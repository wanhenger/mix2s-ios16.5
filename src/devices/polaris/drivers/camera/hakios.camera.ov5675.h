#pragma once
#include <stdint.h>

/* OV5675 exposure is encoded in eighth-lines, unlike the sixteenth-line
 * convention on other OmniVision parts. Keep the API in actual sensor lines. */
static inline uint32_t ov5675_exposure_register(uint32_t lines) { return lines << 3; }
static inline uint32_t ov5675_exposure_lines(uint32_t reg) { return reg >> 3; }
