/*
 * /dev/hakios-touch: a queue of touch samples (see sys/hakios.input.h).
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <miscfs/devfs/devfs.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/hakios.input.h>
#include <sys/systm.h>
#include <sys/sysctl.h>
#include <sys/uio.h>
#include <pexpert/pexpert.h>

#define TOUCH_QUEUE     512             /* records; a power of two */

/*
 * Boot-arg touch_lat=1: for measuring how long a touch takes to reach the panel, a line for every
 * sample posted ("tl: p TYPE FINGER X Y at US", the time in microseconds of mach_absolute_time),
 * to be matched with the window server's lines about reading it (userland/src/inject.c), drawing
 * (eagl.c) and the display driver's about the frame (MiniIOMobileFramebuffer.cpp): see
 * tools/latency.py.
 */
static uint32_t touch_lat = 2;          /* 2: not yet looked up */

extern void loader_log_line(const char *line);

/*
 * A "tl:" line, for the kernel's drivers: into the loader's log as it is written -- the kernel's own
 * log keeps only the last of a run, and a live look at the loader's (XL_FOLLOW) then misses nothing.
 */
void hakios_tl(const char *format, ...) __printflike(1, 2);

void
hakios_tl(const char *format, ...)
{
	char line[192];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	loader_log_line(line);
}

static bool
latency_lines(void)
{
	if (touch_lat == 2) {
		uint32_t on = 0;

		touch_lat = PE_parse_boot_argn("touch_lat", &on, sizeof(on)) && on != 0;
	}
	return touch_lat != 0;
}

static LCK_GRP_DECLARE(touch_lck_grp, "hakios-touch");
static LCK_MTX_DECLARE(touch_lock, &touch_lck_grp);
static struct hakios_touch touch_queue[TOUCH_QUEUE];
static uint32_t touch_head, touch_tail;        /* read from head, add at tail */

#include "hakios.touch-gate.h"

static void cancel_exit_hold(void);

/* The native Polaris power worker calls this before blanking and after a
 * verified wake. Its single worker serializes these transitions. Drop queued
 * contact starts/moves so a stale sample cannot wake the newly dark panel.
 * Keep button records and contact lifts to avoid leaving a held input stuck.
 */
void
hakios_touch_display_set(unsigned power)
{
	if (power > 1) return;
	lck_mtx_lock(&touch_lock);
	bool changed = touch_screen_on != (power != 0);
	touch_gate_display(power != 0);
	if (!power) {
		cancel_exit_hold();
		/* Compact backwards, leaving tail unchanged: the Polaris build also
		 * publishes that monotonic counter to the haptic startup gate. */
		uint32_t head = touch_tail;
		for (uint32_t i = touch_tail; i != touch_head;) {
			struct hakios_touch t = touch_queue[--i % TOUCH_QUEUE];
			if (t.type == HAKIOS_TOUCH_UP || t.type >= HAKIOS_BUTTON_DOWN)
				touch_queue[--head % TOUCH_QUEUE] = t;
		}
		touch_head = head;
	}
	lck_mtx_unlock(&touch_lock);
	if (changed) hakios_tl("touch-gate: display %s; new touches %s\n",
	    power ? "ON" : "OFF", power ? "enabled after held contacts lift" : "blocked");
}

/*
 * The way out when nothing else is at hand: five fingers held on the screen for a second and a
 * half end the run -- control goes back to the loader, like a host request to stop.
 * Only fresh driver contacts on a lit screen count. Blanking cancels the hold;
 * contacts held across wake must lift before they can start another hold.
 */
#define EXIT_FINGERS    5
#define EXIT_HOLD_MS    1500

extern void loader_return(void);
extern bool hakios_diagnostic_stop_request(void);

static int
input_sysctl_diag_stop(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	int value = 0, error;
	error = sysctl_io_number(req, value, sizeof(value), &value, NULL);
	if (error != 0 || req->newptr == 0) {
		return error;
	}
	if (value != 1) {
		return EINVAL;
	}
	return hakios_diagnostic_stop_request() ? 0 : EPERM;
}
SYSCTL_DECL(_kern_hakios);
SYSCTL_PROC(_kern_hakios, OID_AUTO, diag_stop, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0,
    input_sysctl_diag_stop, "I", "test boots only: 1 requests orderly return after the benchmark");

static thread_call_t exit_call;
static uint32_t fingers_down;           /* one bit for each finger a driver says is down */
static uint64_t exit_deadline;

/* With touch_lock held. A canceled callback may already be waiting for this
 * lock, so the callback must also check the current state and deadline. */
static void
cancel_exit_hold(void)
{
	fingers_down = 0;
	exit_deadline = 0;
	if (exit_call != NULL) thread_call_cancel(exit_call);
}

static void
exit_hold_elapsed(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	lck_mtx_lock(&touch_lock);
	bool held = touch_screen_on && exit_deadline != 0 &&
	    mach_absolute_time() >= exit_deadline &&
	    __builtin_popcount(fingers_down) >= EXIT_FINGERS;
	if (held) exit_deadline = 0;
	lck_mtx_unlock(&touch_lock);
	if (!held) return;
	printf("\n--- %d fingers held on the screen for %d ms: back to the loader ---\n", EXIT_FINGERS, EXIT_HOLD_MS);
	hakios_adreno_stop();
	loader_return();
}

/* With touch_lock held. */
static void
count_fingers(uint32_t type, uint32_t finger)
{
	int before = __builtin_popcount(fingers_down), now;
	uint64_t deadline;

	if (finger >= 32 || exit_call == NULL || (type != HAKIOS_TOUCH_DOWN && type != HAKIOS_TOUCH_UP)) {
		return;
	}
	if (type == HAKIOS_TOUCH_DOWN) {
		if (!touch_screen_on || (touch_blocked_fingers & (1u << finger))) return;
		fingers_down |= 1u << finger;
	} else {
		fingers_down &= ~(1u << finger);
	}
	now = __builtin_popcount(fingers_down);
	if (now >= EXIT_FINGERS && before < EXIT_FINGERS) {
		clock_interval_to_deadline(EXIT_HOLD_MS, NSEC_PER_MSEC, &deadline);
		exit_deadline = deadline;
		thread_call_enter_delayed(exit_call, deadline);
	} else if (now < EXIT_FINGERS && before >= EXIT_FINGERS) {
		exit_deadline = 0;
		thread_call_cancel(exit_call);
	}
}

/*
 * What the fingers' samples were like, said every 8 strokes: the lines of touch_lat=1 are many, and a long run's log keeps only its
 * beginning and its end. From the first move after a finger came down, between moves, and from the last move to its lift.
 */
static struct {
	uint64_t last;
	uint32_t strokes, moves, firsts, slow_moves, longest_move, first_sum, first_longest, lift_sum, lift_longest;
	uint32_t finger;
	bool down, moved;
} touch_feel;

static void
touch_feel_add(uint32_t type, uint32_t finger, uint64_t now)
{
	uint64_t nanos;
	uint32_t ms;

	if (type == HAKIOS_TOUCH_DOWN && !touch_feel.down) {
		touch_feel.down = true;
		touch_feel.moved = false;
		touch_feel.finger = finger;
		touch_feel.last = now;
		return;
	}
	if (!touch_feel.down || finger != touch_feel.finger) {
		return;
	}
	absolutetime_to_nanoseconds(now - touch_feel.last, &nanos);
	ms = (uint32_t)(nanos / 1000000);
	touch_feel.last = now;
	if (type == HAKIOS_TOUCH_UP) {
		touch_feel.down = false;
		touch_feel.strokes++;
		touch_feel.lift_sum += ms;
		touch_feel.lift_longest = ms > touch_feel.lift_longest ? ms : touch_feel.lift_longest;
		if (touch_feel.strokes % 8 == 0) {
			printf("touch: %u strokes: first move after %u ms on average, %u at most; %u moves, %u of them over 13 ms apart, %u at most; "
			    "the lift %u ms after the last move on average, %u at most\n", touch_feel.strokes,
			    touch_feel.firsts != 0 ? touch_feel.first_sum / touch_feel.firsts : 0, touch_feel.first_longest, touch_feel.moves,
			    touch_feel.slow_moves, touch_feel.longest_move, touch_feel.lift_sum / touch_feel.strokes, touch_feel.lift_longest);
		}
	} else if (!touch_feel.moved) {
		touch_feel.moved = true;
		touch_feel.firsts++;
		touch_feel.first_sum += ms;
		touch_feel.first_longest = ms > touch_feel.first_longest ? ms : touch_feel.first_longest;
	} else {
		touch_feel.moves++;
		touch_feel.slow_moves += ms > 13;
		touch_feel.longest_move = ms > touch_feel.longest_move ? ms : touch_feel.longest_move;
	}
}

static void
touch_post(uint32_t type, uint32_t finger, uint32_t x, uint32_t y, bool from_driver)
{
	struct hakios_touch *t;

	lck_mtx_lock(&touch_lock);
	/* The escape gesture has the same display/held-contact policy as HID.
	 * Suppressed input must not boost CPUs or wake readers. */
	if (from_driver) count_fingers(type, finger);
	if (!touch_gate_accept(type, finger)) {
		lck_mtx_unlock(&touch_lock);
		return;
	}
	if (touch_tail - touch_head == TOUCH_QUEUE) {
		touch_head++;                   /* nobody reads: drop the oldest */
	}
	t = &touch_queue[touch_tail++ % TOUCH_QUEUE];
	t->time = mach_absolute_time();
	if (from_driver) {
		touch_feel_add(type, finger, t->time);
	}
	if (latency_lines()) {
		uint64_t ns;

		absolutetime_to_nanoseconds(t->time, &ns);
		hakios_tl("tl: p %u %u %u %u at %llu\n", type, finger, x, y, ns / 1000);
	}
	t->type = type;
	t->finger = finger;
	t->x = x > 65535 ? 65535 : x;
	t->y = y > 65535 ? 65535 : y;
	lck_mtx_unlock(&touch_lock);
	if (type >= HAKIOS_TOUCH_DOWN && type <= HAKIOS_TOUCH_UP) {
		hakios_cpufreq_touch();
	}
	wakeup(&touch_queue);
}

void
hakios_touch_post(uint32_t type, uint32_t finger, uint32_t x, uint32_t y)
{
	touch_post(type, finger, x, y, true);
}

static int
touch_open(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return 0;
}

static int
touch_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return 0;
}

static int
touch_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	struct hakios_touch t;
	int error = 0, moved = 0;

	/* a buffer smaller than one record can never be served: say so, instead of blocking for data and then returning 0 (end of file) */
	if (uio_resid(uio) == 0) {
		return 0;
	}
	if (uio_resid(uio) < (user_ssize_t)sizeof(t)) {
		return EINVAL;
	}
	lck_mtx_lock(&touch_lock);
	while (touch_head == touch_tail) {
		error = msleep(&touch_queue, &touch_lock, PZERO | PCATCH, "hakios-touch", NULL);
		if (error) {
			lck_mtx_unlock(&touch_lock);
			return error;
		}
	}
	while (touch_head != touch_tail && uio_resid(uio) >= (user_ssize_t)sizeof(t)) {
		t = touch_queue[touch_head++ % TOUCH_QUEUE];
		lck_mtx_unlock(&touch_lock);
		error = uiomove((caddr_t)&t, sizeof(t), uio);
		lck_mtx_lock(&touch_lock);
		if (error) {
			/* the copy-out failed: put the record back at the head so a lost DOWN or UP does not leave a finger stuck (only if the ring still has room for it) */
			if (touch_tail - touch_head < TOUCH_QUEUE) {
				touch_queue[--touch_head % TOUCH_QUEUE] = t;
			}
			break;
		}
		moved++;
	}
	lck_mtx_unlock(&touch_lock);
	return moved ? 0 : error;
}

static int
touch_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	struct hakios_touch t;
	int error = 0;

	while (uio_resid(uio) >= (user_ssize_t)sizeof(t)) {
		error = uiomove((caddr_t)&t, sizeof(t), uio);
		if (error) {
			break;
		}
		if (t.type < HAKIOS_TOUCH_DOWN || t.type > HAKIOS_BUTTON_UP) {
			return EINVAL;
		}
		touch_post(t.type, t.finger, t.x, t.y, false);
	}
	return error;
}

static const struct cdevsw touch_cdevsw = {
	.d_open = touch_open, .d_close = touch_close, .d_read = touch_read, .d_write = touch_write,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

void
hakios_input_init(void)
{
	extern void hakios_usb_bridge_init(void);
	int major = cdevsw_add(-1, &touch_cdevsw);

	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-touch") == NULL) {
		printf("hakios-touch: cannot create the device\n");
	}
	exit_call = thread_call_allocate(exit_hold_elapsed, NULL);
	hakios_cpufreq_init();
	hakios_virtio_input_init();
	hakios_goodix_init();
	hakios_buttons_init();
	hakios_battery_init();
	hakios_usb_bridge_init();
	hakios_ufs_init();
	hakios_net_init();
	hakios_adreno_init();
	hakios_wifi_init();
	hakios_adsp_init();
	hakios_mpss_init();
}
