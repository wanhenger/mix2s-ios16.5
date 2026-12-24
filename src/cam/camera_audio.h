#ifndef CAMERA_AUDIO_H
#define CAMERA_AUDIO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Streaming 48 kHz mono PCM resampler. Keep the interpolation endpoint across
 * reads: clamping the final sample of each read creates a periodic discontinuity.
 * The integer phase makes output independent of HAL callback/read boundaries. */
struct camera_audio_resampler {
	uint64_t input_count, next_time;
	uint32_t rate;
	int16_t previous;
};

static inline size_t
camera_audio_resample(struct camera_audio_resampler *s, const int16_t *src, size_t count,
    int16_t *dst, size_t capacity)
{
	size_t out = 0;
	for (size_t i = 0; i < count; i++) {
		uint64_t end = s->input_count * s->rate;
		while (s->next_time <= end) {
			/* The caller reserves ceil(count * rate / 48000) + 1 samples. */
			if (out == capacity) return out;
			int64_t value = src[i];
			if (s->input_count) {
				uint64_t fraction = s->next_time - (end - s->rate);
				value = (int64_t)s->previous * (s->rate - fraction) + (int64_t)src[i] * fraction;
				value /= s->rate;
			}
			dst[out++] = (int16_t)value;
			s->next_time += 48000;
		}
		s->previous = src[i];
		s->input_count++;
	}
	return out;
}

#endif
