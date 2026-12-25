/* Read-only cellular snapshot policy, shared by all status consumers. */
#ifndef POLARIS_CELLULAR_STATE_H
#define POLARIS_CELLULAR_STATE_H
#include <stdbool.h>
#include <stddef.h>

enum pv_cellular_field {
    PVFieldAirplane, PVFieldUp, PVFieldRegistered, PVFieldRadio,
    PVFieldDbm, PVFieldIMSRegistration, PVFieldIMSVoice, PVFieldIMSPdp, PVFieldCount
};
struct pv_cellular_source {
    int (*value)(enum pv_cellular_field field);
    void (*carrier)(char *out, size_t capacity);
};
enum pv_cellular_phase { PVCellPending, PVCellAirplane, PVCellLive };
enum { PVCellUnknown = -1, PVCellHidden = -2, PVIMSRegistered = 2 };
struct pv_cellular_snapshot {
    enum pv_cellular_phase phase;
    char carrier[80];
    int radio, dbm, registration, voice, pdp;
};

static inline bool pv_cellular_live(struct pv_cellular_source source) {
    return source.value(PVFieldAirplane) == 0 && source.value(PVFieldUp) == 1 &&
           source.value(PVFieldRegistered) == 1;
}

static inline struct pv_cellular_snapshot pv_cellular_read(struct pv_cellular_source source) {
    if (pv_cellular_live(source)) {
        struct pv_cellular_snapshot s = {.phase = PVCellLive};
        source.carrier(s.carrier, sizeof(s.carrier));
        s.carrier[sizeof(s.carrier) - 1] = 0;
        s.radio = source.value(PVFieldRadio);
        s.dbm = source.value(PVFieldDbm);
        s.registration = source.value(PVFieldIMSRegistration);
        s.voice = source.value(PVFieldIMSVoice);
        s.pdp = source.value(PVFieldIMSPdp);
        /* sysctl fields arrive separately. Do not mix a carrier or signal
         * sample from before a network transition with a later IMS result. */
        if (pv_cellular_live(source) && s.radio == source.value(PVFieldRadio) &&
            s.registration == source.value(PVFieldIMSRegistration)) {
            if (s.dbm < -150 || s.dbm > -30) s.dbm = PVCellUnknown;
            if (s.registration < 0 || s.registration > 3) s.registration = PVCellUnknown;
            if (s.voice < 0 || s.voice > 2) s.voice = PVCellUnknown;
            if (s.pdp < 0 || s.pdp > 1) s.pdp = PVCellUnknown;
            if (s.registration != PVIMSRegistered) s.voice = s.pdp = PVCellHidden;
            return s;
        }
    }
    return (struct pv_cellular_snapshot){
        .phase = source.value(PVFieldAirplane) == 1 ? PVCellAirplane : PVCellPending,
        .radio = PVCellUnknown, .dbm = PVCellUnknown, .registration = PVCellUnknown,
        .voice = PVCellHidden, .pdp = PVCellHidden
    };
}
#endif
