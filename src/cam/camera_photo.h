#ifndef HAKIOS_CAMERA_PHOTO_H
#define HAKIOS_CAMERA_PHOTO_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * The photo/thumbnail path has two pieces of state that are easy to get wrong
 * with plain globals:
 *
 * - A photograph's encoder can overlap another one, so its start time is kept
 *   per BWPhotoEncoderNode rather than in one shared timestamp.
 * - Asking Photos' camera image well to re-fetch the newest asset is a bounded
 *   background task. Repeated or duplicate completion events extend the same
 *   window and coalesce into one worker instead of accumulating wakeups.
 */

#define CAMERA_PHOTO_ENCODE_SLOTS 8

/* With a 45 s window, poll quickly for 3 s, then once a second up to
 * 8 s. Keep sparse retries for a late Photos import. */
static inline uint64_t
camera_photo_refresh_interval(uint64_t remaining, uint64_t window, uint64_t fast)
{
	uint64_t second = window / 45;
	if (remaining > 42 * second || second == 0) return fast;
	return remaining > 37 * second ? second : 6 * second;
}

struct camera_photo_encode {
	const void *node;
	uint64_t began;
	bool active;
};

/* Start timing NODE. A duplicate start for the same node keeps the earlier
 * timestamp so a later completion still reports the full encoding time. When
 * every slot is busy, the oldest timing is replaced rather than dropping the
 * new photograph. */
static inline void
camera_photo_encode_begin(struct camera_photo_encode *slots, size_t count, const void *node, uint64_t now)
{
	size_t free_slot = count;

	if (slots == NULL || count == 0 || node == NULL) {
		return;
	}
	for (size_t i = 0; i < count; i++) {
		if (slots[i].active && slots[i].node == node) {
			return;
		}
		if (!slots[i].active && free_slot == count) {
			free_slot = i;
		}
	}
	if (free_slot == count) {
		free_slot = 0;
		for (size_t i = 1; i < count; i++) {
			if (slots[i].began < slots[free_slot].began) {
				free_slot = i;
			}
		}
	}
	slots[free_slot].node = node;
	slots[free_slot].began = now;
	slots[free_slot].active = true;
}

/* Complete timing for NODE. Returns true and the recorded start time when a
 * matching begin exists; duplicate or unknown completions return false. */
static inline bool
camera_photo_encode_end(struct camera_photo_encode *slots, size_t count, const void *node, uint64_t *began)
{
	if (slots == NULL || node == NULL) {
		return false;
	}
	for (size_t i = 0; i < count; i++) {
		if (slots[i].active && slots[i].node == node) {
			if (began != NULL) {
				*began = slots[i].began;
			}
			slots[i].node = NULL;
			slots[i].began = 0;
			slots[i].active = false;
			return true;
		}
	}
	return false;
}

struct camera_photo_refresh {
	uint64_t window_ticks;
	uint64_t interval_ticks;
	uint64_t deadline;
	uint64_t next_post;
	unsigned requests;
	unsigned posts;
	unsigned consecutive_failures;
	unsigned max_failures;
	bool active;
};

static inline uint64_t
camera_photo_deadline_after(uint64_t now, uint64_t ticks)
{
	return now > UINT64_MAX - ticks ? UINT64_MAX : now + ticks;
}

static inline void
camera_photo_refresh_init(struct camera_photo_refresh *r, uint64_t window_ticks, uint64_t interval_ticks,
    unsigned max_failures)
{
	r->window_ticks = window_ticks;
	r->interval_ticks = interval_ticks != 0 ? interval_ticks : 1;
	r->deadline = 0;
	r->next_post = 0;
	r->requests = 0;
	r->posts = 0;
	r->consecutive_failures = 0;
	r->max_failures = max_failures != 0 ? max_failures : 1;
	r->active = false;
}

/* Record a photograph that has been encoded (or a duplicate completion event).
 * The window is moved to WINDOW_TICKS after NOW, capped only by timer overflow.
 * Repeated events while active keep one worker; the next post is brought
 * forward so a fresh capture is not delayed by the old interval. Returns true
 * when the refresh was inactive and a worker needs to be started. */
static inline bool
camera_photo_refresh_request(struct camera_photo_refresh *r, uint64_t now)
{
	bool start = !r->active;
	uint64_t deadline = camera_photo_deadline_after(now, r->window_ticks);

	if (!r->active || deadline > r->deadline) {
		r->deadline = deadline;
	}
	if (start || now < r->next_post) {
		r->next_post = now;
	}
	r->active = true;
	r->requests++;
	if (start) {
		r->consecutive_failures = 0;
	}
	return start;
}

/* True when a post is due at NOW. The first post of a window is immediate;
 * later posts are spaced by INTERVAL_TICKS. Once NOW reaches the deadline the
 * window ends and no further posts are due. */
static inline bool
camera_photo_refresh_due(struct camera_photo_refresh *r, uint64_t now)
{
	if (!r->active) {
		return false;
	}
	if (now >= r->deadline) {
		r->active = false;
		return false;
	}
	if (now < r->next_post) {
		return false;
	}
	r->posts++;
	r->next_post = camera_photo_deadline_after(now, r->interval_ticks);
	return true;
}

/* Feed NOTIFY_STATUS back from a post. Consecutive failures end the window so
 * a broken notification service cannot keep waking the process. Returns true
 * when the caller should log and stop the worker. */
static inline bool
camera_photo_refresh_result(struct camera_photo_refresh *r, int status)
{
	if (status == 0) {
		r->consecutive_failures = 0;
		return false;
	}
	r->consecutive_failures++;
	if (r->consecutive_failures >= r->max_failures) {
		r->active = false;
		return true;
	}
	return false;
}

static inline void
camera_photo_refresh_cancel(struct camera_photo_refresh *r)
{
	r->active = false;
}

/* Ticks until the next post or the window's deadline, or 0 when inactive. */
static inline uint64_t
camera_photo_refresh_wait(const struct camera_photo_refresh *r, uint64_t now)
{
	uint64_t until;

	if (!r->active) {
		return 0;
	}
	until = r->deadline;
	if (r->next_post < until) {
		until = r->next_post;
	}
	return until > now ? until - now : 0;
}
#endif
