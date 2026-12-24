#ifndef MINI_DISPLAY_ALPHA_H
#define MINI_DISPLAY_ALPHA_H
#include <stdint.h>

/* Premultiplied BGRA source-over. Transparent UI pixels preserve the lower
 * display layer; opaque controls keep their own colour. */
static inline uint32_t mv_source_over(uint32_t source, uint32_t destination)
{
    uint32_t a = source >> 24;
    if (a == 0) return destination;
    if (a == 255) return source;
    const uint32_t mask = 0x00ff00ff, inv = 255 - a;
    /* Two independent 16-bit lanes. (t + 128 + ((t + 128) >> 8))
     * >> 8 is round(t/255) for every possible byte product. */
    uint32_t rb = (destination & mask) * inv + 0x00800080;
    uint32_t ga = ((destination >> 8) & mask) * inv + 0x00800080;
    rb = ((rb + ((rb >> 8) & mask)) >> 8) & mask;
    ga = ((ga + ((ga >> 8) & mask)) >> 8) & mask;
    rb += source & mask;
    ga += (source >> 8) & mask;
    /* Saturate even a malformed, non-premultiplied colour without carrying
     * into the adjacent channel. Valid premultiplied sums already fit. */
    rb = (rb & 0x100 ? 0xff : rb & 0xff) |
         (rb & 0x01000000 ? 0x00ff0000 : rb & 0x00ff0000);
    ga = (ga & 0x100 ? 0xff : ga & 0xff) |
         (ga & 0x01000000 ? 0x00ff0000 : ga & 0x00ff0000);
    return rb | (ga << 8);
}

/* Do not even load the destination for a transparent source. The display's
 * buffers may be expensive to read, and transparent UI covers most video. */
static inline void mv_store_over(uint32_t *destination, uint32_t source)
{
    uint32_t a = source >> 24;
    if (a == 0) return;
    if (a == 255) { *destination = source; return; }
    *destination = mv_source_over(source, *destination);
}
#endif
