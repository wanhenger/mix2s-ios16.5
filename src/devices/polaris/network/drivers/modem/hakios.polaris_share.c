/* Only the network service writes this endpoint. No readable key or persistent
 * enable flag. The station thread owns the firmware and the role transition. */
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include "polaris_hotspot_ap.h"

extern bool polaris_cell_online(void);
void polaris_hotspot_lost_uplink(void);
static LCK_GRP_DECLARE(share_group, "polaris-share");
static LCK_MTX_DECLARE(share_lock, &share_group);
static bool requested;

static int
share_stop_locked(void)
{
    int error = polaris_hotspot_ap_stop();
    if (!error) requested = false;
    return error;
}

void
polaris_hotspot_lost_uplink(void)
{
    lck_mtx_lock(&share_lock);
    if (requested) (void)share_stop_locked();
    lck_mtx_unlock(&share_lock);
}

static int
share_request SYSCTL_HANDLER_ARGS
{
    unsigned char key[63] = {0};
    static const unsigned char ssid[] = "MIX 2S";
    size_t n = req->newlen;
    if (!req->newptr || req->oldptr || (n != 1 && (n < 8 || n > sizeof(key)))) return EINVAL;
    int err = SYSCTL_IN(req, key, n);
    if (!err) {
        lck_mtx_lock(&share_lock);
        if (n == 1) err = key[0] ? EINVAL : share_stop_locked();
        else if (!polaris_cell_online()) err = ENETDOWN;
        else {
            err = polaris_hotspot_ap_start(ssid, sizeof(ssid) - 1, key, (unsigned)n);
            if (!err) requested = true;
        }
        lck_mtx_unlock(&share_lock);
    }
    for (size_t i = 0; i < sizeof(key); ++i) ((volatile unsigned char *)key)[i] = 0;
    return err;
}

/* 0 off, 1 starting, 2 advertising, 3 authorized station, 4 stopping.
 * Never report a request as a successful role change. */
static int
share_state SYSCTL_HANDLER_ARGS
{
    lck_mtx_lock(&share_lock);
    int status = polaris_hotspot_ap_status();
    int error = polaris_hotspot_ap_error();
    int value = !requested ? (status ? 4 : 0) :
        (error && !status ? (error > 0 ? -error : error) : 1 + status);
    lck_mtx_unlock(&share_lock);
    return SYSCTL_OUT(req, &value, sizeof(value));
}

SYSCTL_PROC(_kern, OID_AUTO, hakios_share_request, CTLTYPE_OPAQUE | CTLFLAG_WR | CTLFLAG_LOCKED,
            NULL, 0, share_request, "S", "Start a protected hotspot or stop it");
SYSCTL_PROC(_kern, OID_AUTO, hakios_share_state, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED,
            NULL, 0, share_state, "I", "Polaris hotspot state or negative errno");
