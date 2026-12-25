#ifndef HAKIOS_METAL_CI_LOOKUP_H
#define HAKIOS_METAL_CI_LOOKUP_H
#include <stdint.h>
#include <stddef.h>
/* Core Image's RG8 lookup table may not have a GPU-exportable allocation. */
static inline int hm_ci_lookup_copy(uint32_t fourcc, unsigned format, size_t w, size_t h,
                                    size_t sw, size_t sh, size_t row, size_t allocation, unsigned usage) {
    return fourcc==0x32433038u && format==30 && usage==1 && w && h==1 &&
        w<=sw && h<=sh && w<=SIZE_MAX/2 && row>=w*2 && row<=allocation;
}
#endif
