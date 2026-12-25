/*
 * Darwin-on-redwood: the kernel's side of the Wi-Fi driver's object.
 *
 * The driver of the phone's radio is Linux's ath11k, compiled unmodified outside this tree on a
 * layer that gives it the kernel interfaces it expects, and tied into one object that the
 * kernel links when it is there (tools/mk-ath11k.sh and wifi/lx in the repository; the kernel
 * is built with that object when xnu-build.sh finds it). The object shows one name, lx_start(),
 * and asks for the calls of sys/hakios.lx.h, which are here: memory, time, threads, one lock
 * to sleep under, the kernel's options. What it asks of the radio itself -- its firmware's
 * files, its view of memory, the processor its firmware runs on -- is hakios_wifi.c's to
 * answer, which knows the phone.
 *
 * A kernel built without the object has the lx_start() at the end of this file, which says so.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <os/atomic_private.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/random.h>
#include <sys/hakios.input.h>
#include <sys/hakios.lx.h>
#include <sys/mi8_lx.h>
#include <sys/hakios.net.h>
#include <sys/systm.h>
extern boolean_t hakios_wcn3990_option(const char *, void *, int);
#include <vm/memory_types.h>
#include <vm/vm_kern.h>

extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern uint64_t kvtophys(vm_offset_t va);       /* pmap_paddr_t */
extern kern_return_t thread_terminate(thread_t thread);
extern void thread_set_thread_name(thread_t thread, const char *name);

#define say hakios_wifi_say

static LCK_GRP_DECLARE(lx_lock_group, "redwood-lx");
static LCK_MTX_DECLARE(lx_lock, &lx_lock_group);

/* ---- memory ------------------------------------------------------------------------------------------ */

void *
lx_os_alloc(unsigned long size)
{
	return kalloc_data(size, Z_WAITOK | Z_ZERO);
}

void
lx_os_free(void *memory, unsigned long size)
{
	kfree_data(memory, size);
}

/*
 * In one physical piece, so that it can be mapped a second time without this processor's cache
 * in between (as hakios_adreno.c does with what it shares with the GPU); the first, cached
 * view is written out and never used again.
 */
static vm_offset_t radio_reserved;
static vm_size_t radio_reserved_size;

/* Called before the modem worker starts; defer DMA mapping until FW_READY. */
int
lx_os_reserve_radio_memory(unsigned long size)
{
	vm_offset_t cached = 0;

	size = round_page(size);
	if (radio_reserved != 0) {
		return size == radio_reserved_size ? 0 : EINVAL;
	}
	if (kmem_alloc_contig(kernel_map, &cached, size, 0, 0, 0, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) !=
	    KERN_SUCCESS) {
		say("lx: no %lu bytes of memory in one piece\n", size);
		return ENOMEM;
	}
	radio_reserved = cached;
	radio_reserved_size = size;
	say("lx: reserved %lu bytes before radio startup\n", size);
	return 0;
}

void *
lx_os_radio_memory(unsigned long size, unsigned long long *address)
{
	vm_offset_t cached, uncached;
	uint64_t physical;

	size = round_page(size);
	if (lx_os_reserve_radio_memory(size) != 0) {
		return NULL;
	}
	cached = radio_reserved;
	physical = kvtophys(cached);
	bzero((void *)cached, size);
	for (vm_offset_t line = cached; line < cached + size; line += 64) {
		__asm__ volatile ("dc civac, %0" : : "r" (line));
	}
	__asm__ volatile ("dsb sy");
	uncached = ml_io_map_unmappable(physical, size, VM_WIMG_WCOMB);
	if (mi8_lx_on && uncached != 0) {
		/* Mi 8: the radio sees our memory at its physical address -- identity entries in its context (mi8rp_wsmmu=3, EXP-0210) */
		if (!mi8_wsmmu_map(physical, size)) {
			return NULL;
		}
		*address = physical;
		return (void *)uncached;
	}
	if (uncached == 0 || !hakios_wifi_radio_map(physical, size, address)) {
		return NULL;
	}
	return (void *)uncached;
}

void *
lx_os_map_registers(unsigned long long physical, unsigned long size)
{
	unsigned long long page = trunc_page(physical);
	vm_offset_t mapped = ml_io_map_unmappable(page, round_page(physical + size) - page, VM_WIMG_IO);

	return mapped == 0 ? NULL : (void *)(mapped + (physical - page));
}

/* ---- saying things ----------------------------------------------------------------------------------- */

void
lx_os_print(const char *text)
{
	say("%s", text);
}

void
lx_os_tell(const char *text)
{
	hakios_wifi_tell("%s", text);
}

void
lx_os_panic(const char *text)
{
	panic("%s", text);
}

/* ---- time, threads, sleeping --------------------------------------------------------------------------- */

unsigned long long
lx_os_nanoseconds(void)
{
	uint64_t nanoseconds;

	absolutetime_to_nanoseconds(mach_absolute_time(), &nanoseconds);
	return nanoseconds;
}

void *
lx_os_thread_self(void)
{
	return current_thread();
}

struct lx_thread {
	void (*function)(void *);
	void *argument;
};

static void
lx_thread_runs(void *parameter, __unused wait_result_t result)
{
	struct lx_thread start = *(struct lx_thread *)parameter;

	kfree_type(struct lx_thread, parameter);
	start.function(start.argument);
	thread_terminate(current_thread());
}

int
lx_os_thread(const char *name, void (*function)(void *), void *argument)
{
	struct lx_thread *start = kalloc_type(struct lx_thread, Z_WAITOK | Z_ZERO);
	thread_t thread;

	if (start == NULL) {
		return ENOMEM;
	}
	start->function = function;
	start->argument = argument;
	if (kernel_thread_start(lx_thread_runs, start, &thread) != KERN_SUCCESS) {
		kfree_type(struct lx_thread, start);
		return EAGAIN;
	}
	thread_set_thread_name(thread, name);
	thread_deallocate(thread);
	return 0;
}

void
lx_os_lock(void)
{
	lck_mtx_lock(&lx_lock);
}

void
lx_os_unlock(void)
{
	lck_mtx_unlock(&lx_lock);
}

int
lx_os_sleep(const void *address, unsigned long long nanoseconds)
{
	uint64_t deadline;

	if (nanoseconds == 0) {
		return lck_mtx_sleep(&lx_lock, LCK_SLEEP_DEFAULT, (event_t)address, THREAD_UNINT) == THREAD_TIMED_OUT;
	}
	nanoseconds_to_absolutetime(nanoseconds, &deadline);
	deadline += mach_absolute_time();
	return lck_mtx_sleep_deadline(&lx_lock, LCK_SLEEP_DEFAULT, (event_t)address, THREAD_UNINT, deadline) == THREAD_TIMED_OUT;
}

void
lx_os_wakeup(const void *address)
{
	thread_wakeup((event_t)address);
}

/* ---- the rest of the machine ------------------------------------------------------------------------- */

void
lx_os_random(void *buffer, unsigned long size)
{
	read_random(buffer, (u_int)size);
}

unsigned
lx_os_option(const char *name)
{
    uint32_t value = 0;
    if (hakios_wcn3990_option(name, &value, sizeof(value))) return value;
    return hakios_wifi_option(name);
}

int
lx_os_firmware(const char *name, const void **data, unsigned long *size)
{
	uint64_t length = 0;
	const uint8_t *file;

	if (mi8_lx_on) {
		return mi8_lx_firmware(name, data, size);
	}
	file = hakios_wifi_driver_file(name, &length);

	if (file == NULL) {
		return ENOENT;
	}
	*data = file;
	*size = (unsigned long)length;
	return 0;
}

int
lx_os_rproc_boot(void)
{
	if (mi8_lx_on) {
		return mi8_lx_fw_ready() ? 0 : ENXIO;
	}
	return hakios_wifi_dsp_is_up() ? 0 : ENXIO;
}

int
lx_os_radio_address(unsigned char *address)
{
	return hakios_wifi_radio_address(address);
}

int
lx_os_network(unsigned char *name, unsigned *name_length, unsigned char *passphrase, unsigned *passphrase_length)
{
	return hakios_wifi_network(name, name_length, passphrase, passphrase_length);
}

/* ---- frames: the radio as the link behind en0 (sys/hakios.net.h) ------------------------------------ */

/*
 * A frame from the network stack comes on whatever thread sends it, and the driver's side keeps
 * a record of every thread that enters it: so frames are put in a queue here, and one thread of
 * ours takes them to the driver. Keep discovery and connection setup moving during downloads.
 */
#define LX_QUEUE        64
#define LX_SETUP        16
#define LX_PREFIX       128

struct lx_frame {
	uint64_t queued_ns;
	uint16_t length;
	uint8_t merged;
	uint8_t bytes[HAKIOS_NET_FRAME_MAX];
};

static uint16_t
lx_be16(const uint8_t *p)
{
	return (uint16_t)((unsigned)p[0] << 8 | p[1]);
}

static uint32_t
lx_be32(const uint8_t *p)
{
	return (uint32_t)lx_be16(p) << 16 | lx_be16(p + 2);
}

/* Only inspect ordinary untagged, unfragmented packets. The largest header
 * read below ends at byte 85, even if only LX_PREFIX bytes were copied. */
static unsigned
lx_transport(const uint8_t *p, size_t n, unsigned proto)
{
	if (n >= 34 && lx_be16(p + 12) == 0x0800 && p[14] == 0x45 &&
	    p[23] == proto && !(lx_be16(p + 20) & 0xbfff) && lx_be16(p + 16) == n - 14)
		return 34;
	if (n >= 54 && lx_be16(p + 12) == 0x86dd && p[14] >> 4 == 6 &&
	    p[20] == proto && lx_be16(p + 18) == n - 54)
		return 54;
	return 0;
}

static bool
lx_setup_packet(const uint8_t *p, size_t n)
{
	if (n >= 42 && lx_be16(p + 12) == 0x0806)
		return true;
	unsigned h = lx_transport(p, n, 6);
	if (h && n >= h + 20 && (p[h + 13] & 0x17) == 2 &&
	    (p[h + 12] >> 4) * 4u == n - h)
		return true; /* SYN without application data */
	h = lx_transport(p, n, 17);
	if (h && n >= h + 8 && lx_be16(p + h + 4) == n - h) {
		unsigned dest = lx_be16(p + h + 2);
		return dest == 53 || (dest == 67 && lx_be16(p + h) == 68) ||
		    (dest == 547 && lx_be16(p + h) == 546);
	}
	h = lx_transport(p, n, 58);
	return h == 54 && n >= h + 8 && p[21] == 255 && p[h] >= 133 && p[h] <= 136;
}

/* Only cumulative ACKs with no options or just NOP,NOP,timestamp qualify. */
static bool
lx_plain_ack(const uint8_t *p, size_t n)
{
	unsigned h = lx_transport(p, n, 6);
	if (!h || (n != h + 20 && n != h + 32))
		return false;
	const uint8_t *t = p + h;
	return t[13] == 0x10 && t[12] == (n - h) * 4u && lx_be16(t + 14) != 0 &&
	    !lx_be16(t + 18) && (n == h + 20 || lx_be32(t + 20) == 0x0101080a);
}

static bool lx_link_attached;
static LCK_MTX_DECLARE(lx_queue_lock, &lx_lock_group);
static struct lx_frame *lx_queue;
static struct lx_frame lx_setup[LX_SETUP];
static uint32_t lx_setup_in, lx_setup_out, lx_setup_drop, lx_setup_late, lx_ack_merged, lx_ack_drop;
static uint32_t lx_queue_in, lx_queue_out;      /* frames put in and taken out, counted from the start */
static uint64_t lx_queue_dropped;
static uint32_t lx_tx_epoch, lx_tx_busy, lx_tx_timeouts, lx_tx_errors, lx_tx_peak;
static bool lx_tx_waiting;
static uint32_t lx_tx_delayed, lx_tx_short_drop;
static uint64_t lx_tx_max_wait;

/* Stop at the newest packet for this connection, including payload, FIN,
 * SACK or a window change. Never touch the head owned by lx_queue_runs.
 * At most 63 comparisons, even with a wrapped producer counter. */
static bool
lx_merge_ack(const uint8_t *p, size_t n, unsigned depth, uint8_t *protect)
{
	unsigned h = lx_transport(p, n, 6);
	unsigned addr = h == 34 ? 26 : 22;
	const uint8_t *a = p + h;
	for (unsigned i = 1; i < depth; i++) {
		struct lx_frame *slot = &lx_queue[(lx_queue_in - i) % LX_QUEUE];
		const uint8_t *q = slot->bytes;
		unsigned k = lx_transport(q, slot->length, 6);
		if (!k) {
			/* Unknown layouts, extension headers and fragments are barriers. */
			if (lx_transport(q, slot->length, 17)) continue;
			break;
		}
		if (slot->length < k + 20) break;
		if (k != h || memcmp(a, q + k, 4) || memcmp(p + addr, q + addr, h - addr))
			continue;
		if (slot->length != n || !lx_plain_ack(q, n) || memcmp(p, q, 16) ||
		    (h == 54 && memcmp(p + 16, q + 16, 6)) || memcmp(a + 4, q + h + 4, 4))
			break;
		const uint8_t *b = q + h;
		uint32_t advance = lx_be32(a + 8) - lx_be32(b + 8);
		if (!advance || advance > 65535 || lx_be16(a + 14) != lx_be16(b + 14)) {
			*protect = 255;
			break;
		}
		if (depth < 4 || slot->merged >= (depth >= 24 ? 7 : 3)) break;
		memcpy(slot->bytes, p, n);
		slot->merged++;
		lx_ack_merged++;
		return true;
	}
	return false;
}

/* The SYN alone cannot complete a connection. Keep the next three outbound
 * segments (handshake ACK and initial request) in the same FIFO. A collision,
 * timeout or overflow ends promotion. No later segment can jump the fallback. */
struct lx_start_flow {
	uint64_t until;
	uint8_t left, offset;
	uint8_t tuple[36];
};
static struct lx_start_flow lx_starts[64];

/* A normal TCP segment must not pass the initial packets of its own flow
 * when the four-packet fairness budget expires. */
static bool
lx_setup_precedes(const struct lx_frame *normal)
{
	const uint8_t *p = normal->bytes;
	unsigned h = lx_transport(p, normal->length, 6);
	if (!h || normal->length < h + 20) return false;
	unsigned addr = h == 34 ? 26 : 22;
	for (uint32_t i = lx_setup_out; i != lx_setup_in; i++) {
		const struct lx_frame *s = &lx_setup[i % LX_SETUP];
		if (s->queued_ns > normal->queued_ns) break;
		if (s->length >= h + 20 && lx_transport(s->bytes, s->length, 6) == h &&
		    !memcmp(s->bytes + addr, p + addr, h + 4 - addr)) return true;
	}
	return false;
}

static bool
lx_promote(const uint8_t *p, size_t n, bool setup, bool room, uint64_t now)
{
	unsigned h = lx_transport(p, n, 6);
	if (!h || n < h + 20) return setup && room;
	unsigned addr = h == 34 ? 26 : 22;
	unsigned size = h + 4 - addr;
	struct lx_start_flow *f = &lx_starts[lx_be16(p + h) % 64];
	if (setup) {
		f->left = room ? 3 : 0;
		f->offset = (uint8_t)h;
		f->until = now + 3000000000ull;
		memcpy(f->tuple, p + addr, size);
		return room;
	}
	if (!f->left || f->offset != h || memcmp(f->tuple, p + addr, size)) return false;
	if (!room || now >= f->until) {
		f->left = 0;
		return false;
	}
	f->left--;
	return true;
}

void lx_os_tx_room(void);
void
lx_os_tx_room(void)
{
	lck_mtx_lock(&lx_queue_lock);
	lx_tx_epoch++;
	if (lx_tx_waiting)
		thread_wakeup((event_t)&lx_tx_epoch);
	lck_mtx_unlock(&lx_queue_lock);
}

static void
lx_queue_runs(__unused void *parameter, __unused wait_result_t result)
{
	unsigned burst = 0;
	for (;;) {
		struct lx_frame *frame;

		lck_mtx_lock(&lx_queue_lock);
		while (lx_queue_in == lx_queue_out && lx_setup_in == lx_setup_out) {
			lck_mtx_sleep(&lx_queue_lock, LCK_SLEEP_DEFAULT, (event_t)&lx_queue_in, THREAD_UNINT);
		}
		bool setup = lx_setup_in != lx_setup_out && (burst < 4 || lx_queue_in == lx_queue_out ||
		    lx_setup_precedes(&lx_queue[lx_queue_out % LX_QUEUE]));
		frame = setup ? &lx_setup[lx_setup_out % LX_SETUP] : &lx_queue[lx_queue_out % LX_QUEUE];
		uint32_t epoch = lx_tx_epoch;
		lck_mtx_unlock(&lx_queue_lock);
		uint64_t waited = lx_os_nanoseconds() - frame->queued_ns;
		int error = lx_transmit(frame->bytes, frame->length);
		lck_mtx_lock(&lx_queue_lock);
		if (error == EAGAIN) {
			lx_tx_busy++;
			/* A completion between the send attempt and the lock acquisition
			 * must trigger an immediate retry, not a sleep on a stale edge. */
			if (epoch == lx_tx_epoch) {
				uint64_t delay;
				nanoseconds_to_absolutetime(2000000ull, &delay);
				lx_tx_waiting = true;
				if (lck_mtx_sleep_deadline(&lx_queue_lock, LCK_SLEEP_DEFAULT,
				    (event_t)&lx_tx_epoch, THREAD_UNINT, mach_absolute_time() + delay) == THREAD_TIMED_OUT)
					lx_tx_timeouts++;
				lx_tx_waiting = false;
			}
			lck_mtx_unlock(&lx_queue_lock);
			continue;
		}
		if (error)
			lx_tx_errors++;
		if (waited > lx_tx_max_wait) lx_tx_max_wait = waited;
		if (waited >= 100000000ull) lx_tx_delayed++;
		if (setup) {
			lx_setup_out++;
			if (burst < 4) burst++;
			if (waited >= 100000000ull) lx_setup_late++;
		} else {
			lx_queue_out++;
			burst = 0;
		}
		if (!((lx_queue_out + lx_setup_out) & 511)) {
			uint32_t sent = lx_queue_out + lx_setup_out, peak = lx_tx_peak, busy = lx_tx_busy;
			uint32_t timed = lx_tx_timeouts, errors = lx_tx_errors;
			uint64_t drops = lx_queue_dropped, worst = lx_tx_max_wait;
			uint32_t small = lx_tx_short_drop, late = lx_tx_delayed;
			uint32_t fast = lx_setup_out, lost = lx_setup_drop, slow = lx_setup_late;
			uint32_t merged = lx_ack_merged, ackdrop = lx_ack_drop;
			lx_tx_max_wait = 0;
			lx_tx_peak = (lx_queue_in - lx_queue_out) + (lx_setup_in - lx_setup_out);
			lck_mtx_unlock(&lx_queue_lock);
			printf("wifi-txq: processed=%u peak=%u busy=%u timeout=%u drop=%llu error=%u short_drop=%u late=%u max_us=%llu\n",
			    sent, peak, busy, timed, (unsigned long long)drops, errors, small, late, (unsigned long long)(worst / 1000));
			printf("wifi-setup: sent=%u drop=%u late=%u ack_merged=%u ack_drop=%u\n",
			    fast, lost, slow, merged, ackdrop);
		} else {
			lck_mtx_unlock(&lx_queue_lock);
		}
	}
}

static bool
lx_link_transmit(mbuf_t packet, size_t length)
{
	uint8_t prefix[LX_PREFIX];
	size_t have = length < sizeof(prefix) ? length : sizeof(prefix);
	if (length > HAKIOS_NET_FRAME_MAX || mbuf_copydata(packet, 0, have, prefix) != 0)
		return false;
	bool setup = lx_setup_packet(prefix, length);
	bool ack = lx_plain_ack(prefix, length);
	lck_mtx_lock(&lx_queue_lock);
	uint32_t depth = lx_queue_in - lx_queue_out;
	uint32_t expedited = lx_setup_in - lx_setup_out;
	uint8_t protect = 0;
	uint64_t now = lx_os_nanoseconds();
	bool fast = lx_promote(prefix, length, setup, expedited < LX_SETUP, now);
	if (!fast && ack && depth >= 2 && lx_merge_ack(prefix, length, depth, &protect)) {
		lck_mtx_unlock(&lx_queue_lock);
		return true;
	}
	if (!fast && depth == LX_QUEUE) {
		lx_queue_dropped++;
		if (setup) lx_setup_drop++;
		if (ack) lx_ack_drop++;
		if (length <= 128) lx_tx_short_drop++;
		lck_mtx_unlock(&lx_queue_lock);
		return false;
	}
	struct lx_frame *frame = fast ? &lx_setup[lx_setup_in % LX_SETUP] : &lx_queue[lx_queue_in % LX_QUEUE];
	memcpy(frame->bytes, prefix, have);
	if (length > have && mbuf_copydata(packet, have, length - have, frame->bytes + have) != 0) {
		lck_mtx_unlock(&lx_queue_lock);
		return false;
	}
	frame->queued_ns = now;
	frame->length = (uint16_t)length;
	frame->merged = protect;
	if (fast) lx_setup_in++;
	else lx_queue_in++;
	if (depth + expedited + 1 > lx_tx_peak)
		lx_tx_peak = depth + expedited + 1;
	lck_mtx_unlock(&lx_queue_lock);
	if (depth + expedited == 0)
		thread_wakeup((event_t)&lx_queue_in);
	return true;
}

static struct hakios_net_link lx_link = {
	.name = "the phone's radio (ath11k)",
	.wireless = true,
	.transmit = lx_link_transmit,
};

void
lx_os_net_attach(const unsigned char *address)
{
	thread_t thread;

	if (lx_link_attached) {
		return;
	}
	lx_queue = kalloc_data(LX_QUEUE * sizeof(*lx_queue), Z_WAITOK | Z_ZERO);
	if (lx_queue == NULL || kernel_thread_start(lx_queue_runs, NULL, &thread) != KERN_SUCCESS) {
		say("lx: no memory or no thread for the frames to send: the radio's frames go nowhere\n");
		return;
	}
	thread_set_thread_name(thread, "wifi-send");
	thread_deallocate(thread);
	memcpy(lx_link.address, address, sizeof(lx_link.address));
	lx_link_attached = hakios_net_attach(&lx_link);
	say("lx: %s\n", lx_link_attached ? "the radio is the link behind en0" : "EN0 HAS A LINK ALREADY: the radio's frames go "
	    "nowhere");
}

/*
 * With wifi=1 the interface is made when the kernel starts, before the radio is up: iOS's Wi-Fi
 * side looks for it and for its registry entry as soon as it runs, once, and a radio that
 * turns up twelve seconds later is one it has already failed to open.
 */
void
hakios_lx_net_early(void)
{
	uint8_t address[6];

	if (hakios_wifi_radio_address(address)) {
		lx_os_net_attach(address);
	}
}

void
lx_os_net_link(int up)
{
	if (lx_link_attached) {
		hakios_net_link_state(up != 0);
	}
}

void
lx_os_net_input(const unsigned char *frame, unsigned long length)
{
	extern void hakios_wcn3990_dhcp_input(const unsigned char *, unsigned long);
	hakios_wcn3990_dhcp_input(frame, length);
	if (lx_link_attached && length <= HAKIOS_NET_FRAME_MAX) {
		hakios_net_input(frame, length);
	}
}

/* ---- the radio's interrupts ------------------------------------------------------------------------------- */

extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context);
extern void gic_v3_spi_mask(uint32_t intid);
extern void gic_v3_spi_unmask(uint32_t intid);
extern void gic_v3_spi_detach(uint32_t intid);
extern uint64_t gic_v3_spi_count(uint32_t intid);

#define LX_VECTORS      32

static struct {
	void (*function)(void *);
	void *argument;
	bool attached;
} lx_vector[LX_VECTORS];
static uint32_t lx_irq_first;                   /* the GIC's number of vector 0; 0: no interrupts */
static uint32_t lx_irq_pending;                 /* the vectors that have fired and are not dealt with yet */
static uint32_t lx_irq_running;                 /* the vectors whose function the thread is in */
static thread_t lx_irq_thread;
static LCK_MTX_DECLARE(lx_irq_lock, &lx_lock_group);

/* In interrupt context: the vector masked, and the thread told. */
static void
lx_irq_arrived(__unused void *context, uint32_t intid)
{
	gic_v3_spi_mask(intid);
	os_atomic_or(&lx_irq_pending, 1u << (intid - lx_irq_first), relaxed);
	thread_wakeup((event_t)&lx_irq_pending);
}

static void
lx_irq_runs(__unused void *parameter, __unused wait_result_t result)
{
	for (;;) {
		uint32_t pending;

		for (;;) {
			assert_wait((event_t)&lx_irq_pending, THREAD_UNINT);
			if ((pending = os_atomic_xchg(&lx_irq_pending, 0, acquire)) != 0) {
				clear_wait(current_thread(), THREAD_AWAKENED);
				break;
			}
			thread_block(THREAD_CONTINUE_NULL);
		}
		for (unsigned v = 0; v < LX_VECTORS; v++) {
			if (!(pending & 1u << v)) {
				continue;
			}
			lck_mtx_lock(&lx_irq_lock);
			if (!lx_vector[v].attached) {
				lck_mtx_unlock(&lx_irq_lock);
				continue;
			}
			lx_irq_running |= 1u << v;
			lck_mtx_unlock(&lx_irq_lock);
			lx_vector[v].function(lx_vector[v].argument);
			lck_mtx_lock(&lx_irq_lock);
			lx_irq_running &= ~(1u << v);
			lck_mtx_unlock(&lx_irq_lock);
			thread_wakeup((event_t)&lx_irq_running);
		}
	}
}

int
lx_os_irq_msi(unsigned long long *address, unsigned *data)
{
	uint32_t first = 0;

	if (!hakios_wifi_radio_msi(address, data, &first)) {
		return 0;
	}
	lx_irq_first = first;
	return 1;
}

int
lx_os_irq_attach(unsigned vector, void (*function)(void *), void *argument)
{
	kern_return_t kr;

	if (mi8_lx_on && lx_irq_first == 0 && !mi8_lx_irq_lines(&lx_irq_first)) {
		return ENODEV;                  /* Mi 8 without mi8rp_lxirq=1: the driver's bus looks at its rings instead */
	}
	if (vector >= LX_VECTORS || lx_irq_first == 0 || function == NULL) {
		return EINVAL;
	}
	if (lx_irq_thread == THREAD_NULL) {
		hakios_wifi_tell("lx: wifi_irq: THE GIC'S DISTRIBUTOR IS WRITTEN for the radio's interrupts: each vector's SPI (%u + v) edge-"
		    "triggered, group 1, routed to this processor, then enabled\n", lx_irq_first);
		if (kernel_thread_start(lx_irq_runs, NULL, &lx_irq_thread) != KERN_SUCCESS) {
			lx_irq_thread = THREAD_NULL;
			return ENOMEM;
		}
		thread_set_thread_name(lx_irq_thread, "wifi-irq");
	}
	lck_mtx_lock(&lx_irq_lock);
	lx_vector[vector].function = function;
	lx_vector[vector].argument = argument;
	lx_vector[vector].attached = true;
	lck_mtx_unlock(&lx_irq_lock);
	/* WCN3990's copy engine interrupts are level-high (Linux sdm845.dtsi wifi@18800000); WCN6750's MSIs are edges */
	if ((kr = gic_v3_spi_attach(lx_irq_first + vector, !mi8_lx_on, lx_irq_arrived, NULL)) != KERN_SUCCESS) {
		lck_mtx_lock(&lx_irq_lock);
		lx_vector[vector].attached = false;
		lck_mtx_unlock(&lx_irq_lock);
		return kr == KERN_NAME_EXISTS ? EBUSY : EINVAL;
	}
	gic_v3_spi_mask(lx_irq_first + vector);
	return 0;
}

void
lx_os_irq_enable(unsigned vector)
{
	if (vector < LX_VECTORS && lx_vector[vector].attached) {
		gic_v3_spi_unmask(lx_irq_first + vector);
	}
}

void
lx_os_irq_disable(unsigned vector)
{
	if (vector >= LX_VECTORS || !lx_vector[vector].attached) {
		return;
	}
	gic_v3_spi_mask(lx_irq_first + vector);
	if (current_thread() == lx_irq_thread) {
		return;                         /* (from the vector's own function, or another's: nothing to wait for) */
	}
	lck_mtx_lock(&lx_irq_lock);
	while (lx_irq_running & 1u << vector) {
		lck_mtx_sleep(&lx_irq_lock, LCK_SLEEP_DEFAULT, (event_t)&lx_irq_running, THREAD_UNINT);
	}
	lck_mtx_unlock(&lx_irq_lock);
}

void
lx_os_irq_detach_all(void)
{
	for (unsigned v = 0; v < LX_VECTORS; v++) {
		if (lx_vector[v].attached) {
			gic_v3_spi_detach(lx_irq_first + v);
		}
	}
	lck_mtx_lock(&lx_irq_lock);
	for (unsigned v = 0; v < LX_VECTORS; v++) {
		lx_vector[v].attached = false;
	}
	while (lx_irq_running != 0 && current_thread() != lx_irq_thread) {
		lck_mtx_sleep(&lx_irq_lock, LCK_SLEEP_DEFAULT, (event_t)&lx_irq_running, THREAD_UNINT);
	}
	lck_mtx_unlock(&lx_irq_lock);
	os_atomic_store(&lx_irq_pending, 0, relaxed);
}

unsigned long long
lx_os_irq_count(unsigned vector)
{
	return vector < LX_VECTORS && lx_irq_first != 0 ? gic_v3_spi_count(lx_irq_first + vector) : 0;
}

/* ---- the station (sys/hakios.sta.h) --------------------------------------------------------------------- */

void
lx_os_station(const struct hakios_sta_ops *ops)
{
	hakios_sta_attach(ops);
}

void
lx_os_station_lost(int error)
{
	hakios_sta_lost(error);
}

/* ---- the driver ---------------------------------------------------------------------------------------- */

/* The object has its own; this is the one of a kernel built without it. */
__attribute__((weak)) int
lx_start(void)
{
	say("lx: THE DRIVER IS NOT BUILT IN: its object was not there when this kernel was built (tools/mk-ath11k.sh, then "
	    "build the kernel again)\n");
	return ENXIO;
}

__attribute__((weak)) void
lx_stop(void)
{
}

__attribute__((weak)) int
lx_prepare(void)
{
	return 0;
}

__attribute__((weak)) int
lx_transmit(__unused const unsigned char *frame, __unused unsigned long length)
{
	return ENXIO;
}

int
hakios_lx_start(void)
{
	return lx_start();
}

void
hakios_lx_stop(void)
{
	lx_stop();
}

int
hakios_lx_prepare(void)
{
	return lx_prepare();
}

void
mi8_wifi_stop(void)
{
	if (mi8_lx_on) {
		hakios_lx_stop();
	}
}
