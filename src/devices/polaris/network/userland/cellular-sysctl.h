/* Darwin adapter. Only this layer knows the names and widths of the sysctls. */
#ifndef POLARIS_CELLULAR_SYSCTL_H
#define POLARIS_CELLULAR_SYSCTL_H
#include <sys/types.h>
#include <sys/sysctl.h>
#include "cellular-state.h"

static inline int pv_cellular_sysctl_int(enum pv_cellular_field field) {
    static const char *const keys[PVFieldCount] = {
        [PVFieldAirplane] = "kern.hakios.cellular_airplane",
        [PVFieldUp] = "kern.hakios.cellular_up",
        [PVFieldRegistered] = "kern.hakios.cellular_registered",
        [PVFieldRadio] = "kern.hakios.cellular_radio",
        [PVFieldDbm] = "kern.hakios.cellular_dbm",
        [PVFieldIMSRegistration] = "kern.hakios_ims_registration",
        [PVFieldIMSVoice] = "kern.hakios_ims_voice",
        [PVFieldIMSPdp] = "kern.hakios_ims_pdp"
    };
    int value = PVCellUnknown;
    size_t n = sizeof(value);
    if ((unsigned)field >= PVFieldCount || !keys[field] ||
        sysctlbyname(keys[field], &value, &n, NULL, 0) || n != sizeof(value)) return PVCellUnknown;
    return value;
}

static inline void pv_cellular_sysctl_carrier(char *out, size_t capacity) {
    if (!capacity) return;
    size_t n = capacity;
    if (sysctlbyname("kern.hakios.cellular_operator", out, &n, NULL, 0) || !n || n > capacity) {
        out[0] = 0;
        return;
    }
    out[n < capacity ? n : capacity - 1] = 0;
}

static inline struct pv_cellular_snapshot pv_cellular_status(void) {
    return pv_cellular_read((struct pv_cellular_source){
        .value = pv_cellular_sysctl_int, .carrier = pv_cellular_sysctl_carrier
    });
}
#endif
