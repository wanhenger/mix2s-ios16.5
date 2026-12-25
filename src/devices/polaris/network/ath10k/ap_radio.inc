/* Isolated AP mode. The station worker is the only owner of the vif, channel,
 * WPA state, peer and keys. The IRQ path only validates/copies input frames. */
#include "ap_wire.h"
extern int lx_ap_beacon_on(struct ieee80211_vif *, struct sk_buff *, struct sk_buff *, unsigned);
extern unsigned lx_ap_key_request(const struct lx_wpa *, unsigned, uint8_t *);
extern int lx_ap_key_response(struct lx_wpa *, unsigned, const uint8_t *, unsigned);
static struct {
    bool channel_added, assigned, beacon;
    uint8_t authenticated[6], pmk[32], rsn[257];
    unsigned phase, retries;
    unsigned long long next, expiry;
} ap;

static void
ap_reply(struct lx_radio *r, const uint8_t *dst, unsigned type, unsigned result)
{
    uint8_t *b;
    unsigned len = 30;
    if (type != 0xb0) len += sizeof(ap_rates) + sizeof(ap_more_rates) + sizeof(ap_wmm);
    struct sk_buff *skb = frame_new(r, len, &b);
    if (!skb) return;
    memset(b, 0, len);
    b[0] = (uint8_t)type;
    memcpy(b + 4, dst, 6); memcpy(b + 10, r->vif->addr, 6); memcpy(b + 16, r->vif->addr, 6);
    if (type == 0xb0) { b[26] = 2; b[28] = (uint8_t)result; }
    else {
        b[24] = 0x31; b[25] = 4; b[26] = (uint8_t)result;
        if (!result) { b[28] = 1; b[29] = 0xc0; }
        memcpy(b + 30, ap_rates, sizeof(ap_rates));
        memcpy(b + 30 + sizeof(ap_rates), ap_more_rates, sizeof(ap_more_rates));
        memcpy(b + 30 + sizeof(ap_rates) + sizeof(ap_more_rates), ap_wmm, sizeof(ap_wmm));
    }
    frame_send(r, skb);
}

static void
ap_drop_peer(struct lx_radio *r)
{
    if (ap.phase == 4) lx_tell("polaris-ap: client disconnected\n");
    lx_os_ap_link(NULL, NULL);
    key_drop(r, &r->pairwise_key, true);
    key_drop(r, &r->group_key, false);
    while (r->sta && r->reached > IEEE80211_STA_NOTEXIST) {
        station_state(r, r->reached, r->reached - 1);
        r->reached--;
    }
    r->sta = NULL;
    kfree(r->sta_memory); r->sta_memory = NULL;
    explicit_bzero(&r->wpa, sizeof(r->wpa));
    explicit_bzero(ap.rsn, sizeof(ap.rsn));
    memset(ap.authenticated, 0, sizeof(ap.authenticated));
    ap.phase = ap.retries = ap.expiry = 0;
}

static int
ap_stop(int restore)
{
    struct lx_radio *r = the_radio;
    if (!r || !r->registered) return ENXIO;
    ap_drop_peer(r);
    if (ap.beacon) {
        r->vif->bss_conf.enable_beacon = false;
        bss_changed(r, BSS_CHANGED_BEACON_ENABLED);
    }
    if (r->channel) {
        mutex_lock(&r->wiphy->mtx);
        if (ap.assigned) r->ops->unassign_vif_chanctx(&r->hw, r->vif, &r->vif->bss_conf, r->channel);
        if (r->vif) r->vif->bss_conf.chanctx_conf = NULL;
        if (ap.channel_added) r->ops->remove_chanctx(&r->hw, r->channel);
        mutex_unlock(&r->wiphy->mtx);
        kfree(r->channel); r->channel = NULL;
    }
    station_down(r);
    memset(&r->target, 0, sizeof(r->target));
    explicit_bzero(&ap, sizeof(ap));
    __atomic_store_n(&ap_mode, false, __ATOMIC_RELEASE);
    return restore ? station_up(r) : 0;
}

static int
ap_start(const struct polaris_ap_request *q, int restore)
{
    struct lx_radio *r = the_radio;
    if (!r || !r->registered) return ENXIO;
    if (!q->ssid_length || q->ssid_length > 32 || q->password_length < 8 || q->password_length > 63) return EINVAL;
    if (r->sta) station_leave(r);
    station_down(r);
    __atomic_store_n(&ap_mode, true, __ATOMIC_RELEASE);
    int err = station_up(r);
    if (err) goto failed;
    struct ieee80211_vif *v = r->vif;
    struct ieee80211_hw *hw = &r->hw;
    struct linuxkpi_ieee80211_channel *ch = NULL;
    const unsigned channels[] = {6,1,11};
    unsigned channel = 0;
    for (unsigned i = 0; i < 3; i++) {
        ch = linuxkpi_ieee80211_get_channel(r->wiphy, 2407 + 5 * channels[i]);
        if (ch && ch->max_power > 0 && !(ch->flags & (IEEE80211_CHAN_DISABLED | IEEE80211_CHAN_RADAR |
            IEEE80211_CHAN_NO_IR | IEEE80211_CHAN_NO_OFDM))) { channel = channels[i]; break; }
    }
    if (!channel) { err = EACCES; goto failed; }
    lx_wpa_pmk(q->password, q->password_length, q->ssid, q->ssid_length, ap.pmk);
    v->bss_conf.bssid = v->addr;
    v->bss_conf.txpower = hw->conf.power_level = ch->max_power;
    v->bss_conf.beacon_int = 100; v->bss_conf.dtim_period = 1;
    v->bss_conf.basic_rates = 15; v->bss_conf.assoc_capability = 0x431;
    v->bss_conf.use_short_slot = true; v->bss_conf.use_short_preamble = true;
    v->bss_conf.qos = true;
    if (!hw->conf.listen_interval) hw->conf.listen_interval = 1;
    memcpy(v->cfg.ssid, q->ssid, q->ssid_length); v->cfg.ssid_len = q->ssid_length;
    memset(&r->target, 0, sizeof(r->target));
    memcpy(r->target.address, v->addr, 6);
    memcpy(r->target.elements, ap_rsn, sizeof(ap_rsn));
    r->target.elements_length = sizeof(ap_rsn); r->target.found = true;
    r->target.frequency = ch->center_freq;
    bss_changed(r, BSS_CHANGED_SSID | BSS_CHANGED_BSSID | BSS_CHANGED_BEACON_INT |
                   BSS_CHANGED_BEACON_INFO | BSS_CHANGED_TXPOWER);
    r->channel = kzalloc(sizeof(*r->channel) + hw->chanctx_data_size + 64, GFP_KERNEL);
    if (!r->channel) { err = ENOMEM; goto failed; }
    station_width(r, ch, &r->channel->def);
    r->channel->min_def = r->channel->def;
    r->channel->rx_chains_static = r->channel->rx_chains_dynamic = 2;
    v->bss_conf.chanreq.oper = r->channel->def;
    mutex_lock(&r->wiphy->mtx);
    int ret = r->ops->add_chanctx(hw, r->channel);
    if (!ret) {
        ap.channel_added = true; v->bss_conf.chanctx_conf = r->channel;
        ret = r->ops->assign_vif_chanctx(hw, v, &v->bss_conf, r->channel);
        ap.assigned = !ret;
    }
    mutex_unlock(&r->wiphy->mtx);
    if (ret) { err = -ret; goto failed; }
    unsigned tim = 0;
    uint8_t b[160], p[160], *bp, *pp;
    unsigned bn = ap_advertisement(b,sizeof(b),v->addr,q->ssid,q->ssid_length,channel,&tim);
    unsigned pn = ap_advertisement(p,sizeof(p),v->addr,q->ssid,q->ssid_length,channel,NULL);
    struct sk_buff *bcn = frame_new(r, bn, &bp), *prb = frame_new(r, pn, &pp);
    if (!bcn || !prb) {
        if (bcn) dev_kfree_skb_any(bcn);
        if (prb) dev_kfree_skb_any(prb);
        err = ENOMEM; goto failed;
    }
    memcpy(bp,b,bn); memcpy(pp,p,pn);
    ret = lx_ap_beacon_on(v, bcn, prb, tim);
    dev_kfree_skb_any(bcn); dev_kfree_skb_any(prb);
    if (ret) { err = -ret; goto failed; }
    v->bss_conf.enable_beacon = ap.beacon = true;
    lx_tell("polaris-ap: firmware accepted WPA2 beacon and probe templates, channel %u\n", channel);
    return 0;
failed:
    lx_tell("polaris-ap: start failed %d, restoring station\n", err);
    ap_stop(restore);
    return err;
}

static bool
ap_send(struct lx_radio *r, const uint8_t *frame, unsigned n, bool encrypted)
{
    if (!r->sta || n < 14 || n > 1600) return false;
    bool group = (frame[0] & 1) != 0;
    struct ieee80211_key_conf *key = group ? r->group_key : r->pairwise_key;
    if (encrypted && (!key || r->reached != IEEE80211_STA_AUTHORIZED)) return false;
    uint8_t *bytes;
    struct sk_buff *skb = frame_new(r,n + 18,&bytes);
    if (!skb) return false;
    if (!ap_from_ds(bytes,n + 18,r->vif->addr,frame,n,encrypted)) {
        dev_kfree_skb_any(skb);
        return false;
    }
    struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
    info->flags |= IEEE80211_TX_CTL_ASSIGN_SEQ | IEEE80211_TX_CTL_FIRST_FRAGMENT;
    info->control.hw_key = encrypted ? key : NULL;
    struct ieee80211_tx_control control = { .sta = group ? NULL : r->sta };
    r->ops->tx(&r->hw,&control,skb);
    return true;
}

static void
ap_send_key(struct lx_radio *r, unsigned long long now)
{
    uint8_t frame[14 + 155];
    memcpy(frame,r->sta->addr,6); memcpy(frame + 6,r->vif->addr,6);
    frame[12] = 0x88; frame[13] = 0x8e;
    unsigned n = lx_ap_key_request(&r->wpa, ap.phase, frame + 14);
    if (n) ap_send(r,frame,14 + n,false);
    ap.retries++; ap.next = now + 800000000ull;
}

static void
ap_associate(struct lx_radio *r, const uint8_t *f, unsigned n, unsigned long long now)
{
    unsigned offset = f[0] == 0 ? 28 : 34;
    unsigned response = f[0] == 0 ? 0x10 : 0x30;
    if (n < offset || memcmp(f + 10, ap.authenticated, 6)) return;
    const uint8_t *rsn = ap_association_rsn(f + offset, n - offset, r->vif->cfg.ssid, r->vif->cfg.ssid_len);
    if (!rsn) { ap_reply(r,f + 10,response,40); return; }
    if (r->sta) {
        if (ap.phase == 1 || ap.phase == 3) ap_reply(r,f + 10,response,0);
        return;
    }
    r->sta_memory = kzalloc(64 + sizeof(*r->sta) + r->hw.sta_data_size, GFP_KERNEL);
    if (!r->sta_memory) { ap_reply(r,f + 10,response,17); return; }
    r->sta = (struct ieee80211_sta *)roundup2((uintptr_t)r->sta_memory,64);
    memcpy(r->sta->addr,f + 10,6); memcpy(r->sta->deflink.addr,f + 10,6);
    r->sta->deflink.sta = r->sta; r->sta->link[0] = &r->sta->deflink; r->sta->aid = 1;
    station_abilities(r, f + offset, n - offset);
    r->sta->deflink.ht_cap.ht_supported = false;
    r->sta->deflink.vht_cap.vht_supported = false;
    r->reached = IEEE80211_STA_NOTEXIST;
    while (r->reached < IEEE80211_STA_ASSOC) {
        if (station_state(r,r->reached,r->reached + 1)) {
            ap_reply(r,f + 10,response,17); ap_drop_peer(r); return;
        }
        r->reached++;
    }
    struct lx_wpa *w = &r->wpa;
    memset(w, 0, sizeof(*w));
    memcpy(w->own,r->vif->addr,6); memcpy(w->peer,f + 10,6); memcpy(w->pmk,ap.pmk,32);
    w->rsn_length = 2u + rsn[1]; memcpy(ap.rsn,rsn,w->rsn_length); w->rsn = ap.rsn;
    lx_os_random(w->own_nonce,32); lx_os_random(w->group,16); lx_os_random(w->replay,8);
    w->replay[0] &= 0x7f;
    ap.phase = 1; ap.retries = 0; ap.expiry = now + 8000000000ull;
    lx_tell("polaris-ap: associated, starting WPA2 handshake\n");
    ap_reply(r,f + 10,response,0);
    ap.next = now + 20000000ull;
}

static int
ap_step(unsigned event, const uint8_t *f, unsigned n)
{
    struct lx_radio *r = the_radio;
    unsigned long long now = lx_os_nanoseconds();
    if (!r || !r->vif || !ap.beacon) return 0;
    const uint8_t *own = r->vif->addr;
    if (ap.expiry && now >= ap.expiry) ap_drop_peer(r);
    if (event == AP_MGMT && n >= 24 && !memcmp(f + 4,own,6) && !memcmp(f + 16,own,6) &&
        !(f[10] & 1) && !is_zero_ether_addr(f + 10) && memcmp(f + 10,own,6)) {
        if (f[0] == 0xb0 && n >= 30 && !f[24] && !f[25] && f[26] == 1 && !f[27] && !f[28] && !f[29]) {
            if (r->sta && memcmp(f + 10,ap.authenticated,6)) ap_reply(r,f + 10,0xb0,17);
            else {
                if (r->sta && !(f[1] & 8)) ap_drop_peer(r);
                memcpy(ap.authenticated,f + 10,6);
                if (!r->sta) ap.expiry = now + 5000000000ull;
                ap_reply(r,f + 10,0xb0,0);
            }
        } else if (f[0] == 0 || f[0] == 0x20) ap_associate(r,f,n,now);
        else if ((f[0] == 0xa0 || f[0] == 0xc0) && n >= 26 && !memcmp(f + 10,ap.authenticated,6)) ap_drop_peer(r);
    } else if (r->sta && n >= 14 && event == AP_TX && ap.phase == 4 &&
               !memcmp(f,ap.authenticated,6) && !memcmp(f + 6,own,6)) {
        if (lx_ath10k_tx_ready()) ap_send(r,f,n,true);
    } else if (r->sta && n >= 14 && !memcmp(f + 6, ap.authenticated,6)) {
        if (event == AP_EAPOL && !memcmp(f,own,6) && (ap.phase == 1 || ap.phase == 3) &&
            lx_ap_key_response(&r->wpa,ap.phase,f + 14,n - 14)) {
            if (ap.phase == 1) {
                for (int i = 7; i >= 0; i--) if (++r->wpa.replay[i]) break;
                ap.phase = 3; ap.retries = 0; ap_send_key(r,now);
            } else {
                int ret;
                r->group_key = key_set(r,r->wpa.group,1,false,LX_WPA_CIPHER_CCMP,&ret);
                if (!ret) r->pairwise_key = key_set(r,r->wpa.pairwise,0,true,LX_WPA_CIPHER_CCMP,&ret);
                if (!ret) ret = station_state(r,IEEE80211_STA_ASSOC,IEEE80211_STA_AUTHORIZED);
                if (ret) {
                    lx_tell("polaris-ap: client key installation or authorization failed %d\n",ret);
                    ap_drop_peer(r); return 0;
                }
                r->reached = IEEE80211_STA_AUTHORIZED;
                ap.phase = 4; ap.expiry = now + 300000000000ull;
                lx_os_ap_link(own, r->sta->addr);
                lx_tell("polaris-ap: WPA2 client authorized\n");
            }
        } else if (event == AP_DATA && ap.phase == 4 && (!memcmp(f,own,6) || (f[0] & 1))) {
            ap.expiry = now + 300000000000ull;
            lx_os_ap_deliver(f,n);
        }
    }
    if ((ap.phase == 1 || ap.phase == 3) && now >= ap.next) {
        if (ap.retries >= 4) {
            lx_tell("polaris-ap: WPA2 timeout waiting for message %u\n",ap.phase + 1);
            ap_drop_peer(r);
        }
        else ap_send_key(r,now);
    }
    return ap.phase == 4;
}
static const struct polaris_ap_ops ap_ops = {ap_start, ap_stop, ap_step};
