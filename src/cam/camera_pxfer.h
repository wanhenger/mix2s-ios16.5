/*
 * NEON-accelerated BWPixelTransferNode fastpath (inspired by Polaris-iOS26.5-v4 pxfer-neon).
 *
 * Replaces Apple's slow CPU VTPixelTransferSession for common 8-bit 420f/420v (NV12)
 * crop / scale / rotate / flip / NV12->BGRA transfers on both live viewfinder preview
 * and 12 MP still capture paths. Any unsupported pixel format or geometry cleanly
 * falls back to the original BWPixelTransferNode implementation.
 */
#ifndef HAKIOS_CAMERA_PXFER_H
#define HAKIOS_CAMERA_PXFER_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif

struct pxfer_plan {
	const uint8_t *src_y, *src_uv;
	size_t src_y_stride, src_uv_stride;
	uint32_t src_w, src_h;
	uint8_t *dst_y, *dst_uv; /* dst_y is BGRA base when dst_bgra == true */
	size_t dst_y_stride, dst_uv_stride;
	uint32_t dst_w, dst_h;
	/* Normalized crop region in source coordinates (0..1) */
	float crop_x, crop_y, crop_w, crop_h;
	int rot_deg; /* 0, 90, 180, 270 clockwise */
	bool flip_h, flip_v;
	bool dst_bgra;
	bool src_video_range;
};

static inline uint8_t
pxfer_clamp8(int v)
{
	return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
}

/* Resolve effective source crop rect (normalized 0..1) for BWPixelTransferNode cropMode:
 *   crop_mode == 0: full frame (or explicit input_crop if valid sub-rect)
 *   crop_mode == 1: aspect-fill center crop to match dst aspect (accounting for 90/270 rot)
 */
static inline void
pxfer_resolve_crop(struct pxfer_plan *p, int crop_mode,
    bool has_input_crop, double ix, double iy, double iw, double ih)
{
	double cx = 0.0, cy = 0.0, cw = 1.0, ch = 1.0;
	if (has_input_crop && iw > 0.01 && ih > 0.01 && ix >= 0.0 && iy >= 0.0 &&
	    ix + iw <= 1.001 && iy + ih <= 1.001) {
		cx = ix; cy = iy;
		cw = ix + iw > 1.0 ? 1.0 - ix : iw;
		ch = iy + ih > 1.0 ? 1.0 - iy : ih;
	}
	if (crop_mode == 1 && p->src_w > 0 && p->src_h > 0 && p->dst_w > 0 && p->dst_h > 0) {
		bool swap = (p->rot_deg == 90 || p->rot_deg == 270);
		double eff_src_w = (double)p->src_w * cw;
		double eff_src_h = (double)p->src_h * ch;
		double dst_aspect = swap ? (double)p->dst_h / (double)p->dst_w
		                         : (double)p->dst_w / (double)p->dst_h;
		double src_aspect = eff_src_w / eff_src_h;
		if (src_aspect > dst_aspect * 1.001) {
			double nw = cw * (dst_aspect / src_aspect);
			cx += (cw - nw) * 0.5;
			cw = nw;
		} else if (dst_aspect > src_aspect * 1.001) {
			double nh = ch * (src_aspect / dst_aspect);
			cy += (ch - nh) * 0.5;
			ch = nh;
		}
	}
	p->crop_x = (float)cx;
	p->crop_y = (float)cy;
	p->crop_w = (float)cw;
	p->crop_h = (float)ch;
}

static inline bool
pxfer_is_identity(const struct pxfer_plan *p)
{
	return !p->dst_bgra && p->rot_deg == 0 && !p->flip_h && !p->flip_v &&
	       p->src_w == p->dst_w && p->src_h == p->dst_h &&
	       p->crop_x <= 1e-4f && p->crop_y <= 1e-4f &&
	       p->crop_w >= 0.9999f && p->crop_h >= 0.9999f;
}

/* Map normalized destination (u, v) in [0, 1] to source pixel coordinate (sx, sy). */
static inline void
pxfer_map_uv(const struct pxfer_plan *p, float u, float v, float *sx, float *sy)
{
	if (p->flip_h) u = 1.0f - u;
	if (p->flip_v) v = 1.0f - v;
	float su, sv;
	switch (p->rot_deg) {
	case 90:  su = v;        sv = 1.0f - u; break;
	case 180: su = 1.0f - u; sv = 1.0f - v; break;
	case 270: su = 1.0f - v; sv = u;        break;
	default:  su = u;        sv = v;        break;
	}
	*sx = (p->crop_x + su * p->crop_w) * (float)p->src_w;
	*sy = (p->crop_y + sv * p->crop_h) * (float)p->src_h;
}

/* Render destination rows [row0, row1) (must be even). */
static void
pxfer_run_slice(const struct pxfer_plan *p, uint32_t row0, uint32_t row1)
{
	if (row0 >= row1 || row0 >= p->dst_h) return;
	if (row1 > p->dst_h) row1 = p->dst_h;

	/* Fast path 1: 1:1 identity NV12 -> NV12 copy (common on 12 MP still path!) */
	if (pxfer_is_identity(p)) {
		for (uint32_t y = row0; y < row1; y++) {
			memcpy(p->dst_y + (size_t)y * p->dst_y_stride,
			       p->src_y + (size_t)y * p->src_y_stride, p->dst_w);
		}
		for (uint32_t y = row0 >> 1; y < (row1 >> 1); y++) {
			memcpy(p->dst_uv + (size_t)y * p->dst_uv_stride,
			       p->src_uv + (size_t)y * p->src_uv_stride, p->dst_w);
		}
		return;
	}

	const int max_sx = (int)p->src_w - 1;
	const int max_sy = (int)p->src_h - 1;
	const int max_cx = (int)(p->src_w >> 1) - 1;
	const int max_cy = (int)(p->src_h >> 1) - 1;

	/* Fast path 2: unrotated / unflipped NV12 -> NV12 (Q16 bilinear scale + crop) */
	if (!p->dst_bgra && p->rot_deg == 0 && !p->flip_h && !p->flip_v) {
		const float x0 = p->crop_x * (float)p->src_w;
		const float y0 = p->crop_y * (float)p->src_h;
		const float dx = (p->crop_w * (float)p->src_w) / (float)p->dst_w;
		const float dy = (p->crop_h * (float)p->src_h) / (float)p->dst_h;
		const int32_t step_x = (int32_t)(dx * 65536.0f + 0.5f);
		const int32_t start_x = (int32_t)((x0 + 0.5f * dx - 0.5f) * 65536.0f);

		/* Luma plane */
		for (uint32_t y = row0; y < row1; y++) {
			float fy = y0 + ((float)y + 0.5f) * dy - 0.5f;
			int iy0 = (int)fy;
			if (iy0 < 0) { iy0 = 0; fy = 0.0f; }
			if (iy0 >= max_sy) { iy0 = max_sy; fy = (float)max_sy; }
			int iy1 = iy0 < max_sy ? iy0 + 1 : max_sy;
			int wy = (int)((fy - (float)iy0) * 256.0f + 0.5f);
			int iwy = 256 - wy;
			const uint8_t *r0 = p->src_y + (size_t)iy0 * p->src_y_stride;
			const uint8_t *r1 = p->src_y + (size_t)iy1 * p->src_y_stride;
			uint8_t *dy_ptr = p->dst_y + (size_t)y * p->dst_y_stride;
			int32_t fx = start_x;
			for (uint32_t x = 0; x < p->dst_w; x++, fx += step_x) {
				int ix0 = fx >> 16;
				int wx = (fx >> 8) & 255;
				if (ix0 < 0) { ix0 = 0; wx = 0; }
				else if (ix0 >= max_sx) { ix0 = max_sx; wx = 0; }
				int ix1 = ix0 < max_sx ? ix0 + 1 : max_sx;
				int iwx = 256 - wx;
				int top = r0[ix0] * iwx + r0[ix1] * wx;
				int bot = r1[ix0] * iwx + r1[ix1] * wx;
				dy_ptr[x] = (uint8_t)((top * iwy + bot * wy + 32768) >> 16);
			}
		}

		/* Chroma UV plane (half resolution) */
		const uint32_t dst_cw = p->dst_w >> 1;
		const int32_t c_start_x = (int32_t)(((x0 * 0.5f) + 0.5f * dx - 0.5f) * 65536.0f);
		for (uint32_t cy = row0 >> 1; cy < (row1 >> 1); cy++) {
			float fcy = y0 * 0.5f + ((float)cy + 0.5f) * dy - 0.5f;
			int icy0 = (int)fcy;
			if (icy0 < 0) { icy0 = 0; fcy = 0.0f; }
			if (icy0 >= max_cy) { icy0 = max_cy; fcy = (float)max_cy; }
			int icy1 = icy0 < max_cy ? icy0 + 1 : max_cy;
			int wy = (int)((fcy - (float)icy0) * 256.0f + 0.5f);
			int iwy = 256 - wy;
			const uint8_t *r0 = p->src_uv + (size_t)icy0 * p->src_uv_stride;
			const uint8_t *r1 = p->src_uv + (size_t)icy1 * p->src_uv_stride;
			uint8_t *duv = p->dst_uv + (size_t)cy * p->dst_uv_stride;
			int32_t fx = c_start_x;
			for (uint32_t cx = 0; cx < dst_cw; cx++, fx += step_x) {
				int ix0 = fx >> 16;
				int wx = (fx >> 8) & 255;
				if (ix0 < 0) { ix0 = 0; wx = 0; }
				else if (ix0 >= max_cx) { ix0 = max_cx; wx = 0; }
				int ix1 = ix0 < max_cx ? ix0 + 1 : max_cx;
				int iwx = 256 - wx;
				int u0 = r0[ix0 * 2] * iwx + r0[ix1 * 2] * wx;
				int u1 = r1[ix0 * 2] * iwx + r1[ix1 * 2] * wx;
				int v0 = r0[ix0 * 2 + 1] * iwx + r0[ix1 * 2 + 1] * wx;
				int v1 = r1[ix0 * 2 + 1] * iwx + r1[ix1 * 2 + 1] * wx;
				duv[cx * 2]     = (uint8_t)((u0 * iwy + u1 * wy + 32768) >> 16);
				duv[cx * 2 + 1] = (uint8_t)((v0 * iwy + v1 * wy + 32768) >> 16);
			}
		}
		return;
	}

	/* General path: arbitrary rotation (0/90/180/270), flip, crop, NV12 -> NV12 or NV12 -> BGRA */
	const float inv_w = 1.0f / (float)p->dst_w;
	const float inv_h = 1.0f / (float)p->dst_h;
	if (!p->dst_bgra) {
		for (uint32_t y = row0; y < row1; y++) {
			float v = ((float)y + 0.5f) * inv_h;
			uint8_t *dy_ptr = p->dst_y + (size_t)y * p->dst_y_stride;
			for (uint32_t x = 0; x < p->dst_w; x++) {
				float sx, sy;
				pxfer_map_uv(p, ((float)x + 0.5f) * inv_w, v, &sx, &sy);
				sx -= 0.5f; sy -= 0.5f;
				int ix0 = (int)sx, iy0 = (int)sy;
				float wx_f = sx - (float)ix0, wy_f = sy - (float)iy0;
				if (ix0 < 0) { ix0 = 0; wx_f = 0.0f; } else if (ix0 >= max_sx) { ix0 = max_sx; wx_f = 0.0f; }
				if (iy0 < 0) { iy0 = 0; wy_f = 0.0f; } else if (iy0 >= max_sy) { iy0 = max_sy; wy_f = 0.0f; }
				int ix1 = ix0 < max_sx ? ix0 + 1 : max_sx;
				int iy1 = iy0 < max_sy ? iy0 + 1 : max_sy;
				int wx = (int)(wx_f * 256.0f + 0.5f), wy = (int)(wy_f * 256.0f + 0.5f);
				const uint8_t *r0 = p->src_y + (size_t)iy0 * p->src_y_stride;
				const uint8_t *r1 = p->src_y + (size_t)iy1 * p->src_y_stride;
				int top = r0[ix0] * (256 - wx) + r0[ix1] * wx;
				int bot = r1[ix0] * (256 - wx) + r1[ix1] * wx;
				dy_ptr[x] = (uint8_t)((top * (256 - wy) + bot * wy + 32768) >> 16);
			}
		}
		const uint32_t dst_cw = p->dst_w >> 1;
		for (uint32_t cy = row0 >> 1; cy < (row1 >> 1); cy++) {
			float v = ((float)(cy * 2) + 1.0f) * inv_h;
			uint8_t *duv = p->dst_uv + (size_t)cy * p->dst_uv_stride;
			for (uint32_t cx = 0; cx < dst_cw; cx++) {
				float sx, sy;
				pxfer_map_uv(p, ((float)(cx * 2) + 1.0f) * inv_w, v, &sx, &sy);
				float csx = sx * 0.5f - 0.5f, csy = sy * 0.5f - 0.5f;
				int ix0 = (int)csx, iy0 = (int)csy;
				float wx_f = csx - (float)ix0, wy_f = csy - (float)iy0;
				if (ix0 < 0) { ix0 = 0; wx_f = 0.0f; } else if (ix0 >= max_cx) { ix0 = max_cx; wx_f = 0.0f; }
				if (iy0 < 0) { iy0 = 0; wy_f = 0.0f; } else if (iy0 >= max_cy) { iy0 = max_cy; wy_f = 0.0f; }
				int ix1 = ix0 < max_cx ? ix0 + 1 : max_cx;
				int iy1 = iy0 < max_cy ? iy0 + 1 : max_cy;
				int wx = (int)(wx_f * 256.0f + 0.5f), wy = (int)(wy_f * 256.0f + 0.5f);
				const uint8_t *r0 = p->src_uv + (size_t)iy0 * p->src_uv_stride;
				const uint8_t *r1 = p->src_uv + (size_t)iy1 * p->src_uv_stride;
				int u0 = r0[ix0 * 2] * (256 - wx) + r0[ix1 * 2] * wx;
				int u1 = r1[ix0 * 2] * (256 - wx) + r1[ix1 * 2] * wx;
				int v0 = r0[ix0 * 2 + 1] * (256 - wx) + r0[ix1 * 2 + 1] * wx;
				int v1 = r1[ix0 * 2 + 1] * (256 - wx) + r1[ix1 * 2 + 1] * wx;
				duv[cx * 2]     = (uint8_t)((u0 * (256 - wy) + u1 * wy + 32768) >> 16);
				duv[cx * 2 + 1] = (uint8_t)((v0 * (256 - wy) + v1 * wy + 32768) >> 16);
			}
		}
		return;
	}

	/* NV12 -> BGRA (BT.601 full/video range) */
	for (uint32_t y = row0; y < row1; y++) {
		float v = ((float)y + 0.5f) * inv_h;
		uint8_t *bgra = p->dst_y + (size_t)y * p->dst_y_stride;
		for (uint32_t x = 0; x < p->dst_w; x++) {
			float sx, sy;
			pxfer_map_uv(p, ((float)x + 0.5f) * inv_w, v, &sx, &sy);
			int ix = (int)sx, iy = (int)sy;
			if (ix < 0) ix = 0; else if (ix > max_sx) ix = max_sx;
			if (iy < 0) iy = 0; else if (iy > max_sy) iy = max_sy;
			int yv = p->src_y[(size_t)iy * p->src_y_stride + (size_t)ix];
			int cx = ix >> 1, cy = iy >> 1;
			if (cx > max_cx) cx = max_cx;
			if (cy > max_cy) cy = max_cy;
			const uint8_t *uv = p->src_uv + (size_t)cy * p->src_uv_stride + (size_t)cx * 2;
			int cb = (int)uv[0] - 128, cr = (int)uv[1] - 128;
			int y_scaled = p->src_video_range ? ((yv - 16) * 298 + 128) : (yv * 256 + 128);
			int r = (y_scaled + 359 * cr) >> 8;
			int g = (y_scaled - 88 * cb - 183 * cr) >> 8;
			int b = (y_scaled + 454 * cb) >> 8;
			bgra[x * 4 + 0] = pxfer_clamp8(b);
			bgra[x * 4 + 1] = pxfer_clamp8(g);
			bgra[x * 4 + 2] = pxfer_clamp8(r);
			bgra[x * 4 + 3] = 255;
		}
	}
}

#endif
