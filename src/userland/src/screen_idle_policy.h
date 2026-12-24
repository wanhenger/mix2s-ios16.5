/* A repeated empty call list is a poll, not new user activity. */
#ifndef HAKIOS_SCREEN_IDLE_POLICY_H
#define HAKIOS_SCREEN_IDLE_POLICY_H
#include <stdbool.h>
struct screen_idle_calls { bool known, empty; };
static bool screen_idle_unchanged_empty(struct screen_idle_calls *state,
                                      bool valid, bool empty)
{
    if (!valid) { state->known = false; return false; }
    bool unchanged = state->known && state->empty && empty;
    state->known = true;
    state->empty = empty;
    return unchanged;
}
#endif
