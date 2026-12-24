#pragma once

/* RWCTAB02 sensor tables embedded in hakios.camera.polaris.data.h for all three
 * MIX 2S sensors: IMX363 (rear wide), OV5675 (front), and S5K3M3 (rear telephoto).
 * Supports 8-bit (0x102) and 16-bit (0x202) register writes plus dynamic mode selection. */
struct reg_sequence {
    const uint8_t *data;
    unsigned count;
};
struct sensor_plan {
    struct reg_sequence init, mode, on, off, holdon, holdoff;
    uint32_t width, height, lanes, settle, line, frame, fps_milli;
    bool wide_data; /* true for 16-bit register data (S5K3M3) */
};
/* Default rear wide mode: 8 (2016x1512 2x2 hardware-binned 4:3, matching Polaris-v4)
 * for low-latency, cool, 4x brighter low-light operation; 0=4032x3024, 2=1920x1080@60, 5=1280x720@120. */
static unsigned rear_capture_mode = 8;

/* Verified IMX363 2016x1512 2x2 hardware-binned 4:3 register sequence (from Polaris-iOS26.5-v4).
 * Encoded in RWCTAB02 12-byte entries: {reg_lo, reg_hi, val, 0, kind=0x102 (LE32), delay_us (LE32)}. */
#define R8(r, v) (uint8_t)((r) & 0xff), (uint8_t)(((r) >> 8) & 0xff), (uint8_t)(v), 0, 0x02, 0x01, 0, 0, 0, 0, 0, 0
static const uint8_t imx363_2016x1512_seq[] = {
    /* Common PLL + 4-lane + analog tuning (24 MHz EXTCLK) */
    R8(0x0136, 0x18), R8(0x0137, 0x00),
    R8(0x0301, 0x05), R8(0x0303, 0x02), R8(0x0305, 0x04), R8(0x0306, 0x00),
    R8(0x0307, 0x6b), R8(0x0309, 0x0a), R8(0x030b, 0x01), R8(0x030d, 0x02),
    R8(0x030e, 0x00), R8(0x030f, 0xd8), R8(0x0310, 0x00), R8(0x0114, 0x03),
    R8(0x0820, 0x0a), R8(0x0821, 0x08), R8(0x0822, 0x00), R8(0x0823, 0x00),
    R8(0x31a3, 0x00),
    R8(0x64d4, 0x01), R8(0x64d5, 0xaa), R8(0x64d6, 0x01), R8(0x64d7, 0xa9),
    R8(0x64d8, 0x01), R8(0x64d9, 0xa5), R8(0x64da, 0x01), R8(0x64db, 0xa1),
    R8(0x720a, 0x24), R8(0x720b, 0x89), R8(0x720c, 0x85), R8(0x720d, 0xa1),
    R8(0x720e, 0x6e), R8(0x729c, 0x59), R8(0x817c, 0xff), R8(0x817d, 0x80),
    R8(0x9348, 0x96), R8(0x934b, 0x8c), R8(0x934c, 0x82), R8(0x9353, 0xaa),
    R8(0x9354, 0xaa), R8(0x4073, 0x30), R8(0x4040, 0x00),
    /* 2016x1512 2x2 hardware binning mode (0x0900=1, 0x0901=0x22, VTS=1600, HTS=8832) */
    R8(0x0112, 0x0a), R8(0x0113, 0x0a), R8(0x0220, 0x00), R8(0x0221, 0x11),
    R8(0x0340, 0x06), R8(0x0341, 0x40), R8(0x0342, 0x22), R8(0x0343, 0x80),
    R8(0x0344, 0x00), R8(0x0345, 0x00), R8(0x0346, 0x00), R8(0x0347, 0x00),
    R8(0x0348, 0x0f), R8(0x0349, 0xbf), R8(0x034a, 0x0b), R8(0x034b, 0xcf),
    R8(0x0381, 0x01), R8(0x0383, 0x01), R8(0x0385, 0x01), R8(0x0387, 0x01),
    R8(0x0900, 0x01), R8(0x0901, 0x22), R8(0x31a0, 0x00),
    R8(0x5856, 0x08), R8(0x58d0, 0x10), R8(0x734a, 0x01), R8(0x734f, 0x2b),
    R8(0x7441, 0x55), R8(0x7914, 0x03), R8(0x7928, 0x04), R8(0x7929, 0x04),
    R8(0x793f, 0x03), R8(0xbc7b, 0x18),
    R8(0x0408, 0x00), R8(0x0409, 0x00), R8(0x040a, 0x00), R8(0x040b, 0x00),
    R8(0x040c, 0x07), R8(0x040d, 0xe0), R8(0x040e, 0x05), R8(0x040f, 0xe8),
    R8(0x034c, 0x07), R8(0x034d, 0xe0), R8(0x034e, 0x05), R8(0x034f, 0xe8),
    R8(0x0202, 0x05), R8(0x0203, 0x00), R8(0x0224, 0x06), R8(0x0225, 0x29),
    R8(0x0204, 0x01), R8(0x0205, 0x80), R8(0x0216, 0x00), R8(0x0217, 0x00),
    R8(0x020e, 0x01), R8(0x020f, 0x00), R8(0x0226, 0x01), R8(0x0227, 0x00),
};
#undef R8

static uint32_t read_le32(const uint8_t *p) {
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static uint32_t table_checksum(const uint8_t *p, unsigned size) {
    uint32_t crc = ~0u;
    for (unsigned i = 0; i < size; i++) {
        crc ^= p[i];
        for (unsigned b = 0; b < 8; b++) crc = (crc >> 1) ^ ((crc & 1u) ? 0xedb88320u : 0u);
    }
    return ~crc;
}
static bool standby_sequence(const struct reg_sequence *seq, bool wide_data) {
    if (!seq->count || seq->count > 512) return false;
    uint32_t want_kind = wide_data ? 0x202u : 0x102u;
    for (unsigned i = 0; i < seq->count; i++) {
        const uint8_t *p = seq->data + 12 * i;
        unsigned reg = p[0] | p[1] << 8;
        unsigned val = p[2] | (wide_data ? (unsigned)p[3] << 8 : 0u);
        uint32_t kind = read_le32(p + 4);
        if ((!wide_data && p[3]) || (kind != want_kind && kind != 0x102u) || read_le32(p + 8) > 10000 ||
            (reg == 0x100 && val)) return false;
    }
    return true;
}
static bool decode_plan(const struct module *m, const uint8_t *data, uint64_t size, unsigned mode_idx, struct sensor_plan *out) {
    bool is_rear = (m == &rear), is_front = (m == &front), is_tele = (m == &tele);
    if (!data || !out || (!is_rear && !is_front && !is_tele)) return false;
    unsigned expected_size = is_rear ? 8420u : is_front ? 2768u : 5828u;
    uint32_t expected_crc  = is_rear ? 0x7a27a5d5u : is_front ? 0x607e71deu : 0xfd906ad8u;
    unsigned expected_modes = is_rear ? 8u : is_front ? 1u : 2u;
    if (size != expected_size) return false;
    if (memcmp(data, "RWCTAB02", 8) || read_le32(data+8) != m->slave ||
        read_le32(data+12) != 2 || read_le32(data+16) != 2 ||
        read_le32(data+20) != m->where || read_le32(data+24) != m->id ||
        read_le32(data+28) != ~0u || read_le32(data+32) != 0x3210) return false;
    bool want_binned_43 = (is_rear && mode_idx == 8u);
    if (want_binned_43) mode_idx = 0u;
    unsigned modes = read_le32(data+36);
    if (modes != expected_modes) return false;
    if (mode_idx >= modes) mode_idx = is_rear ? rear_capture_mode : 0;
    if (mode_idx >= modes) return false;

    const uint8_t *p = data + 40 + mode_idx * 48;
    struct sensor_plan plan = {
        .width     = read_le32(p + 0),
        .height    = read_le32(p + 4),
        .lanes     = read_le32(p + 16),
        .settle    = read_le32(p + 24),
        .line      = read_le32(p + 32),
        .frame     = read_le32(p + 36),
        .fps_milli = read_le32(p + 40),
        .wide_data = is_tele,
    };
    if (!plan.width || !plan.height || plan.width > 8192 || plan.height > 8192 ||
        (plan.width & 3) || !plan.frame || !plan.fps_milli ||
        plan.lanes != (is_front ? 2u : 4u) || read_le32(p + 20) || read_le32(p + 44) != 0x2b)
        return false;

    unsigned pos = 40 + 48 * modes;
    for (unsigned i = 0; i < 2; i++) {
        if (size - pos < 12 || memcmp(data + pos, i ? "pwrdn\0\0" : "pwrup\0\0", 8)) return false;
        unsigned n = read_le32(data + pos + 8);
        pos += 12;
        if (n > (size - pos) / 12) return false;
        pos += 12 * n;
    }
    if (size - pos < 4) return false;
    unsigned blocks = read_le32(data + pos);
    pos += 4;
    if (blocks > 32) return false;
    char mode_tag[8] = { 'r', 'e', 's', (char)('0' + mode_idx), 0, 0, 0, 0 };
    for (unsigned i = 0; i < blocks; i++) {
        if (size - pos < 12) return false;
        const uint8_t *name = data + pos;
        unsigned n = read_le32(name + 8);
        pos += 12;
        if (n > (size - pos) / 12) return false;
        struct reg_sequence *seq = NULL;
        if (!memcmp(name, "init\0\0\0", 8)) seq = &plan.init;
        else if (!memcmp(name, mode_tag, 8)) seq = &plan.mode;
        else if (!memcmp(name, "on\0\0\0\0\0", 8) && n <= 8) plan.on = (struct reg_sequence){ data + pos, n };
        else if (!memcmp(name, "off\0\0\0\0", 8) && n <= 8) plan.off = (struct reg_sequence){ data + pos, n };
        else if (!memcmp(name, "holdon\0\0", 8) && n <= 8) plan.holdon = (struct reg_sequence){ data + pos, n };
        else if (!memcmp(name, "holdoff\0", 8) && n <= 8) plan.holdoff = (struct reg_sequence){ data + pos, n };
        if (seq) {
            if (seq->data) return false;
            *seq = (struct reg_sequence){ data + pos, n };
            if (!standby_sequence(seq, plan.wide_data)) return false;
        }
        pos += 12 * n;
    }
    if (pos != size || !plan.init.data || !plan.mode.data ||
        table_checksum(data, pos) != expected_crc) return false;
    if (want_binned_43) {
        plan.width = 2016;
        plan.height = 1512;
        plan.lanes = 4;
        plan.settle = 14;
        plan.line = 8832;
        plan.frame = 1600;
        plan.fps_milli = 30000;
        plan.mode = (struct reg_sequence){ imx363_2016x1512_seq, (unsigned)(sizeof(imx363_2016x1512_seq) / 12u) };
    }
    *out = plan;
    return true;
}

static bool write_reg_sequence(const struct module *m, const struct reg_sequence *seq) {
    for (unsigned j = 0; j < seq->count; j++) {
        const uint8_t *p = seq->data + j * 12;
        uint16_t reg = p[0] | (uint16_t)p[1] << 8;
        uint32_t kind = read_le32(p + 4);
        bool ok;
        if (kind == 0x202) {
            uint8_t bytes[2] = { p[3], p[2] }; /* big-endian 16-bit data */
            ok = !stopping && cci_transfer(m, reg, bytes, 2, false);
        } else {
            uint8_t value = p[2];
            ok = !stopping && cci_transfer(m, reg, &value, 1, false);
        }
        if (!ok) {
            say("camera-polaris: %s reg write failed at %#x\n", m->name, reg);
            return false;
        }
        unsigned us = read_le32(p + 8);
        if (reg == 0x103 && p[2] == 1 && us < 5000) us = 5000;
        if (us) spin_us(us > 100000 ? 100000 : us);
    }
    return true;
}

static bool program_standby(const struct module *m, const struct sensor_plan *plan) {
    if (m != &tele) {
        uint8_t value = 0;
        if (stopping || !cci_transfer(m, 0x100, &value, 1, true) || (value & 1)) return false;
    }
    if (!write_reg_sequence(m, &plan->init) || !write_reg_sequence(m, &plan->mode))
        return false;
    uint8_t shape[4] = {0};
    if (m == &tele) {
        /* Read back output width/height on S5K3M3 (0x034c / 0x034e). */
        if (!cci_transfer(m, 0x034c, shape, 2, true) || !cci_transfer(m, 0x034e, shape + 2, 2, true)) return false;
    } else {
        uint8_t value = 0;
        if (!cci_transfer(m, 0x100, &value, 1, true) || (value & 1) ||
            !cci_transfer(m, m == &rear ? 0x034c : 0x3808, shape, 4, true)) return false;
    }
    unsigned width = shape[0] * 256u + shape[1], height = shape[2] * 256u + shape[3];
    say("camera-polaris: %s standby readback %ux%u (want %ux%u)\n", m->name, width, height, plan->width, plan->height);
    return width == plan->width && height == plan->height;
}
