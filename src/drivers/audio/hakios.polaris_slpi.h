/* SPDX-License-Identifier: MIT
 * Polaris SLPI bring-up, included after the shared SDM845 remoteproc helpers.
 * Opt-in slpi=1 only. Firmware stays on the phone's modem partition.
 * DT: SLPI 0x96b00000/20 MiB, SMEM host 3, SMP2P 430/481,
 * IPC bits 26/24. PAS id 12 and LCX/LMX match qcom_q6v5_pas.
 * SSC vectors and ambient light are exposed through versioned read-only ABIs.
 */
#include <sys/sysctl.h>
#include <kern/sched_prim.h>
#include "hakios.ssc-wire.h"
#include "hakios.slpi_glink.h"
#include "hakios.slpi-samples.h"
extern bool hakios_polaris_display_suspended(void);

#define POLARIS_SLPI_BASE 0x96b00000u
#define POLARIS_SLPI_SIZE 0x01400000u
#define POLARIS_SLPI_PAS 12
#ifndef POLARIS_SLPI_TRIAL
#define POLARIS_SLPI_TRIAL 0
#endif

static struct mi8_remote slpi_remote = {
    .remote = 3, .theirs_item = 481, .doorbell = 1u << 26
};
static unsigned slpi_stopping, slpi_worker_alive;
static int slpi_stage, slpi_services, slpi_error, slpi_sensors;
static bool slpi_running;
static bool slpi_ssc_ready;
#include "hakios.slpi_fastrpc.h"
SYSCTL_DECL(_kern_hakios);
SYSCTL_INT(_kern_hakios, OID_AUTO, slpi_stage, CTLFLAG_RD | CTLFLAG_LOCKED,
    &slpi_stage, 0, "SLPI bring-up stage (0 off; 5 ready; 6 QRTR; 7 stopped)");
SYSCTL_INT(_kern_hakios, OID_AUTO, slpi_services, CTLFLAG_RD | CTLFLAG_LOCKED,
    &slpi_services, 0, "SLPI QRTR service count");
SYSCTL_INT(_kern_hakios, OID_AUTO, slpi_error, CTLFLAG_RD | CTLFLAG_LOCKED,
    &slpi_error, 0, "SLPI bring-up failure stage");
SYSCTL_INT(_kern_hakios, OID_AUTO, slpi_sensors, CTLFLAG_RD | CTLFLAG_LOCKED,
    &slpi_sensors, 0, "SSC discovery: gyro=1 mag=2 accel=4 registry=8 light=16");

static struct slpi_samples_v1 slpi_samples = {.version = 1};
static struct slpi_environment_v1 slpi_environment = {.version = 1};
static unsigned slpi_sample_sequence;
static int slpi_samples_read SYSCTL_HANDLER_ARGS
{
    (void)oidp; (void)arg1; (void)arg2;
    struct slpi_samples_v1 copy;
    for (unsigned retry = 0; retry < 8; retry++) {
        unsigned before = __atomic_load_n(&slpi_sample_sequence, __ATOMIC_ACQUIRE);
        if (before & 1) continue;
        memcpy(&copy, &slpi_samples, sizeof(copy));
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (before == __atomic_load_n(&slpi_sample_sequence, __ATOMIC_RELAXED)) return SYSCTL_OUT(req, &copy, sizeof(copy));
    }
    return EBUSY;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, slpi_samples, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, slpi_samples_read, "S,slpi_samples_v1", "Live SSC vectors; version 1, gyro/mag/accel");

static int slpi_environment_read SYSCTL_HANDLER_ARGS
{
    (void)oidp; (void)arg1; (void)arg2;
    struct slpi_environment_v1 copy;
    for (unsigned retry = 0; retry < 8; retry++) {
        unsigned before = __atomic_load_n(&slpi_sample_sequence, __ATOMIC_ACQUIRE);
        if (before & 1) continue;
        memcpy(&copy, &slpi_environment, sizeof(copy));
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (before == __atomic_load_n(&slpi_sample_sequence, __ATOMIC_RELAXED)) return SYSCTL_OUT(req, &copy, sizeof(copy));
    }
    return EBUSY;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, slpi_environment, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, slpi_environment_read, "S,slpi_environment_v1", "SSC ambient light in lux");

static struct {uint64_t low, high; bool configured;} slpi_sensor[4];
static const char *const slpi_types[] = {"gyro", "mag", "accel", "ambient_light"};

static struct {
    const struct hakios_qrtr_ops *ops;
    struct hakios_qrtr_port *handle;
    uint32_t node, port;
    unsigned received;
} slpi_ssc;

static void slpi_ssc_event(void *ctx, uint64_t low, uint64_t high, uint32_t message,
                           uint64_t ticks, struct ssc_slice input)
{
    (void)ctx;
    if (message == 1025) {
        for (unsigned k = 0; k < 4; k++) if (slpi_sensor[k].low == low && slpi_sensor[k].high == high && (low | high)) {
            uint32_t axes[3], quality;
            if (k == 3) {
                uint32_t lux;
                if (!ticks || !ssc_light(input, &lux, &quality) ||
                    (slpi_environment.light.count && ticks <= slpi_environment.light.ticks)) return;
                __atomic_fetch_add(&slpi_sample_sequence, 1, __ATOMIC_ACQ_REL);
                slpi_environment.light.count++; slpi_environment.light.ticks = ticks;
                slpi_environment.light.lux = lux; slpi_environment.light.accuracy = quality;
                slpi_environment.valid = 1;
                __atomic_fetch_add(&slpi_sample_sequence, 1, __ATOMIC_RELEASE);
                if (slpi_environment.light.count == 1 || !(slpi_environment.light.count % 100))
                    say("slpi: SSC light count=%llu ticks=%llu lux-bits=%08x accuracy=%u\n",
                        slpi_environment.light.count, ticks, lux, quality);
                return;
            }
            if (!ticks || !ssc_vector(input, axes, &quality)) return;
            struct slpi_vector_v1 *sample = k == 0 ? &slpi_samples.gyro : k == 1 ? &slpi_samples.mag : &slpi_samples.accel;
            if (sample->count && ticks <= sample->ticks) return;
            __atomic_fetch_add(&slpi_sample_sequence, 1, __ATOMIC_ACQ_REL);
            sample->count++; sample->ticks = ticks; memcpy(sample->axis, axes, sizeof(axes)); sample->accuracy = quality;
            slpi_samples.valid |= 1u << k;
            __atomic_fetch_add(&slpi_sample_sequence, 1, __ATOMIC_RELEASE);
            if (sample->count == 1 || !(sample->count % 20))
                say("slpi: SSC sample type=%s count=%llu ticks=%llu bits=%08x/%08x/%08x accuracy=%u\n",
                    slpi_types[k], sample->count, ticks, axes[0], axes[1], axes[2], quality);
            return;
        }
        return;
    }
    if (low != 0xababababababababull || high != low || message != 768) return;
    char type[32] = {0};
    struct ssc_slice saved = input;
    while (input.size) {
        struct ssc_field field;
        if (!ssc_next(&input, &field)) return;
        if (field.number == 1) {
            if (field.wire != 2 || !field.bytes.size || field.bytes.size >= sizeof(type) || type[0] ||
                memchr(field.bytes.data, 0, field.bytes.size)) return;
            memcpy(type, field.bytes.data, field.bytes.size);
        } else if (field.number == 2) {
            uint64_t a = 0, b = 0;
            if (field.wire != 2 || !ssc_uid(field.bytes, &a, &b)) return;
        }
    }
    if (!type[0]) return;
    unsigned count = 0;
    while (saved.size) {
        struct ssc_field field;
        if (!ssc_next(&saved, &field)) return;
        if (field.number != 2) continue;
        uint64_t a = 0, b = 0;
        if (!ssc_uid(field.bytes, &a, &b)) return;
        if (!(a | b)) continue;
        if (count++ < 4) say("slpi: SSC sensor=%s UID=%016llx/%016llx\n", type, a, b);
        for (unsigned k = 0; k < 4; k++) if (!strcmp(type, slpi_types[k]) && !(slpi_sensor[k].low | slpi_sensor[k].high)) {
            slpi_sensor[k].low = a; slpi_sensor[k].high = b;
        }
        if (!strcmp(type, "gyro")) slpi_sensors |= 1;
        if (!strcmp(type, "mag")) slpi_sensors |= 2;
        if (!strcmp(type, "accel")) slpi_sensors |= 4;
        if (!strcmp(type, "registry")) slpi_sensors |= 8;
        if (!strcmp(type, "ambient_light")) slpi_sensors |= 16;
    }
    say("slpi: SSC type=%s count=%u discovered=%#x\n", type, count, slpi_sensors);
}

static void slpi_ssc_receive(void *ctx, uint32_t node, uint32_t port, const void *data, size_t size)
{
    (void)ctx;
    if (node != slpi_ssc.node || port != slpi_ssc.port) return;
    unsigned error = 0;
    bool okay = ssc_report(data, size, slpi_ssc_event, NULL, &error);
    if (size >= 7 && ((const uint8_t *)data)[0] == 2) {
        const uint8_t *p = data;
        for (size_t at = 7; at + 3 <= size;) {
            unsigned type = p[at], length = ssc_u16(p + at + 1); at += 3;
            if (length > size - at) break;
            if (type == 0x11 && length == 4) {
                uint32_t response = ssc_u32(p + at);
                say("slpi: SSC internal response=%u\n", response);
                if (okay && !error && !response) slpi_ssc_ready = true;
            }
            at += length;
        }
    }
    if (slpi_ssc.received++ < 32)
        say("slpi: SSC receive bytes=%lu valid=%u error=%u\n", size, okay, error);
}

static void slpi_ssc_discover(struct slpi_glink *link, uint32_t node, uint32_t port)
{
    if (slpi_ssc.handle) return;
    slpi_ssc.ops = slpi_glink_qrtr_ops(link);
    if (!slpi_ssc.ops) return;
    slpi_ssc.node = node; slpi_ssc.port = port;
    slpi_ssc.handle = slpi_ssc.ops->open(slpi_ssc_receive, NULL, NULL);
    if (!slpi_ssc.handle) return;
    const char *const types[] = {"registry", "gyro", "mag", "accel", "ambient_light"};
    for (unsigned n = 0; n < 5; n++) {
        uint8_t request[128];
        size_t size = ssc_discover(request, sizeof(request), (uint16_t)n + 1, types[n]);
        int error = size ? slpi_ssc.ops->send(slpi_ssc.handle, node, port, request, size) : EINVAL;
        say("slpi: SSC discover type=%s send=%d\n", types[n], error);
    }
}

static void slpi_ssc_stream_tick(void)
{
    if (!slpi_ssc.handle || slpi_stopping) return;
    for (unsigned k = 0; k < 4; k++) if (!slpi_sensor[k].configured && (slpi_sensor[k].low | slpi_sensor[k].high)) {
        uint8_t request[128];
        size_t bytes = ssc_stream_mode(request, sizeof(request), (uint16_t)(100 + k), slpi_sensor[k].low, slpi_sensor[k].high, k == 3);
        int error = bytes ? slpi_ssc.ops->send(slpi_ssc.handle, slpi_ssc.node, slpi_ssc.port, request, bytes) : EINVAL;
        slpi_sensor[k].configured = error == 0;
        say("slpi: SSC enable type=%s mode=%s send=%d\n", slpi_types[k], k == 3 ? "on-change" : "20Hz", error);
    }
}

static bool slpi_load(void)
{
    uint32_t bytes = 0, lowest = UINT32_MAX, highest = 0;
    uint8_t *mdt = fs_slurp("image/slpi.mdt", &bytes);
    vm_offset_t header = 0;
    volatile uint64_t *mapped = NULL;
    uint8_t *chunk = NULL;
    uint64_t answer = ~0ull;
    bool okay = false, relocatable = false;
    struct elf_phdr segments[MAX_SEGMENTS];
    unsigned indices[MAX_SEGMENTS], count = 0;
    const uint32_t chunk_size = 65536;
    if (!mdt) return false;
    if (bytes < 52 || bytes > PAGE_SIZE || memcmp(mdt, "\177ELF\1\1\1", 7)) goto out;
    uint32_t phoff; uint16_t phsize, phcount;
    memcpy(&phoff, mdt + 28, 4);
    memcpy(&phsize, mdt + 42, 2);
    memcpy(&phcount, mdt + 44, 2);
    if (phsize != 32 || !phcount || phcount > MAX_SEGMENTS || phoff > bytes ||
        phcount > (bytes - phoff) / 32) goto out;
    for (unsigned i = 0; i < phcount; i++) {
        struct elf_phdr ph;
        memcpy(&ph, mdt + phoff + i * 32, sizeof(ph));
        if (ph.type != 1 || MDT_HASH(ph.flags) || !ph.memory_size) continue;
        if (ph.file_size > ph.memory_size || (uint64_t)ph.paddr + ph.memory_size > UINT32_MAX ||
            (ph.paddr & 7)) goto out;
        relocatable |= (ph.flags & (1u << 27)) != 0;
        lowest = MIN(lowest, ph.paddr);
        highest = MAX(highest, ph.paddr + ph.memory_size);
        segments[count] = ph; indices[count++] = i;
    }
    if (!count || lowest & 4095 || highest > UINT32_MAX - 4095) goto out;
    uint32_t origin = relocatable ? lowest : POLARIS_SLPI_BASE;
    if (lowest < origin || (uint64_t)((highest + 4095) & ~4095u) - origin > POLARIS_SLPI_SIZE) goto out;
    for (unsigned i = 0; i < count; i++) {
        uint32_t rounded = (segments[i].memory_size + 7) & ~7u;
        if (rounded < segments[i].memory_size ||
            (uint64_t)segments[i].paddr - origin + rounded > POLARIS_SLPI_SIZE) goto out;
        for (unsigned j = 0; j < i; j++)
            if ((uint64_t)segments[i].paddr < (uint64_t)segments[j].paddr + ((segments[j].memory_size + 7) & ~7u) &&
                (uint64_t)segments[j].paddr < (uint64_t)segments[i].paddr + rounded) goto out;
        if (segments[i].file_size) {
            char name[32]; struct fs_file file;
            snprintf(name, sizeof(name), "image/slpi.b%02u", indices[i]);
            if (!fs_lookup(name, &file) || file.dir || file.size != segments[i].file_size) goto out;
        }
    }
    say("slpi: firmware %u segments, origin %#x, reserved %#x/%#x, relocated=%u\n",
        count, origin, POLARIS_SLPI_BASE, POLARIS_SLPI_SIZE, relocatable);
    if (kmem_alloc(kernel_map, &header, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
                   VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) goto out;
    memcpy((void *)header, mdt, bytes);
    for (vm_offset_t line = header; line < header + PAGE_SIZE; line += 64)
        __asm__ volatile ("dc civac, %0" : : "r" (line) : "memory");
    settle();
    if (scm("SLPI metadata", SCM_PAS_INIT_IMAGE, SCM_VALUE_AND_BUFFER,
            POLARIS_SLPI_PAS, kvtophys(header), 0, 0, &answer) || answer) goto out;
    if (scm("SLPI reserved memory", SCM_PAS_MEM_SETUP, SCM_THREE_VALUES,
            POLARIS_SLPI_PAS, POLARIS_SLPI_BASE,
            ((highest + 4095) & ~4095u) - origin, 0, &answer) || answer) goto out;
    chunk = pa_dsp_allocate(chunk_size, Z_WAITOK);
    mapped = (volatile uint64_t *)ml_io_map_unmappable(POLARIS_SLPI_BASE, POLARIS_SLPI_SIZE, VM_WIMG_WCOMB);
    if (!chunk || !mapped) goto out;
    for (unsigned pass = 0; pass < 2; pass++) {
        for (unsigned s = 0; s < count; s++) {
            char name[32]; struct fs_file file = {0};
            uint32_t memory = (segments[s].memory_size + 7) & ~7u;
            if (segments[s].file_size) {
                snprintf(name, sizeof(name), "image/slpi.b%02u", indices[s]);
                if (!fs_lookup(name, &file)) goto out;
            }
            for (uint32_t at = 0; at < memory; at += chunk_size) {
                if (__atomic_load_n(&slpi_stopping, __ATOMIC_ACQUIRE)) goto out;
                uint32_t take = MIN(chunk_size, memory - at);
                uint32_t from_file = at < segments[s].file_size ? MIN(take, segments[s].file_size - at) : 0;
                bzero(chunk, take);
                if (from_file && fs_file_read(&file, at, chunk, from_file)) goto out;
                volatile uint64_t *dest = mapped + (segments[s].paddr - origin + at) / 8;
                for (uint32_t n = 0; n < take; n += 8) {
                    uint64_t word; memcpy(&word, chunk + n, 8);
                    if (!pass) dest[n / 8] = word;
                    else if (dest[n / 8] != word) goto out;
                }
            }
        }
        settle();
    }
    okay = true;
out:
    if (mapped) ml_io_unmap((vm_offset_t)mapped, POLARIS_SLPI_SIZE);
    if (chunk) pa_dsp_free(chunk, chunk_size);
    if (header) kmem_free(kernel_map, header, PAGE_SIZE);
    pa_dsp_free(mdt, bytes);
    say("slpi: firmware load/readback=%u\n", okay);
    return okay;
}

static bool slpi_prepare(void)
{
    struct smp2p words;
    if (remote_words(&slpi_remote, &words) && (dsp_state(&words) & DSP_READY) &&
        !(dsp_state(&words) & DSP_STOP_ACK)) {
        say("slpi: already running; refusing to overwrite active firmware\n");
        return false;
    }
    const char *const names[] = {"master-kernel"};
    uint32_t cacheline = 0, psize = 0, size = 0;
    uint32_t partition = smem_partition(SMEM_US, 3, &cacheline, &psize);
    if (!partition) return false;
    make_our_item(3, 430, names, 1);
    slpi_remote.our_item = item_find(partition, cacheline, 430, &size);
    if (!slpi_remote.our_item || size < sizeof(struct smp2p)) return false;
    smp2p_fill(slpi_remote.our_item, 3, names, 1);
    if (!lock_take()) return false;
    bool okay = true;
    const uint32_t items[] = {478, 479}, sizes[] = {32, 16384};
    for (unsigned i = 0; i < 2; i++) {
        uint32_t at = item_find(partition, cacheline, items[i], &size);
        if (!at && item_make_locked(partition, items[i], sizes[i]))
            at = item_find(partition, cacheline, items[i], &size);
        if (!at || size != sizes[i]) { okay = false; break; }
        for (uint32_t n = 0; n < size; n += 4) smem_poke(at + n, 0);
    }
    lock_give();
    settle();
    return okay;
}

static void slpi_ring(void *ctx) { (void)ctx; ring(1u << 24); }

static void slpi_thread(void *unused, wait_result_t result)
{
    (void)unused; (void)result;
    struct slpi_glink *link = NULL;
    bool image_on = false, lcx_voted = false, lmx_voted = false;
    uint64_t answer = ~0ull;
    __atomic_store_n(&slpi_worker_alive, 1, __ATOMIC_RELEASE);
    slpi_stage = 1;
    /* ADSP first mounts the read-only FAT and completes its own firmware load.
     * Its ongoing PCM worker no longer uses FAT parser scratch at stage 6. */
    for (unsigned n = 0; n < 600 && pa_dsp_stage < 6 &&
         !__atomic_load_n(&slpi_stopping, __ATOMIC_ACQUIRE); n++)
        delay_for_interval(100, NSEC_PER_MSEC);
    if (pa_dsp_stage < 6 || !fs.ok || !hakios_sta_present() || slpi_stopping) goto out;
    slpi_stage = 2;
    if (!slpi_prepare() || !slpi_load()) goto out;
    slpi_stage = 3;
    lcx_voted = rpmh_level("lcx.lvl", 256);
    if (!lcx_voted) goto out;
    lmx_voted = rpmh_level("lmx.lvl", 256);
    if (!lmx_voted) goto out;
    if (!qmp_send("{class: image, res: load_state, name: slpi, val: on}")) goto out;
    image_on = true;
    ring(1u << 26);
    if (scm("SLPI authenticate/start", SCM_PAS_AUTH_AND_RESET, SCM_ONE_VALUE,
            POLARIS_SLPI_PAS, 0, 0, 0, &answer) || answer) goto out;
    slpi_running = true;
    slpi_stage = 4;
    bool ready = false;
    for (unsigned n = 0; n < 10000 && !slpi_stopping; n++) {
        struct smp2p words;
        if (remote_words(&slpi_remote, &words)) {
            remote_listen(&slpi_remote, &words);
            uint32_t state = dsp_state(&words);
            if (state & DSP_FATAL) { remote_crash_reason(&slpi_remote); break; }
            if (state & DSP_READY) { ready = true; break; }
        }
        delay_for_interval(1, NSEC_PER_MSEC);
    }
    if (!ready) goto out;
    slpi_stage = 5;
    struct slpi_glink_cfg cfg = {0};
    cfg.name = "dsps"; cfg.remote_pid = 3; cfg.qrtr_node_hint = 9;
    cfg.ctx = &slpi_remote; cfg.smem_item = audio_item; cfg.smem_read = svc_read;
    cfg.smem_write32 = svc_write32; cfg.ring = slpi_ring;
    cfg.sleep_us = svc_sleep_us; cfg.now_us = svc_now_us; cfg.log = svc_log;
    link = slpi_glink_create(&cfg);
    if (!link || slpi_glink_start(link)) goto out;
    const uint32_t raw_sizes[] = {512, 512, 4096, 4096};
    struct slpi_glink_raw_cfg raw = {.name="fastrpcglink-apps-dsp", .local_cid=2,
        .intent_sizes=raw_sizes, .intent_count=4, .receive=slpi_rpc_receive};
    slpi_rpc.channel = slpi_glink_add_raw(link, &raw);
    if (!slpi_rpc.channel) goto out;
    slpi_stage = 6;
    /* Remain live until shutdown. The transport and real vectors were verified
     * in g06; a timer must not silently freeze a foreground sensor client. */
    int previous = -1;
    uint64_t service_check = 0;
    unsigned previous_interval = 0;
    for (; !slpi_stopping;) {
        slpi_glink_poll_once(link);
        slpi_rpc_tick();
        slpi_ssc_stream_tick();
        if (now_us() >= service_check) {
            service_check = now_us() + 5000000;
            struct slpi_qrtr_server servers[32];
            int count = slpi_glink_qrtr_servers(link, servers, 32);
            slpi_services = MAX(0, count);
            if (count != previous) {
                say("slpi: QRTR services=%d\n", count);
                for (int i = 0; i < count; i++)
                    say("slpi: service=%u version=%u instance=%u node=%u port=%u\n",
                        servers[i].service, servers[i].version, servers[i].instance, servers[i].node, servers[i].port);
                previous = count;
            }
            for (int i = 0; i < count; i++)
                if (servers[i].service == 400 && servers[i].version == 1)
                    slpi_ssc_discover(link, servers[i].node, servers[i].port);
            if (!audio_alive(&slpi_remote)) { remote_crash_reason(&slpi_remote); goto out; }
        }
        uint64_t poll_deadline;
        /* Keep sensor streams live for background clients, but drain queued
         * reports in batches while the display is confirmed stopped. Startup
         * and recovery retain the 1 ms cadence. Health checks use wall time. */
        unsigned interval = slpi_samples.valid == 7 ?
            (hakios_polaris_display_suspended() ? 40 : 5) : 1;
        if (interval != previous_interval) {
            say("slpi: display idle polling=%u ms (sensor streams retained)\n", interval);
            previous_interval = interval;
        }
        clock_interval_to_deadline(interval, NSEC_PER_MSEC, &poll_deadline);
        if (assert_wait_deadline((event_t)&slpi_stopping, THREAD_UNINT, poll_deadline) == THREAD_WAITING)
            thread_block(THREAD_CONTINUE_NULL);
    }
out:
    if (slpi_stage < 6) slpi_error = slpi_stage;
    if (slpi_ssc.handle) { slpi_ssc.ops->close(slpi_ssc.handle); slpi_ssc.handle = NULL; }
    if (link) { slpi_glink_stop(link); slpi_glink_destroy(link); }
    if (slpi_running) {
        (void)remote_ask_to_stop(&slpi_remote, "SLPI", 1000);
        if (!scm("SLPI shutdown", SCM_PAS_SHUTDOWN, SCM_ONE_VALUE,
                 POLARIS_SLPI_PAS, 0, 0, 0, &answer) && !answer) slpi_running = false;
    }
    if (image_on && !slpi_running)
        (void)qmp_send("{class: image, res: load_state, name: slpi, val: off}");
    if (!slpi_running) {
        if (lcx_voted) (void)rpmh_level("lcx.lvl", 0);
        if (lmx_voted) (void)rpmh_level("lmx.lvl", 0);
    }
    slpi_rpc_release(!slpi_running);
    say("slpi: discovery finished stage=%d error=%d services=%d running=%u\n",
        slpi_stage, slpi_error, slpi_services, slpi_running);
    slpi_stage = 7;
    __atomic_store_n(&slpi_worker_alive, 0, __ATOMIC_RELEASE);
    thread_terminate(current_thread());
}

static void polaris_slpi_init(void)
{
    uint32_t enabled = POLARIS_SLPI_TRIAL;
    (void)PE_parse_boot_argn("slpi", &enabled, sizeof(enabled));
    if (enabled != 1) return;
    thread_t thread;
    if (kernel_thread_start(slpi_thread, NULL, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}

static void polaris_slpi_stop(unsigned wait)
{
    __atomic_store_n(&slpi_stopping, 1, __ATOMIC_RELEASE);
    if (wait) for (unsigned n = 0; n < 300 && __atomic_load_n(&slpi_worker_alive, __ATOMIC_ACQUIRE); n++)
        delay_for_interval(10, NSEC_PER_MSEC);
    char line[180];
    snprintf(line, sizeof(line), "slpi: exit stage=%d error=%d services=%d active=%u worker=%u\n",
             slpi_stage, slpi_error, slpi_services, slpi_running, slpi_worker_alive);
    loader_log_line(line);
}
