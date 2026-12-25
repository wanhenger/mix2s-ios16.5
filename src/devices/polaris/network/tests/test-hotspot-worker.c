/* Exercise the actual XNU request/worker boundary with a deterministic fake
 * radio. Every external call must happen outside sta_lock. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "polaris_hotspot_ap.h"
typedef void *event_t;
static void *sta_ops;
static int sta_lock, sta_calls, sta_on, asked_power, asked_leave, asked_join, asked_scan, asked_power_on;
static int power_stops;
static struct { unsigned ssid_length; } standing, asked_join_what;
static int sent, received, links, starts, stops, failure, cancel, restore_seen;
static void lck_mtx_lock(int *lock) { assert(!*lock); *lock=1; }
static void lck_mtx_unlock(int *lock) { assert(*lock); *lock=0; }
static void thread_wakeup(event_t ignored) { (void)ignored; }
#define HAKIOS_STA_LINK 7
static void hakios_apple80211_event(int type, int state) { assert(!sta_lock && type == 7 && !state); }
#include "polaris_hotspot_worker.inc"
static void polaris_hotspot_lost_uplink(void) {
    assert(!sta_lock); power_stops++; assert(!polaris_hotspot_ap_stop());
}
#include "ap-power-under-test.inc"
void polaris_hotspot_rx(const unsigned char *frame, unsigned long length) {
    assert(!sta_lock && frame && length == 14); received++;
}
void polaris_hotspot_link(const unsigned char *a, const unsigned char *b) {
    assert(!sta_lock && (!!a == !!b)); links++;
}
static int start(const struct polaris_ap_request *q, int restore) {
    assert(!sta_lock && q->ssid_length == 6 && !memcmp(q->ssid,"MIX 2S",6));
    assert(q->password_length == 10 && !memcmp(q->password,"testonly42",10));
    restore_seen = restore; starts++;
    if (cancel) polaris_hotspot_ap_stop();
    return failure;
}
static int stop(int restore) { assert(!sta_lock && restore == restore_seen); stops++; return 0; }
static int step(unsigned event, const unsigned char *frame, unsigned length) {
    assert(!sta_lock);
    if (event == AP_TX) { assert(length == 14 && frame[0] == 42); sent++; }
    if (event == AP_DATA) lx_os_ap_deliver(frame, length);
    return 1;
}
static void tick(void) {
    lck_mtx_lock(&sta_lock); assert(ap_busy_locked()); ap_worker_locked();
    assert(sta_lock && !sta_calls); lck_mtx_unlock(&sta_lock);
}
int main(void) {
    const struct polaris_ap_ops fake = {start,stop,step};
    const unsigned char *name = (const unsigned char *)"MIX 2S", *key = (const unsigned char *)"testonly42";
    unsigned char frame[14] = {42};
    assert(polaris_hotspot_ap_start(name,6,key,10) == ENXIO);
    sta_ops = &sta_on; sta_on = 1; standing.ssid_length = 9;
    lx_os_ap_register(&fake);
    assert(polaris_hotspot_ap_start(name,6,NULL,0) == EINVAL);
    assert(polaris_hotspot_ap_start(name,6,key,7) == EINVAL);
    assert(polaris_hotspot_ap_start(name,6,key,64) == EINVAL);
    assert(polaris_hotspot_ap_start(name,6,(const unsigned char *)"1234567\n",8) == EINVAL);
    assert(!polaris_hotspot_ap_start(name,6,key,10));
    assert(!polaris_hotspot_ap_status());
    assert(polaris_hotspot_ap_start(name,6,key,10) == EBUSY);
    tick(); assert(starts == 1 && !ap_request.password_length && polaris_hotspot_ap_status() == 1);
    assert(polaris_hotspot_tx(frame,14) == ENETDOWN);
    tick(); assert(polaris_hotspot_ap_status() == 2);
    for (unsigned i=0; i<AP_QUEUE; i++) assert(!polaris_hotspot_tx(frame,14));
    assert(polaris_hotspot_tx(frame,14) == ENOBUFS);
    frame[0] = 0;
    for (unsigned i=0; i<AP_QUEUE; i++) tick();
    assert(sent == AP_QUEUE);
    lx_os_ap_enqueue(AP_DATA, frame, 14); tick(); assert(received == 1);
    assert(!polaris_hotspot_ap_stop()); assert(polaris_hotspot_tx(frame,14) == ENETDOWN);
    tick(); assert(stops == 1 && !polaris_hotspot_ap_status() && asked_join && asked_join_what.ssid_length == 9);
    failure = EOPNOTSUPP; asked_join = 0; sta_on = 0;
    assert(!polaris_hotspot_ap_start(name,6,key,10)); tick();
    assert(!ap_busy_locked() && polaris_hotspot_ap_error() == EOPNOTSUPP && !asked_join);
    failure = 0; cancel = 1;
    assert(!polaris_hotspot_ap_start(name,6,key,10)); tick(); tick();
    assert(!ap_busy_locked() && !polaris_hotspot_ap_error() && stops == 2 && !asked_join);
    assert(!polaris_hotspot_ap_start(name,6,key,10)); assert(!polaris_hotspot_ap_stop());
    assert(!ap_busy_locked() && !ap_request.password_length && starts == 3);
    sta_on = 1; cancel = 0;
    assert(!polaris_hotspot_ap_start(name,6,key,10)); tick(); tick();
    assert(polaris_hotspot_ap_status() == 2 && hakios_sta_ask_power(true) == EBUSY);
    assert(!hakios_sta_ask_power(false));
    assert(power_stops == 1 && !ap_wanted && !sta_on && asked_power && !asked_power_on);
    restore_seen = 0; tick();
    assert(!ap_busy_locked() && !asked_join && stops == 3);
    assert(polaris_hotspot_ap_start(name,6,key,10) == EBUSY);
    puts("PASS AP worker validation, queue ownership, cancellation, radio power-off, unsupported firmware and STA recovery");
    return 0;
}
