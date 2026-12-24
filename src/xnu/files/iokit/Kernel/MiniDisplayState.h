#ifndef MINI_DISPLAY_STATE_H
#define MINI_DISPLAY_STATE_H
#include <stdint.h>
#include <stdbool.h>

#define MDS_SWAP_SIZE 0x46c
#define MDS_LAYERS 4
#define MDS_SURFACE(i) (0x54 + 4 * (i))
#define MDS_SOURCE(i) (0x64 + 16 * (i))
#define MDS_ENABLED(i) (0xa4 + 4 * (i))
#define MDS_DEST(i) (0xc4 + 16 * (i))
#define MDS_SET 0x104
#define MDS_CLEAR 0x108

static inline uint32_t mds_word(const uint8_t *bytes, unsigned at)
{
    uint32_t value; __builtin_memcpy(&value, bytes + at, 4); return value;
}
static inline void mds_put(uint8_t *bytes, unsigned at, uint32_t value)
{
    __builtin_memcpy(bytes + at, &value, 4);
}

/* SwapBegin zeroes a new request; SwapSetLayer marks a changed layer in SET.
 * A NULL layer sets both SET and CLEAR. Unmentioned layers remain displayed.
 * Retain only the fields this compositor consumes. The output's per-swap ID,
 * fences, masks and other metadata remain those of the incoming request.
 * Callers own display references for every resolved, nonzero surface. */
static inline bool
mds_resolve(uint8_t *state, const uint8_t *incoming, uint8_t *output,
            uint32_t *inherited)
{
    if (!state || !incoming || !output || !inherited || state == incoming || state == output) return false;
    uint32_t set = mds_word(incoming, MDS_SET), clear = mds_word(incoming, MDS_CLEAR);
    *inherited = 0;
    __builtin_memcpy(output, incoming, MDS_SWAP_SIZE);
    for (unsigned i = 0; i < MDS_LAYERS; i++) {
        uint32_t bit = 1u << i;
        const unsigned offsets[4] = { MDS_SURFACE(i), MDS_SOURCE(i), MDS_ENABLED(i), MDS_DEST(i) };
        const unsigned lengths[4] = { 4, 16, 4, 16 };
        if ((set | clear) & bit) {
            bool remove = (clear & bit) || mds_word(incoming, MDS_SURFACE(i)) == 0;
            for (unsigned j = 0; j < 4; j++) {
                if (remove) __builtin_memset(state + offsets[j], 0, lengths[j]);
                else __builtin_memcpy(state + offsets[j], incoming + offsets[j], lengths[j]);
            }
        } else if (mds_word(state, MDS_SURFACE(i)) && mds_word(state, MDS_ENABLED(i))) {
            *inherited |= bit;
        }
        for (unsigned j = 0; j < 4; j++)
            __builtin_memcpy(output + offsets[j], state + offsets[j], lengths[j]);
        /* A clipped/disabled layer may still name a surface. It is not a
         * request to expand a zero-size crop to the whole display. */
        if (!mds_word(state, MDS_ENABLED(i))) mds_put(output, MDS_SURFACE(i), 0);
    }
    return true;
}
#endif
