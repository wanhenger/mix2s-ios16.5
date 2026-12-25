#!/usr/bin/env python3
"""Exercise the production Polaris governor and scheduler preference with fake XNU state."""
from pathlib import Path
import subprocess
import tempfile


overlay = Path(__file__).resolve().parents[3]
driver = (overlay / "drivers/power/hakios.cpufreq.c").read_text()
driver = driver[driver.index("#define OSM_LITTLE_PHYS"):driver.index("\nvoid\nhakios_cpufreq_init(void)")]
driver = driver.replace('__asm__ volatile ("dsb sy" ::: "memory");', '__sync_synchronize();')
patch = (overlay / "xnu/polaris-standby-sched.patch").read_text()
added = "\n".join(line[1:] for line in patch.splitlines() if line.startswith("+") and not line.startswith("+++"))
start = added.index("bool sched_polaris_standby;")
end = added.index("\n}", added.index("polaris_idle_little(", start)) + 2
helpers = added[start:end]
# Exercise the actual handoff and idle check, including the redirection IPI.
start = added.index("processor_t little = polaris_idle_little(")
dispatch = added[start:added.index("\n\t}", start) + 3]
start = added.index("bool polaris_directed =")
handoff = added[start:added.index("cpumap_t idle_primaries =", start)]
start = added.index("cpumap_t idle_primaries =")
idle_check = added[start:added.index("needs_smt_rebalance =", start)]
start = added.index("if (polaris_redirect) {")
send_ipi = added[start:added.index("\n\t\t}", start) + 4]
cancel = next(line for line in added.splitlines() if "polaris_dispatch_pending[active_processor" in line)
assert patch.index("polaris_take_dispatch(processor);") < patch.index("Bound threads are dispatched")
assert patch.index("SCHED(processor_balance)(processor, pset);") < patch.index("sched_ipi_perform(polaris_redirect")

mock = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define MAX_CPUS 8
#define MIN(a,b) ((a)<(b)?(a):(b))
#define XO_KHZ 19200
#define ALTERNATE_KHZ 300000
#define NSEC_PER_MSEC 1000000
#define SYSCTL_DECL(...)
#define SYSCTL_INT(...)
#define __unused __attribute__((unused))
#define os_atomic_load(p,order) __atomic_load_n(p,__ATOMIC_SEQ_CST)
#define os_atomic_store(p,v,order) __atomic_store_n(p,v,__ATOMIC_SEQ_CST)
#define os_atomic_xchg(p,v,order) __atomic_exchange_n(p,v,__ATOMIC_SEQ_CST)

typedef uintptr_t vm_offset_t;
typedef struct { unsigned num_cpus; struct { unsigned phys_id; } cpus[MAX_CPUS]; } ml_topology_info_t;
static ml_topology_info_t topology;
static uint32_t little[0x1400/4], big[0x1400/4], sensors[0x200/4];
static uint64_t now = 1000000000, idle[MAX_CPUS];
static bool dark, inject_touch, wake_during_write;
bool hakios_polaris_display_suspended(void) { return dark; }
void hakios_cpufreq_touch(void);
static const ml_topology_info_t *ml_get_topology_info(void) { return &topology; }
static bool ml_cpu_idle_time(int cpu, uint64_t *value) {
    assert(cpu >= 0 && cpu < topology.num_cpus);
    *value = idle[cpu];
    return true;
}
static void tell(const char *fmt, ...) {}
static uint64_t mach_absolute_time(void) { return now; }
static void clock_interval_to_deadline(unsigned n, unsigned unit, uint64_t *d) {
    *d = now + (uint64_t)n * unit;
}
static void delay_for_interval(unsigned n, unsigned unit) {
    /* osm_set reads the hardware request back after this delay. */
    if (wake_during_write) {
        wake_during_write = false;
        dark = false;
    }
}
static bool PE_parse_boot_argn(const char *name, void *value, unsigned size) {
    if (strcmp(name, "cpufreq_touch")) return false;
    assert(size == sizeof(uint32_t));
    *(uint32_t *)value = 1;
    return true;
}
static vm_offset_t ml_io_map(vm_offset_t pa, unsigned size) {
    if (pa == 0x17d43000) return (uintptr_t)little;
    if (pa == 0x17d45800) return (uintptr_t)big;
    assert(pa == 0xc263000);
    return (uintptr_t)sensors;
}

typedef void *thread_call_param_t;
typedef void (*thread_call_func_t)(void *, void *);
typedef struct call { thread_call_func_t fn; uint64_t deadline; } *thread_call_t;
enum { THREAD_CALL_PRIORITY_HIGH = 0, THREAD_CALL_OPTIONS_ONCE = 1 };
static thread_call_t thread_call_allocate_with_options(thread_call_func_t fn, void *arg,
                                                       int priority, unsigned opts) {
    static struct call worker;
    assert(arg == NULL && priority == THREAD_CALL_PRIORITY_HIGH && opts == THREAD_CALL_OPTIONS_ONCE);
    worker.fn = fn;
    return &worker;
}
static void thread_call_enter(thread_call_t call) { call->deadline = now; }
static void thread_call_enter_delayed(thread_call_t call, uint64_t deadline) {
    /* XNU's ONCE call serializes execution, but the last enqueue wins. Force
     * a new touch between govSample() and the periodic enqueue taking effect. */
    if (inject_touch) {
        inject_touch = false;
        hakios_cpufreq_touch();
        assert(call->deadline == now);
    }
    call->deadline = deadline;
}

#define NSEC_PER_SEC 1000000000ULL
static void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *out) { *out = ns; }
enum { BASEPRI_FOREGROUND = 47, BASEPRI_RTQUEUES = 97, PROCESSOR_IDLE = 0,
       PROCESSOR_DISPATCHING, PROCESSOR_RUNNING };
typedef struct processor {
    struct processor *processor_primary;
    int cpu_id, state, current_pri;
    bool no_smt;
} *processor_t;
typedef struct thread {
    int sched_pri, base_pri;
    processor_t bound_processor;
    bool no_smt;
} *thread_t;
typedef struct pset {
    uint64_t cpu_state_map[1], primary_map, recommended_bitmask, cpu_available_map;
    uint64_t pending_AST_URGENT_cpu_mask, pending_AST_PREEMPT_cpu_mask;
    unsigned rt;
} *processor_set_t;
#define PROCESSOR_NULL NULL
#define THREAD_NULL NULL
#define BIT(i) (1ULL << (i))
#define TRUE 1
#define SCHED(op) mock_##op
typedef uint64_t cpumap_t;
typedef enum { SCHED_IPI_NONE, SCHED_IPI_IDLE, SCHED_IPI_EVENT_REBALANCE } sched_ipi_type_t;
static int shared_priority;
static processor_t signaled;
static bool mock_processor_queue_has_priority(processor_t p, int pri, bool gte) {
    assert(p && gte && pri == BASEPRI_FOREGROUND);
    return shared_priority >= pri;
}
static sched_ipi_type_t sched_ipi_action(processor_t target, thread_t t, sched_ipi_type_t event) {
    assert(!t && target->processor_primary == target && target->state == PROCESSOR_IDLE);
    assert(event == SCHED_IPI_EVENT_REBALANCE && signaled == NULL);
    return SCHED_IPI_IDLE;
}
static void sched_ipi_perform(processor_t target, sched_ipi_type_t type) {
    assert(!signaled && type == SCHED_IPI_IDLE);
    signaled = target;
}
static bool sched_slow_secondaries;
static processor_t processor_array[MAX_CPUS];
static unsigned rt_runq_count(processor_set_t set) { return set->rt; }
static bool thread_no_smt(thread_t t) { return t->no_smt; }
static bool processor_active_thread_no_smt(processor_t p) { return p->no_smt; }
static int lsb_first(uint64_t mask) { return mask ? __builtin_ctzll(mask) : -1; }
static int lsb_next(uint64_t mask, int cpu) { return lsb_first(mask & ~((BIT(cpu) << 1) - 1)); }
"""

tests = r"""
static processor_t choose(processor_set_t pset, thread_t thread) {
    CHOOSE_BODY
    return processor_array[0];  /* sentinel for continuing the ordinary XNU search */
}

static bool can_run(processor_set_t pset, processor_t processor, thread_t thread, bool bound_or_rt) {
    TAKE_BODY
    if (bound_or_rt) return true;
    IDLE_BODY
        SEND_BODY
        return false;
    }
    return true;
}

static void cancel_dispatch(processor_t active_processor) {
    CANCEL_BODY
    active_processor->state = PROCESSOR_IDLE;
}

static void check_selection(void) {
    static struct processor cpus[7];
    for (int cpu = 0; cpu < 7; cpu++) {
        processor_array[cpu] = &cpus[cpu];
        cpus[cpu].cpu_id = cpu;
        // XNU pairs logical LITTLE 4,5,6 with big 3,2,1; boot CPU 0 stands alone.
        cpus[cpu].processor_primary = &cpus[cpu < 4 ? cpu : 7-cpu];
    }
    struct pset s = { .cpu_state_map = {0x7f}, .primary_map = 0xf,
        .recommended_bitmask = 0x7f, .cpu_available_map = 0x7f };
    struct thread t = { .base_pri = 31, .sched_pri = 31 };
    #define EXPECT(cpu) assert(choose(&s, &t) == &cpus[cpu])
    assert(polaris_quiet());
    EXPECT(4);
    // Only eligible, idle secondaries with no pending urgent/preempt ASTs.
    s.cpu_state_map[0] &= ~BIT(4);
    EXPECT(5);
    s.cpu_available_map &= ~BIT(5);
    EXPECT(6);
    s.recommended_bitmask &= ~BIT(6);
    EXPECT(0);
    s.cpu_available_map = s.recommended_bitmask = s.cpu_state_map[0] = 0x7f;
    s.pending_AST_URGENT_cpu_mask = BIT(4);
    s.pending_AST_PREEMPT_cpu_mask = BIT(5);
    EXPECT(6);
    s.pending_AST_URGENT_cpu_mask |= BIT(6);
    EXPECT(0);
    s.pending_AST_URGENT_cpu_mask = s.pending_AST_PREEMPT_cpu_mask = 0;
    s.cpu_state_map[0] = s.primary_map;
    EXPECT(0);
    s.cpu_state_map[0] = 0x7f;

    // Respect the sibling, thread affinity, and both priority fields.
    cpus[3].current_pri = BASEPRI_RTQUEUES;
    cpus[2].no_smt = true;
    EXPECT(6);
    cpus[1].current_pri = BASEPRI_RTQUEUES + 1;
    EXPECT(0);
    cpus[3].current_pri = BASEPRI_RTQUEUES - 1;
    EXPECT(4);
    t.no_smt = true; EXPECT(0); t.no_smt = false;
    s.rt = 1; EXPECT(0); s.rt = 0;
    t.bound_processor = &cpus[5]; EXPECT(0); t.bound_processor = NULL;
    t.sched_pri = BASEPRI_RTQUEUES; EXPECT(0);
    t.sched_pri = BASEPRI_FOREGROUND; EXPECT(0);
    t.sched_pri--; EXPECT(4);
    t.base_pri = BASEPRI_FOREGROUND; EXPECT(0);
    t.base_pri--; EXPECT(4);
    sched_slow_secondaries = false; EXPECT(0); sched_slow_secondaries = true;
    dark = false; EXPECT(0); dark = true;  // wake before the next timer tick
    sched_polaris_standby = false; EXPECT(0); sched_polaris_standby = true;
    memset(polaris_dispatch_pending, 0, sizeof(polaris_dispatch_pending));
    processor_t p = &cpus[4], other = &cpus[5];
    t.sched_pri = t.base_pri = 31;
    shared_priority = BASEPRI_FOREGROUND;
    EXPECT(0);  // Clutch already has high priority work on the shared queue
    shared_priority--;
    EXPECT(4);
    dark = false;
    p->state = other->state = PROCESSOR_DISPATCHING;
    assert(!can_run(&s, other, &t, false));  // another CPU can't spend the token
    assert(can_run(&s, p, &t, false));       // exactly one directed wake survives unblank
    assert(!can_run(&s, p, &t, false));
    assert(!signaled);
    for (int state = PROCESSOR_IDLE; state <= PROCESSOR_RUNNING; ++state) {
        p->state = state;
        assert(!can_run(&s, p, &t, false));  // unchanged ordinary awake path
        s.cpu_state_map[0] &= ~s.primary_map;
        assert(can_run(&s, p, &t, false));   // no idle primary, native fallback
        s.cpu_state_map[0] |= s.primary_map;
    }
    dark = true;
    assert(can_run(&s, p, &t, false));  // quiet running background thread
    t.base_pri = BASEPRI_FOREGROUND;
    assert(!can_run(&s, p, &t, false));
    t.base_pri = 31;
    p->state = PROCESSOR_DISPATCHING;
    assert(!can_run(&s, p, &t, false));  // ordinary dispatch while quiet
    p->state = PROCESSOR_IDLE;
    EXPECT(4);
    p->state = PROCESSOR_DISPATCHING;
    cancel_dispatch(p);
    p->state = PROCESSOR_DISPATCHING;
    assert(!can_run(&s, p, &t, false));
    p->state = PROCESSOR_IDLE;
    EXPECT(4);
    p->state = PROCESSOR_DISPATCHING;
    assert(can_run(&s, p, &t, true));   // diverted to RT/bound on wake
    assert(!can_run(&s, p, &t, false));
    p->state = PROCESSOR_IDLE;
    EXPECT(4);
    p->state = PROCESSOR_DISPATCHING;
    shared_priority = BASEPRI_FOREGROUND;  // arrived between choice and dequeue
    dark = false;
    assert(!signaled && !can_run(&s, p, &t, false));
    assert(signaled == &cpus[0]);
    signaled = NULL;
    assert(!can_run(&s, p, &t, false) && !signaled);
    shared_priority = 0;
    dark = true;
    puts("PASS Polaris one-shot dispatch, awake policy, cancellation, RT/bound and Clutch priority race");
    #undef EXPECT
}

static void check_dwell(void) {
    sched_slow_secondaries = dark = true;
    govLoad[1] = 22;
    govPlacement(true);
    now += 3 * NSEC_PER_SEC - 1;
    govPlacement(true);
    assert(!polaris_quiet());
    govLoad[0] = 23;  // even one cluster above the entry threshold restarts dwell
    govPlacement(true);
    govLoad[0] = 22;
    govPlacement(true);
    now += 3 * NSEC_PER_SEC - 1;
    govPlacement(true);
    assert(!polaris_quiet());
    now++;
    govPlacement(true);
    check_selection();
    govLoad[0] = 59;
    govPlacement(true);
    assert(polaris_quiet());
    govLoad[1] = 60;
    govPlacement(true);
    assert(!sched_polaris_standby && !govQuietSince);
    govLoad[0] = govLoad[1] = 0;
    dark = false;
    govPlacement(false);
}

static void check_ticks(void) {
    assert(!sched_polaris_standby);
    dark = true;
    sample(30, 5, 0);
    assert(!sched_polaris_standby);  // 2.9 s since the first sleeping tick
    run_tick(5, 0);
    assert(polaris_quiet());
    expect_mhz(825, 300);
    sample(8, 40, 0);
    assert(polaris_quiet() && govLoad[1] > 22);
    sample(8, 0, 100);
    assert(!sched_polaris_standby && govLoad[0] >= 60);
    sample(45, 0, 5);
    assert(polaris_quiet());
    sample(8, 100, 0);
    assert(!sched_polaris_standby && govLoad[1] >= 60);
    sample(45, 5, 0);
    assert(polaris_quiet());
    temperature(950);
    run_tick(5, 0);
    assert(!govCap[0] && !govCap[1]);
    expect_mhz(825, 300);
    memset(sensors, 0, sizeof(sensors));
    sample(10, 5, 0);
    assert(govSensorFault && !sched_polaris_standby && !govQuietSince);
    temperature(400);
    sample(30, 5, 0);
    assert(!govSensorFault && !sched_polaris_standby);
    run_tick(5, 0);
    assert(polaris_quiet());
    dark = false;
    assert(!polaris_quiet());
    run_tick(5, 0);
    assert(!sched_polaris_standby && !govQuietSince);
    expect_mhz(1612, 576);
    puts("PASS Polaris placement: dwell, load hysteresis, wake, thermal caps, sensor recovery, "
         "idle CPU eligibility, AST, bound, foreground, no-SMT and RT exclusions");
}
""".replace("CHOOSE_BODY", dispatch).replace("TAKE_BODY", handoff).replace(
    "IDLE_BODY", idle_check).replace("SEND_BODY", send_ipi).replace("CANCEL_BODY", cancel)

baseline_tests = r"""
static void temperature(unsigned tenths) {
    for (unsigned i = 0; i < sizeof(cpu_sensors)/sizeof(cpu_sensors[0]); i++)
        sensors[TSENS_STATUS(cpu_sensors[i])/4] = TSENS_VALID | tenths;
}
static void run_tick(unsigned big_busy, unsigned little_busy) {
    uint64_t delta = govCall->deadline - now;
    assert(delta == 0 || delta == 100 * NSEC_PER_MSEC);
    now += delta;
    /* Only one core per cluster is busy. XNU logical 0..6 map to physical
     * 7..1. Core 0 belongs to the loader and is not in the idle counters. */
    for (unsigned i = 0; i < topology.num_cpus; i++) {
        unsigned busy = i == 1 ? big_busy : i == 5 ? little_busy : 0;
        idle[i] += delta * (100 - busy) / 100;
    }
    govCall->deadline = UINT64_MAX;
    govCall->fn(NULL, NULL);
    assert(govCall->deadline == now || govCall->deadline == now + 100 * NSEC_PER_MSEC);
    assert(osm[0].row == little[OSM_PERF_STATE/4] && osm[1].row == big[OSM_PERF_STATE/4]);
    assert(osm[0].row <= govCap[0] && osm[1].row <= govCap[1]);
}
static void sample(unsigned n, unsigned big_busy, unsigned little_busy) {
    while (n--) run_tick(big_busy, little_busy);
}
static void expect_mhz(int b, int l) {
    assert(cpu_big_mhz_value == b && cpu_little_mhz_value == l);
}
int main(void) {
    topology.num_cpus = 7;
    for (unsigned i = 0; i < 7; i++) topology.cpus[i].phys_id = (7-i) << 8;
    /* Representative LUT subset, including the Polaris endpoints, awake
     * floors, and the repeated final entry that terminates the hardware LUT. */
    const unsigned little_mult[] = {0, 21, 25, 30, 40, 60, 80, 92, 92};
    const unsigned big_mult[] = {43, 50, 62, 75, 84, 95, 125, 146, 146};
    for (unsigned i = 0; i < 9; i++) {
        unsigned off = (OSM_LUT + i*OSM_LUT_STRIDE)/4;
        little[off] = i ? 0x40000000 | little_mult[i] : 0x100;
        big[off] = 0x40000000 | big_mult[i];
    }
    temperature(400);
    osm_cpufreq(3, 4);
    assert(osm[0].rows == 8 && osm[1].rows == 8);
    govStart();
    assert(govOn && govTouchBoost && govCall && govMs == 100);
    sample(10, 5, 0);
    expect_mhz(1612, 576);

    inject_touch = true;
    run_tick(5, 0);
    assert(!inject_touch && govCall->deadline == now);
    run_tick(5, 0);
    expect_mhz(2803, 1766);
    assert(govCall->deadline > now);
    dark = true;
    run_tick(5, 0);
    expect_mhz(825, 300);
    assert(govTouchUntil == 0);
    hakios_cpufreq_touch();
    assert(govCall->deadline > now && govTouchUntil == 0);
    dark = false;
    run_tick(5, 0);
    /* Still inside the original 400 ms burst. Wake must not revive it. */
    expect_mhz(1612, 576);
    hakios_cpufreq_touch();
    assert(govCall->deadline == now);
    run_tick(5, 0);
    expect_mhz(2803, 1766);
    sample(2, 5, 0);
    hakios_cpufreq_touch();
    assert(govCall->deadline > now); /* Coalesce another move in this burst. */
    sample(3, 5, 0);
    expect_mhz(2803, 1766);
    sample(6, 5, 0);
    expect_mhz(1612, 576);

    /* A wake between the big and little writes must leave this sample
     * internally consistent. Both floors return on the following tick. */
    dark = wake_during_write = true;
    run_tick(5, 0);
    assert(!wake_during_write && !dark);
    expect_mhz(825, 300);
    run_tick(5, 0);
    expect_mhz(1612, 576);

    dark = true;
    sample(20, 100, 0);
    expect_mhz(2803, 300);
    sample(20, 0, 100);
    expect_mhz(825, 1766);
    sample(20, 100, 100);
    expect_mhz(2803, 1766);
    temperature(950);
    run_tick(100, 100);
    expect_mhz(825, 300);
    dark = false;
    temperature(830);
    hakios_cpufreq_touch();
    sample(3, 100, 100);
    expect_mhz(825, 300);
    temperature(400);
    sample(20, 100, 100);
    expect_mhz(2803, 1766);
    memset(sensors, 0, sizeof(sensors));
    sample(9, 100, 100);
    assert(!govSensorFault);
    run_tick(100, 100);
    assert(govSensorFault);
    expect_mhz(825, 300);
    puts("PASS standby OSM: awake/dark floors, independent load, serialized touch race, "
         "boost cancellation and expiry, thermal priority and sensor loss");
}
"""
helpers_end = baseline_tests.index("int main(void) {")
main = baseline_tests[helpers_end:].replace("int main(void) {", "int main(void) {\n    check_dwell();", 1)
start = main.index("    inject_touch = true;")
main = main[:start] + "    check_ticks();\n" + main[start:]
# The pwr03 fixture requests a full dual-cluster boost on three idle
# touch ticks. Change only those expectations, keeping the busy tests.
cut = main.index("    /* A wake between the big and little writes")
assert main[:cut].count("expect_mhz(2803, 1766);") == 3
main = main[:cut].replace("expect_mhz(2803, 1766);", "expect_mhz(2803, 576);") + r"""
    for (int i = 0; i < 20; ++i) {
        hakios_cpufreq_touch();
        run_tick(5, 0);
        expect_mhz(2803, 576);
    }
    for (int i = 0; i < 20; ++i) {
        hakios_cpufreq_touch();
        run_tick(5, 100);
    }
    expect_mhz(2803, 1766);
    sample(20, 5, 0);
    expect_mhz(1612, 576);
    puts("PASS interactive boost: idle little cluster stays at floor, busy little cluster reaches top");
""" + main[cut:]
with tempfile.TemporaryDirectory() as tmp:
    source = Path(tmp) / "placement.c"
    binary = source.with_suffix("")
    source.write_text(mock + helpers + "\n" + driver + baseline_tests[:helpers_end] + tests + main)
    subprocess.run(["clang", "-std=c11", "-O1", "-Wall", "-Werror", "-fsanitize=address,undefined",
                    str(source), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], cwd=tmp, check=True)
