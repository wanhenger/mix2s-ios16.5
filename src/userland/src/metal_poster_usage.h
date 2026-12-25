#ifndef HAKIOS_METAL_POSTER_USAGE_H
#define HAKIOS_METAL_POSTER_USAGE_H
#include <string.h>
/* PosterBoard samples its backed color render targets in subsequent blur passes.
 * This backend uses the same linear allocation for the target and sampled view. */
static inline unsigned hm_poster_texture_usage(const char *process, unsigned type,
                                              unsigned format, unsigned samples, unsigned usage) {
    if(process && !strcmp(process,"PosterBoard") && type==2 && samples==1 &&
       format>0 && format<250 && (usage&4)) return usage|1;
    return usage;
}
#endif
