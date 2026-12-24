/*
 * Camera v2 software ISP (src/camera_isp.c) for MIX 2S HakiOS:
 * - Metering (isp_measure): staggered grid + optional tap-to-meter AE ROI weighting
 * - 3A (isp_ae, isp_awb): smooth highlight-protected AE with ExposureBias + AE lock,
 *   reference-line constrained AWB with fast startup convergence
 * - Preview & Video (isp_render_nv12_planned, isp_render_viewfinder_size, isp_render_bgra_planned):
 *   anti-aliased 2x2 area-averaged Bayer downsampling, Q10 fixed-point LSC+AWB+CCM,
 *   photographic highlight-rolloff tone curve, and chroma smoothing
 * - Stills (isp_render_still_nv12): 5x5 Malvar-He-Cutler gradient-corrected edge-aware
 *   demosaic, Q10 integer LSC+AWB+CCM, photographic tone curve, ARM64 NEON YUV conversion,
 *   2D edge-preserving luma denoise, strong 5x5 edge-preserving chroma denoise, and
 *   ISO-adaptive unsharp mask
 */
#ifndef CAMERA_ISP_H
#define CAMERA_ISP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "hakios.camera.h"

struct isp_stats {
	double          mean[3];        /* R, G, B above black, in 10-bit steps (ROI-blended for G if active) */
	double          frame_mean[3];  /* whole-frame R, G, B above black */
	double          bright;         /* the level of green that 1 % of the cells are above */
	uint32_t        hist[64];       /* green above black, 16 steps a bin */
	uint32_t        cells;
	double          grey[2], neutral[2];
	uint32_t        grey_cells, neutral_cells;
};

#define LSC_W           17
#define LSC_H           13
struct isp_lsc {
	bool            on;
	float           gain[3][LSC_H][LSC_W];
};

#define TUNE_LIGHTS     6
#define TUNE_CCTS       8
struct isp_tune_set {
	uint32_t        lights;
	struct {
		float           lux_from, lux_to;
		uint32_t        ccts;
		float           cct_from[TUNE_CCTS], cct_to[TUNE_CCTS];
		const float     *v[TUNE_CCTS];  /* 9 floats (CCM) or 4 * 13 * 17 floats (LSC) */
	} light[TUNE_LIGHTS];
};
struct isp_tuning {
	struct isp_tune_set ccm, lsc;
	uint32_t        refs;
	float           ref[16][3];
	void            *file;
};

struct isp {
	float           wb[3];          /* white balance gains, green = 1 */
	float           digital;        /* digital gain when sensor gain saturates */
	float           zoom;           /* digital crop zoom >= 1 */
	bool            turned;         /* 180-degree rotation (bottom-mounted front sensor) */
	float           ccm[3][3];      /* camera RGB (white balanced) -> linear sRGB */
	struct isp_lsc  lsc;
	uint8_t         gamma[4096];    /* linear (959 above black -> 3836) to 8-bit photographic sRGB */
	uint32_t        asked_lines, asked_gain, asked_frame_lines;
	bool            asked;
	uint64_t        ae_sequence;
	uint32_t        max_frame_lines;
	struct isp_tuning *tuning;
	float           exposure_scale; /* ExposureBias Q8 multiplier (1.0 = neutral) */
	float           reported_zoom;
	bool            ae_locked, awb_locked;
	bool            af_searching, af_locked;
	bool            ae_lock_active;
	double          ae_lock_exposure;
	float           ae_lock_scale, ae_previous_scale;
	/* Camera v2: tap-to-meter AE ROI in sensor normalized coords [x0, y0, x1, y1] */
	float           ae_roi[4];
	bool            ae_roi_active;
	unsigned        awb_frames;     /* fast convergence during first 10 frames */
	/* Adaptive dynamic range compression tone curve (1.0 = neutral, up to 2.5 = strong shadow lift) */
	float           drc;
	float           drc_built;
};

void isp_init(struct isp *isp);
void isp_set_drc(struct isp *isp, float target_drc);
float isp_sharpness(const struct hakios_camera_frame *f, const uint8_t *raw, float x0, float y0, float x1, float y1, float *level);
void isp_measure(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, struct isp_stats *s);
bool isp_ae(struct isp *isp, const struct hakios_camera_frame *f, const struct isp_stats *s, struct hakios_camera_command *c);
void isp_awb(struct isp *isp, const struct isp_stats *s);

void isp_render_nv12(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, uint8_t *y, size_t y_stride,
    uint8_t *uv, size_t uv_stride, uint32_t width, uint32_t height, uint32_t first_row, uint32_t end_row, bool video_range);
void isp_render_bgra(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, uint8_t *out, size_t stride,
    uint32_t width, uint32_t height, uint32_t first_row, uint32_t end_row);

struct preview_x;
enum { VIEWFINDER_WIDTH = 1654, VIEWFINDER_HEIGHT = 1240 };
void isp_render_viewfinder(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw,
    uint8_t *y, size_t y_stride, uint8_t *uv, size_t uv_stride, uint32_t first_row, uint32_t end_row,
    const struct preview_x *map);
void isp_render_viewfinder_size(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw,
    uint8_t *y, size_t y_stride, uint8_t *uv, size_t uv_stride, uint32_t width, uint32_t height,
    uint32_t first_row, uint32_t end_row, const struct preview_x *map);
void isp_render_viewfinder_hq(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw,
    uint8_t *y, size_t y_stride, uint8_t *uv, size_t uv_stride, uint32_t width, uint32_t height,
    uint32_t first_row, uint32_t end_row, const struct preview_x *map);
struct preview_x *isp_preview_prepare(const struct isp *isp, const struct hakios_camera_frame *f, uint32_t width, uint32_t height);
void isp_render_nv12_planned(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, uint8_t *y, size_t y_stride,
    uint8_t *uv, size_t uv_stride, uint32_t width, uint32_t height, uint32_t first_row, uint32_t end_row, bool video_range,
    const struct preview_x *map);
void isp_render_bgra_planned(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, uint8_t *out, size_t stride,
    uint32_t width, uint32_t height, uint32_t first_row, uint32_t end_row, const struct preview_x *map);

void isp_render_still_nv12(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, uint8_t *y,
    size_t y_stride, uint8_t *uv, size_t uv_stride, uint32_t width, uint32_t height, uint32_t first_row, uint32_t end_row,
    bool video_range);
void isp_render_full_nv12(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, uint8_t *y, size_t y_stride,
    uint8_t *uv, size_t uv_stride, uint32_t first_row, uint32_t end_row, bool video_range);

/* Local-contrast ("clarity") second pass over a finished still Y plane:
 * phase 1 writes a horizontally 7-tap blurred copy, phase 2 applies a cored
 * vertical 7-tap detail boost in place. Strip-parallel and bit-exact. */
void isp_clarity_hblur(uint8_t *dst, const uint8_t *y, size_t y_stride, uint32_t width,
    uint32_t first_row, uint32_t end_row);
void isp_clarity_apply(uint8_t *y, size_t y_stride, const uint8_t *hb, uint32_t width, uint32_t height,
    uint32_t first_row, uint32_t end_row, int strength_q8, int coring);

bool isp_lsc_from_flat(struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, float *min_ratio);
void isp_set_ccm(struct isp *isp, const float m[9]);
bool isp_load_tuning(struct isp *isp, const char *path);
void isp_tune(struct isp *isp, float lux_index, float cct);
float isp_cct(const struct isp *isp);

#endif
