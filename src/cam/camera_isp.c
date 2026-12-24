/*
 * Camera v2 software ISP for MIX 2S HakiOS (see camera_isp.h).
 *
 * - Metering: fixed staggered grid + optional tap-to-meter AE ROI weighting.
 * - 3A: highlight-protected AE (with ExposureBias & AE lock), reference-line
 *   constrained AWB with fast startup convergence.
 * - Preview & Video: anti-aliased 2x2 Bayer cell area averaging when downscaling
 *   >= 2x, fixed-point Q10 LSC/AWB/CCM, photographic tone curve, NEON NV12 output,
 *   and horizontal edge-preserving chroma denoise.
 * - Stills: 5x5 Malvar-He-Cutler gradient-corrected edge-aware demosaic, Q10 LSC
 *   & CCM, photographic highlight-rolloff tone curve, 3x3 edge-preserving luma
 *   denoise, strong 5x5 edge-preserving chroma (Cb/Cr) denoise, and ISO-adaptive
 *   luma unsharp mask — fully tile-exact across parallel worker strips.
 */
#include <fcntl.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#ifdef __aarch64__
#include <arm_neon.h>
#endif
#include "camera_isp.h"

#define WHITE           959             /* 1023 less nominal black level 64 */
#define LUT_WHITE       3836            /* WHITE in gamma table steps (4x) */

static inline int
clamp_i(int v, int lo, int hi)
{
	return v < lo ? lo : v > hi ? hi : v;
}

static inline uint8_t
clamp_u8(int v)
{
	return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
}

static inline int
med3_i(int a, int b, int c)
{
	int t;
	if (a > b) { t = a; a = b; b = t; }
	if (b > c) { t = b; b = c; c = t; }
	if (a > b) { t = a; a = b; b = t; }
	return b;
}

/* Branchless 5-element median (9 compare-swaps -> ARM64 cmp+csel). */
static inline int
med5_i(int a, int b, int c, int d, int e)
{
#define CSWAP(x, y) do { int _lo = (x) < (y) ? (x) : (y); int _hi = (x) < (y) ? (y) : (x); (x) = _lo; (y) = _hi; } while (0)
	CSWAP(a, b);
	CSWAP(d, e);
	CSWAP(a, c);
	CSWAP(b, c);
	CSWAP(a, d);
	CSWAP(c, d);
	CSWAP(b, e);
	CSWAP(b, c);
	CSWAP(c, d);
#undef CSWAP
	return c;
}

/* Q16 reciprocal LUT for weights 1..20 (replaces slow ARM64 udiv in inner filter loops). */
static const uint32_t inv_q16[21] = {
	0, 65536, 32768, 21845, 16384, 13107, 10923, 9362, 8192, 7282,
	6554, 5958, 5461, 5041, 4681, 4369, 4096, 3855, 3641, 3449, 3277
};

static void
build_gamma_lut(struct isp *isp, float drc)
{
	/* Photographic + Adaptive DRC tone curve (Polaris-v4 crisp black-toe & S-curve):
	 * 1) Filmic black-toe lin^2 / (lin + 0.056) * 1.056 suppresses dark haze/read-noise
	 *    while mapping 0->0 and 1->1 (true peak white 255 instead of 249).
	 * 2) Optional highlight-preserving shadow lift (drc in [1.0, 2.5]):
	 *    lifted = (lin * drc) / (1 + (drc - 1) * lin) — maps 0->0, 1->1.
	 * 3) Standard sRGB OETF + shadow-anchored midtone S-curve (0.48 * s * (1-s)^2 * (2s-1))
	 *    for deep blacks, punchy midtone micro-contrast, and clean highlights. */
	double k = (double)drc;
	if (k < 1.0) k = 1.0;
	if (k > 2.5) k = 2.5;
	for (int i = 0; i < 4096; i++) {
		double lin = (double)i / LUT_WHITE;
		if (lin > 1.0) lin = 1.0;
		lin = (lin * lin) / (lin + 0.056) * 1.056;
		if (k > 1.001) {
			lin = (lin * k) / (1.0 + (k - 1.0) * lin);
		}
		double s = lin <= 0.0031308 ? 12.92 * lin : 1.055 * pow(lin, 1.0 / 2.4) - 0.055;
		double om = 1.0 - s;
		s = s + 0.48 * s * om * om * (2.0 * s - 1.0);
		if (s < 0.0) s = 0.0;
		if (s > 1.0) s = 1.0;
		isp->gamma[i] = (uint8_t)(s * 255.0 + 0.5);
	}
	isp->drc_built = (float)k;
}

void
isp_set_drc(struct isp *isp, float target_drc)
{
	if (!isp || !isfinite(target_drc)) return;
	if (target_drc < 1.0f) target_drc = 1.0f;
	if (target_drc > 2.5f) target_drc = 2.5f;
	float next = isp->drc > 0.0f ? (0.75f * isp->drc + 0.25f * target_drc) : target_drc;
	isp->drc = next;
	if (fabsf(next - isp->drc_built) >= 0.025f) {
		build_gamma_lut(isp, next);
	}
}

void
isp_init(struct isp *isp)
{
	memset(isp, 0, sizeof(*isp));
	isp->wb[0] = isp->wb[1] = isp->wb[2] = 1;
	isp->digital = 1;
	isp->exposure_scale = 1;
	isp->ae_previous_scale = 1;
	isp->zoom = 1;
	isp->drc = 1.0f;
	for (int i = 0; i < 3; i++) {
		isp->ccm[i][i] = 1;
	}
	build_gamma_lut(isp, 1.0f);
}

/* Where red and blue sit in a 2x2 Bayer cell (0 TL, 1 TR, 2 BL, 3 BR). */
static inline void
cell_places(uint32_t bayer, int *r, int *b)
{
	static const int red[4] = { 0, 1, 2, 3 }, blue[4] = { 3, 2, 1, 0 };

	*r = red[bayer & 3];
	*b = blue[bayer & 3];
}

/* Four values of the 2x2 Bayer cell at cx from pair of lines `top' (above black). */
static inline void
cell_blk(const uint8_t *top, size_t stride, uint32_t cx, int black, int v[4])
{
	const uint8_t *g0 = top + (size_t)(cx >> 1) * 5, *g1 = g0 + stride;
	unsigned o = (cx & 1) * 2;
	int a0 = (g0[o] << 2 | ((g0[4] >> (o * 2)) & 3)) - black;
	int a1 = (g0[o + 1] << 2 | ((g0[4] >> (o * 2 + 2)) & 3)) - black;
	int a2 = (g1[o] << 2 | ((g1[4] >> (o * 2)) & 3)) - black;
	int a3 = (g1[o + 1] << 2 | ((g1[4] >> (o * 2 + 2)) & 3)) - black;
	v[0] = a0 > 0 ? a0 : 0;
	v[1] = a1 > 0 ? a1 : 0;
	v[2] = a2 > 0 ? a2 : 0;
	v[3] = a3 > 0 ? a3 : 0;
}

static inline void
cell(const uint8_t *top, size_t stride, uint32_t cx, int v[4])
{
	cell_blk(top, stride, cx, 64, v);
}

float
isp_sharpness(const struct hakios_camera_frame *f, const uint8_t *raw, float x0, float y0, float x1, float y1, float *level)
{
	enum { BLOCK = 4, MAX_BLOCKS = 512 };
	uint32_t cells_w = f->width / 2, cells_h = f->height / 2;
	uint32_t cx0 = (uint32_t)(x0 * cells_w), cx1 = (uint32_t)(x1 * cells_w);
	uint32_t cy0 = (uint32_t)(y0 * cells_h), cy1 = (uint32_t)(y1 * cells_h);
	float above[MAX_BLOCKS], here[MAX_BLOCKS];
	double steps = 0, sum = 0;
	uint32_t blocks_w, rows = 0, n = 0;
	unsigned green = (f->bayer & 3) == 0 || (f->bayer & 3) == 3;
	int black = f->black ? (int)f->black : 64;

	cx1 = cx1 > cells_w ? cells_w : cx1;
	cy1 = cy1 > cells_h ? cells_h : cy1;
	blocks_w = cx1 > cx0 ? (cx1 - cx0) / BLOCK : 0;
	blocks_w = blocks_w > MAX_BLOCKS ? MAX_BLOCKS : blocks_w;
	for (uint32_t by = cy0; by + BLOCK <= cy1; by += BLOCK, rows++) {
		for (uint32_t bx = 0; bx < blocks_w; bx++) {
			uint32_t g = 0;

			for (uint32_t cy = by; cy < by + BLOCK; cy++) {
				const uint8_t *top = raw + (size_t)cy * 2 * f->stride;

				for (uint32_t cx = cx0 + bx * BLOCK; cx < cx0 + bx * BLOCK + BLOCK; cx++) {
					const uint8_t *a = top + (size_t)(cx >> 1) * 5, *b = a + f->stride;
					unsigned i = (cx & 1) * 2 + green, j = i ^ 1;
					int ga = ((a[i] << 2) | ((a[4] >> (2 * i)) & 3)) - black;
					int gb = ((b[j] << 2) | ((b[4] >> (2 * j)) & 3)) - black;
					g += (uint32_t)((ga > 0 ? ga : 0) + (gb > 0 ? gb : 0));
				}
			}
			here[bx] = g / (2.0f * BLOCK * BLOCK);
			sum += here[bx];
			n++;
			if (bx > 0) {
				steps += (here[bx] - here[bx - 1]) * (here[bx] - here[bx - 1]);
			}
			if (rows > 0) {
				steps += (here[bx] - above[bx]) * (here[bx] - above[bx]);
			}
		}
		memcpy(above, here, sizeof(float) * blocks_w);
	}
	double mean = n ? sum / n : 0;

	if (level != NULL) {
		*level = (float)mean;
	}
	return mean > 0 ? (float)(steps / n / (mean * mean)) : 0;
}

static inline void lsc_at(const struct isp *isp, float u, float v, float g[3]);

void
isp_measure(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, struct isp_stats *s)
{
	uint32_t cells_w = f->width / 2, cells_h = f->height / 2;
	double sum[3] = { 0, 0, 0 }, roi_g = 0, grey[2] = { 0, 0 }, neutral[2] = { 0, 0 };
	uint32_t roi_cells = 0;
	float gains[3] = { 1, 1, 1 };
	int r, b;
	int black = f->black ? (int)f->black : 64;
	bool use_roi = isp != NULL && isp->ae_roi_active &&
	    isp->ae_roi[2] > isp->ae_roi[0] && isp->ae_roi[3] > isp->ae_roi[1];

	memset(s, 0, sizeof(*s));
	cell_places(f->bayer, &r, &b);
	uint32_t step = cells_w >= 1024 && cells_h >= 768 ? 8 : 4;
	for (uint32_t y = 0; y < cells_h; y += step) {
		uint32_t alt = step == 8 && y + 4 < cells_h ? y + 4 : y;
		const uint8_t *lines[2] = { raw + (size_t)y * 2 * f->stride, raw + (size_t)alt * 2 * f->stride };
		float pos[2] = { cells_h > 1 ? (float)y / (cells_h - 1) : 0,
		    cells_h > 1 ? (float)alt / (cells_h - 1) : 0 };
		uint32_t shift = step == 8 ? (y >> 1) & 4 : 0;
		for (uint32_t x = 0; x < cells_w; x += step) {
			uint32_t cx = x + shift < cells_w ? x + shift : x;
			unsigned phase = (x >> 3) & 1;
			const uint8_t *top = lines[phase];
			float v_pos = pos[phase];
			float u_pos = cells_w > 1 ? (float)cx / (cells_w - 1) : 0;
			int v[4], g = 0, top_v = 0;

			cell_blk(top, f->stride, cx, black, v);
			for (int i = 0; i < 4; i++) {
				g += i != r && i != b ? v[i] : 0;
				top_v = v[i] > top_v ? v[i] : top_v;
			}
			g /= 2;
			sum[0] += v[r];
			sum[1] += g;
			sum[2] += v[b];
			if (use_roi && u_pos >= isp->ae_roi[0] && u_pos <= isp->ae_roi[2] &&
			    v_pos >= isp->ae_roi[1] && v_pos <= isp->ae_roi[3]) {
				roi_g += g;
				roi_cells++;
			}
			if (top_v < WHITE * 9 / 10 && g >= 24) {
				float cr = (float)v[r], cg = (float)g, cb = (float)v[b];

				if (isp != NULL && isp->lsc.on) {
					lsc_at(isp, u_pos, v_pos, gains);
					cr *= gains[0];
					cg *= gains[1];
					cb *= gains[2];
				}
				grey[0] += cr / cg;
				grey[1] += cb / cg;
				s->grey_cells++;
				if (isp != NULL) {
					float wr = cr * isp->wb[0] / cg, wb = cb * isp->wb[2] / cg;

					if (wr > 0.75f && wr < 1.33f && wb > 0.75f && wb < 1.33f) {
						neutral[0] += cr / cg;
						neutral[1] += cb / cg;
						s->neutral_cells++;
					}
				}
			}
			s->hist[g >> 4 > 63 ? 63 : g >> 4]++;
			s->cells++;
		}
	}
	for (int c = 0; c < 3; c++) {
		s->frame_mean[c] = s->cells ? sum[c] / s->cells : 0;
		s->mean[c] = s->frame_mean[c];
	}
	/* Tap-to-meter ROI: blend 65% tapped region + 35% global frame for natural AE. */
	if (use_roi && roi_cells >= 8) {
		double rmean = roi_g / roi_cells;
		s->mean[1] = 0.65 * rmean + 0.35 * s->frame_mean[1];
	}
	for (int c = 0; c < 2; c++) {
		s->grey[c] = s->grey_cells ? grey[c] / s->grey_cells : 0;
		s->neutral[c] = s->neutral_cells ? neutral[c] / s->neutral_cells : 0;
	}
	for (int i = 63, above = 0; i >= 0; i--) {
		above += s->hist[i];
		if (above * 100 >= (int)s->cells) {
			s->bright = i * 16 + 8;
			break;
		}
	}
}

bool
isp_ae(struct isp *isp, const struct hakios_camera_frame *f, const struct isp_stats *s, struct hakios_camera_command *c)
{
	if (!f->gain_unity || f->frame_lines_min <= f->margin) return false;
	if (f->sequence && isp->ae_sequence && f->sequence < isp->ae_sequence) isp->asked = false;
	if (f->sequence) isp->ae_sequence = f->sequence;
	double now = (double)f->exposure_lines * f->gain / f->gain_unity * isp->digital, ratio, want;
	double scale = isp->exposure_scale > 0 ? isp->exposure_scale : 1;
	if (isp->ae_locked && !isp->ae_lock_active) {
		isp->ae_lock_active = true;
		isp->ae_lock_exposure = now;
		isp->ae_lock_scale = isp->ae_previous_scale > 0 ? isp->ae_previous_scale : 1;
	}
	if (!isp->ae_locked) {
		isp->ae_lock_active = false;
		isp->ae_previous_scale = (float)scale;
	}
	double target = 0.16 * WHITE * scale;
	double mean = s->mean[1] * isp->digital > 0.5 ? s->mean[1] * isp->digital : 0.5;
	double bright = s->bright * isp->digital;
	uint32_t fast = f->frame_lines_min - f->margin;
	uint32_t longest = isp->max_frame_lines ? isp->max_frame_lines : 2 * f->frame_lines_min;
	uint32_t lines, gain, frame_lines = 0;
	double digital = 1;

	uint32_t gain_error = f->gain > isp->asked_gain ? f->gain - isp->asked_gain : isp->asked_gain - f->gain;
	uint32_t gain_tolerance = isp->asked_gain / 12 + 4;
	if (isp->asked && (f->exposure_lines != isp->asked_lines || gain_error > gain_tolerance)) {
		return false;
	}
	ratio = target / mean;
	if (isp->ae_locked) ratio = now > 0 ? isp->ae_lock_exposure * scale / isp->ae_lock_scale / now : 1;
	/* Highlight protection + ISO-gated adaptive DRC shadow recovery:
	 * when bright highlights force AE to pull exposure down in low/moderate ISO,
	 * smoothly raise DRC (1.0..1.85) so shadows stay clear without clipping highlights.
	 * At high ISO (analog gain >= 4x), taper DRC back toward 1.0 so dark sensor
	 * read noise is NEVER amplified into grainy snow. */
	float cur_analog = f->gain_unity ? (float)f->gain / (float)f->gain_unity : 1.0f;
	float drc_want = 1.0f;
	if (!isp->ae_locked && !isp->ae_roi_active && bright * ratio > 0.92 * WHITE * scale && bright > 0) {
		double capped = 0.92 * WHITE * scale / bright;
		double raw_ratio = ratio;
		ratio = capped > ratio * 0.5 ? capped : ratio * 0.5;
		if (ratio > 0.01 && raw_ratio > ratio && cur_analog < 8.0f) {
			float iso_weight = cur_analog <= 4.0f ? 1.0f : (8.0f - cur_analog) * 0.25f;
			float raw_drc = (float)(raw_ratio / ratio);
			if (raw_drc > 1.85f) raw_drc = 1.85f;
			drc_want = 1.0f + (raw_drc - 1.0f) * iso_weight;
		}
	}
	isp_set_drc(isp, drc_want);
	ratio = ratio < 0.25 ? 0.25 : ratio > 4 ? 4 : ratio;
	if (ratio > 0.90 && ratio < 1.10) {
		return false;
	}
	want = now * pow(ratio, 0.58);
	/* 50 Hz mains anti-banding (10 ms = one cycle of 100 Hz illumination).
	 * Physical line periods, independent of skipped consumer frames:
	 * - IMX363 mode 8: 34393 ns/line
	 * - IMX363 mode 2: 20390 ns/line
	 * - OV5675 mode 0: 16458 ns/line (HTS=790 / 48 MHz). Averaging
	 *   consumer read cadence incorrectly reported 24688 ns because reads skip frames. */
	uint32_t eff_line_ns = f->line_ns;
	if (f->sensor == 1 && f->width == 2016 && f->height == 1512) eff_line_ns = 34393u;
	else if (f->sensor == 1 && f->width == 1920 && f->height == 1080) eff_line_ns = 20390u;
	else if (f->sensor == 2 && f->width == 2592 && f->height == 1944) eff_line_ns = 16458u;
	uint32_t band = (eff_line_ns >= 1000 && eff_line_ns <= 2000000)
	    ? (uint32_t)(10000000.0 / (double)eff_line_ns + 0.5) : 0;
	if (band >= 16 && band <= fast && want >= (double)band) {
		uint32_t fast_band = (fast / band) * band;
		uint32_t max_lines = longest > f->margin ? longest - f->margin : fast;
		uint32_t max_band = (max_lines / band) * band;
		if (max_band < fast_band) max_band = fast_band;
		/* For 30 fps Video on IMX363 mode 2 (fast=1220 -> 24.9 ms), allow 30 ms (3*band=1471)
		 * inside fast_band so video can use a 30 ms shutter (frame_lines ~ 1635).
		 * OV5675 uses the ordinary 3*608-line (~30 ms) fast shutter. */
		if (f->sensor == 1 && f->width == 1920 && f->height == 1080 && 3 * band <= max_band) {
			fast_band = 3 * band;
		}
		bool slow_now = f->exposure_lines > fast_band + band / 2;
		double enter_slow = f->sensor == 2 ? 14.0 : 8.0;
		double exit_slow = f->sensor == 2 ? 10.0 : 5.0;
		double g;
		if (want <= (double)fast_band) {
			uint32_t mult = (uint32_t)(want / band);
			if (mult < 1) mult = 1;
			lines = mult * band;
			g = want / lines;
		} else if (!slow_now ? (want <= (double)fast_band * enter_slow) : (want < (double)fast_band * exit_slow)) {
			lines = fast_band;
			g = want / lines;
		} else {
			lines = max_band;
			g = want / lines;
		}
		if (lines + f->margin > f->frame_lines_min) {
			frame_lines = lines + f->margin;
		}
		if (g < 1.0) g = 1.0;
		if (g > (double)f->gain_max / f->gain_unity) {
			digital = g / ((double)f->gain_max / f->gain_unity);
			/* Cap digital gain at 2.0x (not 4.0x) to prevent low-light color snow. */
			digital = digital > 2.0 ? 2.0 : digital;
			g = (double)f->gain_max / f->gain_unity;
		}
		gain = (uint32_t)(g * f->gain_unity + 0.5);
	} else if (want <= fast) {
		lines = want < 4 ? 4 : (uint32_t)want;
		gain = f->gain_unity;
	} else if (want <= (double)fast * 4) {
		lines = fast;
		gain = (uint32_t)(want / fast * f->gain_unity);
	} else {
		lines = (uint32_t)(want / 4);
		lines = lines > longest - f->margin ? longest - f->margin : lines < fast ? fast : lines;
		frame_lines = lines + f->margin;
		double g = want / lines;

		if (g > (double)f->gain_max / f->gain_unity) {
			digital = g / ((double)f->gain_max / f->gain_unity);
			/* Cap digital gain at 2.0x (not 4.0x) to prevent low-light color snow. */
			digital = digital > 2.0 ? 2.0 : digital;
			g = (double)f->gain_max / f->gain_unity;
		}
		gain = (uint32_t)(g * f->gain_unity);
	}
	uint32_t eff_frame = frame_lines ? frame_lines : f->frame_lines_min;
	bool frame_same = (f->frame_lines == 0 ? frame_lines == 0 : eff_frame == f->frame_lines);
	if (lines == f->exposure_lines && gain == f->gain && frame_same) {
		/* Sensor is already at exact target (e.g. dark-room exposure/gain ceiling):
		 * slew digital gain smoothly without spamming redundant I2C/group-hold writes
		 * (which re-trigger OV5675 0x3208 group launch & BLC). */
		isp->digital = (float)((double)isp->digital * 0.75 + digital * 0.25);
		return false;
	}
	if (lines != f->exposure_lines && fabs(digital - (double)isp->digital) > 0.05) {
		/* Damp software digital-gain jumps during a hardware shutter step so N+1
		 * (before new shutter latches) never flashes 2x bright/dark. */
		digital = (double)isp->digital * 0.75 + digital * 0.25;
	}
	isp->digital = (float)digital;
	isp->asked_lines = lines;
	isp->asked_gain = gain;
	isp->asked_frame_lines = frame_lines;
	isp->asked = true;
	memset(c, 0, sizeof(*c));
	c->command = HAKIOS_CAMERA_EXPOSURE;
	c->a = lines;
	c->b = gain;
	c->c = frame_lines;
	return true;
}

static void
on_reference_line(const struct isp_tuning *t, float rg, float bg, uint32_t *segment, float *along)
{
	float x = logf(rg), y = logf(bg), best = INFINITY;

	*segment = 0;
	*along = 0;
	for (uint32_t i = 0; i + 1 < t->refs; i++) {
		float x0 = logf(t->ref[i][0]), y0 = logf(t->ref[i][1]), dx = logf(t->ref[i + 1][0]) - x0,
		    dy = logf(t->ref[i + 1][1]) - y0, length = dx * dx + dy * dy;
		float u = length > 0 ? ((x - x0) * dx + (y - y0) * dy) / length : 0, d;

		u = u < 0 ? 0 : u > 1 ? 1 : u;
		d = (x0 + u * dx - x) * (x0 + u * dx - x) + (y0 + u * dy - y) * (y0 + u * dy - y);
		if (d < best) {
			best = d;
			*segment = i;
			*along = u;
		}
	}
}

float
isp_cct(const struct isp *isp)
{
	const struct isp_tuning *t = isp->tuning;
	uint32_t i;
	float u;

	if (t == NULL || t->refs < 2 || isp->wb[0] <= 0 || isp->wb[2] <= 0) {
		return 0;
	}
	on_reference_line(t, 1 / isp->wb[0], 1 / isp->wb[2], &i, &u);
	return t->ref[i][2] + u * (t->ref[i + 1][2] - t->ref[i][2]);
}

void
isp_awb(struct isp *isp, const struct isp_stats *s)
{
	float r, b;

	if (s->neutral_cells * 32 >= s->cells && s->neutral[0] > 0.01 && s->neutral[1] > 0.01) {
		r = (float)(1 / s->neutral[0]);
		b = (float)(1 / s->neutral[1]);
	} else if (s->grey_cells * 16 >= s->cells && s->grey[0] > 0.01 && s->grey[1] > 0.01) {
		r = (float)(1 / s->grey[0]);
		b = (float)(1 / s->grey[1]);
	} else if (s->mean[0] >= 2 && s->mean[1] >= 2 && s->mean[2] >= 2) {
		r = (float)(s->mean[1] / s->mean[0]);
		b = (float)(s->mean[1] / s->mean[2]);
	} else {
		return;
	}

	if (isp->tuning != NULL && isp->tuning->refs >= 2) {
		const struct isp_tuning *t = isp->tuning;
		uint32_t i;
		float u;

		on_reference_line(t, 1 / r, 1 / b, &i, &u);
		r = 1 / expf(logf(t->ref[i][0]) + u * (logf(t->ref[i + 1][0]) - logf(t->ref[i][0])));
		b = 1 / expf(logf(t->ref[i][1]) + u * (logf(t->ref[i + 1][1]) - logf(t->ref[i][1])));
	}
	r = r < 0.5f ? 0.5f : r > 4 ? 4 : r;
	b = b < 0.5f ? 0.5f : b > 4 ? 4 : b;
	/* Faster initial AWB lock during the first 10 frames after camera open/switch. */
	float alpha = isp->awb_frames < 10 ? 0.35f : 0.10f;
	if (isp->awb_frames < 100) isp->awb_frames++;
	isp->wb[0] = isp->wb[0] * (1.0f - alpha) + r * alpha;
	isp->wb[2] = isp->wb[2] * (1.0f - alpha) + b * alpha;
}

static void
crop(const struct isp *isp, const struct hakios_camera_frame *f, uint32_t width, uint32_t height, uint32_t *x0, uint32_t *y0,
    uint32_t *cw, uint32_t *ch)
{
	uint32_t w = f->width / 2, h = f->height / 2;
	float zoom = isp->zoom < 1 ? 1 : isp->zoom;

	if ((uint64_t)width * h > (uint64_t)height * w) {
		*cw = w;
		*ch = (uint32_t)((uint64_t)w * height / width);
	} else {
		*ch = h;
		*cw = (uint32_t)((uint64_t)h * width / height);
	}
	*cw = (uint32_t)(*cw / zoom) < 2 ? 2 : (uint32_t)(*cw / zoom);
	*ch = (uint32_t)(*ch / zoom) < 2 ? 2 : (uint32_t)(*ch / zoom);
	*x0 = (w - *cw) / 2;
	*y0 = (h - *ch) / 2;
}

void
isp_set_ccm(struct isp *isp, const float m[9])
{
	for (int i = 0; i < 9; i++) {
		isp->ccm[i / 3][i % 3] = m[i];
	}
}

/* Fixed-point Q10 colour matrix (includes WB, digital gain, and LUT_WHITE/WHITE scaling). */
struct pipe_q10 {
	int32_t         m[3][3];
	int32_t         toe;            /* high-ISO soft black noise-floor toe (0 = off) */
	bool            identity;
};

static void
pipe_q10_init(const struct isp *isp, struct pipe_q10 *p)
{
	p->identity = true;
	p->toe = 0;
	const double scale = (double)LUT_WHITE / (double)WHITE * 1024.0;
	for (int c = 0; c < 3; c++) {
		for (int j = 0; j < 3; j++) {
			double v = (double)isp->ccm[c][j] * isp->wb[j] * isp->digital * scale;
			if (v > 65536.0) v = 65536.0;
			if (v < -65536.0) v = -65536.0;
			p->m[c][j] = (int32_t)(v >= 0 ? v + 0.5 : v - 0.5);
			p->identity = p->identity && (c == j ? isp->ccm[c][j] == 1 : isp->ccm[c][j] == 0);
		}
	}
}

/* Gain-adaptive Q10 colour matrix for HQ preview, video, and stills:
 * - Above 3x total gain, smoothly tapers CCM saturation (1.0 -> 0.70 at 16x)
 *   while preserving row-sum == 1 (exact neutral white balance), cutting CCM
 *   off-diagonal chroma-noise amplification by ~45% in low light.
 * - Sets a gentle quadratic black-floor toe at high ISO so +/-3 count dark
 *   read-noise spikes are not blown up by the 12.92x sRGB linear gamma slope. */
static void
pipe_q10_init_for_frame(const struct isp *isp, const struct hakios_camera_frame *f, struct pipe_q10 *p)
{
	float analog = f->gain_unity ? (float)f->gain / (float)f->gain_unity : 1.0f;
	float total_gain = analog * isp->digital;
	float sat = 1.0f;
	if (total_gain > 3.0f) {
		float t = (total_gain - 3.0f) / 13.0f;
		if (t > 1.0f) t = 1.0f;
		sat = 1.0f - 0.30f * t;
	}
	static const double luma_w[3] = { 0.299, 0.587, 0.114 };
	const double scale = (double)LUT_WHITE / (double)WHITE * 1024.0;

	p->identity = true;
	p->toe = total_gain <= 3.5f ? 0 : clamp_i((int)((total_gain - 3.5f) * 0.40f + 0.5f), 0, 5);
	for (int c = 0; c < 3; c++) {
		double row_sum = (double)isp->ccm[c][0] + (double)isp->ccm[c][1] + (double)isp->ccm[c][2];
		for (int j = 0; j < 3; j++) {
			double cm = (double)isp->ccm[c][j];
			if (sat < 0.999f) {
				cm = cm * (double)sat + luma_w[j] * row_sum * (1.0 - (double)sat);
			}
			double v = cm * (double)isp->wb[j] * (double)isp->digital * scale;
			if (v > 65536.0) v = 65536.0;
			if (v < -65536.0) v = -65536.0;
			p->m[c][j] = (int32_t)(v >= 0 ? v + 0.5 : v - 0.5);
			p->identity = p->identity && (c == j ? fabs(cm - 1.0) < 1e-6 : fabs(cm) < 1e-6);
		}
	}
}

static inline int32_t
soft_toe(int32_t v, int32_t toe)
{
	int32_t lim = toe * 2;
	if (v <= 0) return 0;
	if (v < lim) return (v * v) / (lim * 2);
	return v - toe;
}

static inline void
pixel_q10(const struct isp *isp, const struct pipe_q10 *p, int32_t r, int32_t g, int32_t b, uint8_t *rgb)
{
	int32_t o0, o1, o2;
	if (p->toe > 0) {
		r = soft_toe(r, p->toe);
		g = soft_toe(g, p->toe);
		b = soft_toe(b, p->toe);
	}
	if (p->identity) {
		o0 = (p->m[0][0] * r + 512) >> 10;
		o1 = (p->m[1][1] * g + 512) >> 10;
		o2 = (p->m[2][2] * b + 512) >> 10;
	} else {
		o0 = (p->m[0][0] * r + p->m[0][1] * g + p->m[0][2] * b + 512) >> 10;
		o1 = (p->m[1][0] * r + p->m[1][1] * g + p->m[1][2] * b + 512) >> 10;
		o2 = (p->m[2][0] * r + p->m[2][1] * g + p->m[2][2] * b + 512) >> 10;
	}
	rgb[0] = isp->gamma[clamp_i(o0, 0, 4095)];
	rgb[1] = isp->gamma[clamp_i(o1, 0, 4095)];
	rgb[2] = isp->gamma[clamp_i(o2, 0, 4095)];
}

static inline void
lsc_at(const struct isp *isp, float u, float v, float g[3])
{
	float gx = u * (LSC_W - 1), gy = v * (LSC_H - 1);
	int x = (int)gx, y = (int)gy;

	x = x < 0 ? 0 : x > LSC_W - 2 ? LSC_W - 2 : x;
	y = y < 0 ? 0 : y > LSC_H - 2 ? LSC_H - 2 : y;
	float fx = gx - x, fy = gy - y;

	for (int c = 0; c < 3; c++) {
		const float (*t)[LSC_W] = isp->lsc.gain[c];

		g[c] = (t[y][x] * (1 - fx) + t[y][x + 1] * fx) * (1 - fy) +
		    (t[y + 1][x] * (1 - fx) + t[y + 1][x + 1] * fx) * fy;
	}
}

struct preview_x {
	uint32_t first, second;
	int32_t weight_q10;
};
struct preview_gain { int32_t channel[3]; }; /* Q10 fixed-point */

struct preview_x *
isp_preview_prepare(const struct isp *isp, const struct hakios_camera_frame *f, uint32_t width, uint32_t height)
{
	if (width == 0 || height == 0 || width > 8192) return NULL;
	uint32_t x0, y0, cw, ch, cells_w = f->width / 2;
	crop(isp, f, width, height, &x0, &y0, &cw, &ch);
	bool magnified = cw < width && ch < height;
	if (!magnified && !isp->lsc.on) return NULL;
	size_t per_column = sizeof(struct preview_x) + (isp->lsc.on ? LSC_H * sizeof(struct preview_gain) : 0);
	struct preview_x *map = malloc((size_t)width * per_column);
	if (map == NULL) return NULL;
	struct preview_gain *shading = (struct preview_gain *)(map + width);
	uint64_t step = ((uint64_t)cw << 16) / width, at = (uint64_t)x0 << 16;
	for (uint32_t x = 0; x < width; x++, at += step) {
		uint32_t cx0 = (uint32_t)(at >> 16);
		if (magnified) {
			float fx = x0 + (x + 0.5f) * cw / width - 0.5f;
			cx0 = fx < 0 ? 0 : (uint32_t)fx;
			cx0 = cx0 > cells_w - 1 ? cells_w - 1 : cx0;
			map[x].second = cx0 + 1 > cells_w - 1 ? cells_w - 1 : cx0 + 1;
			float w = fx < (float)cx0 ? 0 : fx - cx0;
			map[x].weight_q10 = (int32_t)(w * 1024.0f + 0.5f);
		} else {
			map[x].second = cx0;
			map[x].weight_q10 = 0;
		}
		map[x].first = cx0;
		if (isp->lsc.on) {
			if (x > 0 && cx0 == map[x - 1].first) {
				for (int ly = 0; ly < LSC_H; ly++)
					shading[ly * width + x] = shading[ly * width + x - 1];
				continue;
			}
			float u = cells_w > 1 ? (float)cx0 / (cells_w - 1) : 0;
			float gx = u * (LSC_W - 1);
			int lx = (int)gx;
			lx = lx < 0 ? 0 : lx > LSC_W - 2 ? LSC_W - 2 : lx;
			float fx = gx - lx;
			for (int ly = 0; ly < LSC_H; ly++) for (int c = 0; c < 3; c++) {
				const float *t = isp->lsc.gain[c][ly];
				float g = t[lx] * (1.0f - fx) + t[lx + 1] * fx;
				shading[ly * width + x].channel[c] = clamp_i((int32_t)(g * 1024.0f + 0.5f), 256, 8192);
			}
		}
	}
	return map;
}

struct zoom_cell {
	int32_t red, green, blue;
};

static inline struct zoom_cell
zoom_cell_read(const uint8_t *top, size_t stride, uint32_t x, int red, int green0, int green1, int blue, int black)
{
	int v[4];
	cell_blk(top, stride, x, black, v);
	return (struct zoom_cell){ v[red], (v[green0] + v[green1] + 1) >> 1, v[blue] };
}

static inline void
lsc_at_q10(const struct isp *isp, float u, int ly, int32_t sy_q10, int32_t gains[3])
{
	float gx = u * (LSC_W - 1);
	int lx = clamp_i((int)gx, 0, LSC_W - 2);
	float fx = gx - lx;
	int32_t isy = 1024 - sy_q10;
	for (int c = 0; c < 3; c++) {
		const float (*t)[LSC_W] = isp->lsc.gain[c];
		int32_t g0 = clamp_i((int32_t)((t[ly][lx]     * (1.0f - fx) + t[ly][lx + 1]     * fx) * 1024.0f + 0.5f), 256, 8192);
		int32_t g1 = clamp_i((int32_t)((t[ly + 1][lx] * (1.0f - fx) + t[ly + 1][lx + 1] * fx) * 1024.0f + 0.5f), 256, 8192);
		gains[c] = (g0 * isy + g1 * sy_q10 + 512) >> 10;
	}
}

static inline void
preview_shading_q10(const struct preview_x *map, uint32_t width, uint32_t x, int row, int32_t wy_q10, int32_t gains[3])
{
	const struct preview_gain *a = (const struct preview_gain *)(map + width) + row * width + x;
	int32_t inv = 1024 - wy_q10;
	for (int c = 0; c < 3; c++) {
		gains[c] = (a->channel[c] * inv + a[width].channel[c] * wy_q10 + 512) >> 10;
	}
}

/* One line of preview/video as 8-bit R, G, B.
 * Uses 2x2 Bayer cell area averaging when downscaling >= 2x to eliminate aliasing
 * and boost low-light SNR by +6 dB, bilinear interpolation when magnified, and
 * Q10 fixed-point LSC + AWB + CCM throughout. */
static void
render_line(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, uint32_t width, uint32_t height,
    uint32_t row, uint8_t *rgb, const struct preview_x *map)
{
	uint32_t x0, y0, cw, ch, cells_w = f->width / 2, cells_h = f->height / 2;
	int r, b;
	struct pipe_q10 p;
	int black = f->black ? (int)f->black : 64;

	crop(isp, f, width, height, &x0, &y0, &cw, &ch);
	cell_places(f->bayer, &r, &b);
	int green0 = r == 0 || r == 3 ? 1 : 0, green1 = 3 - green0;
	pipe_q10_init(isp, &p);
	if (isp->turned) {
		row = height - 1 - row;
	}
	if (cw < width && ch < height) {
		float fy = y0 + (row + 0.5f) * ch / height - 0.5f;
		uint32_t cy0 = fy < 0 ? 0 : (uint32_t)fy, cy1;
		cy0 = cy0 > cells_h - 1 ? cells_h - 1 : cy0;
		cy1 = cy0 + 1 > cells_h - 1 ? cells_h - 1 : cy0 + 1;
		float ty = fy < (float)cy0 ? 0 : fy - cy0;
		int32_t ty_q10 = (int32_t)(ty * 1024.0f + 0.5f), ity_q10 = 1024 - ty_q10;
		float v_at = cells_h > 1 ? (float)cy0 / (cells_h - 1) : 0;
		float gy = v_at * (LSC_H - 1);
		int ly = clamp_i((int)gy, 0, LSC_H - 2);
		int32_t sy_q10 = (int32_t)((gy - ly) * 1024.0f + 0.5f);
		const uint8_t *t0 = raw + (size_t)cy0 * 2 * f->stride, *t1 = raw + (size_t)cy1 * 2 * f->stride;
		int32_t gains[3] = { 1024, 1024, 1024 };
		struct zoom_cell left_col[2] = { { 0 } }, right_col[2] = { { 0 } };
		uint32_t left = UINT32_MAX, right = UINT32_MAX;

		for (uint32_t x = 0; x < width; x++) {
			uint32_t cx0, cx1;
			int32_t tx_q10;
			if (map != NULL) {
				cx0 = map[x].first;
				cx1 = map[x].second;
				tx_q10 = map[x].weight_q10;
			} else {
				float fx = x0 + (x + 0.5f) * cw / width - 0.5f;
				cx0 = fx < 0 ? 0 : (uint32_t)fx;
				cx0 = cx0 > cells_w - 1 ? cells_w - 1 : cx0;
				cx1 = cx0 + 1 > cells_w - 1 ? cells_w - 1 : cx0 + 1;
				tx_q10 = (int32_t)((fx < (float)cx0 ? 0 : fx - cx0) * 1024.0f + 0.5f);
			}
			if (cx0 != left) {
				if (cx0 == right) {
					left_col[0] = right_col[0];
					left_col[1] = right_col[1];
				} else {
					left_col[0] = zoom_cell_read(t0, f->stride, cx0, r, green0, green1, b, black);
					left_col[1] = zoom_cell_read(t1, f->stride, cx0, r, green0, green1, b, black);
				}
				if (cx1 == cx0) {
					right_col[0] = left_col[0];
					right_col[1] = left_col[1];
				} else {
					right_col[0] = zoom_cell_read(t0, f->stride, cx1, r, green0, green1, b, black);
					right_col[1] = zoom_cell_read(t1, f->stride, cx1, r, green0, green1, b, black);
				}
				left = cx0;
				right = cx1;
				if (isp->lsc.on) {
					if (map != NULL) {
						preview_shading_q10(map, width, x, ly, sy_q10, gains);
					} else {
						lsc_at_q10(isp, cells_w > 1 ? (float)cx0 / (cells_w - 1) : 0, ly, sy_q10, gains);
					}
				}
			}
			int32_t itx = 1024 - tx_q10;
			int32_t tr = (left_col[0].red * itx + right_col[0].red * tx_q10 + 512) >> 10;
			int32_t br = (left_col[1].red * itx + right_col[1].red * tx_q10 + 512) >> 10;
			int32_t tg = (left_col[0].green * itx + right_col[0].green * tx_q10 + 512) >> 10;
			int32_t bg = (left_col[1].green * itx + right_col[1].green * tx_q10 + 512) >> 10;
			int32_t tb = (left_col[0].blue * itx + right_col[0].blue * tx_q10 + 512) >> 10;
			int32_t bb = (left_col[1].blue * itx + right_col[1].blue * tx_q10 + 512) >> 10;
			int32_t cr = (tr * ity_q10 + br * ty_q10 + 512) >> 10;
			int32_t cg = (tg * ity_q10 + bg * ty_q10 + 512) >> 10;
			int32_t cb = (tb * ity_q10 + bb * ty_q10 + 512) >> 10;
			cr = (cr * gains[0] + 512) >> 10;
			cg = (cg * gains[1] + 512) >> 10;
			cb = (cb * gains[2] + 512) >> 10;
			pixel_q10(isp, &p, cr, cg, cb, rgb + 3 * (isp->turned ? width - 1 - x : x));
		}
		return;
	}

	uint32_t cy = y0 + (uint32_t)((uint64_t)row * ch / height);
	bool box2x2 = (cw >= width * 2 && ch >= height * 2 && cy + 1 < cells_h);
	const uint8_t *top = raw + (size_t)cy * 2 * f->stride;
	const uint8_t *top2 = box2x2 ? top + 2 * f->stride : top;
	uint64_t step = ((uint64_t)cw << 16) / width, at = (uint64_t)x0 << 16;
	float v_pos = cells_h > 1 ? (float)cy / (cells_h - 1) : 0;
	float gy = v_pos * (LSC_H - 1);
	int ly = clamp_i((int)gy, 0, LSC_H - 2);
	int32_t sy_q10 = (int32_t)((gy - ly) * 1024.0f + 0.5f);
	int32_t gains[3] = { 1024, 1024, 1024 };
	uint32_t last = UINT32_MAX;
	int32_t cr = 0, cg = 0, cb = 0;

	for (uint32_t x = 0; x < width; x++, at += step) {
		uint32_t cx = map != NULL ? map[x].first : (uint32_t)(at >> 16);
		if (cx != last) {
			if (box2x2 && cx + 1 < cells_w) {
				int v0[4], v1[4], v2[4], v3[4];
				cell_blk(top,  f->stride, cx,     black, v0);
				cell_blk(top,  f->stride, cx + 1, black, v1);
				cell_blk(top2, f->stride, cx,     black, v2);
				cell_blk(top2, f->stride, cx + 1, black, v3);
				cr = (v0[r] + v1[r] + v2[r] + v3[r] + 2) >> 2;
				cg = (v0[green0] + v0[green1] + v1[green0] + v1[green1] +
				      v2[green0] + v2[green1] + v3[green0] + v3[green1] + 4) >> 3;
				cb = (v0[b] + v1[b] + v2[b] + v3[b] + 2) >> 2;
			} else {
				int v[4];
				cell_blk(top, f->stride, cx, black, v);
				cr = v[r];
				cg = (v[green0] + v[green1] + 1) >> 1;
				cb = v[b];
			}
			last = cx;
			if (isp->lsc.on) {
				if (map != NULL) {
					preview_shading_q10(map, width, x, ly, sy_q10, gains);
				} else {
					lsc_at_q10(isp, cells_w > 1 ? (float)cx / (cells_w - 1) : 0, ly, sy_q10, gains);
				}
			}
		}
		int32_t lr = (cr * gains[0] + 512) >> 10;
		int32_t lg = (cg * gains[1] + 512) >> 10;
		int32_t lb = (cb * gains[2] + 512) >> 10;
		pixel_q10(isp, &p, lr, lg, lb, rgb + 3 * (isp->turned ? width - 1 - x : x));
	}
}

/* Two lines of 8-bit R, G, B -> NV12 (BT.601 full or video range).
 * ARM64 NEON fast path for luma + chroma, with exact scalar tail/fallback. */
static void
nv12_pair(const uint8_t *rgb0, const uint8_t *rgb1, uint32_t width, uint8_t *y0, uint8_t *y1, uint8_t *uv, bool video_range)
{
	static const int32_t full[9]  = { 19595, 38470, 7471, -11058, -21710, 32768, 32768, -27439, -5329 };
	static const int32_t video[9] = { 16829, 33039, 6416,  -9714, -19070, 28784, 28784, -24103, -4681 };
	const int32_t *k = video_range ? video : full;
	int32_t oy = (video_range ? 16 << 16 : 0) + (1 << 15);

#ifdef __aarch64__
	uint16_t kr = (uint16_t)k[0], kg = (uint16_t)k[1], kb = (uint16_t)k[2];
	uint32x4_t voy = vdupq_n_u32((uint32_t)oy);
	for (int l = 0; l < 2; l++) {
		const uint8_t *p = l ? rgb1 : rgb0;
		uint8_t *out = l ? y1 : y0;
		if (out == NULL) continue;
		uint32_t x = 0;
		for (; x + 8 <= width; x += 8) {
			uint8x8x3_t c = vld3_u8(p + 3 * x);
			uint16x8_t r16 = vmovl_u8(c.val[0]);
			uint16x8_t g16 = vmovl_u8(c.val[1]);
			uint16x8_t b16 = vmovl_u8(c.val[2]);
			uint32x4_t lo = vmlal_n_u16(vmlal_n_u16(vmlal_n_u16(voy, vget_low_u16(r16), kr), vget_low_u16(g16), kg), vget_low_u16(b16), kb);
			uint32x4_t hi = vmlal_n_u16(vmlal_n_u16(vmlal_n_u16(voy, vget_high_u16(r16), kr), vget_high_u16(g16), kg), vget_high_u16(b16), kb);
			uint16x8_t y16 = vcombine_u16(vshrn_n_u32(lo, 16), vshrn_n_u32(hi, 16));
			vst1_u8(out + x, vmovn_u16(y16));
		}
		for (; x < width; x++) {
			const uint8_t *q = p + 3 * x;
			out[x] = (uint8_t)((k[0] * q[0] + k[1] * q[1] + k[2] * q[2] + oy) >> 16);
		}
	}
#else
	for (int l = 0; l < 2; l++) {
		const uint8_t *p = l ? rgb1 : rgb0;
		uint8_t *out = l ? y1 : y0;
		for (uint32_t x = 0; out != NULL && x < width; x++, p += 3) {
			out[x] = (uint8_t)((k[0] * p[0] + k[1] * p[1] + k[2] * p[2] + oy) >> 16);
		}
	}
#endif
	for (uint32_t x = 0; x < width; x += 2) {
		uint32_t x1 = x + 1 < width ? x + 1 : x;
		int32_t R = rgb0[3 * x]     + rgb0[3 * x1]     + rgb1[3 * x]     + rgb1[3 * x1];
		int32_t G = rgb0[3 * x + 1] + rgb0[3 * x1 + 1] + rgb1[3 * x + 1] + rgb1[3 * x1 + 1];
		int32_t B = rgb0[3 * x + 2] + rgb0[3 * x1 + 2] + rgb1[3 * x + 2] + rgb1[3 * x1 + 2];
		int32_t cb = (k[3] * R + k[4] * G + k[5] * B + (128 << 18) + (1 << 17) - 1) >> 18;
		int32_t cr = (k[6] * R + k[7] * G + k[8] * B + (128 << 18) + (1 << 17) - 1) >> 18;

		uv[x]     = clamp_u8(cb);
		uv[x + 1] = clamp_u8(cr);
	}
}

/* Horizontal 1D edge-preserving RGB denoise (used by viewfinder & host tile test). */
static void
denoise_line(uint8_t *rgb, uint32_t width, const struct hakios_camera_frame *f)
{
	if (width < 3) return;
	int16_t threshold = f->gain_unity && f->gain / f->gain_unity >= 4 ? 48 : 24;
	typedef uint8_t bytes8 __attribute__((vector_size(8)));
	typedef int16_t lanes8 __attribute__((vector_size(16)));
	size_t end = 3 * (size_t)(width - 1), i = 3;
	uint8_t previous[3];
	memcpy(previous, rgb, 3);
	if (end - i >= 8) {
		bytes8 left, center, right;
		memcpy(&left, rgb, 8);
		do {
			memcpy(&center, rgb + i, 8);
			memcpy(&right, rgb + i + 3, 8);
			lanes8 l = __builtin_convertvector(left, lanes8);
			lanes8 c = __builtin_convertvector(center, lanes8);
			lanes8 r = __builtin_convertvector(right, lanes8);
			lanes8 mask = (l - c <= threshold) & (c - l <= threshold) &
			    (r - c <= threshold) & (c - r <= threshold);
			lanes8 filtered = (l + 2 * c + r + 2) >> 2;
			bytes8 result = __builtin_convertvector((filtered & mask) | (c & ~mask), bytes8);
			if (end - i >= 16) memcpy(&left, rgb + i + 5, 8);
			else memcpy(previous, rgb + i + 5, 3);
			memcpy(rgb + i, &result, 8);
			i += 8;
		} while (end - i >= 8);
	}
	for (unsigned tail = 0; i < end; i++, tail++) {
		int left = previous[tail % 3], center = rgb[i], right = rgb[i + 3];
		previous[tail % 3] = center;
		if (abs(left - center) <= threshold && abs(right - center) <= threshold)
			rgb[i] = (uint8_t)((left + 2 * center + right + 2) / 4);
	}
}

/* Horizontal edge-preserving chroma denoise on interleaved CbCr (width bytes = width/2 pairs).
 * Completely row-local so tiled rendering remains 100% bit-exact. */
static void
denoise_uv_row(uint8_t *uv, uint32_t width, int threshold)
{
	uint32_t pairs = width / 2;
	if (pairs < 5) return;
	uint8_t tmp[8192];
	if (width > sizeof(tmp)) return;
	memcpy(tmp, uv, width);
	for (uint32_t x = 2; x + 2 < pairs; x++) {
		for (int c = 0; c < 2; c++) {
			int ctr = tmp[2 * x + c];
			int sum = ctr * 4, wt = 4;
			int d1l = tmp[2 * (x - 1) + c], d1r = tmp[2 * (x + 1) + c];
			int d2l = tmp[2 * (x - 2) + c], d2r = tmp[2 * (x + 2) + c];
			if (abs(d1l - ctr) <= threshold) { sum += d1l * 2; wt += 2; }
			if (abs(d1r - ctr) <= threshold) { sum += d1r * 2; wt += 2; }
			if (abs(d2l - ctr) <= threshold) { sum += d2l;     wt += 1; }
			if (abs(d2r - ctr) <= threshold) { sum += d2r;     wt += 1; }
			uv[2 * x + c] = (uint8_t)((sum + (wt >> 1)) / wt);
		}
	}
}

void
isp_render_viewfinder_size(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw,
    uint8_t *y, size_t y_stride, uint8_t *uv, size_t uv_stride, uint32_t width, uint32_t height,
    uint32_t first_row, uint32_t end_row, const struct preview_x *map)
{
	if (width < 2 || height < 2 || (width & 1) || (height & 1) || width > 8192) return;
	uint32_t w = width / 2, h = height / 2;
	uint8_t rgb[3 * 4096];
	for (uint32_t row = first_row / 2; row < h && 2 * row < end_row; row++) {
		uint8_t *luma = y + (size_t)(2 * row) * y_stride;
		uint8_t *chroma = uv + (size_t)row * uv_stride;
		render_line(isp, f, raw, w, h, row, rgb, map);
		denoise_line(rgb, w, f);
		for (uint32_t x = 0; x < w; x++) {
			int r = rgb[3 * x], g = rgb[3 * x + 1], b = rgb[3 * x + 2];
			int value = (19595 * r + 38470 * g + 7471 * b + 32768) >> 16;
			int cb = (-11058 * r - 21710 * g + 32768 * b + (128 << 16) + 32767) >> 16;
			int cr = (32768 * r - 27439 * g - 5329 * b + (128 << 16) + 32767) >> 16;
			luma[2 * x] = luma[2 * x + 1] = (uint8_t)value;
			chroma[2 * x] = clamp_u8(cb);
			chroma[2 * x + 1] = clamp_u8(cr);
		}
		if (2 * row + 1 < height) memcpy(luma + y_stride, luma, width);
	}
}

void
isp_render_viewfinder(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw,
    uint8_t *y, size_t y_stride, uint8_t *uv, size_t uv_stride, uint32_t first_row, uint32_t end_row,
    const struct preview_x *map)
{
	isp_render_viewfinder_size(isp, f, raw, y, y_stride, uv, uv_stride, VIEWFINDER_WIDTH, VIEWFINDER_HEIGHT,
	    first_row, end_row, map);
}

/* High-quality preview/video line renderer with:
 * - High-ISO CCM saturation taper + soft black noise-floor toe (pipe_q10_init_for_frame)
 * - Linear RAW-domain 2x2 Bayer cell chroma averaging whenever gain >= 2x (cuts raw R/B
 *   shot-noise variance 4x BEFORE WB/CCM/12.92x gamma can turn spikes into rainbow blotches!)
 * - Edge-preserving RAW-domain luma smoothing at high ISO (>= 5x) while keeping daylight crisp. */
static void
render_line_hq(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, uint32_t width, uint32_t height,
    uint32_t row, uint8_t *rgb, const struct preview_x *map)
{
	uint32_t x0, y0, cw, ch, cells_w = f->width / 2, cells_h = f->height / 2;
	int r, b;
	struct pipe_q10 p;
	int black = f->black ? (int)f->black : 64;

	crop(isp, f, width, height, &x0, &y0, &cw, &ch);
	cell_places(f->bayer, &r, &b);
	int green0 = r == 0 || r == 3 ? 1 : 0, green1 = 3 - green0;
	pipe_q10_init_for_frame(isp, f, &p);
	if (isp->turned) {
		row = height - 1 - row;
	}
	if (cw < width && ch < height) {
		float fy = y0 + (row + 0.5f) * ch / height - 0.5f;
		uint32_t cy0 = fy < 0 ? 0 : (uint32_t)fy, cy1;
		cy0 = cy0 > cells_h - 1 ? cells_h - 1 : cy0;
		cy1 = cy0 + 1 > cells_h - 1 ? cells_h - 1 : cy0 + 1;
		float ty = fy < (float)cy0 ? 0 : fy - cy0;
		int32_t ty_q10 = (int32_t)(ty * 1024.0f + 0.5f), ity_q10 = 1024 - ty_q10;
		float v_at = cells_h > 1 ? (float)cy0 / (cells_h - 1) : 0;
		float gy = v_at * (LSC_H - 1);
		int ly = clamp_i((int)gy, 0, LSC_H - 2);
		int32_t sy_q10 = (int32_t)((gy - ly) * 1024.0f + 0.5f);
		const uint8_t *t0 = raw + (size_t)cy0 * 2 * f->stride, *t1 = raw + (size_t)cy1 * 2 * f->stride;
		int32_t gains[3] = { 1024, 1024, 1024 };
		struct zoom_cell left_col[2] = { { 0 } }, right_col[2] = { { 0 } };
		uint32_t left = UINT32_MAX, right = UINT32_MAX;

		for (uint32_t x = 0; x < width; x++) {
			uint32_t cx0, cx1;
			int32_t tx_q10;
			if (map != NULL) {
				cx0 = map[x].first;
				cx1 = map[x].second;
				tx_q10 = map[x].weight_q10;
			} else {
				float fx = x0 + (x + 0.5f) * cw / width - 0.5f;
				cx0 = fx < 0 ? 0 : (uint32_t)fx;
				cx0 = cx0 > cells_w - 1 ? cells_w - 1 : cx0;
				cx1 = cx0 + 1 > cells_w - 1 ? cells_w - 1 : cx0 + 1;
				tx_q10 = (int32_t)((fx < (float)cx0 ? 0 : fx - cx0) * 1024.0f + 0.5f);
			}
			if (cx0 != left) {
				if (cx0 == right) {
					left_col[0] = right_col[0];
					left_col[1] = right_col[1];
				} else {
					left_col[0] = zoom_cell_read(t0, f->stride, cx0, r, green0, green1, b, black);
					left_col[1] = zoom_cell_read(t1, f->stride, cx0, r, green0, green1, b, black);
				}
				if (cx1 == cx0) {
					right_col[0] = left_col[0];
					right_col[1] = left_col[1];
				} else {
					right_col[0] = zoom_cell_read(t0, f->stride, cx1, r, green0, green1, b, black);
					right_col[1] = zoom_cell_read(t1, f->stride, cx1, r, green0, green1, b, black);
				}
				left = cx0;
				right = cx1;
				if (isp->lsc.on) {
					if (map != NULL) {
						preview_shading_q10(map, width, x, ly, sy_q10, gains);
					} else {
						lsc_at_q10(isp, cells_w > 1 ? (float)cx0 / (cells_w - 1) : 0, ly, sy_q10, gains);
					}
				}
			}
			int32_t itx = 1024 - tx_q10;
			int32_t tr = (left_col[0].red * itx + right_col[0].red * tx_q10 + 512) >> 10;
			int32_t br = (left_col[1].red * itx + right_col[1].red * tx_q10 + 512) >> 10;
			int32_t tg = (left_col[0].green * itx + right_col[0].green * tx_q10 + 512) >> 10;
			int32_t bg = (left_col[1].green * itx + right_col[1].green * tx_q10 + 512) >> 10;
			int32_t tb = (left_col[0].blue * itx + right_col[0].blue * tx_q10 + 512) >> 10;
			int32_t bb = (left_col[1].blue * itx + right_col[1].blue * tx_q10 + 512) >> 10;
			int32_t cr = (tr * ity_q10 + br * ty_q10 + 512) >> 10;
			int32_t cg = (tg * ity_q10 + bg * ty_q10 + 512) >> 10;
			int32_t cb = (tb * ity_q10 + bb * ty_q10 + 512) >> 10;
			cr = (cr * gains[0] + 512) >> 10;
			cg = (cg * gains[1] + 512) >> 10;
			cb = (cb * gains[2] + 512) >> 10;
			pixel_q10(isp, &p, cr, cg, cb, rgb + 3 * (isp->turned ? width - 1 - x : x));
		}
		return;
	}

	uint32_t cy = y0 + (uint32_t)((uint64_t)row * ch / height);
	bool box2x2 = (cw >= width * 2 && ch >= height * 2 && cy + 1 < cells_h);
	const uint8_t *top = raw + (size_t)cy * 2 * f->stride;
	const uint8_t *top2 = box2x2 ? top + 2 * f->stride : top;
	uint64_t step = ((uint64_t)cw << 16) / width, at = (uint64_t)x0 << 16;
	float v_pos = cells_h > 1 ? (float)cy / (cells_h - 1) : 0;
	float gy = v_pos * (LSC_H - 1);
	int ly = clamp_i((int)gy, 0, LSC_H - 2);
	int32_t sy_q10 = (int32_t)((gy - ly) * 1024.0f + 0.5f);
	int32_t gains[3] = { 1024, 1024, 1024 };
	uint32_t last = UINT32_MAX, cached_right_cx = UINT32_MAX;
	int cached_r0[4] = { 0 }, cached_r1[4] = { 0 };
	int32_t cr = 0, cg = 0, cb = 0;

	for (uint32_t x = 0; x < width; x++, at += step) {
		uint32_t cx = map != NULL ? map[x].first : (uint32_t)(at >> 16);
		if (cx != last) {
			if (box2x2 && cx + 1 < cells_w) {
				int v0[4], v1[4], v2[4], v3[4];
				if (cx == cached_right_cx) {
					memcpy(v0, cached_r0, sizeof(v0));
					memcpy(v2, cached_r1, sizeof(v2));
				} else {
					cell_blk(top,  f->stride, cx, black, v0);
					cell_blk(top2, f->stride, cx, black, v2);
				}
				cell_blk(top,  f->stride, cx + 1, black, v1);
				cell_blk(top2, f->stride, cx + 1, black, v3);
				memcpy(cached_r0, v1, sizeof(v1));
				memcpy(cached_r1, v3, sizeof(v3));
				cached_right_cx = cx + 1;
				cr = (v0[r] + v1[r] + v2[r] + v3[r] + 2) >> 2;
				cb = (v0[b] + v1[b] + v2[b] + v3[b] + 2) >> 2;
				cg = (v0[green0] + v0[green1] + v1[green0] + v1[green1] +
				      v2[green0] + v2[green1] + v3[green0] + v3[green1] + 4) >> 3;
			} else {
				int v[4];
				cell_blk(top, f->stride, cx, black, v);
				cr = v[r];
				cg = (v[green0] + v[green1] + 1) >> 1;
				cb = v[b];
			}
			last = cx;
			if (isp->lsc.on) {
				if (map != NULL) {
					preview_shading_q10(map, width, x, ly, sy_q10, gains);
				} else {
					lsc_at_q10(isp, cells_w > 1 ? (float)cx / (cells_w - 1) : 0, ly, sy_q10, gains);
				}
			}
		}
		int32_t lr = (cr * gains[0] + 512) >> 10;
		int32_t lg = (cg * gains[1] + 512) >> 10;
		int32_t lb = (cb * gains[2] + 512) >> 10;
		pixel_q10(isp, &p, lr, lg, lb, rgb + 3 * (isp->turned ? width - 1 - x : x));
	}
}

/* Shadow chroma suppression: at elevated ISO, smoothly attenuates (Cb-128, Cr-128)
 * in near-black pixels (Y < knee) so dark sensor noise renders as clean charcoal
 * instead of colorful neon blotches. Lit pixels (Y >= knee) are untouched. */
static void
suppress_shadow_chroma(uint8_t *uv, const uint8_t *y_row, uint32_t pairs, uint32_t y_step, int knee, int floor_q8)
{
	if (knee <= 0) return;
	uint32_t slope_q16 = (uint32_t)(((256 - floor_q8) << 16) / knee);
	for (uint32_t x = 0; x < pairs; x++) {
		int yv = y_row[x * y_step];
		if (yv < knee) {
			int scale = floor_q8 + (int)((slope_q16 * (uint32_t)yv) >> 16);
			int cb = (int)uv[2 * x] - 128;
			int cr = (int)uv[2 * x + 1] - 128;
			uv[2 * x]     = (uint8_t)(128 + ((cb * scale + (cb >= 0 ? 128 : -128)) >> 8));
			uv[2 * x + 1] = (uint8_t)(128 + ((cr * scale + (cr >= 0 ? 128 : -128)) >> 8));
		}
	}
}

/* 1D 3-tap horizontal median chroma despeckle (removes isolated 1px rainbow spikes). */
static void
despeckle_uv_row_1d(uint8_t *uv, uint32_t width)
{
	uint32_t pairs = width / 2;
	if (pairs < 3) return;
	uint8_t tmp[8192];
	if (width > sizeof(tmp)) return;
	memcpy(tmp, uv, width);
	for (uint32_t x = 1; x + 1 < pairs; x++) {
		uv[2 * x]     = (uint8_t)med3_i(tmp[2 * (x - 1)],     tmp[2 * x],     tmp[2 * (x + 1)]);
		uv[2 * x + 1] = (uint8_t)med3_i(tmp[2 * (x - 1) + 1], tmp[2 * x + 1], tmp[2 * (x + 1) + 1]);
	}
}

/* High-speed 2D denoised anti-blotch viewfinder (~15-22 ms for 1654x1240 on MIX 2S):
 * - RAW-domain 2x2 Bayer chroma averaging + high-ISO CCM saturation taper + soft noise toe
 * - 3x3 2D bilateral + outlier-clamped luma denoise with smooth 2D bilinear upsampling
 * - 3x3 cross-median chroma spike killer (vaporizes isolated rainbow blotches!)
 * - 3x5 2D edge-preserving chroma denoise + shadow chroma suppression
 * - 100% tile-exact across parallel worker strips (independent per-strip halo rows). */
static void
vf_gen_half_row(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw,
    uint32_t w, uint32_t h, int row_i, uint8_t *rgb, uint8_t *y_out, uint8_t *uv_out, const struct preview_x *map)
{
	uint32_t r = row_i < 0 ? 0 : row_i >= (int)h ? h - 1 : (uint32_t)row_i;
	render_line_hq(isp, f, raw, w, h, r, rgb, map);
	for (uint32_t x = 0; x < w; x++) {
		int rr = rgb[3 * x], gg = rgb[3 * x + 1], bb = rgb[3 * x + 2];
		int val = (19595 * rr + 38470 * gg + 7471 * bb + 32768) >> 16;
		int cb = (-11058 * rr - 21710 * gg + 32768 * bb + (128 << 16) + 32767) >> 16;
		int cr = (32768 * rr - 27439 * gg - 5329 * bb + (128 << 16) + 32767) >> 16;
		y_out[x] = (uint8_t)val;
		uv_out[2 * x] = clamp_u8(cb);
		uv_out[2 * x + 1] = clamp_u8(cr);
	}
}

static void
vf_filter_y_row(const uint8_t *top, const uint8_t *mid, const uint8_t *bot, uint8_t *out, uint32_t w, int y_thresh,
    int sharp_q8, int coring)
{
	if (w < 3) {
		memcpy(out, mid, w);
		return;
	}
	out[0] = mid[0];
	out[w - 1] = mid[w - 1];
	for (uint32_t x = 1; x + 1 < w; x++) {
		int c = mid[x], l = mid[x - 1], r = mid[x + 1], t = top[x], b = bot[x];
		int m3 = med3_i(l, c, r);
		if (abs(c - m3) > y_thresh) c = m3;
		int sum = c * 4, wt = 4;
		if (abs(l - c) <= y_thresh) { sum += l; wt++; }
		if (abs(r - c) <= y_thresh) { sum += r; wt++; }
		if (abs(t - c) <= y_thresh) { sum += t; wt++; }
		if (abs(b - c) <= y_thresh) { sum += b; wt++; }
		int dn = (sum * (int)inv_q16[wt] + 32768) >> 16;
		if (sharp_q8 > 0) {
			/* Light viewfinder acutance so the preview looks like the picture,
			 * with a coring gate that scales with ISO to keep noise quiet. */
			int blur = (l + r + t + b + 2) >> 2;
			int detail = dn - blur;
			if (detail > coring) detail -= coring;
			else if (detail < -coring) detail += coring;
			else detail = 0;
			if (detail != 0) {
				int boost = (detail * sharp_q8) >> 8;
				if (boost > 28) boost = 28;
				if (boost < -28) boost = -28;
				dn += boost;
			}
		}
		out[x] = clamp_u8(dn);
	}
}

static void
vf_filter_uv_row(const uint8_t *top, const uint8_t *mid, const uint8_t *bot, uint8_t *out,
    const uint8_t *y_dn, uint32_t pairs, int uv_thresh, int shadow_knee, bool despike_5tap)
{
	uint32_t width = pairs * 2;
	if (pairs < 5) {
		memcpy(out, mid, width);
		return;
	}
	/* Single-pass 3x3 cross-median spike killer + 5-tap 2D edge-preserving chroma filter
	 * with zero integer divisions (Q16 reciprocal LUT) + shadow chroma suppression. */
	out[0] = mid[0]; out[1] = mid[1];
	out[width - 2] = mid[width - 2]; out[width - 1] = mid[width - 1];
	uint32_t slope_q16 = shadow_knee > 0 ? (uint32_t)(((256 - 44) << 16) / shadow_knee) : 0;
	for (uint32_t x = 1; x + 1 < pairs; x++) {
		int yv = y_dn[x];
		int scale = (shadow_knee > 0 && yv < shadow_knee) ? (44 + (int)((slope_q16 * (uint32_t)yv) >> 16)) : 256;
		for (int c = 0; c < 2; c++) {
			uint32_t i = 2 * x + (uint32_t)c;
			int ctr = mid[i];
			int l = mid[i - 2], r = mid[i + 2], u = top[i], d = bot[i];
			if (despike_5tap) {
				int navg = (l + r + u + d + 2) >> 2;
				if (abs(ctr - navg) > 10) ctr = med5_i(ctr, l, r, u, d);
			}
			int sum = ctr * 4, wt = 4;
			if (abs(l - ctr) <= uv_thresh) { sum += l * 2; wt += 2; }
			if (abs(r - ctr) <= uv_thresh) { sum += r * 2; wt += 2; }
			if (abs(u - ctr) <= uv_thresh) { sum += u * 2; wt += 2; }
			if (abs(d - ctr) <= uv_thresh) { sum += d * 2; wt += 2; }
			int val = (sum * (int)inv_q16[wt] + 32768) >> 16;
			if (scale < 256) {
				int dv = val - 128;
				val = 128 + ((dv * scale + (dv >= 0 ? 128 : -128)) >> 8);
			}
			out[i] = (uint8_t)val;
		}
	}
}

static void
vf_expand_y_row(const uint8_t *half, uint8_t *out, uint32_t width)
{
	/* Catmull-Rom midpoint; retain the source samples at even columns. */
	for (uint32_t x = 0; x + 1 < width; x++) {
		out[2 * x] = half[x];
		if (x >= 1 && x + 2 < width) {
			int v = (-(int)half[x - 1] + 9 * (int)half[x] + 9 * (int)half[x + 1] - (int)half[x + 2] + 8) >> 4;
			out[2 * x + 1] = clamp_u8(v);
		} else out[2 * x + 1] = (uint8_t)((half[x] + half[x + 1] + 1) >> 1);
	}
	out[2 * (width - 1)] = out[2 * (width - 1) + 1] = half[width - 1];
}

void
isp_render_viewfinder_hq(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw,
    uint8_t *y, size_t y_stride, uint8_t *uv, size_t uv_stride, uint32_t width, uint32_t height,
    uint32_t first_row, uint32_t end_row, const struct preview_x *map)
{
	if (width < 2 || height < 2 || (width & 1) || (height & 1) || width > 8192) return;
	uint32_t w = width / 2, h = height / 2;
	uint32_t r_start = first_row / 2;
	uint32_t r_stop = (end_row + 1) / 2;
	if (r_stop > h) r_stop = h;
	if (r_start >= r_stop) return;

	static __thread uint8_t *vf_rgb;
	static __thread uint8_t *vf_yraw[4], *vf_uvraw[4], *vf_ydn[2];
	static __thread uint32_t vf_have_w;
	if (w > vf_have_w) {
		free(vf_rgb);
		vf_rgb = malloc(3 * (size_t)w);
		for (int i = 0; i < 4; i++) {
			free(vf_yraw[i]);
			vf_yraw[i] = malloc(w);
			free(vf_uvraw[i]);
			vf_uvraw[i] = malloc(2 * (size_t)w);
		}
		for (int i = 0; i < 2; i++) {
			free(vf_ydn[i]);
			vf_ydn[i] = malloc(w);
		}
		bool complete = vf_rgb && vf_ydn[0] && vf_ydn[1];
		for (int i = 0; i < 4; i++) complete = complete && vf_yraw[i] && vf_uvraw[i];
		vf_have_w = complete ? w : 0;
	}
	if (!vf_have_w) {
		/* Keep showing frames on allocation failure; retry HQ on the next call. */
		isp_render_viewfinder_size(isp,f,raw,y,y_stride,uv,uv_stride,width,height,first_row,end_row,map);
		return;
	}

	float total_gain = (f->gain_unity ? (float)f->gain / (float)f->gain_unity : 1.0f) * isp->digital;
	int y_thresh    = total_gain >= 8.0f ? 30 : total_gain >= 4.0f ? 20 : total_gain >= 2.0f ? 12 : 6;
	int uv_thresh   = total_gain >= 8.0f ? 64 : total_gain >= 4.0f ? 48 : total_gain >= 2.0f ? 32 : 18;
	int shadow_knee = total_gain >= 8.0f ? 52 : total_gain >= 4.0f ? 38 : total_gain >= 2.5f ? 24 : 0;
	bool despike5   = total_gain >= 2.0f;
	int vf_sharp    = total_gain <= 2.0f ? 72 : total_gain <= 4.0f ? 44 : 22;
	int vf_core     = total_gain <= 2.0f ? 4 : total_gain <= 4.0f ? 6 : 8;

	/* A fourth RAW halo row supplies the next denoised row. Keep both
	 * denoised rows so vertical reconstruction needs no duplicate filtering. */
	vf_gen_half_row(isp, f, raw, w, h, (int)r_start - 1, vf_rgb, vf_yraw[(r_start + 4095) & 3u], vf_uvraw[(r_start + 4095) & 3u], map);
	vf_gen_half_row(isp, f, raw, w, h, (int)r_start,     vf_rgb, vf_yraw[(r_start + 4096) & 3u], vf_uvraw[(r_start + 4096) & 3u], map);
	vf_gen_half_row(isp, f, raw, w, h, (int)r_start + 1, vf_rgb, vf_yraw[(r_start + 4097) & 3u], vf_uvraw[(r_start + 4097) & 3u], map);
	vf_filter_y_row(vf_yraw[(r_start+4095)&3u],vf_yraw[r_start&3u],vf_yraw[(r_start+1)&3u],
	    vf_ydn[r_start&1u],w,y_thresh,vf_sharp,vf_core);

	for (uint32_t row = r_start; row < r_stop; row++) {
		uint32_t s_m1 = (row + 4095) & 3u;
		uint32_t s_0  = (row + 4096) & 3u;
		uint32_t s_p1 = (row + 4097) & 3u;
		uint32_t s_p2 = (row + 2) & 3u;
		vf_gen_half_row(isp, f, raw, w, h, (int)row + 2, vf_rgb, vf_yraw[s_p2], vf_uvraw[s_p2], map);
		vf_filter_y_row(vf_yraw[s_0],vf_yraw[s_p1],vf_yraw[s_p2],vf_ydn[(row+1)&1u],w,y_thresh,vf_sharp,vf_core);

		const uint8_t *yc = vf_ydn[row&1u];
		const uint8_t *yn = row+1<h ? vf_ydn[(row+1)&1u] : yc;
		uint8_t *luma0 = y + (size_t)(2 * row) * y_stride;
		uint8_t *chroma = uv + (size_t)row * uv_stride;

		vf_expand_y_row(yc,luma0,w);
		/* RGB scratch is no longer needed until the next RAW row. Reuse it
		 * for the vertical midpoint instead of allocating another line. */
		for(uint32_t x=0;x<w;x++)vf_rgb[x]=(uint8_t)((yc[x]+yn[x]+1)>>1);
		if (2 * row + 1 < height) vf_expand_y_row(vf_rgb,luma0+y_stride,w);

		vf_filter_uv_row(vf_uvraw[s_m1], vf_uvraw[s_0], vf_uvraw[s_p1],
		    chroma, yc, w, uv_thresh, shadow_knee, despike5);
	}
}

void
isp_render_nv12_planned(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, uint8_t *y, size_t y_stride,
    uint8_t *uv, size_t uv_stride, uint32_t width, uint32_t height, uint32_t first_row, uint32_t end_row, bool video_range,
    const struct preview_x *map)
{
	uint8_t line[2][3 * 8192];
	float total_gain = (f->gain_unity ? (float)f->gain / (float)f->gain_unity : 1.0f) * isp->digital;
	int uv_thresh = total_gain >= 8.0f ? 60 : total_gain >= 4.0f ? 44 : total_gain >= 2.0f ? 28 : 14;
	int shadow_knee = total_gain >= 8.0f ? 48 : total_gain >= 4.0f ? 34 : total_gain >= 2.5f ? 22 : 0;
	bool double_uv = total_gain >= 4.0f;

	if (width == 0 || width > 8192) {
		return;
	}
	for (uint32_t row = first_row & ~1u; row < end_row && row < height; row += 2) {
		bool second = row + 1 < height;

		render_line_hq(isp, f, raw, width, height, row, line[0], map);
		denoise_line(line[0], width, f);
		render_line_hq(isp, f, raw, width, height, second ? row + 1 : row, line[1], map);
		denoise_line(line[1], width, f);
		uint8_t *y_row0 = y + (size_t)row * y_stride;
		uint8_t *uv_row = uv + (size_t)(row / 2) * uv_stride;
		nv12_pair(line[0], line[1], width, y_row0,
		    second ? y + (size_t)(row + 1) * y_stride : NULL, uv_row, video_range);
		if (total_gain >= 2.0f) despeckle_uv_row_1d(uv_row, width);
		denoise_uv_row(uv_row, width, uv_thresh);
		if (double_uv) denoise_uv_row(uv_row, width, uv_thresh);
		if (shadow_knee > 0) suppress_shadow_chroma(uv_row, y_row0, width / 2, 2, shadow_knee, 48);
	}
}

void
isp_render_bgra_planned(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, uint8_t *out, size_t stride,
    uint32_t width, uint32_t height, uint32_t first_row, uint32_t end_row, const struct preview_x *map)
{
	uint8_t line[3 * 8192];

	if (width == 0 || width > 8192) {
		return;
	}
	for (uint32_t row = first_row; row < end_row && row < height; row++) {
		uint8_t *o = out + (size_t)row * stride;

		render_line(isp, f, raw, width, height, row, line, map);
		for (uint32_t x = 0; x < width; x++) {
			o[4 * x]     = line[3 * x + 2];
			o[4 * x + 1] = line[3 * x + 1];
			o[4 * x + 2] = line[3 * x];
			o[4 * x + 3] = 255;
		}
	}
}

void
isp_render_nv12(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, uint8_t *y, size_t y_stride,
    uint8_t *uv, size_t uv_stride, uint32_t width, uint32_t height, uint32_t first_row, uint32_t end_row, bool video_range)
{
	struct preview_x *map = isp_preview_prepare(isp, f, width, height);
	isp_render_nv12_planned(isp, f, raw, y, y_stride, uv, uv_stride, width, height, first_row, end_row, video_range, map);
	free(map);
}

void
isp_render_bgra(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, uint8_t *out, size_t stride,
    uint32_t width, uint32_t height, uint32_t first_row, uint32_t end_row)
{
	struct preview_x *map = isp_preview_prepare(isp, f, width, height);
	isp_render_bgra_planned(isp, f, raw, out, stride, width, height, first_row, end_row, map);
	free(map);
}

/* ---- Stills: 5x5 Malvar-He-Cutler demosaic + Q10 LSC/CCM + 2D Y/UV denoise + adaptive sharpening ---- */

static void
cfa(uint32_t bayer, int colour[4])
{
	int r, b;

	cell_places(bayer, &r, &b);
	for (int i = 0; i < 4; i++) {
		colour[i] = i == r ? 0 : i == b ? 2 : 1;
	}
}

/* Unpack one RAW10 line into int16_t values above black (clamped >= 0). */
static void
unpack_line16(const struct hakios_camera_frame *f, const uint8_t *raw, int y, int16_t *out)
{
	y = y < 0 ? 0 : y >= (int)f->height ? (int)f->height - 1 : y;
	const uint8_t *line = raw + (size_t)y * f->stride;
	int black = f->black ? (int)f->black : 64;
	uint32_t w = f->width, x = 0;

	for (; x + 3 < w; x += 4) {
		const uint8_t *g = line + (x >> 2) * 5;
		uint8_t lsbs = g[4];
		int v0 = ((int)g[0] << 2 | (lsbs & 3)) - black;
		int v1 = ((int)g[1] << 2 | ((lsbs >> 2) & 3)) - black;
		int v2 = ((int)g[2] << 2 | ((lsbs >> 4) & 3)) - black;
		int v3 = ((int)g[3] << 2 | ((lsbs >> 6) & 3)) - black;
		out[x + 0] = (int16_t)(v0 > 0 ? v0 : 0);
		out[x + 1] = (int16_t)(v1 > 0 ? v1 : 0);
		out[x + 2] = (int16_t)(v2 > 0 ? v2 : 0);
		out[x + 3] = (int16_t)(v3 > 0 ? v3 : 0);
	}
	for (; x < w; x++) {
		const uint8_t *g = line + (x >> 2) * 5;
		unsigned i = x & 3;
		int v = ((int)g[i] << 2 | ((g[4] >> (i * 2)) & 3)) - black;
		out[x] = (int16_t)(v > 0 ? v : 0);
	}
}

/* High-quality 5x5 Malvar-He-Cutler gradient-corrected demosaic for one full-width row.
 * Stays active at ALL ISOs (matching Polaris-v4) so indoor/low-light stills never drop to
 * blurry 3x3 bilinear; at high ISO (>= 6x) a same-color Bayer impulse clamp suppresses
 * isolated hot/noisy spikes before gradient reconstruction while keeping real edges sharp.
 * l[0..4] hold rows y-2, y-1, y, y+1, y+2. Uses pure Q10 integer LSC & CCM. */
static void
malvar_line(const struct isp *isp, const struct hakios_camera_frame *f, const int16_t *const l[5], uint32_t y,
    const int colour[4], const struct pipe_q10 *p, bool high_iso, uint8_t *rgb)
{
	int w = (int)f->width;
	int32_t rowg_q10[3][LSC_W];
	/* Fixed-point Q16 horizontal LSC step across [0..LSC_W-1]. */
	uint32_t gx_step = w > 1 ? (uint32_t)(((uint64_t)(LSC_W - 1) << 16) / (uint32_t)(w - 1)) : 0;

	if (isp->lsc.on) {
		float v_pos = f->height > 1 ? (float)y / (f->height - 1) : 0;
		float gy = v_pos * (LSC_H - 1);
		int ly = clamp_i((int)gy, 0, LSC_H - 2);
		float sy = gy - ly;
		for (int c = 0; c < 3; c++) {
			for (int gx = 0; gx < LSC_W; gx++) {
				float g = isp->lsc.gain[c][ly][gx] * (1.0f - sy) + isp->lsc.gain[c][ly + 1][gx] * sy;
				rowg_q10[c][gx] = clamp_i((int32_t)(g * 1024.0f + 0.5f), 256, 8192);
			}
		}
	}

	const int16_t *r0 = l[0], *r1 = l[1], *r2 = l[2], *r3 = l[3], *r4 = l[4];
	int row_parity = (int)(y & 1) * 2;
	uint32_t gx_acc = 0;

	for (int x = 0; x < w; x++, gx_acc += gx_step) {
		int site = row_parity + (x & 1);
		int own = colour[site];
		int32_t ch[3];

		if (x >= 2 && x + 2 < w && y >= 2 && y + 2 < f->height) {
			int32_t c = r2[x];
			if (high_iso) {
				/* Same-color Bayer impulse clamp: kills isolated hot/noisy spikes
				 * while keeping 5x5 Malvar-He-Cutler sharp on real edges. */
				int32_t a0 = r2[x - 2], a1 = r2[x + 2], a2 = r0[x], a3 = r4[x];
				int32_t hi = a0 > a1 ? a0 : a1;
				if (a2 > hi) hi = a2;
				if (a3 > hi) hi = a3;
				int32_t lo = a0 < a1 ? a0 : a1;
				if (a2 < lo) lo = a2;
				if (a3 < lo) lo = a3;
				if (c > hi + 12) c = hi + 6;
				else if (c < lo - 12) c = lo - 6;
			}
			if (own == 1) {
				/* Green pixel: horizontal neighbor is colour[site^1], vertical is colour[site^2]. */
				int hc = colour[site ^ 1], vc = colour[site ^ 2];
				int32_t cross4 = (int32_t)r1[x - 1] + r1[x + 1] + r3[x - 1] + r3[x + 1];
				int32_t h_val = (5 * c + 4 * ((int32_t)r2[x - 1] + r2[x + 1]) -
				                 (cross4 + r2[x - 2] + r2[x + 2]) +
				                 ((int32_t)r0[x] + r4[x]) / 2 + 4) >> 3;
				int32_t v_val = (5 * c + 4 * ((int32_t)r1[x] + r3[x]) -
				                 (cross4 + r0[x] + r4[x]) +
				                 ((int32_t)r2[x - 2] + r2[x + 2]) / 2 + 4) >> 3;
				ch[1]  = c;
				ch[hc] = h_val < 0 ? 0 : h_val > 1023 ? 1023 : h_val;
				ch[vc] = v_val < 0 ? 0 : v_val > 1023 ? 1023 : v_val;
			} else {
				/* Red (own=0) or Blue (own=2) pixel. */
				int other = 2 - own;
				int32_t g_val = (4 * c + 2 * ((int32_t)r1[x] + r3[x] + r2[x - 1] + r2[x + 1]) -
				                 ((int32_t)r0[x] + r4[x] + r2[x - 2] + r2[x + 2]) + 4) >> 3;
				int32_t o_val = (6 * c + 2 * ((int32_t)r1[x - 1] + r1[x + 1] + r3[x - 1] + r3[x + 1]) -
				                 (3 * ((int32_t)r0[x] + r4[x] + r2[x - 2] + r2[x + 2])) / 2 + 4) >> 3;
				ch[own]   = c;
				ch[1]     = g_val < 0 ? 0 : g_val > 1023 ? 1023 : g_val;
				ch[other] = o_val < 0 ? 0 : o_val > 1023 ? 1023 : o_val;
			}
		} else {
			/* Border pixels (outer 2-pixel frame). */
			int xm = x > 0 ? x - 1 : 0, xp = x + 1 < w ? x + 1 : w - 1;
			ch[own] = r2[x];
			if (own == 1) {
				ch[colour[site ^ 1]] = ((int32_t)r2[xm] + r2[xp] + 1) >> 1;
				ch[colour[site ^ 2]] = ((int32_t)r1[x]  + r3[x]  + 1) >> 1;
			} else {
				ch[1] = ((int32_t)r1[x] + r3[x] + r2[xm] + r2[xp] + 2) >> 2;
				ch[2 - own] = ((int32_t)r1[xm] + r1[xp] + r3[xm] + r3[xp] + 2) >> 2;
			}
		}

		if (isp->lsc.on) {
			int ix = (int)(gx_acc >> 16);
			if (ix > LSC_W - 2) ix = LSC_W - 2;
			int32_t fx = (int32_t)((gx_acc >> 6) & 1023u);
			int32_t ifx = 1024 - fx;
			for (int c = 0; c < 3; c++) {
				int32_t g = (rowg_q10[c][ix] * ifx + rowg_q10[c][ix + 1] * fx + 512) >> 10;
				ch[c] = (ch[c] * g + 512) >> 10;
			}
		}
		pixel_q10(isp, p, ch[0], ch[1], ch[2], rgb + 3 * x);
	}
}

void
isp_render_full_nv12(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, uint8_t *y, size_t y_stride,
    uint8_t *uv, size_t uv_stride, uint32_t first_row, uint32_t end_row, bool video_range)
{
	uint32_t width = f->width;
	int colour[4];
	struct pipe_q10 p;
	static __thread int16_t *lines[6];
	static __thread uint8_t *rgb[2];
	static __thread uint32_t have;

	if (width > have) {
		for (int i = 0; i < 6; i++) {
			free(lines[i]);
			lines[i] = malloc(sizeof(int16_t) * width);
		}
		for (int i = 0; i < 2; i++) {
			free(rgb[i]);
			rgb[i] = malloc(3 * (size_t)width);
		}
		have = width;
	}
	cfa(f->bayer, colour);
	pipe_q10_init(isp, &p);
	for (uint32_t row = first_row & ~1u; row < end_row && row < f->height; row += 2) {
		for (int i = 0; i < 6; i++) {
			unpack_line16(f, raw, (int)row - 2 + i, lines[i]);
		}
		const int16_t *const above[5] = { lines[0], lines[1], lines[2], lines[3], lines[4] };
		const int16_t *const below[5] = { lines[1], lines[2], lines[3], lines[4], lines[5] };
		bool second = row + 1 < f->height;

		malvar_line(isp, f, above, row, colour, &p, false, rgb[0]);
		malvar_line(isp, f, below, second ? row + 1 : row, colour, &p, false, rgb[1]);
		nv12_pair(rgb[0], rgb[1], width, y + (size_t)row * y_stride,
		    second ? y + (size_t)(row + 1) * y_stride : NULL,
		    uv + (size_t)(row / 2) * uv_stride, video_range);
	}
}

/* 3x3 9-tap partial-blend bilateral luma denoise + 3x3 Gaussian USM with highlight halo
 * guard (Polaris-v4 architecture) on one Y row:
 * - Full 9-tap (4/2/1 weighted) bilateral preserves diagonal edges cleanly.
 * - Partial blend (y_blend_q8 / 256) keeps 47%-75% of the original unblurred micro-detail
 *   instead of replacing pixels 100% with the filtered average.
 * - Isotropic 3x3 Gaussian [1 2 1; 2 4 2; 1 2 1]/16 USM with highlight-halo cap (Y >= 177)
 *   delivers crisp micro-contrast at every ISO without white ringing halos. */
static void
still_filter_y_row(const uint8_t *top, const uint8_t *mid, const uint8_t *bot, uint8_t *out,
    uint32_t width, int y_thresh, int y_blend_q8, int sharp_q8, int coring)
{
	if (width < 3) {
		memcpy(out, mid, width);
		return;
	}
	out[0] = mid[0];
	out[width - 1] = mid[width - 1];
	for (uint32_t x = 1; x + 1 < width; x++) {
		int c  = mid[x];
		int l  = mid[x - 1], r  = mid[x + 1];
		int t  = top[x],     b  = bot[x];
		int tl = top[x - 1], tr = top[x + 1];
		int bl = bot[x - 1], br = bot[x + 1];

		/* Full 3x3 9-tap edge-preserving bilateral filter (weights: center=4, card=2, diag=1; max wt=16). */
		int sum = c * 4, wt = 4;
		if (abs(l  - c) <= y_thresh) { sum += l  * 2; wt += 2; }
		if (abs(r  - c) <= y_thresh) { sum += r  * 2; wt += 2; }
		if (abs(t  - c) <= y_thresh) { sum += t  * 2; wt += 2; }
		if (abs(b  - c) <= y_thresh) { sum += b  * 2; wt += 2; }
		if (abs(tl - c) <= y_thresh) { sum += tl;     wt += 1; }
		if (abs(tr - c) <= y_thresh) { sum += tr;     wt += 1; }
		if (abs(bl - c) <= y_thresh) { sum += bl;     wt += 1; }
		if (abs(br - c) <= y_thresh) { sum += br;     wt += 1; }
		int avg = (sum * (int)inv_q16[wt] + 32768) >> 16;
		int diff = avg - c;
		int dn = c + ((diff * y_blend_q8 + (diff >= 0 ? 128 : -128)) >> 8);

		if (sharp_q8 > 0) {
			/* Isotropic 3x3 Gaussian USM with coring + highlight halo protection. */
			int blur = (c * 4 + (l + r + t + b) * 2 + (tl + tr + bl + br) + 8) >> 4;
			int detail = dn - blur;
			if (detail > coring) detail -= coring;
			else if (detail < -coring) detail += coring;
			else detail = 0;
			if (detail != 0) {
				int boost = (detail * sharp_q8 + (detail >= 0 ? 128 : -128)) >> 8;
				if (boost > 28) boost = 28;
				if (boost < -28) boost = -28;
				if (dn >= 177 && boost > 0) {
					int cap = (255 - dn) >> 2;
					if (boost > cap) boost = cap;
				}
				dn += boost;
			}
		}
		out[x] = clamp_u8(dn);
	}
}

/* Strong 5x5 edge-preserving chroma denoise with 3x3 cross-median spike killer & shadow
 * chroma suppression on interleaved CbCr rows (width bytes).
 * Reads 5 consecutive chroma rows r[0..4] (centered at r[2]), writes denoised row to out. */
static void
still_filter_uv_row(const uint8_t *const rows[5], uint8_t *out, const uint8_t *y_row,
    uint32_t width, int thresh, int shadow_knee, bool despike)
{
	uint32_t pairs = width / 2;
	if (pairs < 5) {
		memcpy(out, rows[2], width);
		return;
	}
	static __thread uint8_t *smed;
	static __thread uint32_t smed_cap;
	if (width > smed_cap) {
		free(smed);
		smed = malloc(width);
		smed_cap = width;
	}
	const uint8_t *center_row = rows[2];
	if (despike && smed) {
		memcpy(smed, rows[2], 4);
		memcpy(smed + width - 4, rows[2] + width - 4, 4);
		for (uint32_t x = 1; x + 1 < pairs; x++) {
			for (int c = 0; c < 2; c++) {
				int m1 = med5_i(
				    rows[2][2 * x + c],
				    rows[2][2 * (x - 1) + c], rows[2][2 * (x + 1) + c],
				    rows[1][2 * x + c],       rows[3][2 * x + c]);
				if (thresh >= 48 && x >= 2 && x + 2 < pairs) {
					/* Wide radius-2 cross median also eliminates 2x2 upscaled chroma blotches */
					m1 = med5_i(m1,
					    rows[2][2 * (x - 2) + c], rows[2][2 * (x + 2) + c],
					    rows[0][2 * x + c],       rows[4][2 * x + c]);
				}
				smed[2 * x + c] = (uint8_t)m1;
			}
		}
		center_row = smed;
	}
	memcpy(out, center_row, 4);
	memcpy(out + width - 4, center_row + width - 4, 4);
	/* Separable-like sparse 5x5 diamond/box (13 taps: center + 4 near + 4 diag + 4 far) */
	for (uint32_t x = 2; x + 2 < pairs; x++) {
		for (int c = 0; c < 2; c++) {
			int ctr = center_row[2 * x + c];
			int sum = ctr * 4, wt = 4;
			const int near[4] = {
				center_row[2 * (x - 1) + c], center_row[2 * (x + 1) + c],
				rows[1][2 * x + c],          rows[3][2 * x + c],
			};
			for (int k = 0; k < 4; k++) {
				if (abs(near[k] - ctr) <= thresh) { sum += near[k] * 2; wt += 2; }
			}
			const int far[8] = {
				rows[1][2 * (x - 1) + c], rows[1][2 * (x + 1) + c],
				rows[3][2 * (x - 1) + c], rows[3][2 * (x + 1) + c],
				center_row[2 * (x - 2) + c], center_row[2 * (x + 2) + c],
				rows[0][2 * x + c],       rows[4][2 * x + c],
			};
			for (int k = 0; k < 8; k++) {
				if (abs(far[k] - ctr) <= thresh) { sum += far[k]; wt += 1; }
			}
			out[2 * x + c] = (uint8_t)((sum * (int)inv_q16[wt] + 32768) >> 16);
		}
	}
	if (shadow_knee > 0 && y_row != NULL) {
		suppress_shadow_chroma(out, y_row, pairs, 2, shadow_knee, 44);
	}
}

static void
demosaic_row_malvar(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, uint32_t row,
    const int colour[4], const struct pipe_q10 *p, bool high_iso, int16_t *const l[5], uint8_t *rgb)
{
	for (int i = 0; i < 5; i++) {
		unpack_line16(f, raw, (int)row - 2 + i, l[i]);
	}
	malvar_line(isp, f, (const int16_t *const *)l, row, colour, p, high_iso, rgb);
}

/* Produce one raw (unfiltered) NV12 row-pair (2 luma rows + 1 chroma row) for a native-size still. */
static void
native_still_pair(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, uint32_t pair_idx,
    const int colour[4], const struct pipe_q10 *p, bool high_iso, int16_t *window[5], int *prev_at,
    uint8_t *rgb0, uint8_t *rgb1, uint8_t *y0, uint8_t *y1, uint8_t *uv, bool video_range)
{
	uint32_t width = f->width, height = f->height;
	uint32_t r0 = pair_idx * 2;
	if (r0 >= height) r0 = height - 1;
	uint32_t r1 = r0 + 1 < height ? r0 + 1 : r0;

	for (int k = 0; k < 2; k++) {
		uint32_t rr = k ? r1 : r0;
		uint32_t at = isp->turned ? height - 1 - rr : rr;
		uint8_t *rgb = k ? rgb1 : rgb0;
		if (*prev_at >= 0 && (int)at == *prev_at + 1) {
			int16_t *reuse = window[0];
			window[0] = window[1]; window[1] = window[2];
			window[2] = window[3]; window[3] = window[4];
			window[4] = reuse;
			unpack_line16(f, raw, (int)at + 2, reuse);
		} else if (*prev_at >= 0 && (int)at == *prev_at - 1) {
			int16_t *reuse = window[4];
			window[4] = window[3]; window[3] = window[2];
			window[2] = window[1]; window[1] = window[0];
			window[0] = reuse;
			unpack_line16(f, raw, (int)at - 2, reuse);
		} else {
			for (int i = 0; i < 5; i++)
				unpack_line16(f, raw, (int)at + i - 2, window[i]);
		}
		*prev_at = (int)at;
		malvar_line(isp, f, (const int16_t *const *)window, at, colour, p, high_iso, rgb);
		if (isp->turned) {
			for (uint32_t x = 0; x < width / 2; x++) {
				uint8_t *left = rgb + 3 * x, *right = rgb + 3 * (width - 1 - x);
				uint8_t t0 = left[0], t1 = left[1], t2 = left[2];
				left[0] = right[0]; left[1] = right[1]; left[2] = right[2];
				right[0] = t0; right[1] = t1; right[2] = t2;
			}
		}
	}
	nv12_pair(rgb0, rgb1, width, y0, y1, uv, video_range);
}

/* Exact Q10 Catmull-Rom cubic weights (a = -0.5, sum == 1024 identically). */
static inline void
catmull_weights_q10(float t, int32_t w[4])
{
	float t2 = t * t, t3 = t2 * t;
	int32_t q0 = (int32_t)lrintf((-0.5f * t + t2 - 0.5f * t3) * 1024.0f);
	int32_t q1 = (int32_t)lrintf((1.0f - 2.5f * t2 + 1.5f * t3) * 1024.0f);
	int32_t q2 = (int32_t)lrintf((0.5f * t + 2.0f * t2 - 1.5f * t3) * 1024.0f);
	w[0] = q0;
	w[1] = q1;
	w[2] = q2;
	w[3] = 1024 - q0 - q1 - q2;
}

/* Produce one raw (unfiltered) NV12 row-pair for a scaled or digitally zoomed still
 * using separable 4-tap Catmull-Rom bicubic interpolation (replaces blurry bilinear 2x
 * upscaling on 2016x1512 -> 4032x3024 while remaining 100% strip-parallel bit-exact). */
static void
scaled_still_pair(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, uint32_t pair_idx,
    uint32_t width, uint32_t height, uint32_t x0, uint32_t y0, float sx_step, float sy_step,
    const int colour[4], const struct pipe_q10 *p, bool high_iso, int16_t *lines[5],
    uint8_t *rows[4], int32_t cached[4], int16_t *vbuf, uint8_t *out[2],
    uint8_t *y_out0, uint8_t *y_out1, uint8_t *uv_out, bool video_range)
{
	int fw = (int)f->width, fh = (int)f->height;
	uint32_t row = pair_idx * 2;
	if (row >= height) row = height - 1;

	/* Horizontal source span actually needed by this row (saves vertical work when zoomed). */
	int fx_lo = (int)floorf(2.0f * x0 + 0.5f * sx_step - 0.5f) - 1;
	int fx_hi = (int)floorf(2.0f * x0 + (width - 0.5f) * sx_step - 0.5f) + 2;
	if (fx_lo < 0) fx_lo = 0;
	if (fx_hi > fw - 1) fx_hi = fw - 1;

	for (int k = 0; k < 2; k++) {
		uint32_t r = row + (uint32_t)k < height ? row + (uint32_t)k : row;
		uint32_t at = isp->turned ? height - 1 - r : r;
		float sy = 2.0f * y0 + (at + 0.5f) * sy_step - 0.5f;
		int sy0 = sy < 0.0f ? 0 : (int)sy;
		if (sy0 > fh - 1) sy0 = fh - 1;
		float ty = sy < (float)sy0 ? 0.0f : sy - (float)sy0;
		if (ty > 1.0f) ty = 1.0f;

		uint32_t want[4] = {
			(uint32_t)(sy0 > 0 ? sy0 - 1 : 0),
			(uint32_t)sy0,
			(uint32_t)(sy0 + 1 < fh ? sy0 + 1 : fh - 1),
			(uint32_t)(sy0 + 2 < fh ? sy0 + 2 : fh - 1),
		};
		const uint8_t *rp[4];
		for (int n = 0; n < 4; n++) {
			uint32_t sl = want[n] & 3u;
			if (cached[sl] != (int32_t)want[n]) {
				demosaic_row_malvar(isp, f, raw, want[n], colour, p, high_iso, lines, rows[sl]);
				cached[sl] = (int32_t)want[n];
			}
			rp[n] = rows[sl];
		}

		/* Pass 1: vertical 4-tap Catmull-Rom into Q2 signed int16 vbuf (10-bit precision). */
		int32_t wy[4];
		catmull_weights_q10(ty, wy);
		const uint8_t *r0 = rp[0], *r1 = rp[1], *r2 = rp[2], *r3 = rp[3];
		int32_t wy0 = wy[0], wy1 = wy[1], wy2 = wy[2], wy3 = wy[3];
		for (int fx = fx_lo; fx <= fx_hi; fx++) {
			int off = 3 * fx;
			vbuf[off + 0] = (int16_t)((wy0 * r0[off + 0] + wy1 * r1[off + 0] + wy2 * r2[off + 0] + wy3 * r3[off + 0] + 128) >> 8);
			vbuf[off + 1] = (int16_t)((wy0 * r0[off + 1] + wy1 * r1[off + 1] + wy2 * r2[off + 1] + wy3 * r3[off + 1] + 128) >> 8);
			vbuf[off + 2] = (int16_t)((wy0 * r0[off + 2] + wy1 * r1[off + 2] + wy2 * r2[off + 2] + wy3 * r3[off + 2] + 128) >> 8);
		}

		/* Pass 2: horizontal 4-tap Catmull-Rom -> 8-bit RGB. */
		uint8_t *o = out[k];
		for (uint32_t x = 0; x < width; x++) {
			float sx = 2.0f * x0 + (x + 0.5f) * sx_step - 0.5f;
			int sx0 = sx < 0.0f ? 0 : (int)sx;
			if (sx0 > fw - 1) sx0 = fw - 1;
			float tx = sx < (float)sx0 ? 0.0f : sx - (float)sx0;
			if (tx > 1.0f) tx = 1.0f;

			int32_t wx[4];
			catmull_weights_q10(tx, wx);
			int i0 = 3 * (sx0 > 0 ? sx0 - 1 : 0);
			int i1 = 3 * sx0;
			int i2 = 3 * (sx0 + 1 < fw ? sx0 + 1 : fw - 1);
			int i3 = 3 * (sx0 + 2 < fw ? sx0 + 2 : fw - 1);
			uint8_t *px = o + 3 * (isp->turned ? width - 1 - x : x);
			int32_t wx0 = wx[0], wx1 = wx[1], wx2 = wx[2], wx3 = wx[3];
			for (int c = 0; c < 3; c++) {
				int32_t v = (wx0 * vbuf[i0 + c] + wx1 * vbuf[i1 + c] +
				             wx2 * vbuf[i2 + c] + wx3 * vbuf[i3 + c] + 2048) >> 12;
				px[c] = clamp_u8(v);
			}
		}
	}
	nv12_pair(out[0], out[1], width, y_out0, y_out1, uv_out, video_range);
}

void
isp_render_still_nv12(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, uint8_t *y, size_t y_stride,
    uint8_t *uv, size_t uv_stride, uint32_t width, uint32_t height, uint32_t first_row, uint32_t end_row, bool video_range)
{
	uint32_t x0, y0, cw, ch, fw = f->width;
	int colour[4];
	struct pipe_q10 p;
	static __thread int16_t *lines[5], *vbuf;
	static __thread uint8_t *rows[4], *out[2];
	static __thread uint8_t *yring[10], *uvring[5];
	static __thread uint32_t have_fw, have_width;

	if (fw > have_fw) {
		for (int i = 0; i < 5; i++) {
			free(lines[i]);
			lines[i] = malloc(sizeof(int16_t) * fw);
		}
		for (int i = 0; i < 4; i++) {
			free(rows[i]);
			rows[i] = malloc(3 * (size_t)fw);
		}
		free(vbuf);
		vbuf = malloc(3 * (size_t)fw * sizeof(int16_t));
		have_fw = fw;
	}
	if (width > have_width) {
		for (int i = 0; i < 2; i++) {
			free(out[i]);
			out[i] = malloc(3 * (size_t)width);
		}
		for (int i = 0; i < 10; i++) {
			free(yring[i]);
			yring[i] = malloc(width);
		}
		for (int i = 0; i < 5; i++) {
			free(uvring[i]);
			uvring[i] = malloc(width + 2);
		}
		have_width = width;
	}
	if (!lines[4] || !rows[3] || !vbuf || !out[1] || !yring[9] || !uvring[4]) return;

	crop(isp, f, width, height, &x0, &y0, &cw, &ch);
	cfa(f->bayer, colour);
	pipe_q10_init_for_frame(isp, f, &p);

	/* Gain-adaptive denoise, despeckle, shadow chroma suppression & sharpening (v2.4):
	 * - Partial-blend 9-tap bilateral keeps 47%-75% original micro-detail intact.
	 * - Strong 3x3 Gaussian USM (with highlight halo guard) stays active across all ISOs.
	 * - 5-pair rolling NV12 window (10 luma rows, 5 chroma rows) => zero tile seams! */
	float total_gain = (f->gain_unity ? (float)f->gain / f->gain_unity : 1.0f) * isp->digital;
	bool high_iso    = total_gain >= 6.0f;
	bool despike     = total_gain >= 2.0f;
	int y_thresh     = total_gain >= 8.0f ? 24 : total_gain >= 4.0f ? 18 : total_gain >= 2.0f ? 14 : 10;
	int y_blend_q8   = total_gain >= 8.0f ? 136 : total_gain >= 4.0f ? 116 : total_gain >= 2.0f ? 80 : 64;
	int uv_thresh    = total_gain >= 8.0f ? 64 : total_gain >= 4.0f ? 48 : total_gain >= 2.0f ? 32 : 18;
	int shadow_knee  = total_gain >= 8.0f ? 52 : total_gain >= 4.0f ? 38 : total_gain >= 2.5f ? 24 : 0;
	int sharp_q8     = total_gain <= 2.0f ? 160 : total_gain <= 4.0f ? 148 : total_gain <= 8.0f ? 124 : 108;
	int sharp_core   = total_gain <= 4.0f ? 3 : 5;

	uint32_t start = first_row & ~1u, stop = end_row < height ? end_row : height;
	if (start >= stop) return;
	uint32_t total_pairs = (height + 1) / 2;
	uint32_t p_start = start / 2, p_stop = (stop + 1) / 2;

	bool native = (width == fw && height == f->height && isp->zoom == 1);
	int16_t *window[5] = { lines[0], lines[1], lines[2], lines[3], lines[4] };
	int prev_at = -1;
	int32_t cached[4] = { -1, -1, -1, -1 };
	float sx_step = 2.0f * cw / width, sy_step = 2.0f * ch / height;

	int32_t generated_pair = (int32_t)p_start - 3;
	for (uint32_t pi = p_start; pi < p_stop; pi++) {
		int32_t need_pair = (int32_t)(pi + 2 < total_pairs ? pi + 2 : total_pairs - 1);
		while (generated_pair < need_pair) {
			generated_pair++;
			uint32_t gp = generated_pair < 0 ? 0 : (uint32_t)generated_pair;
			uint32_t uv_slot = (uint32_t)(generated_pair + 4096) % 5;
			uint32_t y_slot0 = ((uint32_t)(generated_pair + 4096) * 2) % 10;
			uint32_t y_slot1 = (y_slot0 + 1) % 10;
			if (native) {
				native_still_pair(isp, f, raw, gp, colour, &p, high_iso, window, &prev_at,
				    rows[0], rows[1], yring[y_slot0], yring[y_slot1], uvring[uv_slot], video_range);
			} else {
				scaled_still_pair(isp, f, raw, gp, width, height, x0, y0, sx_step, sy_step,
				    colour, &p, high_iso, lines, rows, cached, vbuf, out,
				    yring[y_slot0], yring[y_slot1], uvring[uv_slot], video_range);
			}
		}
		/* Filter 2 luma rows of pair pi using rolling yring (10 rows = 5 pairs, zero collisions!) */
		uint32_t y_base = (pi + 4096) * 2;
		uint32_t r0 = pi * 2;
		uint32_t idx_m1 = (pi > 0 ? y_base - 1 : y_base) % 10;
		uint32_t idx_0  = y_base % 10;
		uint32_t idx_1  = (r0 + 1 < height ? y_base + 1 : y_base) % 10;
		uint32_t idx_2  = (r0 + 2 < height ? y_base + 2 : idx_1) % 10;
		uint8_t *y_dst0 = y + (size_t)r0 * y_stride;
		still_filter_y_row(yring[idx_m1], yring[idx_0], yring[idx_1],
		    y_dst0, width, y_thresh, y_blend_q8, sharp_q8, sharp_core);
		if (r0 + 1 < height) {
			still_filter_y_row(yring[idx_0], yring[idx_1], yring[idx_2],
			    y + (size_t)(r0 + 1) * y_stride, width, y_thresh, y_blend_q8, sharp_q8, sharp_core);
		}
		/* Filter 1 chroma row of pair pi using 5 consecutive UV rows + 3x3 cross median + shadow chroma suppression */
		const uint8_t *uv5[5];
		for (int d = -2; d <= 2; d++) {
			int32_t tp = (int32_t)pi + d;
			if (tp < 0) tp = 0;
			if (tp >= (int32_t)total_pairs) tp = (int32_t)total_pairs - 1;
			uv5[d + 2] = uvring[(uint32_t)(tp + 4096) % 5];
		}
		still_filter_uv_row(uv5, uv + (size_t)pi * uv_stride, y_dst0, width, uv_thresh, shadow_knee, despike);
	}
}

/* ---- v2.3 clarity: 7-tap Gaussian local contrast on the finished still Y plane ----
 * Two strip-parallel phases so the result is bit-exact for any strip split:
 *  - isp_clarity_hblur() writes a horizontally blurred 8-bit copy of the Y rows;
 *  - isp_clarity_apply() blurs that copy vertically (radius 3, taps 1 6 15 20 15 6 1)
 *    and adds a cored high-pass boost to the Y row in place.
 * This restores the micro-contrast that the 2x bilinear upscale from the binned sensor
 * (2016x1512 -> 4032x3024) and the denoise take away - the "local tone mapping" punch
 * of the reference stack, without touching resolution, color or the RAW pipeline. */
static const int clarity_taps[7] = { 1, 6, 15, 20, 15, 6, 1 };

void
isp_clarity_hblur(uint8_t *dst, const uint8_t *y, size_t y_stride, uint32_t width,
    uint32_t first_row, uint32_t end_row)
{
	if (dst == NULL || y == NULL || width < 8) return;
	int w = (int)width;
	for (uint32_t r = first_row; r < end_row; r++) {
		const uint8_t *src = y + (size_t)r * y_stride;
		uint8_t *out = dst + (size_t)r * width;
		int x = 0;
		for (; x < 3 && x < w; x++) {
			int acc = 0;
			for (int k = 0; k < 7; k++)
				acc += clarity_taps[k] * src[clamp_i(x + k - 3, 0, w - 1)];
			out[x] = (uint8_t)((acc + 32) >> 6);
		}
		for (; x + 3 < w; x++) {
			int acc = clarity_taps[0] * src[x - 3] + clarity_taps[1] * src[x - 2] +
			    clarity_taps[2] * src[x - 1] + clarity_taps[3] * src[x] +
			    clarity_taps[4] * src[x + 1] + clarity_taps[5] * src[x + 2] +
			    clarity_taps[6] * src[x + 3];
			out[x] = (uint8_t)((acc + 32) >> 6);
		}
		for (; x < w; x++) {
			int acc = 0;
			for (int k = 0; k < 7; k++)
				acc += clarity_taps[k] * src[clamp_i(x + k - 3, 0, w - 1)];
			out[x] = (uint8_t)((acc + 32) >> 6);
		}
	}
}

void
isp_clarity_apply(uint8_t *y, size_t y_stride, const uint8_t *hb, uint32_t width, uint32_t height,
    uint32_t first_row, uint32_t end_row, int strength_q8, int coring)
{
	if (y == NULL || hb == NULL || width < 8 || height < 2 || strength_q8 <= 0) return;
	if (first_row >= height) return;
	if (end_row > height) end_row = height;
	for (uint32_t r = first_row; r < end_row; r++) {
		uint8_t *row = y + (size_t)r * y_stride;
		const uint8_t *b0 = hb + (size_t)(r > 2 ? r - 3 : 0) * width;
		const uint8_t *b1 = hb + (size_t)(r > 1 ? r - 2 : 0) * width;
		const uint8_t *b2 = hb + (size_t)(r > 0 ? r - 1 : 0) * width;
		const uint8_t *b3 = hb + (size_t)r * width;
		const uint8_t *b4 = hb + (size_t)(r + 1 < height ? r + 1 : height - 1) * width;
		const uint8_t *b5 = hb + (size_t)(r + 2 < height ? r + 2 : height - 1) * width;
		const uint8_t *b6 = hb + (size_t)(r + 3 < height ? r + 3 : height - 1) * width;
		for (uint32_t x = 0; x < width; x++) {
			int acc = clarity_taps[0] * b0[x] + clarity_taps[1] * b1[x] +
			    clarity_taps[2] * b2[x] + clarity_taps[3] * b3[x] +
			    clarity_taps[4] * b4[x] + clarity_taps[5] * b5[x] +
			    clarity_taps[6] * b6[x];
			int blur = (acc + 32) >> 6;
			int detail = (int)row[x] - blur;
			if (detail > coring) detail -= coring;
			else if (detail < -coring) detail += coring;
			else continue;
			int boost = (detail * strength_q8 + 128) >> 8;
			if (boost > 56) boost = 56;
			if (boost < -56) boost = -56;
			row[x] = clamp_u8((int)row[x] + boost);
		}
	}
}

/* ---- Lens shading from a flat field & Chromatix RWCISP02 tuning loader ---- */

bool
isp_lsc_from_flat(struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, float *min_ratio)
{
	uint32_t cells_w = f->width / 2, cells_h = f->height / 2;
	uint32_t half_w = cells_w / (LSC_W - 1) / 2, half_h = cells_h / (LSC_H - 1) / 2;
	float level[3][LSC_H][LSC_W], top[3] = { 0, 0, 0 };
	uint32_t clipped = 0, seen = 0;
	int r, b;
	int black = f->black ? (int)f->black : 64;

	cell_places(f->bayer, &r, &b);
	for (int gy = 0; gy < LSC_H; gy++) {
		for (int gx = 0; gx < LSC_W; gx++) {
			int cx0 = (int)((uint64_t)gx * (cells_w - 1) / (LSC_W - 1)) - (int)half_w;
			int cy0 = (int)((uint64_t)gy * (cells_h - 1) / (LSC_H - 1)) - (int)half_h;
			double sum[3] = { 0, 0, 0 };
			uint32_t n = 0;

			for (int cy = cy0; cy <= cy0 + 2 * (int)half_h; cy += 2) {
				for (int cx = cx0; cx <= cx0 + 2 * (int)half_w; cx += 2) {
					int v[4];
					if (cx < 0 || cy < 0 || cx >= (int)cells_w || cy >= (int)cells_h) continue;
					cell_blk(raw + (size_t)cy * 2 * f->stride, f->stride, (uint32_t)cx, black, v);
					sum[0] += v[r];
					sum[2] += v[b];
					for (int j = 0; j < 4; j++) {
						sum[1] += j != r && j != b ? v[j] / 2.0 : 0;
						clipped += v[j] > WHITE - 30;
					}
					seen += 4;
					n++;
				}
			}
			for (int c = 0; c < 3; c++) {
				level[c][gy][gx] = n ? (float)(sum[c] / n) : 0;
				top[c] = level[c][gy][gx] > top[c] ? level[c][gy][gx] : top[c];
			}
		}
	}
	if (top[1] < 100 || clipped * 1000 > seen) return false;
	float darkest = 1;
	for (int c = 0; c < 3; c++) {
		for (int gy = 0; gy < LSC_H; gy++) {
			for (int gx = 0; gx < LSC_W; gx++) {
				float l = level[c][gy][gx] > 1 ? level[c][gy][gx] : 1;
				isp->lsc.gain[c][gy][gx] = top[c] / l;
				if (c == 1 && l / top[c] < darkest) darkest = l / top[c];
			}
		}
	}
	isp->lsc.on = true;
	if (min_ratio != NULL) *min_ratio = darkest;
	return true;
}

static bool
tune_set(const uint8_t **p, const uint8_t *end, struct isp_tune_set *set, size_t floats)
{
	uint32_t n;
	if (end - *p < 4) return false;
	memcpy(&n, *p, 4);
	*p += 4;
	if (n == 0 || n > TUNE_LIGHTS) return false;
	set->lights = n;
	for (uint32_t i = 0; i < n; i++) {
		if (end - *p < 12) return false;
		memcpy(&set->light[i].lux_from, *p, 4);
		memcpy(&set->light[i].lux_to, *p + 4, 4);
		memcpy(&set->light[i].ccts, *p + 8, 4);
		*p += 12;
		if (set->light[i].ccts == 0 || set->light[i].ccts > TUNE_CCTS) return false;
		for (uint32_t j = 0; j < set->light[i].ccts; j++) {
			if ((size_t)(end - *p) < (2 + floats) * 4) return false;
			memcpy(&set->light[i].cct_from[j], *p, 4);
			memcpy(&set->light[i].cct_to[j], *p + 4, 4);
			set->light[i].v[j] = (const float *)(const void *)(*p + 8);
			*p += (2 + floats) * 4;
		}
	}
	return true;
}

bool
isp_load_tuning(struct isp *isp, const char *path)
{
	struct isp_tuning *t = calloc(1, sizeof(*t));
	int fd = open(path, O_RDONLY);
	struct stat st;
	const uint8_t *p, *end;
	bool good = false;

	if (isp->tuning != NULL) {
		free(isp->tuning->file);
		free(isp->tuning);
		isp->tuning = NULL;
	}
	if (t != NULL && fd >= 0 && fstat(fd, &st) == 0 && st.st_size > 8 && st.st_size < (16 << 20) &&
	    (t->file = malloc((size_t)st.st_size)) != NULL && read(fd, t->file, (size_t)st.st_size) == st.st_size) {
		p = t->file;
		end = p + st.st_size;
		good = memcmp(p, "RWCISP02", 8) == 0;
		p += 8;
		good = good && tune_set(&p, end, &t->ccm, 9) && tune_set(&p, end, &t->lsc, 4 * LSC_W * LSC_H) && end - p >= 4;
		if (good) {
			memcpy(&t->refs, p, 4);
			p += 4;
			good = t->refs <= 16 && (size_t)(end - p) >= t->refs * 12;
		}
		if (good) {
			memcpy(t->ref, p, t->refs * 12);
		}
	}
	if (fd >= 0) close(fd);
	if (!good) {
		if (t != NULL) free(t->file);
		free(t);
		return false;
	}
	isp->tuning = t;
	return true;
}

static void
pick(const float *from, const float *to, uint32_t n, float x, uint32_t *a, uint32_t *b, float *t)
{
	*a = *b = n - 1;
	*t = 0;
	for (uint32_t i = 0; i < n; i++) {
		if (x <= to[i]) {
			*a = *b = i;
			if (i > 0 && x < from[i]) {
				*a = i - 1;
				*t = (x - to[i - 1]) / (from[i] - to[i - 1]);
			}
			return;
		}
	}
}

static void
tune_blend(const struct isp_tune_set *set, float lux_index, float cct, size_t floats, float *out)
{
	float from[TUNE_LIGHTS], to[TUNE_LIGHTS], tl;
	uint32_t la, lb;

	for (uint32_t i = 0; i < set->lights; i++) {
		from[i] = set->light[i].lux_from;
		to[i] = set->light[i].lux_to;
	}
	pick(from, to, set->lights, lux_index, &la, &lb, &tl);
	memset(out, 0, floats * sizeof(float));
	for (int k = 0; k < 2; k++) {
		uint32_t l = k ? lb : la, ca, cb;
		float w = k ? tl : 1 - tl, tc;
		if (w == 0) continue;
		pick(set->light[l].cct_from, set->light[l].cct_to, set->light[l].ccts, cct, &ca, &cb, &tc);
		for (size_t i = 0; i < floats; i++) {
			out[i] += w * ((1 - tc) * set->light[l].v[ca][i] + tc * set->light[l].v[cb][i]);
		}
	}
}

void
isp_tune(struct isp *isp, float lux_index, float cct)
{
	const struct isp_tuning *t = isp->tuning;
	float m[9], g[4 * LSC_H * LSC_W];
	const int grid = LSC_H * LSC_W;

	if (t == NULL) return;
	tune_blend(&t->ccm, lux_index, cct, 9, m);
	isp_set_ccm(isp, m);
	tune_blend(&t->lsc, lux_index, cct, 4 * (size_t)grid, g);
	for (int gy = 0; gy < LSC_H; gy++) {
		for (int gx = 0; gx < LSC_W; gx++) {
			int at = gy * LSC_W + gx;
			isp->lsc.gain[0][gy][gx] = g[at];
			isp->lsc.gain[1][gy][gx] = (g[grid + at] + g[2 * grid + at]) / 2;
			isp->lsc.gain[2][gy][gx] = g[3 * grid + at];
		}
	}
	isp->lsc.on = true;
}
