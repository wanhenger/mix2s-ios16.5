/* All state here is protected by sta_lock. Frames are copied before the RX DMA
 * buffer is recycled. The station worker owns the tail until step() returns. */
#define AP_QUEUE 64u
struct ap_frame { unsigned event, length; unsigned char bytes[1600]; };
static struct ap_frame ap_queue[AP_QUEUE];
static unsigned ap_head, ap_tail;
static const struct polaris_ap_ops *ap_ops;
static struct polaris_ap_request ap_request;
static bool ap_wanted, ap_switching;
static int ap_status, ap_error;

extern void polaris_hotspot_link(const unsigned char *ap, const unsigned char *peer);
void lx_os_ap_link(const unsigned char *ap, const unsigned char *peer)
{
    polaris_hotspot_link(ap, peer);
}

extern void polaris_hotspot_rx(const unsigned char *frame, unsigned long length);

static bool
ap_busy_locked(void)
{
    return ap_wanted || ap_switching || ap_status != 0;
}

void
lx_os_ap_register(const struct polaris_ap_ops *ops)
{
    lck_mtx_lock(&sta_lock);
    ap_ops = ops;
    lck_mtx_unlock(&sta_lock);
}

int
polaris_hotspot_ap_start(const unsigned char *ssid, unsigned int slen,
                         const unsigned char *password, unsigned int plen)
{
    if (!ssid || !password || slen < 1 || slen > 32 || plen < 8 || plen > 63)
        return EINVAL;
    for (unsigned i = 0; i < plen; i++)
        if (password[i] < 0x20 || password[i] > 0x7e) return EINVAL;
    lck_mtx_lock(&sta_lock);
    if (!sta_ops || !ap_ops || ap_busy_locked() || asked_power) {
        int error = (!sta_ops || !ap_ops) ? ENXIO : EBUSY;
        lck_mtx_unlock(&sta_lock);
        return error;
    }
    memcpy(ap_request.ssid, ssid, slen);
    memcpy(ap_request.password, password, plen);
    ap_request.ssid_length = (unsigned char)slen;
    ap_request.password_length = (unsigned char)plen;
    ap_error = 0;
    ap_wanted = true;
    lck_mtx_unlock(&sta_lock);
    thread_wakeup((event_t)&sta_ops);
    return 0;
}

int
polaris_hotspot_ap_stop(void)
{
    lck_mtx_lock(&sta_lock);
    ap_wanted = false;
    bzero(&ap_request, sizeof(ap_request));
    lck_mtx_unlock(&sta_lock);
    thread_wakeup((event_t)&sta_ops);
    return 0;
}

int
polaris_hotspot_ap_status(void)
{
    lck_mtx_lock(&sta_lock);
    int status = ap_status;
    lck_mtx_unlock(&sta_lock);
    return status;
}

int
polaris_hotspot_ap_error(void)
{
    lck_mtx_lock(&sta_lock);
    int error = ap_error;
    lck_mtx_unlock(&sta_lock);
    return error;
}

static int
ap_queue_frame(unsigned event, const unsigned char *frame, unsigned long length)
{
    if (!frame || length < 14 || length > sizeof(ap_queue[0].bytes)) return EINVAL;
    lck_mtx_lock(&sta_lock);
    if (!ap_wanted || !ap_status || (event == AP_TX && ap_status != 2)) {
        lck_mtx_unlock(&sta_lock);
        return ENETDOWN;
    }
    if (ap_head - ap_tail >= AP_QUEUE) {
        lck_mtx_unlock(&sta_lock);
        return ENOBUFS;
    }
    struct ap_frame *slot = &ap_queue[ap_head++ % AP_QUEUE];
    slot->event = event;
    slot->length = (unsigned)length;
    memcpy(slot->bytes, frame, length);
    bool wake = ap_head - ap_tail == 1;
    lck_mtx_unlock(&sta_lock);
    if (wake) thread_wakeup((event_t)&sta_ops);
    return 0;
}

void
lx_os_ap_enqueue(unsigned event, const unsigned char *frame, unsigned length)
{
    (void)ap_queue_frame(event, frame, length);
}

int
polaris_hotspot_tx(const unsigned char *frame, unsigned long length)
{
    return ap_queue_frame(AP_TX, frame, length);
}

void
lx_os_ap_deliver(const unsigned char *frame, unsigned long length)
{
    polaris_hotspot_rx(frame, length);
}

/* Enter and return with sta_lock held. No firmware call or network callback
 * runs under it. A stop supersedes a pending start, even during PMK derivation. */
static void
ap_worker_locked(void)
{
    const struct polaris_ap_ops *ops = ap_ops;
    bool restore = sta_on;
    sta_calls = true;
    if (ap_wanted != (ap_status != 0)) {
        bool start = ap_wanted;
        struct polaris_ap_request request = ap_request;
        bzero(&ap_request, sizeof(ap_request));
        ap_switching = true;
        ap_head = ap_tail = 0;
        lck_mtx_unlock(&sta_lock);
        int error = start ? ops->start(&request, restore) : ops->stop(restore);
        bzero(&request, sizeof(request));
        if (start) hakios_apple80211_event(HAKIOS_STA_LINK, 0);
        lck_mtx_lock(&sta_lock);
        ap_switching = false;
        ap_error = error;
        ap_status = start && !error ? 1 : 0;
        if (!ap_status) {
            ap_wanted = false;
            if (restore && standing.ssid_length && !asked_join && !asked_leave && !asked_power) {
                asked_join_what = standing;
                asked_join = true;
            }
        }
    } else {
        struct ap_frame *slot = ap_head != ap_tail ? &ap_queue[ap_tail % AP_QUEUE] : NULL;
        lck_mtx_unlock(&sta_lock);
        int clients = slot ? ops->step(slot->event, slot->bytes, slot->length) : ops->step(AP_POLL, NULL, 0);
        lck_mtx_lock(&sta_lock);
        if (slot) ap_tail++;
        ap_status = clients == 1 ? 2 : 1;
    }
    sta_calls = false;
    thread_wakeup((event_t)&sta_calls);
}

