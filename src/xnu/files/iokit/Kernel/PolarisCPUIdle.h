/* Native scheduler hotplug + PSCI, with hardware OFF/ON verification.
 * The kernel boot CPU and the firmware service CPU are never powered off. */
#include <kern/sched_prim.h>
#include <kern/processor.h>

extern "C" {
kern_return_t processor_start(processor_t);
kern_return_t processor_exit(processor_t);
processor_t thread_bind(processor_t);
int64_t psci_smp_affinity_state(int);
bool gic_v3_idle_routes_begin(uint32_t);
void gic_v3_idle_routes_end(void);
bool gic_v3_cpu_is_ready(int);
bool hakios_native_idle_wake_changed(unsigned);
unsigned hakios_native_idle_generation(void);
}

static IOCPU *gNativeCPUs[MAX_CPUS];
static uint64_t gNativeCPUParked;
static processor_t gNativeCPUPreviousBinding;
static bool gNativeCPUBound, gNativeCPURoutes, gNativeCPUFailed;
static unsigned gNativeCPUOnlineBefore;

static bool
polarisCPUWaitState(int cpu, int64_t wanted)
{
    uint64_t deadline;
    clock_interval_to_deadline(250, NSEC_PER_MSEC, &deadline);
    do {
        int64_t state = psci_smp_affinity_state(cpu);
        if (state == wanted && (wanted != 0 || gic_v3_cpu_is_ready(cpu))) return true;
        if (state < 0) return false;
        delay_for_interval(1, NSEC_PER_MSEC);
    } while (mach_absolute_time() < deadline);
    return false;
}

static void
polarisCPURestore(void)
{
    if (!gNativeCPUBound) return;
    bool restored = true;
    for (unsigned i = 0; i < MAX_CPUS && i < 64; ++i) {
        if (!(gNativeCPUParked & (1ULL << i))) continue;
        kern_return_t ret = processor_start(gNativeCPUs[i]->getMachProcessor());
        bool on = ret == KERN_SUCCESS && gNativeCPUs[i]->getCPUState() == kIOCPUStateRunning &&
            polarisCPUWaitState((int)i, 0);
        hakios_tl("native-cpus: resume cpu=%u result=%d firmware-on=%u irq-ready=%u\n",
            i, ret, psci_smp_affinity_state((int)i) == 0, gic_v3_cpu_is_ready((int)i));
        if (on) gNativeCPUParked &= ~(1ULL << i);
        else restored = false;
    }
    /* Never route an interrupt back to a CPU that failed to rejoin. */
    if (restored && gNativeCPURoutes) {
        gic_v3_idle_routes_end();
        gNativeCPURoutes = false;
    }
    if (restored) {
        thread_bind(gNativeCPUPreviousBinding);
        gNativeCPUBound = false;
    } else {
        gNativeCPUFailed = true;
    }
    hakios_tl("native-cpus: restored=%u online=%u expected=%u pending=%#llx\n",
        restored, processor_avail_count, gNativeCPUOnlineBefore, gNativeCPUParked);
}

static bool
polarisCPUQuiesce(unsigned generation)
{
    uint32_t enable = 0, limit = 64;
    if (!PE_parse_boot_argn("native_idle_park", &enable, sizeof(enable)) || enable != 1) return true;
    if (gNativeCPUFailed && !gNativeCPUBound) return true; /* retained-core fallback */
    if (gNativeCPUBound) return false;
    (void)PE_parse_boot_argn("native_idle_park_count", &limit, sizeof(limit));
    IOCPU *boot = gNativeCPUs[master_cpu];
    if (!boot || !limit) return false;
    gNativeCPUOnlineBefore = processor_avail_count;
    gNativeCPUPreviousBinding = thread_bind(boot->getMachProcessor());
    gNativeCPUBound = true;
    thread_block(THREAD_CONTINUE_NULL);
    if (cpu_number() != master_cpu) goto fail;
    gNativeCPURoutes = gic_v3_idle_routes_begin(ml_get_topology_info()->cpus[master_cpu].phys_id);
    if (!gNativeCPURoutes) goto fail;
    for (unsigned i = 0, count = 0; i < MAX_CPUS && i < 64 && count < limit; ++i) {
        IOCPU *cpu = gNativeCPUs[i];
        if (!cpu || i == (unsigned)master_cpu || cpu->getCPUState() != kIOCPUStateRunning) continue;
        if (hakios_native_idle_wake_changed(generation)) goto cancel;
        hakios_tl("native-cpus: offline begin cpu=%u\n", i);
        kern_return_t ret = processor_exit(cpu->getMachProcessor());
        /* Record scheduler-offline CPUs even if firmware verification fails,
         * so every successful native shutdown is included in rollback. */
        if (cpu->getCPUState() == kIOCPUStateStopped) gNativeCPUParked |= 1ULL << i;
        if (ret != KERN_SUCCESS || !(gNativeCPUParked & (1ULL << i)) || !polarisCPUWaitState((int)i, 1)) {
            hakios_tl("native-cpus: offline failed cpu=%u result=%d firmware=%lld\n",
                i, ret, psci_smp_affinity_state((int)i));
            goto fail;
        }
        ++count;
        hakios_tl("native-cpus: offline cpu=%u firmware-off=1\n", i);
    }
    hakios_tl("native-cpus: parked=%#llx online=%u before=%u keeper=%d\n",
        gNativeCPUParked, processor_avail_count, gNativeCPUOnlineBefore, master_cpu);
    return true;
cancel:
    hakios_tl("native-cpus: wake arrived during offline; rolling back\n");
    polarisCPURestore();
    return true;
fail:
    polarisCPURestore();
    gNativeCPUFailed = true;
    return false;
}

/* One persistent kernel worker owns the thread binding and every CPU state
 * transition. Display-off hotplug does not put applications to sleep and is
 * independent of system-sleep assertions. Native system sleep uses the same
 * worker synchronously, so display and power-policy transitions cannot race. */
static IOLock *gNativeCPURequestLock;
static bool gNativeCPUWorkerReady, gNativeCPUDesired, gNativeCPUPending;
static unsigned gNativeCPURequest, gNativeCPUCompleted, gNativeCPUGeneration;
static bool gNativeCPUResult = true;

static void
polarisCPUWorker(void *, wait_result_t)
{
    IOLockLock(gNativeCPURequestLock);
    for (;;) {
        while (!gNativeCPUPending)
            IOLockSleep(gNativeCPURequestLock, &gNativeCPURequest, THREAD_UNINT);
        unsigned request = gNativeCPURequest, generation = gNativeCPUGeneration;
        bool park = gNativeCPUDesired;
        gNativeCPUPending = false;
        IOLockUnlock(gNativeCPURequestLock);
        bool result;
        /* Initial state capture can race a display edge. Recheck hardware
         * before taking CPUs away from a display which is already awake. */
        bool parkDisplay = park && hakios_polaris_display_suspended();
        if (parkDisplay) result = gNativeCPUBound ? !gNativeCPUFailed : polarisCPUQuiesce(generation);
        else { polarisCPURestore(); result = !gNativeCPUBound; }
        IOLockLock(gNativeCPURequestLock);
        if (request == gNativeCPURequest && park && !parkDisplay) gNativeCPUDesired = false;
        gNativeCPUCompleted = request;
        gNativeCPUResult = result;
        IOLockWakeup(gNativeCPURequestLock, &gNativeCPUCompleted, false);
        if (request != gNativeCPURequest) gNativeCPUPending = true;
    }
}

static bool
polarisCPURequest(bool park, unsigned generation, bool wait, bool refresh = false)
{
    if (!__atomic_load_n(&gNativeCPUWorkerReady, __ATOMIC_ACQUIRE)) return true;
    IOLockLock(gNativeCPURequestLock);
    if (refresh || gNativeCPUDesired != park || gNativeCPURequest == 0) {
        gNativeCPUDesired = park;
        gNativeCPUGeneration = generation;
        ++gNativeCPURequest;
        gNativeCPUPending = true;
        IOLockWakeup(gNativeCPURequestLock, &gNativeCPURequest, false);
    }
    unsigned request = gNativeCPURequest;
    while (wait && gNativeCPUCompleted < request)
        IOLockSleep(gNativeCPURequestLock, &gNativeCPUCompleted, THREAD_UNINT);
    bool result = !wait || gNativeCPUResult;
    IOLockUnlock(gNativeCPURequestLock);
    return result;
}

extern "C" void
hakios_native_cpus_display(unsigned asleep)
{
    (void)polarisCPURequest(asleep != 0, hakios_native_idle_generation(), false, true);
}

extern "C" bool
hakios_native_cpus_park(unsigned generation)
{
    return polarisCPURequest(true, generation, true);
}

extern "C" void
hakios_native_cpus_resume(void)
{
    (void)polarisCPURequest(false, hakios_native_idle_generation(), true);
}

static void
polarisCPUIdleInit(void)
{
    uint32_t enable = 0;
    if (gNativeCPURequestLock || !PE_parse_boot_argn("native_idle_park", &enable, sizeof(enable)) || enable != 1) return;
    gNativeCPURequestLock = IOLockAlloc();
    if (!gNativeCPURequestLock) return;
    thread_t worker;
    if (kernel_thread_start(polarisCPUWorker, NULL, &worker) != KERN_SUCCESS) return;
    thread_deallocate(worker);
    __atomic_store_n(&gNativeCPUWorkerReady, true, __ATOMIC_RELEASE);
    hakios_tl("native-cpus: native display hotplug worker ready\n");
    hakios_native_cpus_display(hakios_polaris_display_suspended());
}
