/* Included in lx_wpa.c, sharing the station implementation's existing AES,
 * HMAC, PTK derivation and constant-time comparisons. */
#include "ap_wire.h"

/* RFC 3394 wrapping for the fixed 48-byte RSN + GTK KDE + padding block. */
static void
ap_wrap_gtk(const uint8_t *kek, const uint8_t *gtk, uint8_t *out)
{
    uint8_t rk[176], block[16];
    static const uint8_t kde[] = {221,22,0,15,172,1,1,0};
    memset(out, 0xa6, 8);
    memcpy(out + 8, ap_rsn, 22);
    memcpy(out + 30, kde, 8);
    memcpy(out + 38, gtk, 16);
    out[54] = 221; out[55] = 0;
    aes_keys(kek, rk);
    for (unsigned j = 0; j < 6; j++) for (unsigned i = 1; i <= 6; i++) {
        memcpy(block, out, 8); memcpy(block + 8, out + 8*i, 8);
        aes_encrypt(rk, block);
        block[7] ^= (uint8_t)(6*j + i);
        memcpy(out, block, 8); memcpy(out + 8*i, block + 8, 8);
    }
    wipe(rk, sizeof(rk)); wipe(block, sizeof(block));
}

unsigned
lx_ap_key_request(const struct lx_wpa *w, unsigned phase, uint8_t *out)
{
    unsigned size = phase == 1 ? 99 : 155;
    unsigned info = 2 | INFO_PAIRWISE | INFO_ACK;
    if (phase == 3) info |= INFO_MIC | INFO_INSTALL | INFO_SECURE | INFO_ENCRYPTED;
    else if (phase != 1) return 0;
    memset(out, 0, size);
    out[0] = 2; out[1] = 3; out[3] = (uint8_t)(size - 4); out[4] = 2;
    out[5] = (uint8_t)(info >> 8); out[6] = (uint8_t)info; out[8] = 16;
    memcpy(out + AT_REPLAY, w->replay, 8);
    memcpy(out + AT_NONCE, w->own_nonce, 32);
    if (phase == 3) {
        out[AT_DATA_LENGTH + 1] = 56;
        ap_wrap_gtk(w->kek, w->group, out + AT_DATA);
        mic_of(w, 2, out, size, out + AT_MIC);
    }
    return size;
}

int
lx_ap_key_response(struct lx_wpa *w, unsigned phase, const uint8_t *m, unsigned n)
{
    uint8_t mic[16], zeros[32] = {0};
    if ((phase != 1 && phase != 3) || n < AT_DATA || n > MESSAGE_MOST ||
        (m[0] != 1 && m[0] != 2 && m[0] != 3) || m[1] != 3 || m[4] != 2 ||
        4u + ((unsigned)m[2] << 8) + m[3] != n ||
        AT_DATA + ((unsigned)m[97] << 8) + m[98] != n ||
        m[5] != (phase == 1 ? 1 : 3) || m[6] != (2 | INFO_PAIRWISE) ||
        !ct_equal(m + AT_REPLAY, w->replay, 8)) return 0;
    if (phase == 1) {
        if (ct_equal(m + AT_NONCE, zeros, 32) || n - AT_DATA != w->rsn_length ||
            !ct_equal(m + AT_DATA, w->rsn, w->rsn_length)) return 0;
        struct lx_wpa trial = *w;
        memcpy(trial.peer_nonce, m + AT_NONCE, 32);
        derive(&trial);
        mic_of(&trial, 2, m, n, mic);
        int ok = ct_equal(mic, m + AT_MIC, 16);
        if (ok) *w = trial;
        wipe(&trial, sizeof(trial)); wipe(mic, sizeof(mic));
        return ok;
    }
    if (n != AT_DATA || !w->have_keys) return 0;
    mic_of(w, 2, m, n, mic);
    int ok = ct_equal(mic, m + AT_MIC, 16);
    wipe(mic, sizeof(mic));
    return ok;
}
