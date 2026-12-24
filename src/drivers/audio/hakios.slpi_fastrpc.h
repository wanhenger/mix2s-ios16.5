/* SPDX-License-Identifier: MIT
 * SLPI FastRPC sensor-PD client. Shares only memory allocated for this client;
 * pages remain pinned if shutdown or ownership reclamation cannot be proven.
 * Wire layout follows the documented Linux FastRPC message/argument ABI.
 */
#include "hakios.fastrpc-wire.h"
#include "hakios.slpi-files.h"
static struct {
    struct slpi_glink *channel;
    vm_offset_t memory;
    uint64_t physical, owners, context;
    bool reply, attempted, shared, reserved, pending, failed;
    int32_t result;
    unsigned stage, inputs, outputs, calls, reverse_errors, bad_parameters;
    struct srpc_arg args[8]; uint32_t offsets[8];
    uint64_t deadline;
    vm_offset_t files_view;
    struct srfs files;
    uint8_t primitive[16], error[256], incoming[4096], returned[8192];
    uint32_t listener, reverse_context, reverse_result, returned_bytes;
    char soc_text[6][32];
} slpi_rpc;

static void slpi_rpc_cache(vm_offset_t address, size_t bytes)
{
    for (vm_offset_t line = address; line < address + bytes; line += 64)
        __asm__ volatile ("dc civac, %0" : : "r" (line) : "memory");
    settle();
}

static bool slpi_rpc_owners(uint64_t next)
{
    vm_offset_t page = 0;
    if (kmem_alloc(kernel_map, &page, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
                   VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) return false;
    uint32_t *source = (void *)page;
    uint64_t *region = (void *)(page + 64), *extra = (void *)(page + 512);
    struct {uint32_t vmid, perm; uint64_t context; uint32_t context_size, reserved;} *dest = (void *)(page + 128);
    unsigned sources = 0, destinations = 0;
    for (unsigned bit = 0; bit < 32; bit++) {
        if (slpi_rpc.owners & (1ull << bit)) source[sources++] = bit;
        if (next & (1ull << bit)) {dest[destinations].vmid = bit; dest[destinations++].perm = bit == 3 ? 7 : 6;}
    }
    region[0] = slpi_rpc.physical; region[1] = PAGE_SIZE;
    uint64_t phys = kvtophys(page), answer = ~0ull;
    extra[0] = sources * 4; extra[1] = phys + 128; extra[2] = destinations * sizeof(*dest); extra[3] = 0;
    slpi_rpc_cache(page, PAGE_SIZE);
    int result = scm("SLPI FastRPC DMA ownership", SCM_CALL(0xc, 0x16), 0x1117,
                     phys + 64, 16, phys, phys + 512, &answer);
    kmem_free(kernel_map, page, PAGE_SIZE);
    say("slpi: FastRPC ownership result=%d answer=%#llx\n", result, answer);
    if (result || answer) return false;
    slpi_rpc.owners = next;
    return true;
}

static void slpi_rpc_receive(void *ctx, const void *data, size_t bytes)
{
    (void)ctx;
    const uint8_t *input = data;
    if (bytes < 12) return;
    uint64_t context = ssc_u64(input);
    int32_t result = (int32_t)ssc_u32(input + 8);
    if (slpi_rpc.calls < 12 || result)
        say("slpi: FastRPC response context=%#llx result=%#x bytes=%lu\n", context, result, bytes);
    if (slpi_rpc.pending && context == slpi_rpc.context) {slpi_rpc.result = result; slpi_rpc.reply = true;}
}

static bool slpi_rpc_record(vm_offset_t view, const char *name, uint32_t *offset, uint32_t *length)
{
    const uint8_t *payload = (const uint8_t *)view;
    uint32_t bytes = ssc_u32(payload + 4), at = 8;
    char expected[16] = {0}; size_t n = strlen(name);
    if (n >= sizeof(expected) || ssc_u32(payload) != 0x50554e58 || bytes > 0x03f00000 - 8) return false;
    memcpy(expected, name, n);
    while (at <= bytes + 8 && bytes + 8 - at >= 24) {
        const uint8_t *record = payload + at;
        uint32_t size = ssc_u32(record + 16); at += 24;
        if (size > bytes + 8 - at || size > UINT32_MAX - 15 || ssc_u32(record + 20)) return false;
        if (!memcmp(record, expected, 16)) {*offset = at; *length = size; return true;}
        uint32_t step = (size + 15) & ~15u;
        if (step > bytes + 8 - at) return false;
        at += step;
    }
    return false;
}

static bool slpi_rpc_allocate(void)
{
    kern_return_t allocation = kmem_alloc_contig(kernel_map, &slpi_rpc.memory, PAGE_SIZE, PAGE_SIZE - 1,
        (ppnum_t)(0xffffffffull >> PAGE_SHIFT), 0, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
        VM_KERN_MEMORY_IOKIT);
    say("slpi: FastRPC DMA32 allocation status=%d\n", allocation);
    if (allocation == KERN_SUCCESS) {
        slpi_rpc.physical = kvtophys(slpi_rpc.memory);
        say("slpi: FastRPC allocator physical=%#llx\n",slpi_rpc.physical);
    }
    else {
        /* Only use an explicit slpi.dma record from our verified payload.
         * Never infer free space from adjacent firmware/reserved regions. */
        vm_offset_t view=ml_io_map_unmappable(0xf0000000,0x03f00000,VM_WIMG_WCOMB);
        if (!view) return false;
        uint32_t at = 0, bytes = 0;
        if (slpi_rpc_record(view, "slpi.dma", &at, &bytes) && bytes == 65536 && !(at & (PAGE_SIZE - 1))) {
            slpi_rpc.physical = 0xf0000000ull + at; slpi_rpc.reserved = true;
        }
        ml_io_unmap(view,0x03f00000);
        if (!slpi_rpc.reserved) return false;
        slpi_rpc.memory=ml_io_map_unmappable(slpi_rpc.physical,PAGE_SIZE,VM_WIMG_WCOMB);
        if (!slpi_rpc.memory) return false;
        bzero((void *)slpi_rpc.memory,PAGE_SIZE);
        say("slpi: FastRPC explicit reserved payload DMA at %#llx\n",slpi_rpc.physical);
    }
    if (!slpi_rpc.physical || slpi_rpc.physical + PAGE_SIZE > 0x100000000ull ||
        (slpi_rpc.physical & (PAGE_SIZE - 1))) {
        if (slpi_rpc.reserved) ml_io_unmap(slpi_rpc.memory,PAGE_SIZE);
        else kmem_free(kernel_map, slpi_rpc.memory, PAGE_SIZE);
        slpi_rpc.memory = 0; return false;
    }
    slpi_rpc.owners = 1ull << 3;
    slpi_rpc.shared = slpi_rpc_owners((1ull << 3) | (1ull << 5) | (1ull << 6) | (1ull << 15));
    if (!slpi_rpc.shared) {
        if (slpi_rpc.reserved) ml_io_unmap(slpi_rpc.memory,PAGE_SIZE);
        else kmem_free(kernel_map, slpi_rpc.memory, PAGE_SIZE);
        slpi_rpc.memory = 0;
    }
    return slpi_rpc.shared;
}

static bool slpi_rpc_begin(uint32_t handle, unsigned method, unsigned inputs, unsigned outputs,
                           const struct srpc_arg *args, bool kernel_client)
{
    if (slpi_rpc.pending || slpi_rpc.failed || method > 31 || !slpi_rpc.memory) return false;
    if (!srpc_pack((void *)slpi_rpc.memory, PAGE_SIZE, slpi_rpc.physical,
                    inputs, outputs, args, slpi_rpc.offsets)) {slpi_rpc.failed = true; return false;}
    if (kernel_client) {
        const uint8_t *wire = (const uint8_t *)slpi_rpc.memory;
        say("slpi: FastRPC attach wire pointer=%#llx length=%llu count=%u index=%u page=%#llx bytes=%llu client=%#x\n",
            ssc_u64(wire), ssc_u64(wire + 8), ssc_u32(wire + 16), ssc_u32(wire + 20),
            ssc_u64(wire + 24), ssc_u64(wire + 32), ssc_u32(wire + slpi_rpc.offsets[0]));
    }
    slpi_rpc.inputs = inputs; slpi_rpc.outputs = outputs;
    if (inputs + outputs) memcpy(slpi_rpc.args, args, (inputs + outputs) * sizeof(*args));
    slpi_rpc_cache(slpi_rpc.memory, PAGE_SIZE);
    struct {uint32_t client, tid; uint64_t context; uint32_t handle, scalars; uint64_t address, size;} message = {0};
    _Static_assert(sizeof(message) == 40, "FastRPC message layout");
    message.client = kernel_client ? 0 : 0x7373; message.tid = 0x7373;
    message.context = slpi_rpc.context = ((uint64_t)++slpi_rpc.calls << 16) | 2;
    message.handle = handle; message.scalars = method << 24 | inputs << 16 | outputs << 8;
    message.address = slpi_rpc.physical; message.size = PAGE_SIZE;
    slpi_rpc.reply = false; slpi_rpc.pending = true;
    /* next2 legitimately waits indefinitely when firmware has no file work.
     * The asynchronous poller and shutdown path remain responsive. */
    slpi_rpc.deadline = slpi_rpc.stage == 6 ? 0 : now_us() + 3000000;
    int error = slpi_glink_raw_send(slpi_rpc.channel, &message, sizeof(message), 1000);
    if (error) {slpi_rpc.failed = true; say("slpi: FastRPC send failed stage=%u error=%d\n", slpi_rpc.stage, error);}
    return !error;
}

static void slpi_rpc_socinfo(void)
{
    uint32_t cacheline = 0, size = 0, length = 0;
    uint32_t partition = smem_partition(SMEM_GLOBAL, SMEM_GLOBAL, &cacheline, &size);
    uint32_t at = partition ? item_find(partition, cacheline, 137, &length) : 0;
    if (!at) {
        uint32_t record[4];
        if (smem_peek(208 + 137 * 16, record, sizeof(record)) && record[0] &&
            record[1] < SMEM_SIZE && record[2] <= SMEM_SIZE - record[1]) {at = record[1]; length = record[2];}
    }
    uint8_t info[68];
    if (!at || length < sizeof(info) || !smem_peek(at, info, sizeof(info)) || ssc_u32(info + 4) != 321) {
        say("slpi: sensor config SoC metadata unavailable\n"); return;
    }
    static const char *names[] = {"soc_id", "revision", "hw_platform", "platform_version", "platform_subtype", "platform_subtype_id"};
    uint32_t version = ssc_u32(info + 8), subtype = ssc_u32(info + 64);
    snprintf(slpi_rpc.soc_text[0], 32, "%u\n", ssc_u32(info + 4));
    snprintf(slpi_rpc.soc_text[1], 32, "%u.%u\n", version >> 16, version & 65535);
    /* The product is verified as polaris by the host before temporary boot.
     * This selects the OEM sensor configuration, independently of SoC board IDs. */
    snprintf(slpi_rpc.soc_text[2], 32, "POLARIS\n");
    snprintf(slpi_rpc.soc_text[3], 32, "%u\n", ssc_u32(info + 56));
    if (!subtype) snprintf(slpi_rpc.soc_text[4], 32, "Unknown\n");
    snprintf(slpi_rpc.soc_text[5], 32, "%u\n", subtype);
    for (unsigned k = 0; k < 6; k++) {
        char path[80]; snprintf(path, sizeof(path), "/sys/devices/soc0/%s", names[k]);
        int entry = srfs_find(&slpi_rpc.files, path);
        if (entry >= 0) {slpi_rpc.files.entries[entry].data = (const uint8_t *)slpi_rpc.soc_text[k];
                        slpi_rpc.files.entries[entry].bytes = (uint32_t)strlen(slpi_rpc.soc_text[k]);}
    }
    say("slpi: sensor config runtime SoC=%u revision=%u.%u subtype=%u\n", ssc_u32(info + 4), version >> 16, version & 65535, subtype);
}

static bool slpi_rpc_files(void)
{
    uint32_t at = 0, bytes = 0;
    slpi_rpc.files_view = ml_io_map_unmappable(0xf0000000, 0x03f00000, VM_WIMG_WCOMB);
    if (!slpi_rpc.files_view) return false;
    if (!slpi_rpc_record(slpi_rpc.files_view, "slpi.files", &at, &bytes) ||
        !srfs_init(&slpi_rpc.files, (const void *)(slpi_rpc.files_view + at), bytes)) return false;
    say("slpi: read-only sensor files ready entries=%u bytes=%u\n", slpi_rpc.files.count, bytes);
    slpi_rpc_socinfo(); return true;
}

static void slpi_rpc_next(void)
{
    uint32_t primitive[] = {slpi_rpc.reverse_context, slpi_rpc.reverse_result,
                            slpi_rpc.returned_bytes, sizeof(slpi_rpc.incoming)};
    struct srpc_arg args[] = {{primitive, NULL, 16}, {slpi_rpc.returned, NULL, slpi_rpc.returned_bytes},
        {NULL, slpi_rpc.primitive, 16}, {NULL, slpi_rpc.incoming, sizeof(slpi_rpc.incoming)}};
    (void)slpi_rpc_begin(3, 4, 2, 2, args, false);
}

/* Exactly one request may own the shared page. Listener next2 is asynchronous:
 * an idle DSP cannot stall QRTR polling, the UI, or the shutdown worker. */
static void slpi_rpc_tick(void)
{
    if (slpi_stopping || slpi_rpc.failed || !slpi_rpc.channel) return;
    if (!slpi_rpc.attempted) {
        /* GLINK opens before sensor PD initialization completes. g02 attached
         * after SSC Control succeeded; preserve that verified ordering. */
        if (!slpi_ssc_ready) return;
        struct slpi_glink_channel_status status;
        if (slpi_glink_raw_status(slpi_rpc.channel, &status)) return;
        slpi_rpc.attempted = true;
        say("slpi: FastRPC channel open local=%u remote=%u\n", status.local_cid, status.remote_cid);
        if (!slpi_rpc_allocate() || !slpi_rpc_files()) {
            say("slpi: FastRPC DMA/files setup failed\n"); slpi_rpc.failed = true; return;
        }
        uint32_t client = 0x7373; struct srpc_arg arg = {&client, NULL, 4};
        slpi_rpc.stage = 1; (void)slpi_rpc_begin(1, 0, 1, 0, &arg, true); return;
    }
    if (!slpi_rpc.pending) return;
    if (!slpi_rpc.reply) {
        if (slpi_rpc.deadline && now_us() > slpi_rpc.deadline) {
            say("slpi: FastRPC timeout stage=%u; shared page pinned until DSP shutdown\n", slpi_rpc.stage);
            slpi_rpc.failed = true;
        }
        return;
    }
    slpi_rpc_cache(slpi_rpc.memory, PAGE_SIZE);
    slpi_rpc.pending = false;
    if (slpi_rpc.result) {
        say("slpi: FastRPC failed stage=%u result=%#x\n", slpi_rpc.stage, slpi_rpc.result);
        slpi_rpc.failed = true; return;
    }
    for (unsigned k = slpi_rpc.inputs; k < slpi_rpc.inputs + slpi_rpc.outputs; k++) {
        /* Use only our saved bounds; DSP-modified pointer tables are ignored. */
        if (slpi_rpc.args[k].bytes) memcpy(slpi_rpc.args[k].output,
            (const void *)(slpi_rpc.memory + slpi_rpc.offsets[k]), slpi_rpc.args[k].bytes);
    }
    if (slpi_rpc.stage == 1) {
        say("slpi: FastRPC sensor-PD attach result=0\n");
        const char name[] = "adsp_default_listener"; uint32_t primitive[] = {sizeof(name), sizeof(slpi_rpc.error)};
        struct srpc_arg args[] = {{primitive,NULL,8},{name,NULL,sizeof(name)},
            {NULL,slpi_rpc.primitive,8},{NULL,slpi_rpc.error,sizeof(slpi_rpc.error)}};
        slpi_rpc.stage = 2; (void)slpi_rpc_begin(0, 0, 2, 2, args, false);
    } else if (slpi_rpc.stage == 2) {
        slpi_rpc.listener = ssc_u32(slpi_rpc.primitive);
        uint32_t error = ssc_u32(slpi_rpc.primitive + 4);
        say("slpi: FastRPC listener open handle=%#x error=%#x\n", slpi_rpc.listener, error);
        if (error || !slpi_rpc.listener) {slpi_rpc.failed = true; return;}
        slpi_rpc.stage = 3; (void)slpi_rpc_begin(slpi_rpc.listener, 0, 0, 0, NULL, false);
    } else if (slpi_rpc.stage == 3) {
        say("slpi: FastRPC listener registered\n");
        uint32_t primitive[] = {slpi_rpc.listener, sizeof(slpi_rpc.error)};
        struct srpc_arg args[] = {{primitive,NULL,8},{NULL,slpi_rpc.primitive,4},{NULL,slpi_rpc.error,sizeof(slpi_rpc.error)}};
        slpi_rpc.stage = 4; (void)slpi_rpc_begin(0, 1, 1, 2, args, false);
    } else if (slpi_rpc.stage == 4) {
        slpi_rpc.stage = 5; (void)slpi_rpc_begin(3, 3, 0, 0, NULL, false);
    } else if (slpi_rpc.stage == 5) {
        say("slpi: FastRPC reverse listener ready\n");
        slpi_rpc.stage = 6; slpi_rpc.reverse_result = UINT32_MAX; slpi_rpc_next();
    } else if (slpi_rpc.stage == 6) {
        slpi_rpc.reverse_context = ssc_u32(slpi_rpc.primitive);
        uint32_t handle = ssc_u32(slpi_rpc.primitive + 4), scalars = ssc_u32(slpi_rpc.primitive + 8);
        uint32_t bytes = ssc_u32(slpi_rpc.primitive + 12); size_t written = 0;
        if (bytes > sizeof(slpi_rpc.incoming)) {
            say("slpi: reverse input exceeds capacity bytes=%u\n", bytes); slpi_rpc.failed = true; return;
        }
        slpi_rpc.reverse_result = srfs_dispatch(&slpi_rpc.files, handle, scalars,
            slpi_rpc.incoming, bytes, slpi_rpc.returned, sizeof(slpi_rpc.returned), &written);
        slpi_rpc.returned_bytes = slpi_rpc.reverse_result ? 0 : (uint32_t)written;
        if (slpi_rpc.reverse_result) slpi_rpc.reverse_errors++;
        if ((!slpi_rpc.reverse_result && (slpi_rpc.calls < 40 ||
                 (slpi_rpc.files.last_path[0] && (slpi_rpc.calls < 1000 || !(slpi_rpc.calls % 256))))) ||
            (slpi_rpc.reverse_result && (slpi_rpc.reverse_errors <= 12 || !(slpi_rpc.reverse_errors % 256))))
            say("slpi: reverse request handle=%u scalars=%#x result=%u bytes=%u path=%s\n",
                handle, scalars, slpi_rpc.reverse_result, bytes, slpi_rpc.files.last_path);
        if (slpi_rpc.reverse_result == 14) slpi_rpc.bad_parameters++; else slpi_rpc.bad_parameters = 0;
        if (slpi_rpc.bad_parameters >= 16) {
            say("slpi: FastRPC failed: repeated invalid reverse requests\n"); slpi_rpc.failed = true; return;
        }
        slpi_rpc_next();
    }
}

static void slpi_rpc_release(bool stopped)
{
    if (slpi_rpc.files_view) {ml_io_unmap(slpi_rpc.files_view, 0x03f00000); slpi_rpc.files_view = 0;}
    if (!slpi_rpc.memory) return;
    if (stopped && (!slpi_rpc.shared || slpi_rpc_owners(1ull << 3))) {
        if (slpi_rpc.reserved) ml_io_unmap(slpi_rpc.memory,PAGE_SIZE);
        else kmem_free(kernel_map, slpi_rpc.memory, PAGE_SIZE);
        slpi_rpc.memory = 0;
        say("slpi: FastRPC DMA reclaimed\n");
    } else say("slpi: FastRPC DMA retained until reset (DSP/ownership not reclaimed)\n");
}
