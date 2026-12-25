/*
 * en1: the modem's packets as a network interface Darwin will use.
 *
 * Darwin's own cellular interface (pdp_ip0) is made by its baseband stack, which is not here. What
 * is here is the kernel's Ethernet-looking interface (hakios.net.c) and configd, which treats an
 * Ethernet interface whose link comes up the way it treats a USB Ethernet adapter: it runs DHCP
 * on it, takes the address, the router and the DNS servers it is given, and routes through it.
 * So the modem's IP packets (the Polaris IPA, QMAP mux 1) are shown as Ethernet frames between two
 * made-up stations, the interface's and "the router's", and this file answers, in the kernel,
 * what the stack asks of the router: ARP for any address (everything is behind the router) and
 * DHCP with the data session's settings (the address and DNS servers the modem got from the
 * network, QMI WDS). Packets to the router go to the modem; packets from the modem
 * come from the router. IPv6 is not carried (the session is IPv4).
 *
 * The mask and the router given to DHCP are not the modem's: a cellular session is a point-to-point
 * link, and its "gateway" need not be in any subnet with the address, which DHCP cannot express.
 * The interface normally gets a /24 and router .1 (or .2). Widen that subnet if the modem
 * assigned what would otherwise be its network or broadcast address.
 */
#ifndef POLARIS_CELL_HOST_TEST
#include <kern/clock.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <sys/kpi_mbuf.h>
#include <sys/systm.h>
#include <sys/hakios.net.h>
#include <sys/hakios.ipa.h>
#include "polaris_ipa_path.h"
#include "polaris_hotspot_ap.h"
#endif
#include "polaris_hotspot.h"

#define CELL_UNIT 1
#define CELL_MUX 1
#define CELL_QUEUE 32
_Static_assert(PH_FRAME == HAKIOS_NET_FRAME_MAX, "Ethernet MTU");

extern bool polaris_cell_online(void);
extern void polaris_hotspot_lost_uplink(void);
void polaris_hotspot_link(const unsigned char *, const unsigned char *);
void polaris_hotspot_rx(const unsigned char *, unsigned long);
bool polaris_cell_start(struct polaris_ipa_path *);
void polaris_cell_stop(void);
void polaris_cell_poll(struct polaris_ipa_path *);

static const uint8_t cell_mac[6] = { 0x02, 0x68, 0x61, 0x6b, 0x69, 0x01 };
static const uint8_t router_mac[6] = { 0x02, 0x68, 0x61, 0x6b, 0x69, 0xfe };

/* This lock serializes the IPA, link state and address translation. The single
 * en1 worker copies RX data before returning DMA ownership. It dispatches to
 * XNU and the WLAN queue only after dropping the lock. */
static LCK_GRP_DECLARE(cell_lock_group, "hakios-cell");
static LCK_MTX_DECLARE(cell_lock, &cell_lock_group);
static struct polaris_ipa_path *polaris_path;
static struct ph_network session;
static struct ph_gateway hotspot;
static bool cell_attached;
static unsigned cell_epoch, ap_epoch;
static struct {
    uint64_t arp, dhcp, sent, received, dropped_out, dropped_in, ap_sent, ap_received;
} counts;

/* Bound backlog while the four hardware buffers are busy. Never send queued
 * traffic from an earlier station or data session. */
struct pending_ip {
    size_t length;
    unsigned peer;
    bool shared;
    uint8_t bytes[PH_FRAME - 14];
};
static struct pending_ip pending[CELL_QUEUE];
static unsigned head, queued;
struct received_ip { size_t length; uint8_t bytes[PH_FRAME]; };
static struct received_ip incoming[CELL_QUEUE];
static unsigned incoming_count;

static uint64_t cell_seconds(void) {
    uint64_t t, ns;
    clock_get_uptime(&t); absolutetime_to_nanoseconds(t, &ns);
    return ns / 1000000000u;
}
static bool online_locked(void) {
    return session.client && polaris_path && !polaris_path->failure &&
        !polaris_path->diag_fault_bits && polaris_cell_online();
}
static bool send_locked(const uint8_t *ip, size_t n, bool shared) {
    if (!online_locked() || n < 20 || n > sizeof(pending[0].bytes)) return false;
    if (!queued && polaris_ipa_path_transmit(polaris_path, CELL_MUX, ip, n)) {
        ++counts.sent; if (shared) ++counts.ap_sent;
        return true;
    }
    /* Queue only on hardware back pressure. A rejected packet or a fault
     * must not block the entire interface behind an unsendable frame. */
    if (queued == CELL_QUEUE || !online_locked() || (!queued &&
            polaris_path->tx_posted - polaris_path->tx_completed < 4)) return false;
    struct pending_ip *item = &pending[(head + queued++) % CELL_QUEUE];
    item->length = n; item->peer = ap_epoch; item->shared = shared;
    memcpy(item->bytes, ip, n);
    return true;
}
static void drain_locked(void) {
    while (queued && online_locked()) {
        struct pending_ip *item = &pending[head];
        if (item->shared && (item->peer != ap_epoch || !ph_leased(&hotspot, cell_seconds()))) {
            ++counts.dropped_out;
        } else if (polaris_ipa_path_transmit(polaris_path, CELL_MUX, item->bytes, item->length)) {
            ++counts.sent; if (item->shared) ++counts.ap_sent;
        } else if (polaris_path->tx_posted - polaris_path->tx_completed >= 4) break;
        else ++counts.dropped_out;
        head = (head + 1) % CELL_QUEUE; --queued;
    }
}

static bool cell_transmit(mbuf_t packet, size_t length) {
    uint8_t frame[PH_FRAME];
    if (length < 14 || length > sizeof(frame) || mbuf_copydata(packet, 0, length, frame)) return false;
    size_t reply = 0;
    bool sent = false;
    lck_mtx_lock(&cell_lock);
    if (!online_locked()) goto out;
    uint16_t type = ph_read16(frame + 12);
    if (type == 0x0806) {
        reply = ph_arp(&session, frame, length, true);
        if (reply) ++counts.arp;
    } else if (type == 0x0800) {
        uint8_t *ip = frame + 14;
        size_t h = ph_ip_header(ip, length - 14);
        if (!h) goto out;
        size_t n = ph_read16(ip + 2);
        if (ph_is_dhcp(ip, h, n - h)) {
            uint8_t event;
            reply = ph_dhcp(&session, frame, length, &event);
            if (reply) {
                ++counts.dhcp;
                printf("cell: en1 DHCP response %u mtu=%u\n", (unsigned)event, session.mtu);
            }
        } else if (ph_read32(ip + 12) == session.client) {
            if (n <= session.mtu) {
                ph_local_tx(&hotspot, ip, h, n - h, cell_seconds());
                sent = send_locked(ip, n, false);
            } else if ((ip[9] == 6 || ip[9] == 17) && !(ph_read16(ip + 6) & 0x1fff)) {
                /* Also inform the phone if configd ignored DHCP's MTU. */
                reply = ph_icmp_error(&session, frame, h, true);
            }
        }
    }
out:
    if (!reply && !sent) ++counts.dropped_out;
    lck_mtx_unlock(&cell_lock);
    if (reply) hakios_net_input_unit(CELL_UNIT, frame, reply);
    return reply || sent;
}

void polaris_hotspot_link(const unsigned char *ap, const unsigned char *peer) {
    lck_mtx_lock(&cell_lock);
    ++ap_epoch;
    ph_link(&hotspot, online_locked() ? &session : NULL, ap, peer);
    lck_mtx_unlock(&cell_lock);
}
void polaris_hotspot_rx(const unsigned char *packet, unsigned long length) {
    uint8_t frame[PH_FRAME];
    if (!packet || length < 14 || length > sizeof(frame)) return;
    size_t n = length;
    memcpy(frame, packet, n);
    lck_mtx_lock(&cell_lock);
    uint64_t previous = hotspot.lease_until, now = cell_seconds();
    enum ph_action action = online_locked() ? ph_from_client(&hotspot, frame, &n, now) : PH_DROP;
    if (previous && (previous <= now || !hotspot.lease_until)) ++ap_epoch;
    if (!previous && hotspot.lease_until) printf("cell: hotspot DHCP lease active\n");
    if (action == PH_UPLINK && !send_locked(frame + 14, n - 14, true)) ++counts.dropped_out;
    lck_mtx_unlock(&cell_lock);
    if (action == PH_CLIENT) (void)polaris_hotspot_tx(frame, n);
}

/* Called by the IPA reader while holding cell_lock. The DMA buffer cannot be
 * retained and the callback must not submit frames to either driver here. */
static void cell_receive(uint8_t mux, const uint8_t *ip, size_t length) {
    if (mux != CELL_MUX || !online_locked() || !ip || length > PH_FRAME - 14 ||
        !ph_ip_header(ip, length) || ph_read16(ip + 2) != length || incoming_count == CELL_QUEUE) {
        ++counts.dropped_in;
        return;
    }
    struct received_ip *r = &incoming[incoming_count++];
    r->length = 14 + length;
    memcpy(r->bytes + 14, ip, length);
}
static unsigned cell_poll(void) {
    static unsigned ticks;
    static unsigned last_completion, last_failure;
    lck_mtx_lock(&cell_lock);
    if (!polaris_path) { lck_mtx_unlock(&cell_lock); return 0; }
    unsigned epoch = cell_epoch, peer = ap_epoch;
    incoming_count = 0;
    unsigned received = polaris_ipa_path_receive(polaris_path, cell_receive);
    drain_locked();
    bool busy = queued || polaris_path->tx_posted != polaris_path->tx_completed;
    unsigned done = polaris_path->tx_completed;
    unsigned failure = polaris_path->failure | polaris_path->diag_fault_bits;
    bool progress = done != last_completion && (done <= 4 || !last_completion);
    if (session.client && (++ticks % 4096 == 0 || progress || failure != last_failure)) {
        printf("cell: en1 tx=%llu rx=%llu dropped=%llu/%llu ARP=%llu DHCP=%llu hotspot=%llu/%llu IPA=%u/%u bad=%u fault=%u\n",
               counts.sent, counts.received, counts.dropped_out, counts.dropped_in,
               counts.arp, counts.dhcp, counts.ap_sent, counts.ap_received,
               polaris_path->tx_posted, polaris_path->tx_completed, polaris_path->rx_bad, polaris_path->failure);
    }
    last_completion = done;
    last_failure = failure;
    lck_mtx_unlock(&cell_lock);
    for (unsigned i = 0; i < incoming_count; ++i) {
        struct received_ip *r = &incoming[i];
        lck_mtx_lock(&cell_lock);
        if (epoch != cell_epoch || !online_locked()) { lck_mtx_unlock(&cell_lock); break; }
        enum ph_action action = peer == ap_epoch ?
            ph_from_modem(&hotspot, r->bytes, r->length, cell_seconds()) : PH_HOST;
        if (action == PH_HOST) ph_ether(&session, r->bytes, 0x0800);
        if (action == PH_DROP) ++counts.dropped_in;
        else {
            ++counts.received;
            if (action == PH_CLIENT) ++counts.ap_received;
            if (action == PH_CLIENT ? counts.ap_received == 1 : counts.received - counts.ap_received == 1)
                printf("cell: first IPv4 return path=%s\n", action == PH_CLIENT ? "hotspot" : "en1");
        }
        lck_mtx_unlock(&cell_lock);
        if (action == PH_CLIENT) (void)polaris_hotspot_tx(r->bytes, r->length);
        else if (action == PH_HOST) hakios_net_input_unit(CELL_UNIT, r->bytes, r->length);
    }
    return received ? received : (unsigned)busy;
}

static struct hakios_net_link cell_link = {
    .name = "the modem through the IPA", .unit = CELL_UNIT,
    .address = { 0x02, 0x68, 0x61, 0x6b, 0x69, 0x01 },
    .wireless = false, .up = false, .transmit = cell_transmit, .poll = cell_poll,
};

void hakios_cell_session(bool up, uint32_t address, uint32_t mask, uint32_t gateway,
                         uint32_t dns1, uint32_t dns2, uint32_t mtu) {
    (void)mask; (void)gateway;
    lck_mtx_lock(&cell_lock);
    up = up && cell_attached && polaris_path && address && mtu >= 576 && mtu <= 1500;
    bool was_up = session.client != 0;
    bool changed = was_up && (!up || session.client != address || session.dns1 != dns1 ||
                              session.dns2 != dns2 || session.mtu != mtu);
    if (!up || changed) {
        ++cell_epoch; ++ap_epoch; head = queued = 0;
        ph_link(&hotspot, NULL, NULL, NULL);
        memset(hotspot.local_until, 0, sizeof(hotspot.local_until));
        memset(&session, 0, sizeof(session));
    }
    if (up) {
        session.client = address; session.mtu = mtu;
        session.mask = 0xffffff00u;
        while (session.mask && ((address & ~session.mask) == 0 || (address | session.mask) == 0xffffffffu))
            session.mask <<= 1;
        session.router = (address & session.mask) | 1;
        if (session.router == address) ++session.router;
        session.dns1 = dns1; session.dns2 = dns2;
        memcpy(session.server_mac, router_mac, 6); memcpy(session.client_mac, cell_mac, 6);
    }
    lck_mtx_unlock(&cell_lock);
    if (changed) {
        polaris_hotspot_lost_uplink();
        hakios_net_link_state_unit(CELL_UNIT, false);
    }
    if (up && (!was_up || changed)) hakios_net_link_state_unit(CELL_UNIT, true);
}

/* The modem worker alone starts/stops the path. Once en1 exists, only its
 * worker services DMA until stop detaches the path under the same mutex. */
void hakios_cell_attach(void) {
    if (!cell_attached) cell_attached = hakios_net_attach(&cell_link);
}
bool polaris_cell_start(struct polaris_ipa_path *path) {
    if (!path || !path->rx_ready || !path->tx_ready || path->failure) return false;
    hakios_cell_attach();
    if (!cell_attached) return false;
    lck_mtx_lock(&cell_lock);
    polaris_path = path;
    lck_mtx_unlock(&cell_lock);
    return true;
}
void polaris_cell_stop(void) {
    hakios_cell_session(false, 0, 0, 0, 0, 0, 0);
    lck_mtx_lock(&cell_lock);
    polaris_path = NULL;
    lck_mtx_unlock(&cell_lock);
}
void polaris_cell_poll(struct polaris_ipa_path *path) {
    lck_mtx_lock(&cell_lock);
    if (!polaris_path && path) polaris_ipa_path_poll(path);
    lck_mtx_unlock(&cell_lock);
}
