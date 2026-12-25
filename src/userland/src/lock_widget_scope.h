#ifndef HAKIOS_LOCK_WIDGET_SCOPE_H
#define HAKIOS_LOCK_WIDGET_SCOPE_H
#include <math.h>
static inline int lw_accessory_size(double width,double height) {
    return isfinite(width) && isfinite(height) && width>0 && width<=320 && height>0 && height<=80;
}
#endif
