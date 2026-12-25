/* WPA2-Personal, CCMP only. No open or legacy fallback. */
#ifndef POLARIS_AP_WIRE_H
#define POLARIS_AP_WIRE_H
static const uint8_t ap_rsn[] = {
    48,20, 1,0, 0,15,172,4, 1,0,0,15,172,4, 1,0,0,15,172,2, 0,0
};
static const uint8_t ap_rates[] = {1,8, 0x82,0x84,0x8b,0x96,12,18,24,36};
static const uint8_t ap_more_rates[] = {50,4,48,72,96,108};
static const uint8_t ap_wmm[] = {221,24,0,80,242,2,1,1,0,0,
    3,0xa4,0,0, 0x27,0xa4,0,0, 0x42,0x43,94,0, 0x62,0x32,47,0};
static unsigned
ap_advertisement(uint8_t *out, unsigned capacity, const uint8_t *addr, const uint8_t *ssid,
                 unsigned slen, unsigned channel, unsigned *tim)
{
    if (capacity < 160 || slen == 0 || slen > 32 || channel < 1 || channel > 11) return 0;
    memset(out, 0, 36);
    out[0] = tim ? 0x80 : 0x50;
    memset(out + 4, 0xff, 6);
    memcpy(out + 10, addr, 6); memcpy(out + 16, addr, 6);
    out[32] = 100; /* 100 TU */
    out[34] = 0x31; out[35] = 4; /* ESS, Privacy, short preamble and short slot */
    unsigned n = 36;
    out[n++] = 0; out[n++] = (uint8_t)slen;
    memcpy(out + n, ssid, slen); n += slen;
    memcpy(out + n, ap_rates, sizeof(ap_rates)); n += sizeof(ap_rates);
    out[n++] = 3; out[n++] = 1; out[n++] = (uint8_t)channel;
    if (tim) {
        const uint8_t dtim[] = {5,4,0,1,0,0};
        *tim = n; memcpy(out + n, dtim, sizeof(dtim)); n += sizeof(dtim);
    }
    out[n++] = 42; out[n++] = 1; out[n++] = 0;
    memcpy(out + n, ap_rsn, sizeof(ap_rsn)); n += sizeof(ap_rsn);
    memcpy(out + n, ap_more_rates, sizeof(ap_more_rates)); n += sizeof(ap_more_rates);
    memcpy(out + n, ap_wmm, sizeof(ap_wmm)); n += sizeof(ap_wmm);
    return n;
}

/* Require exactly one unambiguous WPA2-PSK/CCMP pair. PMF-required, TKIP,
 * WPA1, alternative AKMs and malformed or duplicated IEs are rejected. */
static int
ap_accept_rsn(const uint8_t *ie, unsigned size)
{
    if (size < 20 || size != 2u + ie[1] || ie[0] != 48 || memcmp(ie + 2, ap_rsn + 2, 18)) return 0;
    if (size == 20) return 1;
    if (size < 22 || (ie[20] & 0x42)) return 0;
    if (size == 22) return 1;
    if (size < 24) return 0;
    unsigned rest = 24u + 16u * ((unsigned)ie[22] | ((unsigned)ie[23] << 8));
    return size == rest || (size == rest + 4 && (ie[20] & 0x80));
}
static const uint8_t *
ap_association_rsn(const uint8_t *ies, unsigned n, const uint8_t *ssid, unsigned slen)
{
    const uint8_t *rsn = NULL;
    int named = 0, rates = 0;
    while (n) {
        if (n < 2 || 2u + ies[1] > n) return NULL;
        unsigned size = 2u + ies[1];
        if (ies[0] == 0) {
            if (named || slen != ies[1] || memcmp(ies + 2, ssid, slen)) return NULL;
            named = 1;
        } else if (ies[0] == 48) {
            if (rsn || !ap_accept_rsn(ies, size)) return NULL;
            rsn = ies;
        } else if (ies[0] == 1 && ies[1] > 0 && ies[1] <= 8) rates = 1;
        ies += size; n -= size;
    }
    return named && rates ? rsn : NULL;
}
/* Native Wi-Fi frames go to HTT with the MAC header present. Native mode
 * inserts CCMP IV/MIC in firmware, so only the 802.11 and SNAP headers belong
 * here. Plaintext transmission is limited to 802.1X before key installation. */
static unsigned
ap_from_ds(uint8_t *out, unsigned capacity, const uint8_t *bssid,
           const uint8_t *eth, unsigned n, int protected_data)
{
    if (n < 14 || n > 1600 || capacity < n + 18) return 0;
    int eapol = eth[12] == 0x88 && eth[13] == 0x8e;
    if (!!protected_data == eapol) return 0;
    memset(out, 0, 24);
    out[0] = 8; out[1] = protected_data ? 0x42 : 0x02;
    memcpy(out + 4, eth, 6);
    memcpy(out + 10, bssid, 6);
    memcpy(out + 16, eth + 6, 6);
    const uint8_t snap[] = {0xaa,0xaa,3,0,0,0};
    memcpy(out + 24,snap,sizeof(snap));
    memcpy(out + 30,eth + 12,n - 12);
    return n + 18;
}
#endif
