/*
 * camera_h264.h -- small real-time H.264 Baseline (Intra_16x16 only, all-IDR) encoder.
 *
 * Used by the HakiOS camera video path to replace the extremely slow software
 * HEVC reference encoder.  Input is NV12 (420f: Y plane + interleaved UV plane).
 * Output is one length-prefixed (AVCC) access unit per frame plus an avcC
 * configuration record.  Every frame is an IDR picture with SPS/PPS available
 * through cam_h264_avcc_config().
 *
 * Design notes:
 *  - every macroblock is Intra_16x16 (V/H/DC/Plane chosen by SAD); luma uses
 *    the DC Hadamard path, chroma uses chroma DC Hadamard + 4x4 AC blocks.
 *  - encoder reconstruction mirrors the FFmpeg 8-bit decoder arithmetic exactly
 *    (int16 coefficient storage, dequant shifts, IDCT rounding) so that the
 *    decoded picture matches the encoder's reference pixels bit for bit when
 *    the loop filter is disabled.
 *  - one slice per group of macroblock rows, no deblocking by default.
 */
#ifndef CAMERA_H264_H
#define CAMERA_H264_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

#include "camera_h264_tables.h"

#define CH264_SCALE_BITS 20
#define CH264_PAD 16
#define CH264_MAX_SLICES 8
#define CH264_MAX_WORKERS 4
#if defined(__GNUC__)
#define CH264_FORCE_INLINE static inline __attribute__((always_inline))
#else
#define CH264_FORCE_INLINE static inline
#endif

typedef struct cam_h264 {
    int width, height;      /* visible size (even numbers) */
    int cw, ch;             /* coded size, multiples of 16 */
    int mbw, mbh;
    int qp;
    int deblock;            /* 1: signal in-loop deblocking enabled */
    int nslices;
    int slice_rows[CH264_MAX_SLICES + 1];
    int frame_index;
    int repeat_headers;     /* include SPS/PPS NALs in the first access unit */
    int dc_nc_from_ac;      /* 1: luma DC nC predicted from neighbouring AC nnz (FFmpeg) */
    int overflow;
    int nthreads;           /* >1: run slices on the worker pool */

    /* source planes (coded size, padded by edge replication) */
    uint8_t *src_y, *src_cb, *src_cr;
    int stride_y, stride_c; /* cw, cw/2 */

    /* reconstructed planes with CH264_PAD border, initialised with 128 */
    uint8_t *recon_y, *recon_cb, *recon_cr;
    int rys, rcs;

    /* quantiser tables for current qp */
    int mult4[3], dqraw4[3], maxlvl4[3];
    int mult_dc, maxlvl_dc, dq0raw;
    int mult_c4[3], dqraw_c4[3], maxlvl_c4[3];
    int mult_cdc, maxlvl_cdc, dq0craw;

    /* neighbour non-zero counts, one entry per MB (raster order) */
    uint8_t *nnz_ldc;       /* [mbw*mbh] */
    uint8_t *nnz_lac;       /* [mbw*mbh*16], spatial by*4+bx */
    uint8_t *nnz_cdc;       /* [mbw*mbh*2] */
    uint8_t *nnz_cac;       /* [mbw*mbh*8], comp*4 + by*2+bx */

    uint8_t *sps, *pps;
    int sps_len, pps_len;
    uint8_t *avcccfg;
    int avcccfg_len;

    uint8_t *out;
    int out_len, out_cap;
    uint8_t *rbsp[CH264_MAX_SLICES];
    int rbsp_cap[CH264_MAX_SLICES];
    uint8_t *eb[CH264_MAX_SLICES];
    int eb_cap[CH264_MAX_SLICES];
    int slice_eb_len[CH264_MAX_SLICES];
    int slice_fail[CH264_MAX_SLICES];
} cam_h264_t;

/* ------------------------------------------------------------------ */
/* bit writer                                                          */
/* ------------------------------------------------------------------ */

typedef struct ch264_bw {
    uint8_t *buf;
    int cap;
    int len;
    uint64_t acc;
    int nbits;
    int overflow;
} ch264_bw_t;

static void ch264_bw_init(ch264_bw_t *b, uint8_t *buf, int cap)
{
    b->buf = buf;
    b->cap = cap;
    b->len = 0;
    b->acc = 0;
    b->nbits = 0;
    b->overflow = 0;
}

static void ch264_bw_put(ch264_bw_t *b, uint32_t val, int n)
{
    if (n <= 0)
        return;
    if (n < 32)
        val &= (1u << n) - 1u;
    b->acc = (b->acc << n) | (uint64_t)val;
    b->nbits += n;
    while (b->nbits >= 8) {
        b->nbits -= 8;
        if (b->len < b->cap)
            b->buf[b->len++] = (uint8_t)(b->acc >> b->nbits);
        else
            b->overflow = 1;
    }
    if (b->nbits > 0)
        b->acc &= ((uint64_t)1 << b->nbits) - 1;
    else
        b->acc = 0;
}

static void ch264_bw_zeros(ch264_bw_t *b, int n)
{
    while (n > 32) {
        ch264_bw_put(b, 0, 32);
        n -= 32;
    }
    if (n > 0)
        ch264_bw_put(b, 0, n);
}

static void ch264_bw_ue(ch264_bw_t *b, uint32_t v)
{
    uint32_t x = v + 1;
    int k = 31 - __builtin_clz(x);
    if (k)
        ch264_bw_zeros(b, k);
    ch264_bw_put(b, x, k + 1);
}

static void ch264_bw_se(ch264_bw_t *b, int v)
{
    uint32_t code = v <= 0 ? (uint32_t)(-2 * v) : (uint32_t)(2 * v - 1);
    ch264_bw_ue(b, code);
}

/* ------------------------------------------------------------------ */
/* small helpers                                                       */
/* ------------------------------------------------------------------ */

static inline int ch264_clip255(int v)
{
    return v < 0 ? 0 : (v > 255 ? 255 : v);
}

static inline int ch264_nc(int haveA, int nA, int haveB, int nB)
{
    if (haveA && haveB)
        return (nA + nB + 1) >> 1;
    if (haveA)
        return nA;
    if (haveB)
        return nB;
    return 0;
}

/* zigzag scan position -> raster (v*4+u) and FFmpeg memory layout (u*4+v) */
static const uint8_t ch264_zz_raster[16] = {
    0, 1, 4, 8, 5, 2, 3, 6, 9, 12, 13, 10, 7, 11, 14, 15
};
static const uint8_t ch264_zz_fi[16] = {
    0, 4, 1, 2, 5, 8, 12, 9, 6, 3, 7, 10, 13, 14, 11, 15
};

/* luma 4x4 block decode/transmission order k -> (bx, by) */
static const uint8_t ch264_blk_of_k[16][2] = {
    {0, 0}, {1, 0}, {0, 1}, {1, 1},
    {2, 0}, {3, 0}, {2, 1}, {3, 1},
    {0, 2}, {1, 2}, {0, 3}, {1, 3},
    {2, 2}, {3, 2}, {2, 3}, {3, 3},
};

static inline int ch264_k_of_blk(int bx, int by)
{
    int i8x8 = ((by >> 1) << 1) | (bx >> 1);
    int i4x4 = ((by & 1) << 1) | (bx & 1);
    return (i8x8 << 2) | i4x4;
}

/* quantiser class ((v & 1) + (u & 1)) of zigzag scan position s (same value
 * for the raster index ch264_zz_raster[s] and the FFmpeg index ch264_zz_fi[s]) */
static const uint8_t ch264_cls_scan[16] = {
    0, 1, 1, 0, 2, 0, 1, 1, 1, 1, 2, 0, 2, 1, 1, 2
};

CH264_FORCE_INLINE int ch264_quant(int w, int mult, int maxlvl)
{
    int s = w >> 31;
    int a = (w ^ s) - s;
    int l = (int)(((int64_t)a * (int64_t)mult + (1 << (CH264_SCALE_BITS - 1))) >> CH264_SCALE_BITS);
    if (l > maxlvl)
        l = maxlvl;
    return (l ^ s) - s;
}

/*
 * Quantise the 15 AC coefficients of a 4x4 block (raster W -> scan order
 * int16 levels, lk[0] unused).  Returns a 15-bit mask : bit (s-1) is set when
 * scan position s is non-zero.
 */
CH264_FORCE_INLINE uint32_t ch264_quant_ac16(const int *wk, int16_t *lk, const int *m4, const int *mx)
{
    uint32_t mask = 0;
    int v;
    lk[0] = 0;
#define CH264_Q1(s_) do { \
        v = ch264_quant(wk[ch264_zz_raster[s_]], m4[ch264_cls_scan[s_]], mx[ch264_cls_scan[s_]]); \
        lk[s_] = (int16_t)v; \
        mask |= (uint32_t)(v != 0) << ((s_) - 1); \
    } while (0)
    CH264_Q1(1); CH264_Q1(2); CH264_Q1(3); CH264_Q1(4); CH264_Q1(5);
    CH264_Q1(6); CH264_Q1(7); CH264_Q1(8); CH264_Q1(9); CH264_Q1(10);
    CH264_Q1(11); CH264_Q1(12); CH264_Q1(13); CH264_Q1(14); CH264_Q1(15);
#undef CH264_Q1
    return mask;
}

/* ------------------------------------------------------------------ */
/* transforms                                                          */
/* ------------------------------------------------------------------ */

/* forward 4x4 integer transform: in/out raster (row = v, col = u) */
CH264_FORCE_INLINE void ch264_fdct4(const int *in, int *out)
{
    int t[16];
    for (int r = 0; r < 4; r++) {
        int x0 = in[r * 4 + 0], x1 = in[r * 4 + 1], x2 = in[r * 4 + 2], x3 = in[r * 4 + 3];
        int s0 = x0 + x3, s1 = x1 + x2, s2 = x1 - x2, s3 = x0 - x3;
        t[r * 4 + 0] = s0 + s1;
        t[r * 4 + 1] = 2 * s3 + s2;
        t[r * 4 + 2] = s0 - s1;
        t[r * 4 + 3] = s3 - 2 * s2;
    }
    for (int c = 0; c < 4; c++) {
        int x0 = t[0 * 4 + c], x1 = t[1 * 4 + c], x2 = t[2 * 4 + c], x3 = t[3 * 4 + c];
        int s0 = x0 + x3, s1 = x1 + x2, s2 = x1 - x2, s3 = x0 - x3;
        out[0 * 4 + c] = s0 + s1;
        out[1 * 4 + c] = 2 * s3 + s2;
        out[2 * 4 + c] = s0 - s1;
        out[3 * 4 + c] = s3 - 2 * s2;
    }
}

/* 4x4 Hadamard H4 * M * H4, indexing a*4+b */
CH264_FORCE_INLINE void ch264_hadamard4(const int *in, int *out)
{
    int t[16];
    for (int r = 0; r < 4; r++) {
        int x0 = in[r * 4 + 0], x1 = in[r * 4 + 1], x2 = in[r * 4 + 2], x3 = in[r * 4 + 3];
        t[r * 4 + 0] = x0 + x1 + x2 + x3;
        t[r * 4 + 1] = x0 + x1 - x2 - x3;
        t[r * 4 + 2] = x0 - x1 - x2 + x3;
        t[r * 4 + 3] = x0 - x1 + x2 - x3;
    }
    for (int c = 0; c < 4; c++) {
        int x0 = t[0 * 4 + c], x1 = t[1 * 4 + c], x2 = t[2 * 4 + c], x3 = t[3 * 4 + c];
        out[0 * 4 + c] = x0 + x1 + x2 + x3;
        out[1 * 4 + c] = x0 + x1 - x2 - x3;
        out[2 * 4 + c] = x0 - x1 - x2 + x3;
        out[3 * 4 + c] = x0 - x1 + x2 - x3;
    }
}

/*
 * Inverse 4x4 transform with FFmpeg's exact 8-bit arithmetic, fused with the
 * prediction add and 8-bit clip.  blk is in FFmpeg memory layout
 * (fi = u*4+v, int16); pred/dst point at the top-left pixel of the 4x4 block.
 */
CH264_FORCE_INLINE void ch264_idct4_add(const int16_t *blk, const uint8_t *pred, int pstride,
                            uint8_t *dst, int dstride)
{
    int16_t t[16];
    memcpy(t, blk, sizeof(t));
    t[0] = (int16_t)(t[0] + 32);
    for (int i = 0; i < 4; i++) {
        uint32_t z0 = (uint32_t)(int32_t)t[i] + (uint32_t)(int32_t)t[i + 8];
        uint32_t z1 = (uint32_t)(int32_t)t[i] - (uint32_t)(int32_t)t[i + 8];
        uint32_t z2 = (uint32_t)((int32_t)t[i + 4] >> 1) - (uint32_t)(int32_t)t[i + 12];
        uint32_t z3 = (uint32_t)(int32_t)t[i + 4] + (uint32_t)((int32_t)t[i + 12] >> 1);
        t[i] = (int16_t)(z0 + z3);
        t[i + 4] = (int16_t)(z1 + z2);
        t[i + 8] = (int16_t)(z1 - z2);
        t[i + 12] = (int16_t)(z0 - z3);
    }
    for (int i = 0; i < 4; i++) {
        uint32_t z0 = (uint32_t)(int32_t)t[4 * i + 0] + (uint32_t)(int32_t)t[4 * i + 2];
        uint32_t z1 = (uint32_t)(int32_t)t[4 * i + 0] - (uint32_t)(int32_t)t[4 * i + 2];
        uint32_t z2 = (uint32_t)((int32_t)t[4 * i + 1] >> 1) - (uint32_t)(int32_t)t[4 * i + 3];
        uint32_t z3 = (uint32_t)(int32_t)t[4 * i + 1] + (uint32_t)((int32_t)t[4 * i + 3] >> 1);
        int r0 = (int32_t)(z0 + z3) >> 6;
        int r1 = (int32_t)(z1 + z2) >> 6;
        int r2 = (int32_t)(z1 - z2) >> 6;
        int r3 = (int32_t)(z0 - z3) >> 6;
        dst[0 * dstride + i] = (uint8_t)ch264_clip255((int)pred[0 * pstride + i] + r0);
        dst[1 * dstride + i] = (uint8_t)ch264_clip255((int)pred[1 * pstride + i] + r1);
        dst[2 * dstride + i] = (uint8_t)ch264_clip255((int)pred[2 * pstride + i] + r2);
        dst[3 * dstride + i] = (uint8_t)ch264_clip255((int)pred[3 * pstride + i] + r3);
    }
}

/* ------------------------------------------------------------------ */
/* intra prediction                                                    */
/* ------------------------------------------------------------------ */

/*
 * Intra_16x16 prediction into dst (16x16 uint8, row stride 16) fused with the
 * SAD against src (row stride `stride`).  Returns the SAD.
 * mode: 0=V, 1=H, 2=DC, 3=Plane (bitstream mb_type order)
 */
CH264_FORCE_INLINE int ch264_pred16_sad(int mode, uint8_t *dst, const uint8_t *src, int stride,
                                   const uint8_t *top, const uint8_t *left, int tlc,
                                   int have_top, int have_left)
{
    int sad = 0;
    if (mode == 0) {
        for (int y = 0; y < 16; y++) {
            const uint8_t *s = src + y * stride;
            uint8_t *d = dst + y * 16;
            for (int x = 0; x < 16; x++) {
                int p = top[x];
                d[x] = (uint8_t)p;
                int df = (int)s[x] - p;
                sad += df < 0 ? -df : df;
            }
        }
    } else if (mode == 1) {
        for (int y = 0; y < 16; y++) {
            const uint8_t *s = src + y * stride;
            uint8_t *d = dst + y * 16;
            int p = left[y];
            memset(d, p, 16);
            for (int x = 0; x < 16; x++) {
                int df = (int)s[x] - p;
                sad += df < 0 ? -df : df;
            }
        }
    } else if (mode == 2) {
        int dc;
        if (have_top && have_left) {
            int sum = 0;
            for (int i = 0; i < 16; i++)
                sum += top[i] + left[i];
            dc = (sum + 16) >> 5;
        } else if (have_top) {
            int sum = 0;
            for (int i = 0; i < 16; i++)
                sum += top[i];
            dc = (sum + 8) >> 4;
        } else if (have_left) {
            int sum = 0;
            for (int i = 0; i < 16; i++)
                sum += left[i];
            dc = (sum + 8) >> 4;
        } else {
            dc = 128;
        }
        for (int y = 0; y < 16; y++) {
            const uint8_t *s = src + y * stride;
            uint8_t *d = dst + y * 16;
            memset(d, dc, 16);
            for (int x = 0; x < 16; x++) {
                int df = (int)s[x] - dc;
                sad += df < 0 ? -df : df;
            }
        }
    } else {
        int H = 0, V = 0;
        for (int i = 1; i <= 8; i++) {
            int tp = top[7 + i];
            int tm = (i == 8) ? tlc : top[7 - i];
            int lp = left[7 + i];
            int lm = (i == 8) ? tlc : left[7 - i];
            H += i * (tp - tm);
            V += i * (lp - lm);
        }
        int b = (5 * H + 32) >> 6;
        int c = (5 * V + 32) >> 6;
        int a = 16 * (top[15] + left[15] + 1) - 7 * (b + c);
        for (int y = 0; y < 16; y++) {
            const uint8_t *s = src + y * stride;
            uint8_t *d = dst + y * 16;
            int ay = a + c * y;
            for (int x = 0; x < 16; x++) {
                int v = (ay + b * x) >> 5;
                v = v < 0 ? 0 : (v > 255 ? 255 : v);
                d[x] = (uint8_t)v;
                int df = (int)s[x] - v;
                sad += df < 0 ? -df : df;
            }
        }
    }
    return sad;
}

/*
 * Intra 8x8 chroma prediction into dst (8x8 uint8, row stride 8) fused with
 * the SAD against src (row stride `stride`).  Returns the SAD.
 * mode: 0=DC, 1=H, 2=V, 3=Plane (bitstream intra_chroma_pred_mode order)
 */
CH264_FORCE_INLINE int ch264_pred8_sad(int mode, uint8_t *dst, const uint8_t *src, int stride,
                                  const uint8_t *top, const uint8_t *left, int tlc,
                                  int have_top, int have_left)
{
    int sad = 0;
    if (mode == 0) {
        int st0 = top[0] + top[1] + top[2] + top[3];
        int st1 = top[4] + top[5] + top[6] + top[7];
        int sl0 = left[0] + left[1] + left[2] + left[3];
        int sl1 = left[4] + left[5] + left[6] + left[7];
        int pv[4];
        if (have_top && have_left) {
            pv[0] = (st0 + sl0 + 4) >> 3;
            pv[1] = (st1 + 2) >> 2;
            pv[2] = (sl1 + 2) >> 2;
            pv[3] = (st1 + sl1 + 4) >> 3;
        } else if (have_top) {
            pv[0] = pv[2] = (st0 + 2) >> 2;
            pv[1] = pv[3] = (st1 + 2) >> 2;
        } else if (have_left) {
            pv[0] = pv[1] = (sl0 + 2) >> 2;
            pv[2] = pv[3] = (sl1 + 2) >> 2;
        } else {
            pv[0] = pv[1] = pv[2] = pv[3] = 128;
        }
        for (int y = 0; y < 8; y++) {
            const uint8_t *s = src + y * stride;
            uint8_t *d = dst + y * 8;
            int p0 = (y < 4) ? pv[0] : pv[2];
            int p1 = (y < 4) ? pv[1] : pv[3];
            d[0] = d[1] = d[2] = d[3] = (uint8_t)p0;
            d[4] = d[5] = d[6] = d[7] = (uint8_t)p1;
            for (int x = 0; x < 4; x++) {
                int df = (int)s[x] - p0;
                sad += df < 0 ? -df : df;
            }
            for (int x = 4; x < 8; x++) {
                int df = (int)s[x] - p1;
                sad += df < 0 ? -df : df;
            }
        }
    } else if (mode == 1) {
        for (int y = 0; y < 8; y++) {
            const uint8_t *s = src + y * stride;
            uint8_t *d = dst + y * 8;
            int p = left[y];
            memset(d, p, 8);
            for (int x = 0; x < 8; x++) {
                int df = (int)s[x] - p;
                sad += df < 0 ? -df : df;
            }
        }
    } else if (mode == 2) {
        for (int y = 0; y < 8; y++) {
            const uint8_t *s = src + y * stride;
            uint8_t *d = dst + y * 8;
            for (int x = 0; x < 8; x++) {
                int p = top[x];
                d[x] = (uint8_t)p;
                int df = (int)s[x] - p;
                sad += df < 0 ? -df : df;
            }
        }
    } else {
        int H = 0, V = 0;
        for (int i = 0; i < 4; i++) {
            int tp = top[4 + i];
            int tm = (i == 3) ? tlc : top[2 - i];
            int lp = left[4 + i];
            int lm = (i == 3) ? tlc : left[2 - i];
            H += (i + 1) * (tp - tm);
            V += (i + 1) * (lp - lm);
        }
        int b = (34 * H + 32) >> 6;
        int c = (34 * V + 32) >> 6;
        int a = 16 * (top[7] + left[7] + 1) - 3 * (b + c);
        for (int y = 0; y < 8; y++) {
            const uint8_t *s = src + y * stride;
            uint8_t *d = dst + y * 8;
            int ay = a + c * y;
            for (int x = 0; x < 8; x++) {
                int v = (ay + b * x) >> 5;
                v = v < 0 ? 0 : (v > 255 ? 255 : v);
                d[x] = (uint8_t)v;
                int df = (int)s[x] - v;
                sad += df < 0 ? -df : df;
            }
        }
    }
    return sad;
}

/* ------------------------------------------------------------------ */
/* CAVLC residual writer                                               */
/* ------------------------------------------------------------------ */

/*
 * coef[] is in zigzag scan order (index 0 = DC for full blocks; for AC blocks
 * coef[0] is the first AC coefficient).  `tc` is the number of non-zero
 * coefficients and `last` the index of the last non-zero one (-1 if tc == 0).
 * Returns TotalCoeff.
 *
 * The bit writer state is kept in local registers for the whole block and
 * flushed 32 bits at a time; the caller must leave at least 256 bytes of
 * headroom in the slice buffer (checked here).
 */
/*
 * coef[] is in zigzag scan order (index 0 = DC for full blocks; for AC blocks
 * coef[0] is the first AC coefficient).  nzmask has bit i set when coef[i] is
 * non-zero.  Returns TotalCoeff.
 *
 * The bit writer state lives in local registers for the whole block and is
 * flushed 32 bits at a time; the caller must leave at least 256 bytes of
 * headroom in the slice buffer (checked here).
 */
CH264_FORCE_INLINE int ch264_write_block(ch264_bw_t *bw, const int16_t *coef, int max_coeff,
                             int chroma_dc, int nc, uint32_t nzmask)
{
    if (bw->overflow)
        return 0;
    if (bw->len + 256 > bw->cap) {
        bw->overflow = 1;
        return 0;
    }
    uint8_t *p = bw->buf + bw->len;
    uint64_t acc = bw->acc;
    int nb = bw->nbits;

#define CH264_BW_PUT(v_, n_) do { \
        int _n = (n_); \
        if (_n > 0) { \
            uint64_t _v = (uint64_t)(v_); \
            if (_n < 32) \
                _v &= ((uint64_t)1 << _n) - 1; \
            else \
                _v &= 0xFFFFFFFFull; \
            acc = (acc << _n) | _v; \
            nb += _n; \
            if (nb >= 32) { \
                nb -= 32; \
                uint32_t _w = (uint32_t)(acc >> nb); \
                p[0] = (uint8_t)(_w >> 24); \
                p[1] = (uint8_t)(_w >> 16); \
                p[2] = (uint8_t)(_w >> 8); \
                p[3] = (uint8_t)_w; \
                p += 4; \
            } \
        } \
    } while (0)

    int idx = chroma_dc ? 4 : (nc < 2 ? 0 : (nc < 4 ? 1 : (nc < 8 ? 2 : 3)));
    int tc = nzmask ? __builtin_popcount(nzmask) : 0;
    if (tc == 0) {
        CH264_BW_PUT(ch264_coeff_token[idx][0][0][0], ch264_coeff_token[idx][0][0][1]);
        goto done;
    }

    {
        int hi = 31 - __builtin_clz(nzmask);
        int tz = (hi + 1) - tc;
        int t1 = 0;
        uint32_t sign = 0;
        {
            uint32_t m = nzmask;
            for (int i = 0; i < 3 && m; i++) {
                int k = 31 - __builtin_clz(m);
                m &= ~(1u << k);
                int v = coef[k];
                if (v == 1 || v == -1) {
                    t1++;
                    sign = (sign << 1) | (v < 0 ? 1u : 0u);
                } else {
                    break;
                }
            }
        }
        CH264_BW_PUT(ch264_coeff_token[idx][tc][t1][0], ch264_coeff_token[idx][tc][t1][1]);
        if (t1)
            CH264_BW_PUT(sign, t1);

        int sl = (tc > 10 && t1 < 3) ? 1 : 0;
        int run[16];
        uint32_t m = nzmask;
        for (int i = 0; i < tc; i++) {
            int k = 31 - __builtin_clz(m);
            m &= ~(1u << k);
            int v = coef[k];
            int nextk = m ? (31 - __builtin_clz(m)) : -1;
            run[i] = k - nextk - 1;
            if (i < t1)
                continue;
            int code = v > 0 ? 2 * (v - 1) : 2 * (-v - 1) + 1;
            if (i == t1 && t1 < 3)
                code -= 2;
            int prefix, suffix_size, suffix;
            if (sl == 0) {
                if (code < 14) {
                    prefix = code;
                    suffix = 0;
                    suffix_size = 0;
                } else if (code < 30) {
                    prefix = 14;
                    suffix = code - 14;
                    suffix_size = 4;
                } else {
                    prefix = 15;
                    suffix = code - 30;
                    suffix_size = 12;
                }
            } else {
                prefix = code >> sl;
                suffix = code - (prefix << sl);
                suffix_size = sl;
                if (prefix >= 15) {
                    prefix = 15;
                    suffix = code - (15 << sl);
                    suffix_size = 12;
                }
            }
            uint64_t bcode = ((uint64_t)1 << suffix_size) | (uint64_t)(uint32_t)suffix;
            CH264_BW_PUT(bcode, prefix + 1 + suffix_size);
            sl += !sl;
            int thr = 3 << (sl - 1);
            if ((v > thr || v < -thr) && sl < 6)
                sl++;
        }

        if (tc < max_coeff) {
            if (chroma_dc)
                CH264_BW_PUT(ch264_total_zeros_cdc[tc][tz][0], ch264_total_zeros_cdc[tc][tz][1]);
            else
                CH264_BW_PUT(ch264_total_zeros[tc][tz][0], ch264_total_zeros[tc][tz][1]);
        }

        int zeros_left = tz;
        for (int i = 0; i + 1 < tc && zeros_left > 0; i++) {
            int rb = run[i];
            int zl = ch264_zero_left_map[zeros_left];
            if (rb > 14)
                rb = 14;
            CH264_BW_PUT(ch264_run_before[zl][rb][0], ch264_run_before[zl][rb][1]);
            zeros_left -= rb;
        }
    }
done:
    acc &= nb ? (((uint64_t)1 << nb) - 1) : 0;
    bw->len = (int)(p - bw->buf);
    bw->acc = acc;
    bw->nbits = nb;
    return tc;
#undef CH264_BW_PUT
}

/* ------------------------------------------------------------------ */
/* macroblock encoder                                                  */
/* ------------------------------------------------------------------ */

static void ch264_encode_mb(cam_h264_t *e, ch264_bw_t *bw, int mbx, int mby, int r0)
{
    const int mbw = e->mbw;
    const int mbidx = mby * mbw + mbx;
    const int have_top = mby > r0;
    const int have_left = mbx > 0;
    const int px = mbx * 16, py = mby * 16;
    const int rys = e->rys, rcs = e->rcs;
    const int sty = e->stride_y, stc = e->stride_c;
    const uint8_t *sy = e->src_y + py * sty + px;
    uint8_t *ry = e->recon_y;
    uint8_t *rc[2];
    rc[0] = e->recon_cb;
    rc[1] = e->recon_cr;

    uint8_t top[16] = {0}, left[16] = {0};
    int tlc = 128;
    if (have_top) {
        const uint8_t *tp = ry + (py + 15) * rys + px + 16;
        memcpy(top, tp, 16);
        if (have_left)
            tlc = tp[-1];
    }
    if (have_left) {
        const uint8_t *lp = ry + (py + 16) * rys + px + 15;
        for (int i = 0; i < 16; i++)
            left[i] = lp[i * rys];
    }

    /* ---- luma mode selection + prediction ---- */
    uint8_t pred[256], ptmp[256];
    int bestmode = 2, bestsad = 0x7fffffff;
    for (int m = 0; m < 4; m++) {
        if (m == 0 && !have_top)
            continue;
        if (m == 1 && !have_left)
            continue;
        if (m == 3 && !(have_top && have_left))
            continue;
        int sad = ch264_pred16_sad(m, ptmp, sy, sty, top, left, tlc, have_top, have_left);
        if (sad < bestsad) {
            bestsad = sad;
            bestmode = m;
            memcpy(pred, ptmp, 256);
        }
    }

    /* ---- luma forward transform ---- */
    int W[16][16];
    for (int k = 0; k < 16; k++) {
        int bx = ch264_blk_of_k[k][0], by = ch264_blk_of_k[k][1];
        int res[16];
        for (int y = 0; y < 4; y++) {
            const uint8_t *s = sy + (by * 4 + y) * sty + bx * 4;
            const uint8_t *p = pred + (by * 4 + y) * 16 + bx * 4;
            for (int x = 0; x < 4; x++)
                res[y * 4 + x] = (int)s[x] - (int)p[x];
        }
        ch264_fdct4(res, W[k]);
    }

    /* ---- luma DC Hadamard + quantise ---- */
    int S[16], Wh[16], dc_lev[16];
    for (int by = 0; by < 4; by++)
        for (int bx = 0; bx < 4; bx++)
            S[bx * 4 + by] = W[ch264_k_of_blk(bx, by)][0];
    ch264_hadamard4(S, Wh);
    for (int i = 0; i < 16; i++)
        dc_lev[i] = ch264_quant(Wh[i], e->mult_dc, e->maxlvl_dc);

    /* ---- luma AC quantise (scan order, int16 levels) ---- */
    int16_t lev[16][16];
    uint32_t nz_l[16];
    int luma_any = 0;
    {
        const int *mult4 = e->mult4, *maxlvl4 = e->maxlvl4;
        for (int k = 0; k < 16; k++) {
            nz_l[k] = ch264_quant_ac16(W[k], lev[k], mult4, maxlvl4);
            if (nz_l[k])
                luma_any = 1;
        }
    }

    /* ---- chroma prediction ---- */
    const int cx = mbx * 8, cy = mby * 8;
    uint8_t ctop[2][8] = {{0}}, cleft[2][8] = {{0}};
    int ctlc[2] = {128, 128};
    const uint8_t *sc[2];
    sc[0] = e->src_cb + cy * stc + cx;
    sc[1] = e->src_cr + cy * stc + cx;
    for (int comp = 0; comp < 2; comp++) {
        uint8_t *rp = rc[comp];
        if (have_top) {
            const uint8_t *tp = rp + (cy + 15) * rcs + cx + 16;
            memcpy(ctop[comp], tp, 8);
            if (have_left)
                ctlc[comp] = tp[-1];
        }
        if (have_left) {
            const uint8_t *lp = rp + (cy + 16) * rcs + cx + 15;
            for (int i = 0; i < 8; i++)
                cleft[comp][i] = lp[i * rcs];
        }
    }
    int bestm = 0, bestc = 0x7fffffff;
    uint8_t ctmp[2][64], cpred[2][64];
    for (int m = 0; m < 4; m++) {
        if ((m == 1 || m == 3) && !have_left)
            continue;
        if ((m == 2 || m == 3) && !have_top)
            continue;
        int sad = ch264_pred8_sad(m, ctmp[0], sc[0], stc, ctop[0], cleft[0], ctlc[0], have_top, have_left);
        sad += ch264_pred8_sad(m, ctmp[1], sc[1], stc, ctop[1], cleft[1], ctlc[1], have_top, have_left);
        if (sad < bestc) {
            bestc = sad;
            bestm = m;
            memcpy(cpred[0], ctmp[0], 64);
            memcpy(cpred[1], ctmp[1], 64);
        }
    }

    /* ---- chroma forward transform + quantise ---- */
    int Wc[2][4][16], cdc_lev[2][4];
    int16_t clev[2][4][16];
    uint32_t nz_c[2][4];
    for (int comp = 0; comp < 2; comp++) {
        for (int by = 0; by < 2; by++) {
            for (int bx = 0; bx < 2; bx++) {
                int res[16];
                for (int y = 0; y < 4; y++) {
                    const uint8_t *s = sc[comp] + (by * 4 + y) * stc + bx * 4;
                    const uint8_t *p = cpred[comp] + (by * 4 + y) * 8 + bx * 4;
                    for (int x = 0; x < 4; x++)
                        res[y * 4 + x] = (int)s[x] - (int)p[x];
                }
                ch264_fdct4(res, Wc[comp][by * 2 + bx]);
            }
        }
        int s00 = Wc[comp][0][0], s01 = Wc[comp][1][0], s10 = Wc[comp][2][0], s11 = Wc[comp][3][0];
        cdc_lev[comp][0] = ch264_quant(s00 + s01 + s10 + s11, e->mult_cdc, e->maxlvl_cdc);
        cdc_lev[comp][1] = ch264_quant(s00 - s01 + s10 - s11, e->mult_cdc, e->maxlvl_cdc);
        cdc_lev[comp][2] = ch264_quant(s00 + s01 - s10 - s11, e->mult_cdc, e->maxlvl_cdc);
        cdc_lev[comp][3] = ch264_quant(s00 - s01 - s10 + s11, e->mult_cdc, e->maxlvl_cdc);
        const int *mult4 = e->mult_c4, *maxlvl4 = e->maxlvl_c4;
        for (int b = 0; b < 4; b++)
            nz_c[comp][b] = ch264_quant_ac16(Wc[comp][b], clev[comp][b], mult4, maxlvl4);
    }
    int cac_any = 0, cdc_any = 0;
    for (int comp = 0; comp < 2; comp++) {
        for (int i = 0; i < 4; i++)
            if (cdc_lev[comp][i])
                cdc_any = 1;
        for (int b = 0; b < 4; b++)
            if (nz_c[comp][b])
                cac_any = 1;
    }
    int chroma_cbp = cac_any ? 2 : (cdc_any ? 1 : 0);

    /* ---- macroblock layer syntax ---- */
    ch264_bw_ue(bw, (uint32_t)(1 + bestmode + 4 * chroma_cbp + (luma_any ? 12 : 0)));
    ch264_bw_ue(bw, (uint32_t)bestm);
    ch264_bw_se(bw, 0); /* mb_qp_delta */

    /* luma DC block */
    int nC_dc;
    if (e->dc_nc_from_ac) {
        int nA = have_left ? e->nnz_lac[(mbidx - 1) * 16 + 3] : 0;
        int nB = have_top ? e->nnz_lac[(mbidx - mbw) * 16 + 12] : 0;
        nC_dc = ch264_nc(have_left, nA, have_top, nB);
    } else {
        int nA = have_left ? e->nnz_ldc[mbidx - 1] : 0;
        int nB = have_top ? e->nnz_ldc[mbidx - mbw] : 0;
        nC_dc = ch264_nc(have_left, nA, have_top, nB);
    }
    {
        int16_t dc_zz[16];
        uint32_t dcmask = 0;
        for (int s = 0; s < 16; s++) {
            int v = dc_lev[ch264_zz_fi[s]];
            dc_zz[s] = (int16_t)v;
            dcmask |= (uint32_t)(v != 0) << s;
        }
        e->nnz_ldc[mbidx] = (uint8_t)ch264_write_block(bw, dc_zz, 16, 0, nC_dc, dcmask);
    }

    /* luma AC blocks */
    uint8_t *nnz_lac = e->nnz_lac + mbidx * 16;
    if (luma_any) {
        for (int k = 0; k < 16; k++) {
            int bx = ch264_blk_of_k[k][0], by = ch264_blk_of_k[k][1];
            int haveA = (bx > 0) || have_left;
            int haveB = (by > 0) || have_top;
            int nA = 0, nB = 0;
            if (bx > 0)
                nA = nnz_lac[by * 4 + (bx - 1)];
            else if (have_left)
                nA = e->nnz_lac[(mbidx - 1) * 16 + by * 4 + 3];
            if (by > 0)
                nB = nnz_lac[(by - 1) * 4 + bx];
            else if (have_top)
                nB = e->nnz_lac[(mbidx - mbw) * 16 + 12 + bx];
            int nC = ch264_nc(haveA, nA, haveB, nB);
            nnz_lac[by * 4 + bx] = (uint8_t)ch264_write_block(bw, &lev[k][1], 15, 0, nC, nz_l[k]);
        }
    } else {
        memset(nnz_lac, 0, 16);
    }

    /* chroma DC */
    if (chroma_cbp) {
        for (int comp = 0; comp < 2; comp++) {
            int16_t cz[4];
            uint32_t cmask = 0;
            for (int i = 0; i < 4; i++) {
                int v = cdc_lev[comp][i];
                cz[i] = (int16_t)v;
                cmask |= (uint32_t)(v != 0) << i;
            }
            e->nnz_cdc[mbidx * 2 + comp] = (uint8_t)ch264_write_block(bw, cz, 4, 1, -1, cmask);
        }
    } else {
        e->nnz_cdc[mbidx * 2] = 0;
        e->nnz_cdc[mbidx * 2 + 1] = 0;
    }

    /* chroma AC */
    uint8_t *nnz_cac = e->nnz_cac + mbidx * 8;
    if (chroma_cbp == 2) {
        for (int comp = 0; comp < 2; comp++) {
            for (int b = 0; b < 4; b++) {
                int bx = b & 1, by = b >> 1;
                int haveA = (bx > 0) || have_left;
                int haveB = (by > 0) || have_top;
                int nA = 0, nB = 0;
                if (bx > 0)
                    nA = nnz_cac[comp * 4 + by * 2 + (bx - 1)];
                else if (have_left)
                    nA = e->nnz_cac[(mbidx - 1) * 8 + comp * 4 + by * 2 + 1];
                if (by > 0)
                    nB = nnz_cac[comp * 4 + (by - 1) * 2 + bx];
                else if (have_top)
                    nB = e->nnz_cac[(mbidx - mbw) * 8 + comp * 4 + 2 + bx];
                int nC = ch264_nc(haveA, nA, haveB, nB);
                nnz_cac[comp * 4 + b] = (uint8_t)ch264_write_block(bw, &clev[comp][b][1], 15, 0, nC, nz_c[comp][b]);
            }
        }
    } else {
        memset(nnz_cac, 0, 8);
    }

    /* ---- reconstruction: luma ---- */
    {
        int vh[16];
        ch264_hadamard4(dc_lev, vh);
        for (int k = 0; k < 16; k++) {
            int bx = ch264_blk_of_k[k][0], by = ch264_blk_of_k[k][1];
            uint8_t *dst = ry + (py + by * 4 + 16) * rys + px + bx * 4 + 16;
            const uint8_t *pp = pred + (by * 4) * 16 + bx * 4;
            int16_t dc16 = (int16_t)(int32_t)(((int64_t)vh[bx * 4 + by] * (int64_t)e->dq0raw + 128) >> 8);
            uint32_t lm = nz_l[k];
            int lastnz = lm ? 32 - __builtin_clz(lm) : 0;
            if (lastnz == 0) {
                int r = ((int32_t)(int16_t)(dc16 + 32)) >> 6;
                if (r == 0) {
                    for (int y = 0; y < 4; y++)
                        memcpy(dst + y * rys, pp + y * 16, 4);
                } else {
                    for (int y = 0; y < 4; y++) {
                        const uint8_t *pr = pp + y * 16;
                        uint8_t *dr = dst + y * rys;
                        for (int x = 0; x < 4; x++)
                            dr[x] = (uint8_t)ch264_clip255((int)pr[x] + r);
                    }
                }
                continue;
            }
            int16_t blk[16] = {0};
            blk[0] = dc16;
            const int16_t *lk = lev[k];
            for (int s = 1; s <= lastnz; s++) {
                int fi = ch264_zz_fi[s];
                int cl = ch264_cls_scan[s];
                blk[fi] = (int16_t)(((int32_t)lk[s] * e->dqraw4[cl] + 32) >> 6);
            }
            ch264_idct4_add(blk, pp, 16, dst, rys);
        }
    }

    /* ---- reconstruction: chroma ---- */
    for (int comp = 0; comp < 2; comp++) {
        uint8_t *rp = rc[comp];
        if (chroma_cbp == 0) {
            for (int y = 0; y < 8; y++)
                memcpy(rp + (cy + 16 + y) * rcs + cx + 16, cpred[comp] + y * 8, 8);
            continue;
        }
        int t0 = cdc_lev[comp][0], t1 = cdc_lev[comp][1], t2 = cdc_lev[comp][2], t3 = cdc_lev[comp][3];
        int vv[4];
        vv[0] = t0 + t1 + t2 + t3;
        vv[1] = t0 - t1 + t2 - t3;
        vv[2] = t0 + t1 - t2 - t3;
        vv[3] = t0 - t1 - t2 + t3;
        for (int b = 0; b < 4; b++) {
            int bx = b & 1, by = b >> 1;
            uint8_t *dst = rp + (cy + 16 + by * 4) * rcs + cx + 16 + bx * 4;
            const uint8_t *pp = cpred[comp] + by * 4 * 8 + bx * 4;
            int16_t dc16 = (int16_t)((int32_t)((uint32_t)vv[b] * (uint32_t)e->dq0craw) >> 7);
            uint32_t cm = (chroma_cbp == 2) ? nz_c[comp][b] : 0;
            int lastnz = cm ? 32 - __builtin_clz(cm) : 0;
            if (lastnz == 0) {
                int r = ((int32_t)(int16_t)(dc16 + 32)) >> 6;
                if (r == 0) {
                    for (int y = 0; y < 4; y++)
                        memcpy(dst + y * rcs, pp + y * 8, 4);
                } else {
                    for (int y = 0; y < 4; y++) {
                        const uint8_t *pr = pp + y * 8;
                        uint8_t *dr = dst + y * rcs;
                        for (int x = 0; x < 4; x++)
                            dr[x] = (uint8_t)ch264_clip255((int)pr[x] + r);
                    }
                }
                continue;
            }
            int16_t blk[16] = {0};
            blk[0] = dc16;
            const int16_t *lk = clev[comp][b];
            for (int s = 1; s <= lastnz; s++) {
                int fi = ch264_zz_fi[s];
                int cl = ch264_cls_scan[s];
                blk[fi] = (int16_t)(((int32_t)lk[s] * e->dqraw_c4[cl] + 32) >> 6);
            }
            ch264_idct4_add(blk, pp, 8, dst, rcs);
        }
    }
}

/* ------------------------------------------------------------------ */
/* frame / stream level                                                */
/* ------------------------------------------------------------------ */

static void ch264_copy_source(cam_h264_t *e, const uint8_t *y, int ys, const uint8_t *uv, int uvs)
{
    const int w = e->width, h = e->height, cw = e->cw, ch = e->ch;
    for (int r = 0; r < ch; r++) {
        const uint8_t *src = y + (r < h ? r : h - 1) * ys;
        uint8_t *dst = e->src_y + r * cw;
        memcpy(dst, src, (size_t)w);
        if (cw > w)
            memset(dst + w, src[w - 1], (size_t)(cw - w));
    }
    const int cw2 = cw >> 1, ch2 = ch >> 1, w2 = w >> 1, h2 = h >> 1;
    for (int r = 0; r < ch2; r++) {
        const uint8_t *src = uv + (r < h2 ? r : h2 - 1) * uvs;
        uint8_t *db = e->src_cb + r * cw2;
        uint8_t *dr = e->src_cr + r * cw2;
        for (int x = 0; x < w2; x++) {
            db[x] = src[2 * x];
            dr[x] = src[2 * x + 1];
        }
        if (cw2 > w2) {
            uint8_t cbl = src[2 * (w2 - 1)], crl = src[2 * (w2 - 1) + 1];
            memset(db + w2, cbl, (size_t)(cw2 - w2));
            memset(dr + w2, crl, (size_t)(cw2 - w2));
        }
    }
}

static int ch264_escape_rbsp(const uint8_t *src, int len, uint8_t *dst)
{
    int o = 0, zeros = 0;
    for (int i = 0; i < len; i++) {
        uint8_t v = src[i];
        if (zeros >= 2 && v <= 3) {
            dst[o++] = 3;
            zeros = 0;
        }
        dst[o++] = v;
        if (v == 0)
            zeros++;
        else
            zeros = 0;
    }
    return o;
}

static void ch264_append_nal(cam_h264_t *e, const uint8_t *nal, int len)
{
    if (e->out_len + 4 + len > e->out_cap) {
        e->overflow = 1;
        return;
    }
    e->out[e->out_len++] = (uint8_t)(len >> 24);
    e->out[e->out_len++] = (uint8_t)(len >> 16);
    e->out[e->out_len++] = (uint8_t)(len >> 8);
    e->out[e->out_len++] = (uint8_t)len;
    memcpy(e->out + e->out_len, nal, len);
    e->out_len += len;
}

/* default 4x4 scaling list (flat 16): ls[m][class] per FFmpeg ff_h264_ps.c */
static const int ch264_ls[6][3] = {
    {10, 13, 16}, {11, 14, 18}, {13, 16, 20},
    {14, 18, 23}, {16, 20, 25}, {18, 23, 29}
};

static inline int ch264_maxlvl_clamp(int v)
{
    /* baseline profile escape path carries a 12-bit suffix */
    return v > 2063 ? 2063 : v;
}

static void ch264_setup_q(cam_h264_t *e)
{
    static const int k100[3] = {400, 320, 256};
    int qp = e->qp < 0 ? 0 : (e->qp > 51 ? 51 : e->qp);
    e->qp = qp;
    int m = qp % 6, sh = qp / 6;
    for (int c = 0; c < 3; c++) {
        int dq = ch264_ls[m][c] << sh;
        e->mult4[c] = (int)((((int64_t)1 << CH264_SCALE_BITS) * k100[c] + 50 * (int64_t)dq) / (100 * (int64_t)dq));
        e->dqraw4[c] = ch264_ls[m][c] << (sh + 6);
        e->maxlvl4[c] = ch264_maxlvl_clamp(dq > 0 ? 32767 / dq : 0);
    }
    int dcq = ch264_ls[m][0] << sh;
    e->mult_dc = (int)((((int64_t)1 << CH264_SCALE_BITS) + dcq / 2) / dcq);
    e->dq0raw = ch264_ls[m][0] << (sh + 6);
    e->maxlvl_dc = ch264_maxlvl_clamp(dcq > 0 ? 8191 / dcq : 0);

    int cqp = ch264_chroma_qp[qp];
    int mc = cqp % 6, shc = cqp / 6;
    for (int c = 0; c < 3; c++) {
        int dq = ch264_ls[mc][c] << shc;
        e->mult_c4[c] = (int)((((int64_t)1 << CH264_SCALE_BITS) * k100[c] + 50 * (int64_t)dq) / (100 * (int64_t)dq));
        e->dqraw_c4[c] = ch264_ls[mc][c] << (shc + 6);
        e->maxlvl_c4[c] = ch264_maxlvl_clamp(dq > 0 ? 32767 / dq : 0);
    }
    int cdcq = ch264_ls[mc][0] << shc;
    e->mult_cdc = (int)((((int64_t)1 << (CH264_SCALE_BITS + 1)) + cdcq / 2) / cdcq);
    e->dq0craw = ch264_ls[mc][0] << (shc + 6);
    e->maxlvl_cdc = ch264_maxlvl_clamp(cdcq > 0 ? 16383 / cdcq : 0);
}

static int ch264_build_sps_pps(cam_h264_t *e)
{
    uint8_t tmp[256];
    ch264_bw_t b;

    /* SPS */
    ch264_bw_init(&b, tmp, sizeof(tmp));
    ch264_bw_put(&b, 0x67, 8);
    ch264_bw_put(&b, 66, 8);   /* profile_idc baseline */
    ch264_bw_put(&b, 0x80, 8); /* constraint_set0_flag */
    ch264_bw_put(&b, 31, 8);   /* level_idc 3.1 */
    ch264_bw_ue(&b, 0);        /* sps id */
    ch264_bw_ue(&b, 0);        /* log2_max_frame_num_minus4 */
    ch264_bw_ue(&b, 2);        /* pic_order_cnt_type */
    ch264_bw_ue(&b, 1);        /* max_num_ref_frames */
    ch264_bw_put(&b, 0, 1);    /* gaps */
    ch264_bw_ue(&b, (uint32_t)(e->mbw - 1));
    ch264_bw_ue(&b, (uint32_t)(e->mbh - 1));
    ch264_bw_put(&b, 1, 1);    /* frame_mbs_only_flag */
    ch264_bw_put(&b, 1, 1);    /* direct_8x8_inference_flag */
    int cr = (e->cw - e->width) / 2, cb = (e->ch - e->height) / 2;
    if (cr || cb) {
        ch264_bw_put(&b, 1, 1);
        ch264_bw_ue(&b, 0);
        ch264_bw_ue(&b, (uint32_t)cr);
        ch264_bw_ue(&b, 0);
        ch264_bw_ue(&b, (uint32_t)cb);
    } else {
        ch264_bw_put(&b, 0, 1);
    }
    /* VUI */
    ch264_bw_put(&b, 1, 1);
    ch264_bw_put(&b, 0, 1);    /* aspect_ratio_info_present */
    ch264_bw_put(&b, 0, 1);    /* overscan_info_present */
    ch264_bw_put(&b, 1, 1);    /* video_signal_type_present */
    ch264_bw_put(&b, 5, 3);    /* video_format unspecified */
    ch264_bw_put(&b, 1, 1);    /* video_full_range_flag */
    ch264_bw_put(&b, 0, 1);    /* colour_description_present */
    ch264_bw_put(&b, 0, 1);    /* chroma_loc_info_present */
    ch264_bw_put(&b, 1, 1);    /* timing_info_present */
    ch264_bw_put(&b, 1, 32);   /* num_units_in_tick */
    ch264_bw_put(&b, 60, 32);  /* time_scale */
    ch264_bw_put(&b, 0, 1);    /* fixed_frame_rate */
    ch264_bw_put(&b, 0, 1);    /* nal_hrd */
    ch264_bw_put(&b, 0, 1);    /* vcl_hrd */
    ch264_bw_put(&b, 0, 1);    /* pic_struct_present */
    ch264_bw_put(&b, 0, 1);    /* bitstream_restriction */
    ch264_bw_put(&b, 1, 1);    /* rbsp trailing */
    if (b.nbits)
        ch264_bw_put(&b, 0, 8 - b.nbits);
    if (b.len > 128 || b.overflow)
        return -1;
    e->sps_len = b.len;
    memcpy(e->sps, tmp, (size_t)b.len);

    /* PPS */
    ch264_bw_init(&b, tmp, sizeof(tmp));
    ch264_bw_put(&b, 0x68, 8);
    ch264_bw_ue(&b, 0);        /* pps id */
    ch264_bw_ue(&b, 0);        /* sps id */
    ch264_bw_put(&b, 0, 1);    /* entropy_coding_mode */
    ch264_bw_put(&b, 0, 1);    /* bottom_field_pic_order_in_frame_present */
    ch264_bw_ue(&b, 0);        /* num_slice_groups_minus1 */
    ch264_bw_ue(&b, 0);        /* num_ref_idx_l0_default_active_minus1 */
    ch264_bw_ue(&b, 0);        /* num_ref_idx_l1_default_active_minus1 */
    ch264_bw_put(&b, 0, 1);    /* weighted_pred_flag */
    ch264_bw_put(&b, 0, 2);    /* weighted_bipred_idc */
    ch264_bw_se(&b, 0);        /* pic_init_qp_minus26 */
    ch264_bw_se(&b, 0);        /* pic_init_qs_minus26 */
    ch264_bw_se(&b, 0);        /* chroma_qp_index_offset */
    ch264_bw_put(&b, 1, 1);    /* deblocking_filter_control_present */
    ch264_bw_put(&b, 0, 1);    /* constrained_intra_pred */
    ch264_bw_put(&b, 0, 1);    /* redundant_pic_cnt_present */
    ch264_bw_put(&b, 1, 1);    /* rbsp trailing */
    if (b.nbits)
        ch264_bw_put(&b, 0, 8 - b.nbits);
    if (b.len > 128 || b.overflow)
        return -1;
    e->pps_len = b.len;
    memcpy(e->pps, tmp, (size_t)b.len);

    /* avcC */
    {
        int o = 0;
        e->avcccfg[o++] = 1;
        e->avcccfg[o++] = e->sps[1];
        e->avcccfg[o++] = e->sps[2];
        e->avcccfg[o++] = e->sps[3];
        e->avcccfg[o++] = 0xFF;
        e->avcccfg[o++] = 0xE1;
        e->avcccfg[o++] = (uint8_t)(e->sps_len >> 8);
        e->avcccfg[o++] = (uint8_t)e->sps_len;
        memcpy(e->avcccfg + o, e->sps, (size_t)e->sps_len);
        o += e->sps_len;
        e->avcccfg[o++] = 1;
        e->avcccfg[o++] = (uint8_t)(e->pps_len >> 8);
        e->avcccfg[o++] = (uint8_t)e->pps_len;
        memcpy(e->avcccfg + o, e->pps, (size_t)e->pps_len);
        o += e->pps_len;
        e->avcccfg_len = o;
    }
    return 0;
}

static void cam_h264_destroy(cam_h264_t *e)
{
    if (!e)
        return;
    free(e->src_y);
    free(e->recon_y);
    free(e->nnz_ldc); free(e->nnz_lac); free(e->nnz_cdc); free(e->nnz_cac);
    free(e->sps); free(e->pps); free(e->avcccfg);
    free(e->out);
    for (int s = 0; s < CH264_MAX_SLICES; s++) {
        free(e->rbsp[s]);
        free(e->eb[s]);
    }
    free(e);
}

static cam_h264_t *cam_h264_create(int width, int height, int qp, int slices)
{
    cam_h264_t *e = (cam_h264_t *)calloc(1, sizeof(*e));
    if (!e)
        return NULL;
    e->width = width & ~1;
    e->height = height & ~1;
    e->cw = (e->width + 15) & ~15;
    e->ch = (e->height + 15) & ~15;
    e->mbw = e->cw >> 4;
    e->mbh = e->ch >> 4;
    e->qp = qp;
    e->deblock = 0;
    e->repeat_headers = 1;
    e->dc_nc_from_ac = 1;

    int ns = slices < 1 ? 1 : (slices > CH264_MAX_SLICES ? CH264_MAX_SLICES : slices);
    if (ns > e->mbh)
        ns = e->mbh;
    e->nslices = ns;
    e->nthreads = ns;
    for (int i = 0; i <= ns; i++)
        e->slice_rows[i] = (i * e->mbh) / ns;

    e->stride_y = e->cw;
    e->stride_c = e->cw >> 1;
    e->rys = e->cw + 2 * CH264_PAD;
    e->rcs = (e->cw >> 1) + 2 * CH264_PAD;

    size_t nsrc = (size_t)e->cw * e->ch + 2 * (size_t)(e->cw >> 1) * (e->ch >> 1);
    size_t nrec = (size_t)e->rys * (e->ch + 2 * CH264_PAD) + 2 * (size_t)e->rcs * ((e->ch >> 1) + 2 * CH264_PAD);
    e->src_y = (uint8_t *)malloc(nsrc);
    e->src_cb = e->src_y ? e->src_y + (size_t)e->cw * e->ch : NULL;
    e->src_cr = e->src_cb ? e->src_cb + (size_t)(e->cw >> 1) * (e->ch >> 1) : NULL;
    e->recon_y = (uint8_t *)malloc(nrec);
    e->recon_cb = e->recon_y ? e->recon_y + (size_t)e->rys * (e->ch + 2 * CH264_PAD) : NULL;
    e->recon_cr = e->recon_cb ? e->recon_cb + (size_t)e->rcs * ((e->ch >> 1) + 2 * CH264_PAD) : NULL;

    int nmb = e->mbw * e->mbh;
    e->nnz_ldc = (uint8_t *)calloc((size_t)nmb, 1);
    e->nnz_lac = (uint8_t *)calloc((size_t)nmb * 16, 1);
    e->nnz_cdc = (uint8_t *)calloc((size_t)nmb * 2, 1);
    e->nnz_cac = (uint8_t *)calloc((size_t)nmb * 8, 1);

    e->sps = (uint8_t *)malloc(128);
    e->pps = (uint8_t *)malloc(128);
    e->avcccfg = (uint8_t *)malloc(512);
    e->out_cap = 8 * 1024 * 1024;
    e->out = (uint8_t *)malloc((size_t)e->out_cap);
    for (int s = 0; s < ns; s++) {
        int mbcount = (e->slice_rows[s + 1] - e->slice_rows[s]) * e->mbw;
        e->rbsp_cap[s] = mbcount * 1024 + 16384;
        e->rbsp[s] = (uint8_t *)malloc((size_t)e->rbsp_cap[s]);
        e->eb_cap[s] = e->rbsp_cap[s] + e->rbsp_cap[s] / 8 + 256;
        e->eb[s] = (uint8_t *)malloc((size_t)e->eb_cap[s]);
        if (!e->rbsp[s] || !e->eb[s]) {
            cam_h264_destroy(e);
            return NULL;
        }
    }

    if (!e->src_cr || !e->recon_cr || !e->nnz_ldc || !e->nnz_lac || !e->nnz_cdc || !e->nnz_cac ||
        !e->sps || !e->pps || !e->avcccfg || !e->out) {
        cam_h264_destroy(e);
        return NULL;
    }
    memset(e->recon_y, 128, nrec); /* fill entire recon allocation (contiguous) */
    ch264_setup_q(e);
    if (ch264_build_sps_pps(e) != 0) {
        cam_h264_destroy(e);
        return NULL;
    }
    return e;
}

/* Encode one slice (row range) into its private RBSP/escape buffer. */
static void ch264_encode_slice(cam_h264_t *e, int s)
{
    const int r0 = e->slice_rows[s], r1 = e->slice_rows[s + 1];
    ch264_bw_t bw;
    e->slice_fail[s] = 1;
    e->slice_eb_len[s] = 0;
    ch264_bw_init(&bw, e->rbsp[s], e->rbsp_cap[s]);
    ch264_bw_put(&bw, 0x65, 8); /* IDR slice, nal_ref_idc 3 */
    ch264_bw_ue(&bw, (uint32_t)(r0 * e->mbw)); /* first_mb_in_slice */
    ch264_bw_ue(&bw, 7);        /* slice_type: I */
    ch264_bw_ue(&bw, 0);        /* pps id */
    ch264_bw_put(&bw, 0, 4);    /* frame_num */
    ch264_bw_ue(&bw, (uint32_t)(e->frame_index & 1)); /* idr_pic_id */
    ch264_bw_put(&bw, 0, 1);    /* no_output_of_prior_pics_flag */
    ch264_bw_put(&bw, 0, 1);    /* long_term_reference_flag */
    ch264_bw_se(&bw, e->qp - 26); /* slice_qp_delta */
    if (e->deblock) {
        ch264_bw_ue(&bw, 0);
        ch264_bw_se(&bw, 0);
        ch264_bw_se(&bw, 0);
    } else {
        ch264_bw_ue(&bw, 1);    /* disable_deblocking_filter_idc */
    }
    for (int mby = r0; mby < r1; mby++)
        for (int mbx = 0; mbx < e->mbw; mbx++)
            ch264_encode_mb(e, &bw, mbx, mby, r0);
    ch264_bw_put(&bw, 1, 1);    /* rbsp_trailing_bits */
    if (bw.nbits)
        ch264_bw_put(&bw, 0, 8 - bw.nbits);
    if (bw.overflow)
        return;
    int eb_len = ch264_escape_rbsp(e->rbsp[s], bw.len, e->eb[s]);
    e->slice_eb_len[s] = eb_len;
    e->slice_fail[s] = 0;
}

/*
 * Persistent worker pool for slice-parallel encoding.  The caller's thread
 * just dispatches and waits: on HakiOS the caller runs on the media pipeline
 * thread (low QoS / little cluster), whereas these workers request
 * USER_INTERACTIVE QoS so they land on the big cores.
 */
struct ch264_pool {
    pthread_once_t once;
    pthread_mutex_t lock;
    pthread_cond_t work_cv, done_cv;
    pthread_t threads[CH264_MAX_WORKERS];
    int stop;
    int workers;
    int active;
    int next_slice;
    uint64_t gen;
    cam_h264_t *enc;
};
static struct ch264_pool ch264_pool = {
    .once = PTHREAD_ONCE_INIT,
    .lock = PTHREAD_MUTEX_INITIALIZER,
    .work_cv = PTHREAD_COND_INITIALIZER,
    .done_cv = PTHREAD_COND_INITIALIZER,
};
static pthread_mutex_t ch264_encode_lock = PTHREAD_MUTEX_INITIALIZER;

static void *ch264_worker(void *arg)
{
    uint64_t seen = 0;
    (void)arg;
#ifdef __APPLE__
    pthread_setname_np("hakios-h264");
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
    for (;;) {
        pthread_mutex_lock(&ch264_pool.lock);
        while (ch264_pool.gen == seen && !ch264_pool.stop)
            pthread_cond_wait(&ch264_pool.work_cv, &ch264_pool.lock);
        if (ch264_pool.stop) {
            pthread_mutex_unlock(&ch264_pool.lock);
            return NULL;
        }
        seen = ch264_pool.gen;
        cam_h264_t *e = ch264_pool.enc;
        pthread_mutex_unlock(&ch264_pool.lock);
        for (;;) {
            int s = __atomic_fetch_add(&ch264_pool.next_slice, 1, __ATOMIC_RELAXED);
            if (s >= e->nslices)
                break;
            ch264_encode_slice(e, s);
        }
        pthread_mutex_lock(&ch264_pool.lock);
        if (--ch264_pool.active == 0)
            pthread_cond_signal(&ch264_pool.done_cv);
        pthread_mutex_unlock(&ch264_pool.lock);
    }
}

static void ch264_pool_init(void)
{
    for (int i = 0; i < CH264_MAX_WORKERS; i++) {
        if (pthread_create(&ch264_pool.threads[i], NULL, ch264_worker, NULL) == 0)
            ch264_pool.workers++;
    }
}

static void ch264_pool_run(cam_h264_t *e)
{
    pthread_once(&ch264_pool.once, ch264_pool_init);
    if (ch264_pool.workers <= 0) {
        for (int s = 0; s < e->nslices; s++)
            ch264_encode_slice(e, s);
        return;
    }
    pthread_mutex_lock(&ch264_pool.lock);
    ch264_pool.enc = e;
    ch264_pool.next_slice = 0;
    ch264_pool.active = ch264_pool.workers;
    ch264_pool.gen++;
    pthread_cond_broadcast(&ch264_pool.work_cv);
    pthread_mutex_unlock(&ch264_pool.lock);
    if (ch264_pool.workers < e->nslices) {
        for (;;) {
            int s = __atomic_fetch_add(&ch264_pool.next_slice, 1, __ATOMIC_RELAXED);
            if (s >= e->nslices)
                break;
            ch264_encode_slice(e, s);
        }
    }
    pthread_mutex_lock(&ch264_pool.lock);
    while (ch264_pool.active > 0)
        pthread_cond_wait(&ch264_pool.done_cv, &ch264_pool.lock);
    pthread_mutex_unlock(&ch264_pool.lock);
}

/*
 * Encode one NV12 frame (y: plane 0, uv: interleaved plane 1).
 * Returns the AVCC access unit length, or -1 on overflow.
 */
static int cam_h264_encode(cam_h264_t *e, const uint8_t *y, int y_stride, const uint8_t *uv, int uv_stride)
{
    if (!e || !y || !uv)
        return -1;
    pthread_mutex_lock(&ch264_encode_lock);
    e->overflow = 0;
    ch264_copy_source(e, y, y_stride, uv, uv_stride);
    e->out_len = 0;

    if (e->frame_index == 0 && e->repeat_headers) {
        ch264_append_nal(e, e->sps, e->sps_len);
        ch264_append_nal(e, e->pps, e->pps_len);
    }

    if (e->nthreads > 1 && e->nslices > 1)
        ch264_pool_run(e);
    else {
        for (int s = 0; s < e->nslices; s++)
            ch264_encode_slice(e, s);
    }

    for (int s = 0; s < e->nslices; s++) {
        if (e->slice_fail[s]) {
            pthread_mutex_unlock(&ch264_encode_lock);
            return -1;
        }
        ch264_append_nal(e, e->eb[s], e->slice_eb_len[s]);
        if (e->overflow) {
            pthread_mutex_unlock(&ch264_encode_lock);
            return -1;
        }
    }
    e->frame_index++;
    int ret = e->out_len;
    pthread_mutex_unlock(&ch264_encode_lock);
    return ret;
}

/* Dynamically adjust quantization parameter (18..42) for per-frame rate control.
 * SPS/PPS stay valid because slice_qp_delta = e->qp - 26 is emitted per slice. */
static void cam_h264_set_qp(cam_h264_t *e, int qp)
{
    if (!e)
        return;
    if (qp < 18) qp = 18;
    if (qp > 42) qp = 42;
    if (e->qp == qp)
        return;
    pthread_mutex_lock(&ch264_encode_lock);
    e->qp = qp;
    ch264_setup_q(e);
    pthread_mutex_unlock(&ch264_encode_lock);
}

static const uint8_t *cam_h264_frame(const cam_h264_t *e, int *len)
{
    if (len)
        *len = e->out_len;
    return e->out;
}

static const uint8_t *cam_h264_avcc_config(const cam_h264_t *e, int *len)
{
    if (len)
        *len = e->avcccfg_len;
    return e->avcccfg;
}

static inline const uint8_t *cam_h264_sps(const cam_h264_t *e, int *len)
{
    if (len)
        *len = e->sps_len;
    return e->sps;
}

static inline const uint8_t *cam_h264_pps(const cam_h264_t *e, int *len)
{
    if (len)
        *len = e->pps_len;
    return e->pps;
}

/* test helpers: pre-deblocking reconstruction planes */
static const uint8_t *cam_h264_recon_y(const cam_h264_t *e, int *stride)
{
    if (stride)
        *stride = e->rys;
    return e->recon_y;
}

static const uint8_t *cam_h264_recon_cb(const cam_h264_t *e, int *stride)
{
    if (stride)
        *stride = e->rcs;
    return e->recon_cb;
}

static const uint8_t *cam_h264_recon_cr(const cam_h264_t *e, int *stride)
{
    if (stride)
        *stride = e->rcs;
    return e->recon_cr;
}

#endif /* CAMERA_H264_H */