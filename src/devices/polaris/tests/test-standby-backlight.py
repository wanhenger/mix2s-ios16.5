"""Run the standby framebuffer power selector and WLED worker with a mock SPMI bus."""
from pathlib import Path
import subprocess
import tempfile


root = Path(__file__).resolve().parents[3]
headers = root / 'devices/polaris/drivers/input'
fb = (root / 'xnu/files/iokit/Kernel/MiniIOMobileFramebuffer.cpp').read_text()
selector = fb[fb.index('\tcase kFBMethodRequestPowerChange:'):]
selector = selector[:selector.index('\n\tcase ', 1)]

mock = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
typedef uintptr_t vm_offset_t;
#define NSEC_PER_USEC 1000u
#define NSEC_PER_MSEC 1000000u
#define OBS_DONE 1u
#define OBS_FAILURE 2u
#define OBS_DENIED 4u
#define OBS_DROPPED 8u
#define ARB_CHANNEL(n) (0x900u + 4u*(n))
#define ARB_OWNER(n) (0x700u + 4u*(n))
#define weak_import weak  /* Darwin's optional symbol, on ELF */
static vm_offset_t arb_core = 1, arb_config = 2;
static unsigned owner, status = OBS_DONE, writes, reads, attempts[2];
static uint8_t wled = 0x85, data;
static uint64_t now;
static bool locked, touch, pipeline = true, fail[2], readFail, badAck;
static bool blankDuringWake, wakeAfterWrite;
static void hakios_native_idle_wake(unsigned reason) { assert(reason == 2); }
static void button_log(const char *fmt, ...) { (void)fmt; }
static bool find_channel(uint32_t id, uint16_t *channel) {
    assert(id == 0x3d8); *channel = 9; return true;
}
static vm_offset_t ml_io_map(vm_offset_t base, unsigned size) {
    assert(base == 0x0c690000 && size == 0x1000); return 3;
}
static void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *out) { *out = ns; }
static uint64_t mach_absolute_time(void) { return now; }
static void clock_interval_to_deadline(unsigned n, unsigned unit, uint64_t *out) {
    *out = now + (uint64_t)n * unit;
}
static void hakios_spmi_lock(void) { assert(!locked); locked = true; }
static void hakios_spmi_unlock(void) { assert(locked); locked = false; }
static void hakios_touch_display_set(unsigned on) {
    assert(!locked && on <= 1);
    if (on) assert(pipeline && (wled & 0x80));
    touch = on;
}
static uint32_t mmio_read(vm_offset_t base, unsigned reg) {
    if (base == arb_core) { assert(reg == ARB_CHANNEL(9)); return 0x3d8u << 8; }
    if (base == arb_config) { assert(reg == ARB_OWNER(9)); return owner; }
    assert(base == 3 && reg == 8);
    if (!(status & OBS_DONE)) now += NSEC_PER_USEC * 100;
    return status;
}
static void mmio_write(vm_offset_t base, unsigned reg, unsigned value) {
    assert(base == 3 && locked);
    if (reg == 0x10) { assert(value <= 255); data = value; return; }
    assert(reg == 0 && value == (0x46u << 4) && (data & 0x7f) == (wled & 0x7f));
    ++writes;
    if (status == OBS_DONE) wled = data;
}
void hakios_polaris_backlight_set(unsigned) __attribute__((weak));
static bool spmi_read(uint16_t channel, uint8_t reg, uint8_t *out, uint32_t count) {
    assert(channel == 9 && !locked);
    ++reads;
    if (readFail) return false;
    if (reg == 4) { assert(count == 2); out[0] = 0x17; out[1] = 0x10; return true; }
    assert(reg == 0x46 && count == 1);
    *out = badAck && (wled & 0x80) ? wled ^ 0x80 : wled;
    if (wakeAfterWrite && !(wled & 0x80)) {
        wakeAfterWrite = false;
        hakios_polaris_backlight_set(1);
    }
    return true;
}
#include "hakios.backlight.polaris.h"
bool hakios_polaris_display_power(unsigned on) {
    assert(on <= 1 && !locked);
    if (!on) assert(!(wled & 0x80) && !touch);
    ++attempts[on];
    if (fail[on]) return false;
    pipeline = on;
    if (on && blankDuringWake) {
        blankDuringWake = false;
        hakios_polaris_backlight_set(0);
    }
    return true;
}
enum { kFBMethodRequestPowerChange = 12, kIOReturnBadArgument = 1, kIOReturnSuccess = 0 };
struct Arguments { unsigned scalarInputCount; };
static int dispatch(unsigned op, const uint64_t *in, struct Arguments *args) {
    switch (op) { SELECTOR default: return 7; }
}
static void request(uint64_t value) {
    struct Arguments args = {1};
    assert(dispatch(12, &value, &args) == 0);
}
static void check(bool on) {
    assert(wled == (on ? 0x85 : 5) && pipeline == on && touch == on && !locked);
    assert(polaris_power_applied == polaris_power_request);
}
'''

tests = r'''
int main(void) {
    polaris_backlight_init();
    assert(polaris_power_window && touch && !writes);
    struct Arguments args = {1};
    uint64_t invalid = 2;
    assert(dispatch(12, &invalid, &args) == kIOReturnBadArgument && !polaris_power_request);

    // Failed DPU shutdown leaves the WLED off. Retries follow the deadline,
    // including when duplicate requests arrive between button polls.
    fail[0] = true;
    request(0); polaris_backlight_poll();
    assert(wled == 5 && !touch && pipeline && attempts[0] == 1 && writes == 1);
    assert(polaris_power_applied != polaris_power_request);
    unsigned before = reads;
    now += 499 * NSEC_PER_MSEC;
    request(0); polaris_backlight_poll();
    assert(attempts[0] == 1 && reads == before);
    fail[0] = false; now += NSEC_PER_MSEC; polaris_backlight_poll(); check(false);
    assert(attempts[0] == 2 && writes == 1);

    // Synchronous DPU wake followed immediately by a blank in one poll
    // interval must still stop the DPU, even though WLED never lit.
    request(1); assert(pipeline && !touch && wled == 5);
    request(0); polaris_backlight_poll(); check(false);
    assert(attempts[0] == 3 && writes == 1);

    // Failed wake cannot enable light or touch. Opposite edges bypass
    // both the 200 ms wake and 500 ms shutdown backoff.
    fail[1] = true;
    request(1); polaris_backlight_poll();
    assert(wled == 5 && !touch && !pipeline);
    before = attempts[1]; now += 199 * NSEC_PER_MSEC; polaris_backlight_poll();
    assert(attempts[1] == before);
    now += NSEC_PER_MSEC; polaris_backlight_poll(); assert(attempts[1] == before + 1);
    request(0); polaris_backlight_poll(); check(false);
    fail[1] = false; request(1); polaris_backlight_poll(); check(true);
    fail[0] = true; request(0); polaris_backlight_poll(); assert(!touch && pipeline);
    request(1); polaris_backlight_poll(); check(true);
    fail[0] = false;

    // No DPU gating on failed SPMI writes, missing ownership or timeout.
    before = attempts[0]; request(0);
    owner = 1; polaris_backlight_poll(); owner = 0;
    readFail = true; polaris_backlight_poll(); readFail = false;
    for (unsigned flag = OBS_FAILURE; flag <= OBS_DROPPED; flag <<= 1) {
        status = OBS_DONE | flag; polaris_backlight_poll();
        assert(!locked && wled == 0x85 && !touch && pipeline);
    }
    uint64_t start = now;
    status = 0; polaris_backlight_poll();
    assert(now - start == 2000 * NSEC_PER_USEC && attempts[0] == before && !locked);
    status = OBS_DONE; polaris_backlight_poll(); check(false);
    request(1); badAck = true; polaris_backlight_poll();
    assert(!touch && polaris_power_applied != polaris_power_request);
    badAck = false; polaris_backlight_poll(); check(true);

    // Superseded operations cannot turn touch back on or gate an awake DPU.
    before = attempts[0]; request(0); wakeAfterWrite = true; polaris_backlight_poll();
    assert(attempts[0] == before && pipeline && !touch);
    polaris_backlight_poll(); check(true);
    request(0); polaris_backlight_poll(); check(false);
    request(1); blankDuringWake = true; polaris_backlight_poll();
    assert(!touch && wled == 5);
    polaris_backlight_poll(); check(false);

    // A panic/loader return cannot wait on the stopped lock owner.
    locked = true; hakios_polaris_backlight_quiesce();
    assert(locked && wled == 0x85 && polaris_power_request == 0x80000001u);
    locked = false; before = writes;
    hakios_polaris_backlight_set(0); polaris_backlight_poll();
    assert(writes == before && polaris_power_request == 0x80000001u);
    puts("PASS standby WLED: timed retries, rapid reversals, SPMI faults, stale work and loader quiesce");
}
'''

with tempfile.TemporaryDirectory() as d:
    binary = Path(d) / 'backlight'
    source = mock.replace('SELECTOR', selector) + tests
    subprocess.run(['clang', '-std=c11', '-O1', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I', headers, '-x', 'c', '-', '-o', binary],
                   input=source, text=True, check=True)
    subprocess.run([binary], cwd=d, check=True, timeout=5)
