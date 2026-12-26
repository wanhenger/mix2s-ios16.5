/* Native IOPM policy with a suspend-to-idle platform backend. The firmware
 * service CPU and kernel drivers stay available; this is not power collapse.
 * The root domain owns assertions, application notifications and transitions.
 * No display-off hook requests system sleep or bypasses an assertion. */
#include <IOKit/IOLocks.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSData.h>
#include <kern/thread.h>
#include <sys/sysctl.h>
extern "C" {
#include "../../bsd/sys/hakios.input.h"
}
extern "C" void hakios_touch_post(uint32_t, uint32_t, uint32_t, uint32_t);

extern "C" bool hakios_polaris_display_suspended(void);
extern "C" void hakios_tl(const char *, ...);
extern "C" bool hakios_native_cpus_park(unsigned generation);
extern "C" void hakios_native_cpus_resume(void);
extern "C" void hakios_native_cpus_display(unsigned asleep);

static IOLock *gNativeIdleLock;
static bool gNativeIdleEnabled, gNativeIdleActive;
static unsigned gNativeIdleGeneration, gNativeIdleReason;
static uint64_t gNativeIdleAlarm[3];
static unsigned gNativeIdleRelative;
static OSObject *gNativeIdleSettings;
static uint32_t gNativeIdleEntries, gNativeIdleWakes;
static thread_call_t gNativeIdleTestCall;
static uint64_t gNativeIdleTestStart;
static unsigned gNativeIdleTestStep;
static bool gNativeIdleTestRelease;
SYSCTL_DECL(_kern_hakios);
SYSCTL_UINT(_kern_hakios, OID_AUTO, native_sleep_entries, CTLFLAG_RD | CTLFLAG_LOCKED,
    &gNativeIdleEntries, 0, "Native IOPM suspend-to-idle entries");
SYSCTL_UINT(_kern_hakios, OID_AUTO, native_sleep_wakes, CTLFLAG_RD | CTLFLAG_LOCKED,
    &gNativeIdleWakes, 0, "Native IOPM suspend-to-idle wakes");

extern "C" void
hakios_native_idle_wake(unsigned reason)
{
    hakios_native_cpus_display(0);
    if (!gNativeIdleEnabled) return;
    IOLockLock(gNativeIdleLock);
    ++gNativeIdleGeneration;
    gNativeIdleReason = reason;
    IOLockWakeup(gNativeIdleLock, &gNativeIdleGeneration, false);
    IOLockUnlock(gNativeIdleLock);
}

extern "C" unsigned
hakios_native_idle_generation(void)
{
    if (!gNativeIdleEnabled) return 0;
    IOLockLock(gNativeIdleLock);
    unsigned generation = gNativeIdleGeneration;
    IOLockUnlock(gNativeIdleLock);
    return generation;
}

extern "C" bool
hakios_native_idle_wake_changed(unsigned generation)
{
    if (!gNativeIdleEnabled) return false;
    IOLockLock(gNativeIdleLock);
    bool changed = generation != gNativeIdleGeneration;
    IOLockUnlock(gNativeIdleLock);
    return changed;
}

static uint64_t
polarisCalendarSeconds(const IOPMCalendarStruct *c)
{
    if (c->year < 1970 || c->year > 2399 || c->month < 1 || c->month > 12 ||
        c->day < 1 || c->hour > 23 || c->minute > 59 || c->second > 59) return 0;
    static const unsigned days[] = {31,28,31,30,31,30,31,31,30,31,30,31};
    bool leap = c->year % 4 == 0 && (c->year % 100 != 0 || c->year % 400 == 0);
    if (c->day > days[c->month - 1] + (c->month == 2 && leap)) return 0;
    uint64_t total = 0;
    for (unsigned y = 1970; y < c->year; ++y)
        total += 365 + (y % 4 == 0 && (y % 100 != 0 || y % 400 == 0));
    for (unsigned m = 1; m < c->month; ++m) total += days[m - 1] + (m == 2 && leap);
    return ((total + c->day - 1) * 24 + c->hour) * 3600 + c->minute * 60 + c->second;
}

static IOReturn
polarisNativeIdleSetting(OSObject *, const OSSymbol *type, OSObject *value, uintptr_t)
{
    IOLockLock(gNativeIdleLock);
    IOReturn result = kIOReturnSuccess;
    if (type->isEqualTo(kIOPMSettingDebugWakeRelativeKey)) {
        OSNumber *n = OSDynamicCast(OSNumber, value);
        if (n) gNativeIdleRelative = n->unsigned32BitValue();
        else result = kIOReturnBadArgument;
        if (n) hakios_tl("native-idle: relative wake setting=%u seconds\n", gNativeIdleRelative);
    } else {
        unsigned slot = type->isEqualTo(kIOPMSettingAutoWakeCalendarKey) ? 0 :
            (type->isEqualTo(kIOPMSettingMaintenanceWakeCalendarKey) ? 1 : 2);
        OSData *d = OSDynamicCast(OSData, value);
        if (d && d->getLength() == sizeof(IOPMCalendarStruct)) {
            const IOPMCalendarStruct *c = (const IOPMCalendarStruct *)d->getBytesNoCopy();
            uint64_t seconds = polarisCalendarSeconds(c);
            if (!c->year || seconds) {
                gNativeIdleAlarm[slot] = seconds;
                hakios_tl("native-idle: calendar wake slot=%u utc=%llu\n", slot, seconds);
            }
            else result = kIOReturnBadArgument;
        } else result = kIOReturnBadArgument;
    }
    IOLockWakeup(gNativeIdleLock, &gNativeIdleGeneration, false);
    IOLockUnlock(gNativeIdleLock);
    return result;
}

/* A sleeping system suspends the user-space replay helper. Diagnostic key
 * edges must therefore originate in the kernel, like the real PMIC worker.
 * Production images never enable native_idle_test. */
static void
polarisNativeIdleTest(thread_call_param_t, thread_call_param_t)
{
    static const unsigned at[] = {50,65,80,95,275,290,350};
    uint64_t deadline;
    hakios_touch_post(gNativeIdleTestRelease ? HAKIOS_BUTTON_UP : HAKIOS_BUTTON_DOWN,
        HAKIOS_BUTTON_LOCK, 0, 0);
    hakios_tl("native-idle-test: key %s step=%u\n", gNativeIdleTestRelease ? "up" : "down", gNativeIdleTestStep);
    if (!gNativeIdleTestRelease) {
        gNativeIdleTestRelease = true;
        clock_interval_to_deadline(80, NSEC_PER_MSEC, &deadline);
    } else {
        gNativeIdleTestRelease = false;
        if (++gNativeIdleTestStep == sizeof(at) / sizeof(at[0])) return;
        nanoseconds_to_absolutetime((uint64_t)at[gNativeIdleTestStep] * NSEC_PER_SEC, &deadline);
        deadline += gNativeIdleTestStart;
    }
    thread_call_enter_delayed(gNativeIdleTestCall, deadline);
}

static void
polarisNativeIdleInit(IOService *provider)
{
    uint32_t enable = 0;
    if (!PE_parse_boot_argn("native_idle_sleep", &enable, sizeof(enable)) || enable != 1) return;
    gNativeIdleLock = IOLockAlloc();
    IOPMrootDomain *root = IOService::getPMRootDomain();
    if (!gNativeIdleLock || !root) return;
    const OSSymbol *settings[] = {
        OSSymbol::withCString(kIOPMSettingAutoWakeCalendarKey),
        OSSymbol::withCString(kIOPMSettingMaintenanceWakeCalendarKey),
        OSSymbol::withCString("SleepServiceWakeCalendarDate"),
        OSSymbol::withCString(kIOPMSettingDebugWakeRelativeKey), NULL
    };
    bool valid = true;
    for (unsigned i = 0; i < 4; ++i) valid = valid && settings[i];
    IOReturn ret = valid ? root->registerPMSettingController(settings, polarisNativeIdleSetting,
        provider, 0, &gNativeIdleSettings) : kIOReturnNoMemory;
    for (unsigned i = 0; i < 4; ++i) if (settings[i]) settings[i]->release();
    gNativeIdleEnabled = ret == kIOReturnSuccess;
    /* Diagnostic image only. Production has no automatic wake deadline. */
    (void)PE_parse_boot_argn("native_idle_wake_after", &gNativeIdleRelative, sizeof(gNativeIdleRelative));
    uint32_t test = 0;
    if (gNativeIdleEnabled && PE_parse_boot_argn("native_idle_test", &test, sizeof(test)) && test == 1) {
        gNativeIdleTestCall = thread_call_allocate(polarisNativeIdleTest, NULL);
        if (gNativeIdleTestCall) {
            uint64_t deadline;
            gNativeIdleTestStart = mach_absolute_time();
            clock_interval_to_deadline(50, NSEC_PER_SEC, &deadline);
            thread_call_enter_delayed(gNativeIdleTestCall, deadline);
        }
    }
    provider->setProperty("PlatformSleepMode", gNativeIdleEnabled ? "suspend-to-idle" : "unavailable");
    hakios_tl("native-idle: IOPM platform backend ready=%u; retained kernel/firmware services\n",
        gNativeIdleEnabled);
}

static void
polarisNativeIdleSleep(IOService *provider)
{
    /* A native demand sleep on an active display is declined by the platform.
     * Never enter the incomplete IOCPUSleepKernel path on this board. */
    if (!gNativeIdleEnabled || !hakios_polaris_display_suspended()) {
        hakios_tl("native-idle: platform entry cancelled (backend/display not ready)\n");
        return;
    }
    IOLockLock(gNativeIdleLock);
    unsigned generation = gNativeIdleGeneration;
    uint64_t relative = 0;
    if (gNativeIdleRelative) clock_interval_to_deadline(gNativeIdleRelative, NSEC_PER_SEC, &relative);
    gNativeIdleRelative = 0;
    gNativeIdleActive = true;
    gNativeIdleReason = 0;
    ++gNativeIdleEntries;
    IOPMrootDomain *root = IOService::getPMRootDomain();
    /* Match IOCPUSleepKernel: the transition watchdog must not mistake time
     * spent asleep for a driver which failed to acknowledge a transition. */
    if (root) root->stop_watchdog_timer();
    hakios_tl("native-idle: IOPM sleep enter=%u\n", gNativeIdleEntries);
    IOLockUnlock(gNativeIdleLock);
    bool parked = hakios_native_cpus_park(generation);
    IOLockLock(gNativeIdleLock);
    if (!parked) {
        gNativeIdleReason = 5;
        ++gNativeIdleGeneration;
    }
    while (generation == gNativeIdleGeneration) {
        uint64_t deadline = relative;
        clock_sec_t seconds;
        clock_usec_t microseconds;
        clock_get_calendar_microtime(&seconds, &microseconds);
        unsigned alarm = 3;
        for (unsigned i = 0; i < 3; ++i) {
            if (!gNativeIdleAlarm[i]) continue;
            uint64_t candidate;
            uint64_t now = mach_absolute_time();
            uint64_t ns = gNativeIdleAlarm[i] > seconds ?
                (gNativeIdleAlarm[i] - seconds) * NSEC_PER_SEC - microseconds * 1000ULL : 0;
            nanoseconds_to_absolutetime(ns, &candidate);
            candidate += now;
            if (!deadline || candidate < deadline) { deadline = candidate; alarm = i; }
        }
        if (deadline && mach_absolute_time() >= deadline) {
            if (alarm < 3) gNativeIdleAlarm[alarm] = 0;
            gNativeIdleReason = alarm == 1 || alarm == 2 ? 4 : 3;
            break;
        }
        if (deadline) IOLockSleepDeadline(gNativeIdleLock, &gNativeIdleGeneration, deadline, THREAD_UNINT);
        else IOLockSleep(gNativeIdleLock, &gNativeIdleGeneration, THREAD_UNINT);
    }
    unsigned reason = gNativeIdleReason;
    gNativeIdleActive = false;
    ++gNativeIdleWakes;
    IOLockUnlock(gNativeIdleLock);
    hakios_native_cpus_resume();
    const char *name = reason == 1 ? "PowerButton" : reason == 2 ? "Display" : reason == 5 ? "CPUFailure" : "RTC";
    if (root) {
        root->start_watchdog_timer();
        root->setProperty(kIOPMRootDomainWakeTypeKey, reason == 4 ? "Maintenance" : "User");
        root->claimSystemWakeEvent(provider, kIOPMWakeEventSource, name, NULL);
    }
    hakios_tl("native-idle: IOPM wake=%u reason=%s\n", gNativeIdleWakes, name);
}
