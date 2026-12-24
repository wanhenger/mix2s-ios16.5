#ifndef HAKIOS_CAMERA_PREVIEW_H
#define HAKIOS_CAMERA_PREVIEW_H
#include <stdbool.h>
#include <stdint.h>

/* Compare capture timestamps, not the current clock: a slow source must still
 * show its newest frame. Never let an unsigned subtraction wrap on a restart. */
static inline bool
camera_preview_obsolete(uint64_t newest, uint64_t frame, uint64_t budget)
{
	return newest > frame && newest - frame > budget;
}

/* A frame is also stale when it is already older than the display budget and
 * a newer frame has been submitted. Requiring the newer frame prevents a slow
 * source (the newest frame is its own best) from starving the preview. */
static inline bool
camera_preview_stale(uint64_t newest, uint64_t frame, uint64_t now, uint64_t relative_budget, uint64_t age_budget,
    uint64_t timestamp_tolerance)
{
	if (newest <= frame) return false;
	/* Capture time and the graph's CMTime can differ by a few microseconds
	 * after conversion. That is the same frame, not a newer capture. Without
	 * this guard, every newest frame taking >age_budget to render is dropped. */
	if (newest - frame <= timestamp_tolerance) return false;
	if (newest - frame > relative_budget) return true;
	return now > frame && now - frame > age_budget;
}
#endif
