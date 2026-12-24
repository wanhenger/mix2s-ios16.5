#pragma once
#include <sys/conf.h>
#include <sys/uio.h>
#include <sys/hakios.camera.h>
#include <miscfs/devfs/devfs.h>

static LCK_GRP_DECLARE(camera_api_group, "Polaris camera");
static LCK_MTX_DECLARE(camera_api_lock, &camera_api_group);

static bool api_online, api_running;
static unsigned api_opens, api_sensor = 1, api_mode = ~0u, api_slot;
static uint64_t api_sequence, api_last_read;
static unsigned api_exp_verify; /* >0: read back sensor exposure/gain registers on this frame */
static unsigned api_timing_diag;
#include "hakios.camera.ov5675.h"
static struct sensor_plan api_plan;
static const struct module *api_module;
static struct hakios_camera_frame api_frame;

static bool api_reg(unsigned reg, unsigned value, unsigned bytes) {
    if (!bytes || bytes > 3) return false;
    if (api_sensor == 3 && bytes == 2) {
        /* S5K3M3 expects atomic 16-bit big-endian writes. */
        uint8_t data[2] = { (uint8_t)(value >> 8), (uint8_t)(value & 0xff) };
        return cci_transfer(api_module, (uint16_t)reg, data, 2, false);
    }
    /* IMX363 / OV5675 CamX emits separate 8-bit writes for adjacent registers. */
    for (unsigned i = 0; i < bytes; i++) {
        uint8_t data = (uint8_t)(value >> (8 * (bytes - i - 1)));
        if (!cci_transfer(api_module, (uint16_t)(reg + i), &data, 1, false)) return false;
    }
    return true;
}

static unsigned api_get(unsigned reg, unsigned bytes, unsigned fallback) {
    uint8_t data[3] = { 0 };
    if (!cci_transfer(api_module, (uint16_t)reg, data, bytes, true)) return fallback;
    unsigned v = 0;
    for (unsigned i = 0; i < bytes; i++) v = v * 256 + data[i];
    return v;
}

static bool api_seq(const struct reg_sequence *seq) {
    if (!seq || !seq->count) return true;
    return write_reg_sequence(api_module, seq);
}

static void api_stop(void) {
    focus_down();
    if (api_module && session.acquired) {
        if (api_plan.off.count) (void)api_seq(&api_plan.off);
        else (void)api_reg(0x100, 0, 1);
    }
    sensor_phy_down();
    path_down();
    (void)sensor_down(&session);
    api_running = false;
    if (page_tables) {
        kmem_free(kernel_map, page_tables, round_page((2 + ((frames_bytes + 0x1fffff) >> 21)) * 4096));
        page_tables = 0;
    }
}

static bool api_start(void) {
    const uint8_t *data;
    unsigned size, mode_req;

    if (api_sensor == 2) {
        api_module = &front;
        data = ov5675_table;
        size = sizeof(ov5675_table);
        path_phy_index = 2;
        mode_req = 0;
    } else if (api_sensor == 3) {
        api_module = &tele;
        data = s5k3m3_table;
        size = sizeof(s5k3m3_table);
        path_phy_index = 1;
        mode_req = api_mode == ~0u ? 0u : api_mode;
    } else {
        api_sensor = 1;
        api_module = &rear;
        data = imx363_table;
        size = sizeof(imx363_table);
        path_phy_index = 0;
        mode_req = api_mode == ~0u ? rear_capture_mode : api_mode;
    }

    bzero(&api_plan, sizeof(api_plan));
    path_broken = false;
    if (!decode_plan(api_module, data, size, mode_req, &api_plan)) {
        say("camera-polaris: decode_plan failed sensor=%u mode=%u\n", api_sensor, mode_req);
        return false;
    }
    unsigned stride = RAW10_STRIDE(api_plan.width);
    path_sensor_mode = true;
    bool ready = frames_alloc(api_plan.width, api_plan.height, stride, 1) &&
        sensor_up(&session, api_module) && identify(api_module) &&
        program_standby(api_module, &api_plan) && path_clocks_up();
    if (ready) {
        csid = map_block("CSID lite170", CSID_PHYS, 0x1000);
        ife  = map_block("IFE lite170", IFE_PHYS, 0x4000);
        smmu = map_block("apps SMMU", SMMU_PHYS, 0x1000);
        ready = csid && ife && smmu && smmu_up() && csid_reset() &&
            csid_config(path_phy_index, api_plan.lanes, api_plan.lanes == 2 ? 0x10 : 0x3210, 0,
                        api_plan.width, api_plan.height, false) &&
            ife_config(FRAME_ADDRESSES + CAM_HEADER_BYTES, stride * api_plan.height, stride * api_plan.height) &&
            sensor_phy_up(&api_plan) &&
            (api_plan.on.count ? api_seq(&api_plan.on) : api_reg(0x100, 1, 1));
    }
    if (!ready) { api_stop(); return false; }

    bzero(&api_frame, sizeof(api_frame));
    memcpy(api_frame.magic, HAKIOS_CAMERA_MAGIC, 8);
    api_frame.header_bytes = sizeof(api_frame);
    api_frame.width = api_plan.width;
    api_frame.height = api_plan.height;
    api_frame.stride = stride;
    api_frame.format = 1;
    api_frame.bayer = api_sensor == 2 ? 3 : api_sensor == 3 ? 1 : 0; /* 0=RGGB, 1=GRBG, 3=BGGR */
    api_frame.black = 64;
    api_frame.sensor = api_sensor;
    api_frame.focus = HAKIOS_CAMERA_NO_FOCUS;
    /* Exact line period derived from CamX fps_milli and frame_length_lines. */
    uint64_t denom = (uint64_t)api_plan.fps_milli * api_plan.frame;
    api_frame.line_ns = denom ? (uint32_t)(1000000000000ULL / denom) : 10615u;
    /* OV5675 res0: HTS=0x0316 (790), timing clock=48 MHz. The
     * metadata table rounds to 30 fps; use the physical line period for AE.
     * Consumer read intervals include skipped frames and cannot calibrate it. */
    if (api_sensor == 2 && api_plan.width == 2592 && api_plan.height == 1944)
        api_frame.line_ns = 16458u;
    api_frame.frame_lines_min = api_plan.frame;
    api_frame.frame_lines_max = 65535;
    api_frame.frame_lines = api_plan.frame;
    api_frame.margin = api_sensor == 1 ? 10 : 8;
    api_frame.exposure_lines = api_plan.frame / 2;
    if (api_sensor == 2) {
        api_frame.gain_unity = 128;
        api_frame.gain_max = 1984;
    } else if (api_sensor == 3) {
        api_frame.gain_unity = 32;
        api_frame.gain_max = 512;
    } else {
        api_frame.gain_unity = 1024;
        api_frame.gain_max = 16384;
    }
    api_frame.gain = api_frame.gain_unity;

    if (api_sensor == 1) focus_up(&rear, 26, 100, 600, 240);
    else if (api_sensor == 3) focus_up(&tele, 27, 128, 528, 256);

    api_frame.focus = focus_ready ? focus_position : HAKIOS_CAMERA_NO_FOCUS;
    api_sequence = 0;
    api_slot = 0;
    api_exp_verify = 2; /* verify initial registers on first 2 frames */
    PE_parse_boot_argn("cam_timing_diag", &api_timing_diag, sizeof(api_timing_diag));
    api_running = true;
    say("camera-polaris: Darwin sensor %u (%s) mode=%u streaming %ux%u fps=%u.%u line_ns=%u\n",
        api_sensor, api_module->name, mode_req, api_plan.width, api_plan.height,
        api_plan.fps_milli / 1000, (api_plan.fps_milli % 1000) / 100, api_frame.line_ns);
    return true;
}

static void api_measure(void) {
    api_frame.focus = focus_ready ? focus_position : HAKIOS_CAMERA_NO_FOCUS;
    if (api_sensor == 2) {
        api_frame.exposure_lines = ov5675_exposure_lines(api_get(0x3500, 3, ov5675_exposure_register(api_frame.exposure_lines)));
        api_frame.gain = api_get(0x3508, 2, api_frame.gain);
        api_frame.frame_lines = api_get(0x380e, 2, api_frame.frame_lines);
    } else if (api_sensor == 3) {
        api_frame.exposure_lines = api_get(0x0202, 2, api_frame.exposure_lines);
        api_frame.gain = api_get(0x0204, 2, api_frame.gain);
        api_frame.frame_lines = api_get(0x0340, 2, api_frame.frame_lines);
    } else {
        api_frame.exposure_lines = api_get(0x0202, 2, api_frame.exposure_lines);
        unsigned reg = api_get(0x0204, 2, 0);
        api_frame.gain = reg < 512 ? 524288u / (512 - reg) : api_frame.gain_max;
        api_frame.frame_lines = api_get(0x0340, 2, api_frame.frame_lines);
    }
}

static int api_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p) {
    lck_mtx_lock(&camera_api_lock);
    api_opens++;
    lck_mtx_unlock(&camera_api_lock);
    return 0;
}

static int api_close(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p) {
    lck_mtx_lock(&camera_api_lock);
    if (api_opens) api_opens--;
    if (!api_opens && api_running) api_stop();
    lck_mtx_unlock(&camera_api_lock);
    return 0;
}

static int api_read(__unused dev_t dev, struct uio *uio, __unused int flags) {
    if (uio_resid(uio) < (user_ssize_t)sizeof(api_frame)) return EINVAL;
    for (unsigned ms = 0; !api_online && !stopping && ms < 2000; ms += 20) wait_ms(20);
    if (!api_online || stopping) return EAGAIN;

    lck_mtx_lock(&camera_api_lock);
    int error = 0;
    api_last_read = mach_absolute_time();
    if (!api_online || stopping) { error = ENXIO; goto done; }
    if (!api_running && !api_start()) {
        if (api_sensor == 3) {
            say("camera-polaris: S5K3M3 start failed; resetting default sensor to IMX363\n");
            api_sensor = 1;
            api_mode = 0;
        }
        error = EIO;
        goto done;
    }
    if (uio_resid(uio) == sizeof(api_frame)) {
        error = uiomove((caddr_t)&api_frame, sizeof(api_frame), uio);
        goto done;
    }

    bool complete = false;
    for (unsigned ms = 0; ms < 1500 && !stopping; ms++) {
        if (rd(ife + BUS_IRQ_STATUS1) & 1) { complete = true; break; }
        wait_ms(1);
    }
    if (!complete) {
        show_paths("Darwin frame timeout");
        api_stop();
        error = EIO;
        goto done;
    }

    unsigned slot = api_slot;
    api_slot ^= 1;
    unsigned bytes = api_frame.stride * api_frame.height;
    wr(ife + WM0_IMAGE_ADDR, FRAME_ADDRESSES + CAM_HEADER_BYTES + (uint64_t)api_slot * bytes);
    wr(ife + BUS_IRQ_CLEAR1, 1);
    wr(ife + BUS_IRQ_GLOBAL_CLEAR, 1);

    vm_offset_t start = frames + CAM_HEADER_BYTES + (uint64_t)slot * bytes;
    for (vm_offset_t p = start & ~63UL; p < start + bytes; p += 64)
        __asm__ volatile("dc civac, %0" :: "r"(p));
    __asm__ volatile("dsb sy");

    api_frame.sequence = ++api_sequence;
    api_frame.time = mach_absolute_time();
    api_frame.focus = focus_ready ? focus_position : HAKIOS_CAMERA_NO_FOCUS;
    /* Only hit bit-banged I2C when verifying startup or recent exposure changes,
     * eliminating ~3 ms of busy-spin I2C overhead on steady-state frames. */
    if (api_exp_verify || (api_timing_diag && api_sensor == 2)) {
        api_measure();
        if (api_exp_verify) api_exp_verify--;
    }
    if (api_timing_diag && api_sensor == 2 && api_sequence <= 100) {
        /* CSID's hardware SOF timestamps use the board's 19.2 MHz qtimer.
         * Their difference measures consecutive sensor frames, including frames
         * skipped by this consumer, without inferring timing from read cadence. */
        uint64_t curr = (uint64_t)rd(csid + 0x294) << 32 | rd(csid + 0x290);
        uint64_t prev = (uint64_t)rd(csid + 0x29c) << 32 | rd(csid + 0x298);
        uint64_t delta = curr > prev ? curr - prev : 0;
        say("camera-polaris: front timing sequence=%llu sof_ticks=%llu period_ns=%llu slot=%u exposure=%u gain=%u vts=%u wm=%#x/%#x\n",
            api_sequence, delta, delta * 10000 / 192, slot, api_frame.exposure_lines,
            api_frame.gain, api_frame.frame_lines, rd(ife + WM0_STATUS0), rd(ife + WM0_STATUS1));
    }

    struct cam_header *record = (void *)frames;
    record->bayer = api_frame.bayer;
    record->frames = MIN((unsigned)api_sequence, 2u);
    record->last = slot;
    strlcpy(record->sensor, api_module->name, sizeof(record->sensor));
    for (vm_offset_t p = frames; p < frames + sizeof(*record); p += 64)
        __asm__ volatile("dc cvac, %0" :: "r"(p));
    __asm__ volatile("dsb sy");

    error = uiomove((caddr_t)&api_frame, sizeof(api_frame), uio);
    if (!error) error = uiomove((caddr_t)start, (int)MIN((user_ssize_t)bytes, uio_resid(uio)), uio);
    if (api_sequence <= 3 || api_sequence % 120 == 0)
        say("camera-polaris: Darwin frame sensor=%u sequence=%llu bytes=%u exposure=%u gain=%u\n",
            api_sensor, api_sequence, bytes, api_frame.exposure_lines, api_frame.gain);
done:
    lck_mtx_unlock(&camera_api_lock);
    return error;
}

static int api_write(__unused dev_t dev, struct uio *uio, __unused int flags) {
    struct hakios_camera_command c;
    if (uio_resid(uio) != sizeof(c)) return EINVAL;
    int error = uiomove((caddr_t)&c, sizeof(c), uio);
    if (error) return error;
    if (c.bytes) return EINVAL;

    lck_mtx_lock(&camera_api_lock);
    if (stopping) { lck_mtx_unlock(&camera_api_lock); return ENXIO; }
    if (c.command == HAKIOS_CAMERA_SENSOR) {
        if (c.a < 1 || c.a > 3) {
            error = EINVAL;
        } else {
            unsigned want_mode = c.b;
            if (c.a != api_sensor || want_mode != api_mode) {
                if (api_running) api_stop();
                api_sensor = c.a;
                api_mode = want_mode;
            }
        }
    } else if (c.command == HAKIOS_CAMERA_EXPOSURE && api_running) {
        unsigned frame = c.c ? c.c : api_frame.frame_lines_min;
        frame = MAX(frame, api_frame.frame_lines_min);
        frame = MIN(frame, 65535u);
        unsigned lines = MIN(MAX(c.a, 1u), frame - api_frame.margin);
        unsigned gain = MIN(MAX(c.b, api_frame.gain_unity), api_frame.gain_max);
        bool ok = api_seq(&api_plan.holdon);
        if (api_sensor == 2) {
            ok = api_reg(0x380e, frame, 2) && ok;
            ok = api_reg(0x3500, ov5675_exposure_register(lines), 3) && ok;
            ok = api_reg(0x3508, gain, 2) && ok;
        } else if (api_sensor == 3) {
            ok = api_reg(0x0340, frame, 2) && ok;
            ok = api_reg(0x0202, lines, 2) && ok;
            ok = api_reg(0x0204, gain, 2) && ok;
        } else {
            unsigned greg = gain > 0 ? (512u - 524288u / gain) : 0u;
            if (greg > 480u) greg = 480u;
            ok = api_reg(0x0340, frame, 2) && ok;
            ok = api_reg(0x0202, lines, 2) && ok;
            ok = api_reg(0x0204, greg, 2) && ok;
            gain = 524288u / (512u - greg);
        }
        ok = api_seq(&api_plan.holdoff) && ok;
        if (ok) {
            api_frame.exposure_lines = lines;
            api_frame.gain = gain;
            api_frame.frame_lines = frame;
            api_exp_verify = 2; /* verify sensor latched the new exposure over next 2 frames */
        } else {
            error = EIO;
        }
        if (api_sequence < 8) {
            api_measure();
            say("camera-polaris: exposure sensor=%u requested=%u/%u frame=%u measured=%u/%u frame=%u ok=%d\n",
                api_sensor, lines, gain, frame, api_frame.exposure_lines, api_frame.gain, api_frame.frame_lines, ok);
        }
    } else if (c.command == HAKIOS_CAMERA_FOCUS) {
        if (!api_running || (api_sensor != 1 && api_sensor != 3) || !focus_move(c.a))
            error = ENODEV;
    } else {
        error = EINVAL;
    }
    lck_mtx_unlock(&camera_api_lock);
    return error;
}

static const struct cdevsw api_cdev = {
    .d_open = api_open, .d_close = api_close, .d_read = api_read, .d_write = api_write,
    .d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
    .d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

static void api_make(void) {
    int major = cdevsw_add(-1, &api_cdev);
    if (major >= 0 && devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-camera"))
        say("camera-polaris: /dev/hakios-camera registered (IMX363 + OV5675 + S5K3M3)\n");
}

static void api_serve(void) {
    requested = 2;
    api_online = true;
    while (!stopping) {
        wait_ms(100);
        lck_mtx_lock(&camera_api_lock);
        uint64_t elapsed = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - api_last_read, &elapsed);
        if (api_running && elapsed > 5000 * NSEC_PER_MSEC) api_stop();
        lck_mtx_unlock(&camera_api_lock);
    }
    api_online = false;
}

void hakios_polaris_camera_stop(void) {
    lck_mtx_lock(&camera_api_lock);
    api_online = false;
    if (api_running) api_stop();
    stopping = true;
    lck_mtx_unlock(&camera_api_lock);
    say("camera-polaris: orderly stop completed; sensors and DMA off\n");
}
