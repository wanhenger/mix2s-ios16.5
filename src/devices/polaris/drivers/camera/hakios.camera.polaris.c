/*
 * Xiaomi MIX 2S camera bring-up. Board wiring is from this handset's Recovery
 * device tree and CamX V1 sensor modules. Register descriptions were checked
 * against MiCode dipper-p-oss 760a09a154b039a892a5ddd05906048f8ab295b9.
 * cam_polaris=1 reads GPIO, clock, PMIC and RPMh state. It does not start a sensor.
 * cam_polaris=2 briefly powers each sensor to verify its chip ID without streaming.
 * cam_polaris=3 isolates the clock domain and reads regulator votes, sensors off.
 * cam_polaris=4 tests the DT voltage vote with the enable bit left untouched.
 * cam_polaris=5 isolates inactive gates and clocks with sensors held off.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <machine/machine_routines.h>
#include <vm/memory_types.h>
#include <pexpert/pexpert.h>
#include <sys/hakios.input.h>
#include <sys/hakios.audio.h>
#include <sys/systm.h>

extern kern_return_t thread_terminate(thread_t);
extern void loader_log_putc(char);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t, vm_size_t, uint32_t);
extern void ml_io_unmap(vm_offset_t, vm_size_t);

static vm_offset_t north, south, east, gcc, arb_core, arb_config, observer, rsc, database;
static uint32_t requested;
static bool standby_requested;

static uint32_t rd(vm_offset_t address) { return *(volatile uint32_t *)address; }
static void wr(vm_offset_t address, uint32_t value) {
    __asm__ volatile("dmb oshst" ::: "memory");
    *(volatile uint32_t *)address = value;
    __asm__ volatile("dsb osh" ::: "memory");
}

static void say(const char *format, ...) __printflike(1, 2);
static void say(const char *format, ...) {
    char text[512];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    for (const char *p = text; *p; p++) loader_log_putc(*p);
    if (ml_get_interrupts_enabled()) printf("%s", text);
}

/* The permanent IO submap is small and shared with display, GPU and input.
 * These diagnostic mappings live in kernel_map and are released after use.
 * Round both ends explicitly because PMIC configuration is not page-aligned. */
struct mapping { vm_offset_t base; vm_size_t size; vm_offset_t physical; };
static struct mapping mappings[32];
static unsigned mapping_count;

static vm_offset_t map_block(const char *name, vm_offset_t physical, vm_size_t bytes) {
    vm_offset_t offset = physical & PAGE_MASK;
    vm_size_t size = (bytes + offset + PAGE_MASK) & ~((vm_size_t)PAGE_MASK);
    for (unsigned i=0;i<mapping_count;i++)
        if (mappings[i].physical==physical-offset && mappings[i].size>=size) return mappings[i].base+offset;
    if (mapping_count >= sizeof(mappings) / sizeof(mappings[0])) return 0;
    say("camera-polaris: mapping %s pa=%#llx bytes=%#llx\n", name,
        (uint64_t)physical, (uint64_t)size);
    vm_offset_t base = ml_io_map_unmappable(physical - offset, size, VM_WIMG_IO);
    if (!base) return 0;
    mappings[mapping_count++] = (struct mapping){base, size, physical-offset};
    say("camera-polaris: mapped %s\n", name);
    return base + offset;
}

static void release_mappings(void) {
    while (mapping_count) {
        struct mapping *mapping = &mappings[--mapping_count];
        ml_io_unmap(mapping->base, mapping->size);
    }
}

static void spin_us(uint32_t microseconds) {
    uint64_t interval;
    nanoseconds_to_absolutetime((uint64_t)microseconds * NSEC_PER_USEC, &interval);
    uint64_t until = mach_absolute_time() + interval;
    while (mach_absolute_time() < until) { }
}

/* The MIX 2S DT selects qcom,sdm845-pinctrl-v2. V1 has no EAST tile.
 * Reads of the wrong tile can return zero, writes can reset the SoC. */
static vm_offset_t pin_address(unsigned pin) {
    switch (pin) {
    case 13: case 15: case 16: case 17: case 18: case 19: case 20: case 21: case 26:
        return south + pin * 0x1000;
    case 9: case 27: case 28: case 29: case 77: case 87:
        return east + pin * 0x1000;
    case 79: case 80: case 102:
        return north + pin * 0x1000;
    default:
        return 0;
    }
}

static bool find_channel(uint16_t peripheral, uint16_t *channel) {
    for (unsigned n = 0; n < 512; n++) {
        if (((rd(arb_core + 0x900 + 4 * n) >> 8) & 0xfff) == peripheral) {
            *channel = (uint16_t)n;
            return true;
        }
    }
    return false;
}

/* The shared observer is a read port. It does not change PMIC configuration. */
static bool pmic_read(uint16_t peripheral, uint8_t reg, uint8_t *value) {
    uint16_t number;
    if (!find_channel(peripheral, &number)) return false;
    vm_offset_t channel = observer + (uint32_t)number * 0x80;
    hakios_spmi_lock();
    wr(channel, 1u << 27 | (uint32_t)reg << 4);
    uint32_t status = 0;
    for (unsigned elapsed = 0; elapsed < 2000; elapsed += 5) {
        status = rd(channel + 8);
        if (status & 1) break;
        spin_us(5);
    }
    *value = (uint8_t)rd(channel + 0x18);
    hakios_spmi_unlock();
    return (status & 15) == 1;
}

struct db_slave { uint16_t id, header, data, count, version, reserved[3]; };
struct db_header { uint32_t version; char magic[4]; struct db_slave slave[8]; uint32_t checksum, reserved; uint8_t data[]; };
struct db_entry { char id[8]; uint32_t priority[2], address; uint16_t length, offset; };

static uint32_t resource(const char *name) {
    const volatile struct db_header *db = (const volatile void *)database;
    char key[8] = {0};
    for (unsigned n = 0; n < sizeof(key) && name[n]; n++) key[n] = name[n];
    if ((uint8_t)db->magic[0] != 0xdb || (uint8_t)db->magic[1] != 0x30 ||
        (uint8_t)db->magic[2] != 0x03 || (uint8_t)db->magic[3] != 0x0c) {
        say("camera-polaris: command database signature invalid (%02x %02x %02x %02x)\n",
            (uint8_t)db->magic[0], (uint8_t)db->magic[1], (uint8_t)db->magic[2], (uint8_t)db->magic[3]);
        return 0;
    }
    for (unsigned i = 0; i < 8; i++) {
        const volatile struct db_slave *slave = &db->slave[i];
        unsigned count = slave->count, offset = slave->header;
        if (!slave->id || !count || count > 512 || (offset & 3) ||
            sizeof(*db) + offset + count * sizeof(struct db_entry) > 0x20000) continue;
        const volatile struct db_entry *entries = (const volatile void *)(db->data + offset);
        for (unsigned j = 0; j < count; j++) {
            const volatile struct db_entry *entry = &entries[j];
            /* strncmp uses SIMD and may read 16 bytes from an 8-byte ID.
             * Device mappings need explicit bounded, aligned scalar accesses. */
            bool equal = true;
            for (unsigned k = 0; k < sizeof(key); k++)
                if (entry->id[k] != key[k]) { equal = false; break; }
            if (!equal) continue;
            say("camera-polaris: RPMh %s address=%#x aux-bytes=%u\n", name, entry->address, entry->length);
            return entry->address;
        }
    }
    say("camera-polaris: RPMh %s not found\n", name);
    return 0;
}

static void inspect_pmic_gpio(unsigned pin) {
    uint16_t peripheral = (uint16_t)(0xc0 + pin - 1), channel;
    uint8_t type = 0, subtype = 0, status = 0, mode = 0, vin = 0, out = 0, enable = 0, source = 0, pull = 0;
    bool found = find_channel(peripheral, &channel);
    bool read = found && pmic_read(peripheral, 4, &type) && pmic_read(peripheral, 5, &subtype) &&
        pmic_read(peripheral, 0x10, &status) && pmic_read(peripheral, 0x40, &mode) &&
        pmic_read(peripheral, 0x41, &vin) && pmic_read(peripheral, 0x45, &out) && pmic_read(peripheral, 0x46, &enable) &&
        pmic_read(peripheral, 0x44, &source) && pmic_read(peripheral, 0x42, &pull);
    say("camera-polaris: PM8998 GPIO%u channel=%d read=%d type=%#x subtype=%#x status=%#x mode=%#x vin=%#x out=%#x enable=%#x source=%#x pull=%#x owner=%u\n",
        pin, found ? (int)channel : -1, read, type, subtype, status, mode, vin, out, enable, source, pull,
        found ? rd(arb_config + 0x700 + 4 * channel) & 7 : 0);
}

/* Polaris sensor power and identification. */
extern lck_mtx_t hakios_rsc_lock;
static vm_offset_t camcc;
static uint32_t bob;
static volatile bool stopping;

static bool await_bits(vm_offset_t reg, uint32_t mask, uint32_t value, unsigned us) {
    for (unsigned n = 0; n < us; n += 5) {
        if ((rd(reg) & mask) == value) return true;
        spin_us(5);
    }
    return false;
}

/* Only TCS1, and only the voltage and enable words of PMI8998 BOB.
 * Preserve the idle command slot, and never rewrite a busy sequencer. */
static bool bob_command(unsigned offset, bool write, uint32_t *data) {
    if (bob != 0x40300 || (offset != 0 && offset != 4)) return false;
    if (write && (requested != 2 && (requested != 4 || offset != 0))) return false;
    if (write && (offset ? *data > 1 : (*data && *data != 3312))) return false;
    vm_offset_t t = rsc + 0xd00 + 672;
    lck_mtx_lock(&hakios_rsc_lock);
    if (rd(t + 0x18) != 1 || rd(t + 0x14) || rd(t + 0x1c) || (rd(rsc + 0xd04) & 2)) {
        uint32_t sts = rd(t + 0x18), ctl = rd(t + 0x14), en = rd(t + 0x1c), irq = rd(rsc + 0xd04);
        lck_mtx_unlock(&hakios_rsc_lock);
        say("camera-polaris: TCS1 unavailable status=%#x control=%#x enabled=%#x irq=%#x\n", sts, ctl, en, irq);
        return false;
    }
    uint32_t msg = rd(t + 0x30), addr = rd(t + 0x34), old = rd(t + 0x38), wait = rd(t + 0x10);
    wr(t + 0x30, write ? 0x10108 : 0x108);
    wr(t + 0x34, bob + offset);
    wr(t + 0x38, write ? *data : 0);
    wr(t + 0x10, 1);
    wr(t + 0x1c, 1);
    wr(t + 0x14, 1u << 16);
    (void)rd(t + 0x14);
    wr(t + 0x14, (1u << 16) | (1u << 24));
    spin_us(50);
    bool idle = await_bits(t + 0x18, 1, 1, 5000);
    uint32_t status = rd(t + 0x3c);
    bool ok = idle && (status & 0x10100) == 0x10100;
    uint32_t response = idle && !write ? rd(t + 0x40) : 0;
    if (ok && !write) *data = response & (offset == 0 ? 0x1fffu : 1u);
    if (idle) {
        wr(t + 0x14, 1u << 16);
        (void)rd(t + 0x14);
        wr(t + 0x14, 0);
        (void)rd(t + 0x14);
        wr(t + 0x1c, 0);
        wr(rsc + 0xd08, 2);
        ok &= await_bits(rsc + 0xd04, 2, 0, 1000);
        wr(t + 0x10, wait);
        wr(t + 0x30, msg);
        wr(t + 0x34, addr);
        wr(t + 0x38, old);
    }
    lck_mtx_unlock(&hakios_rsc_lock);
    say("camera-polaris: BOB +%u write=%d value=%u idle=%d status=%#x response=%#x\n",
        offset, write, *data, idle, status, response);
    return ok;
}

struct module {
    const char *name;
    unsigned reset, analog, custom, mclk, sda, scl, digital;
    uint32_t cmd, branch;
    uint16_t where, id;
    uint8_t slave;
};
static const struct module rear = {"IMX363",80,87,102,13,17,18,11,0x4004,0x401c,0x16,0x363,0x34};
static const struct module front = {"OV5675",9,29,0,15,19,20,9,0x4044,0x405c,0x300b,0x5675,0x6c};
/* Rear telephoto S5K3M3 (cam-sensor@1): reset=GPIO28, VANA=GPIO79, VDIG=GPIO77 (TLMM),
 * MCLK3=GPIO16 (CAMCC 0x4064/0x407c, 24 MHz), CCI1=GPIO19/20, CSIPHY1, slave 0x20. */
static const struct module tele = {"S5K3M3",28,79,77,16,19,20,0,0x4064,0x407c,0x0002,0xa001,0x20};

struct sensor_session {
    const struct module *sensor;
    vm_offset_t pmic;
    uint16_t channel;
    uint32_t cfg[7], io[7], mnd[4], pll_user, pll_l, pll_frac;
    unsigned pins[7];
    bool acquired, digital, clock, pll, xo, gdsc, bob_enabled, bob_voltage;
};
static struct sensor_session session;

static bool digital_write(struct sensor_session *s, unsigned reg, uint8_t value) {
    if (requested != 2 && (requested != 5 || (reg == 0x44 && value))) return false;
    uint16_t id = 0xbf + s->sensor->digital;
    if (!s->pmic || (id != 0xca && id != 0xc8) ||
        !((reg == 0x40 && value <= 1) || (reg == 0x44 && (value == 0 || value == 0x80)))) return false;
    hakios_spmi_lock();
    bool owner = ((rd(arb_core + 0x900 + 4*s->channel) >> 8) & 0xfff) == id &&
        !(rd(arb_config + 0x700 + 4*s->channel) & 7);
    if (owner) {
        wr(s->pmic + 0x10, value);
        wr(s->pmic, reg << 4);
    }
    bool ok = owner && await_bits(s->pmic + 8, 15, 1, 2000);
    hakios_spmi_unlock();
    uint8_t back;
    return ok && pmic_read(id, reg, &back) && back == value;
}

static bool claim_sensor(struct sensor_session *s, const struct module *m) {
    *s = (struct sensor_session){.sensor=m, .pins={m->reset,m->analog,21,m->mclk,m->sda,m->scl,m->custom}};
    if (stopping || !camcc) {
        say("camera-polaris: %s unavailable stop=%d CAMCC=%d\n",m->name,stopping,camcc!=0);return false;
    }
    if (rd(camcc + m->branch) & 1) {
        say("camera-polaris: %s owned branch=%#x\n",m->name,rd(camcc+m->branch));return false;
    }
    if (m->digital) {
        uint16_t id = 0xbf + m->digital;
        if (!find_channel(id, &s->channel)) {
            say("camera-polaris: %s unavailable PMIC channel\n",m->name);return false;
        }
        if (rd(arb_config + 0x700 + 4*s->channel) & 7) {
            say("camera-polaris: %s owned channel=%#x\n",m->name,rd(arb_config+0x700+4*s->channel));return false;
        }
        const uint8_t checks[][2] = {{4,0x10},{5,0x10},{0x40,0},{0x41,0},{0x44,0},{0x46,0x80}};
        for (unsigned i = 0; i < sizeof(checks)/sizeof(checks[0]); i++) {
            uint8_t v=0;
            if (!pmic_read(id, checks[i][0], &v) || v != checks[i][1]) {
                say("camera-polaris: %s PMIC check %#x actual=%#x expected=%#x\n",m->name,checks[i][0],v,checks[i][1]);return false;
            }
        }
        s->pmic = map_block("camera DVDD", 0xc600000UL + 0x10000UL*s->channel, 0x1000);
        if (!s->pmic) return false;
    }
    for (unsigned i = 0; i < 7; i++) {
        if (!s->pins[i]) continue;
        vm_offset_t pin = pin_address(s->pins[i]);
        if (!pin) return false;
        s->cfg[i] = rd(pin);
        s->io[i] = rd(pin + 4) & 2;
        if ((s->cfg[i] & 0x23c) || s->io[i] || (i < 3 && (rd(pin + 4) & 1))) {
            say("camera-polaris: %s GPIO%u owned cfg=%#x io=%#x\n",m->name,s->pins[i],s->cfg[i],rd(pin+4));return false;
        }
    }
    return true;
}

static bool drive(unsigned n, bool high) {
    if (requested != 2 && (requested != 5 || high)) return false;
    vm_offset_t pin = pin_address(n);
    if (!pin || (n != 21 && n != 80 && n != 87 && n != 102 && n != 9 && n != 29 && n != 26 &&
                 n != 27 && n != 28 && n != 77 && n != 79)) return false;
    wr(pin + 4, high ? 2 : 0);
    wr(pin, 0x200);
    return (rd(pin) & 0x3ff) == 0x200 && (rd(pin + 4) & 2) == (high ? 2u : 0);
}

static bool bob_set(unsigned offset, uint32_t value) {
    uint32_t back = 0;
    if (!bob_command(offset, true, &value)) return false;
    for (unsigned retry = 0; retry < 3; retry++) {
        spin_us(500);
        if (!bob_command(offset, false, &back)) return false;
        if (back == value) return true;
    }
    say("camera-polaris: BOB +%u readback mismatch want=%u got=%u\n", offset, value, back);
    return false;
}

static bool analog_source(struct sensor_session *s) {
    uint32_t mv = 0, on = 0;
    if (!bob_command(0, false, &mv) || !bob_command(4, false, &on)) return false;
    say("camera-polaris: BOB initial mV=%u enabled=%u\n", mv, on);
    if (on > 1 || (mv && (mv < 3312 || mv > 3600)) || (!mv && on)) return false;
    if (!mv) {
        s->bob_voltage = true;
        if (!bob_set(0, 3312)) return false;
    }
    if (!on) {
        s->bob_enabled = true;
        if (!bob_set(4, 1)) return false;
    }
    spin_us(1000);
    return true;
}

static bool power_domain(struct sensor_session *s) {
    uint32_t xo = rd(gcc + 0xb02c);
    if (!(xo & 1)) {
        s->xo = true;
        wr(gcc + 0xb02c, xo | 1);
    }
    if (!await_bits(gcc + 0xb02c, 0x80000001u, 1, 1000)) return false;
    uint32_t domain = rd(camcc + 0xb134);
    if (domain & 1) {
        s->gdsc = true;
        wr(camcc + 0xb134, domain & ~1u);
        spin_us(2);
    }
    return await_bits(camcc + 0xb138, 1u << 16, 1u << 16, 2000);
}

/* SDM845 Fabia PLL2 at 960 MHz, even output /2. MCLK0 divides
 * by ten and uses the 8-bit dual-edge M/N divider with M=1, N=2.
 * MCLK2 takes 19.2 MHz straight from XO. */
static bool start_clock(struct sensor_session *s) {
    const struct module *m = s->sensor;
    vm_offset_t cmd = camcc + m->cmd, pll = camcc + 0x2000;
    bool mclk24 = (m == &rear || m == &tele);
    if (rd(cmd) & 1 || rd(camcc + m->branch) & 1) return false;
    if (mclk24) {
        if (rd(pll) || rd(pll + 0x2c)) return false;
        s->pll_l = rd(pll + 4);
        s->pll_user = rd(pll + 0xc);
        s->pll_frac = rd(pll + 0x38);
        s->pll = true;
        wr(pll + 4, 50);
        wr(pll + 0x38, 0);
        wr(pll + 0xc, (s->pll_user & ~0xf00u) | 0x100);
        wr(pll, 0x800004);
        wr(pll + 0x2c, 1);
        if (!await_bits(pll, 0x80000000u, 0x80000000u, 2000)) return false;
        wr(pll + 0xc, rd(pll + 0xc) | 7);
        wr(pll, rd(pll) | 1);
        if ((rd(pll + 0xc) & 0xf07) != 0x107 || rd(pll + 4) != 50 || rd(pll + 0x38)) return false;
    }
    for (unsigned i = 0; i < 4; i++) s->mnd[i] = rd(cmd + 4 + 4*i);
    s->clock = true;
    if (mclk24) {
        wr(cmd + 8, (s->mnd[1] & ~255u) | 1);
        wr(cmd + 12, (s->mnd[2] & ~255u) | 254);
        wr(cmd + 16, (s->mnd[3] & ~255u) | 253);
    }
    uint32_t cfg = (s->mnd[0] & ~0x371fu) | (mclk24 ? 0x2113 : 1);
    wr(cmd + 4, cfg);
    wr(cmd, rd(cmd) | 1);
    if (!await_bits(cmd, 1, 0, 1000) || rd(cmd + 4) != cfg) return false;
    wr(camcc + m->branch, rd(camcc + m->branch) | 1);
    if (!await_bits(camcc + m->branch, 0x80000001u, 1, 1000)) return false;
    if (requested == 5) return true; /* clock tree only, never mux the pin */
    wr(pin_address(m->mclk), 0x44);
    return (rd(pin_address(m->mclk)) & 0x3ff) == 0x44;
}

static bool stop_clock(struct sensor_session *s) {
    const struct module *m = s->sensor;
    vm_offset_t cmd = camcc + m->cmd, pll = camcc + 0x2000;
    bool mclk24 = (m == &rear || m == &tele);
    bool ok = true;
    if (s->clock) {
        wr(pin_address(m->mclk), s->cfg[3]);
        wr(camcc + m->branch, rd(camcc + m->branch) & ~1u);
        ok = await_bits(camcc + m->branch, 0x80000001u, 0x80000000u, 1000);
        for (unsigned i = 0; i < (mclk24 ? 4u : 1u); i++) wr(cmd + 4 + 4*i, s->mnd[i]);
        wr(cmd, rd(cmd) | 1);
        ok &= await_bits(cmd, 1, 0, 1000);
        s->clock = false;
    }
    if (s->pll) {
        wr(pll, rd(pll) & ~1u);
        wr(pll + 0x2c, 0);
        wr(pll, 0);
        wr(pll + 0xc, s->pll_user);
        wr(pll + 4, s->pll_l);
        wr(pll + 0x38, s->pll_frac);
        ok &= await_bits(pll, 0x80000005u, 0, 1000);
        s->pll = false;
    }
    return ok;
}


/* Open-drain CCI. Drive zero or release to a pull-up, never drive high.
 * The sensor address passed here is the module file's eight-bit value. */
static void cci_line(unsigned pin, bool release) {
    vm_offset_t p = pin_address(pin);
    wr(p + 4, 0);
    wr(p, release ? 3 : 0x203);
    spin_us(5);
}
static bool cci_raise(const struct module *m) {
    cci_line(m->scl, true);
    return await_bits(pin_address(m->scl) + 4, 1, 1, 500);
}
static bool cci_start(const struct module *m) {
    cci_line(m->sda, true);
    if (stopping || !cci_raise(m) || !(rd(pin_address(m->sda) + 4) & 1)) return false;
    cci_line(m->sda, false);
    cci_line(m->scl, false);
    return true;
}
static bool cci_byte(const struct module *m, uint8_t *byte, bool read, bool last) {
    uint8_t in = 0;
    for (unsigned i = 0; i < 8; i++) {
        cci_line(m->sda, read || (*byte & (0x80 >> i)));
        if (!cci_raise(m)) return false;
        in = (in << 1) | (rd(pin_address(m->sda) + 4) & 1);
        cci_line(m->scl, false);
    }
    cci_line(m->sda, !read || last);
    if (!cci_raise(m)) return false;
    bool ack = !(rd(pin_address(m->sda) + 4) & 1);
    cci_line(m->scl, false);
    if (read) *byte = in;
    return read || ack;
}
static bool cci_transfer(const struct module *m, uint16_t reg, uint8_t *bytes, unsigned n, bool read) {
    uint8_t address[] = {m->slave, reg >> 8, reg & 255, m->slave | 1};
    bool ok = cci_start(m);
    for (unsigned i = 0; i < 3 && ok; i++) ok = cci_byte(m, address+i, false, false);
    if (ok && read) ok = cci_start(m) && cci_byte(m, address+3, false, false);
    for (unsigned i = 0; i < n && ok; i++) ok = cci_byte(m, bytes+i, read, i+1 == n);
    cci_line(m->scl, false);
    cci_line(m->sda, false);
    ok &= cci_raise(m);
    cci_line(m->sda, true);
    return ok && (rd(pin_address(m->sda) + 4) & 1);
}

static bool identify(const struct module *m) {
    uint8_t bytes[2] = {0};
    for (unsigned n = 0; n < 10 && !stopping; n++) {
        if (cci_transfer(m, m->where, bytes, 2, true)) {
            uint16_t id = ((uint16_t)bytes[0] << 8) | bytes[1];
            /* S5K3M3 ships in both rev A (0xa001) and rev B (0xb001) silicon on MIX 2S. */
            bool ok = (id == m->id) || (m == &tele && (id == 0xb001 || id == 0x30d3));
            say("camera-polaris: %s id=%#x expected=%#x match=%d attempt=%u\n",
                m->name, id, m->id, ok, n+1);
            return ok;
        }
        spin_us(2000);
    }
    say("camera-polaris: %s no ACK slave=%#x SDA=%#x SCL=%#x\n", m->name, m->slave,
        rd(pin_address(m->sda)+4), rd(pin_address(m->scl)+4));
    return false;
}

/* Use the separate power-up and power-down orders in the CamX V1 modules.
 * The BOB voltage and enable votes are left alone when already present. */
static bool sensor_up(struct sensor_session *s, const struct module *m) {
    say("camera-polaris: %s checking GPIO ownership\n", m->name);
    if (!claim_sensor(s, m)) return false;
    if (!power_domain(s)) {
        say("camera-polaris: domain failed XO=%#x GDSC=%#x cfg=%#x\n",
            rd(gcc+0xb02c),rd(camcc+0xb134),rd(camcc+0xb138));
        return false;
    }
    if (stopping || !analog_source(s)) {
        say("camera-polaris: %s analog source unavailable\n", m->name);
        return false;
    }
    s->acquired = true;
    if (!drive(m->reset, false) || !drive(m->analog, true)) return false;
    spin_us(1000);
    if (m->custom && m != &tele) {
        if (!drive(m->custom, true)) return false;
        spin_us(1000);
    }
    if (stopping || !drive(21, true)) return false;
    spin_us(1000);
    if (m->digital) {
        s->digital = true;
        if (!digital_write(s, 0x40, 1) || !digital_write(s, 0x44, 0x80)) {
            say("camera-polaris: %s DVDD readback failed\n", m->name);
            return false;
        }
    } else if (m->custom) {
        /* S5K3M3 DVDD comes from camera_aux_ldo on TLMM GPIO77 (after VIO). */
        if (!drive(m->custom, true)) return false;
    }
    spin_us(m == &front ? 10000 : 1000);
    if (m != &front) {
        if (!drive(m->reset, true)) return false;
        spin_us(12000);
    }
    if (stopping || !start_clock(s)) {
        say("camera-polaris: %s MCLK failed PLL=%#x cmd=%#x branch=%#x\n",
            m->name, rd(camcc+0x2000), rd(camcc+m->cmd), rd(camcc+m->branch));
        return false;
    }
    if (m == &front && !drive(m->reset, true)) return false;
    spin_us(m == &front ? 5000 : 10000);
    say("camera-polaris: %s powered MCLK=%u kHz\n", m->name, m == &front ? 19200 : 24000);
    return true;
}

static bool sensor_down(struct sensor_session *s) {
    const struct module *m = s->sensor;
    if (!m) return true;
    bool ok = true;
    if (s->acquired) {
        if (m == &front) {
            ok &= stop_clock(s);
            spin_us(1000);
        }
        ok &= drive(m->reset, false);
        spin_us(m == &front ? 10000 : 1000);
        if (s->digital) {
            ok &= digital_write(s, 0x44, 0);
            ok &= digital_write(s, 0x40, 0);
            spin_us(1000);
        } else if (m == &tele && m->custom) {
            ok &= drive(m->custom, false);
            spin_us(1000);
        }
        ok &= drive(21, false);
        spin_us(1000);
        if (m->custom && m != &tele) {
            ok &= drive(m->custom, false);
            spin_us(1000);
        }
        ok &= drive(m->analog, false);
        spin_us(1000);
        if (m != &front) ok &= stop_clock(s);
        for (unsigned i = 0; i < 7; i++) {
            if (!s->pins[i]) continue;
            vm_offset_t p = pin_address(s->pins[i]);
            wr(p, s->cfg[i]);
            wr(p + 4, s->io[i]);
            ok &= rd(p) == s->cfg[i] && (rd(p + 4) & 2) == s->io[i];
        }
    }
    say("camera-polaris: %s local pins and clock restored=%d\n",m->name,ok);
    bool released = !s->bob_enabled || bob_set(4, 0);
    if (s->bob_voltage && released) ok &= bob_set(0, 0);
    ok &= released;
    if (s->gdsc) {
        wr(camcc + 0xb134, rd(camcc + 0xb134) | 1);
        spin_us(2);
        ok &= await_bits(camcc + 0xb138, 1u << 15, 1u << 15, 2000);
    }
    if (s->gdsc) say("camera-polaris: domain after collapse GDSC=%#x cfg=%#x\n",
        rd(camcc+0xb134), rd(camcc+0xb138));
    if (s->xo) {
        wr(gcc + 0xb02c, rd(gcc + 0xb02c) & ~1u);
        ok &= !(rd(gcc + 0xb02c) & 1);
    }
    say("camera-polaris: %s shutdown restored=%d XO=%#x\n", m->name, ok, rd(gcc+0xb02c));
    s->acquired = false;
    return ok;
}

static void check_supply(void) {
    /* No writes to the regulator, PMIC GPIOs or TLMM. Keep checkpoints
     * far enough apart for the host to fetch the live log. */
    if (requested != 3 || stopping) return;
    uint32_t mv = 0, enabled = 0;
    say("camera-polaris: BOB checking initial votes only\n");
    delay_for_interval(3, NSEC_PER_SEC);
    if (stopping || !bob_command(0, false, &mv) || !bob_command(4, false, &enabled)) return;
    say("camera-polaris: BOB initial mV=%u enabled=%u, sensors remain off\n", mv, enabled);
    delay_for_interval(3, NSEC_PER_SEC);
    if (stopping) return;
    struct sensor_session domain = {.sensor=&rear};
    bool ready = power_domain(&domain);
    say("camera-polaris: domain power-up=%d\n", ready);
    bool restored = sensor_down(&domain);
    say("camera-polaris: domain test ready=%d restored=%d\n", ready, restored);
}

/* Exercise only an initially unrequested, disabled regulator. Do not
 * program enable or change shared votes. Leave the camera gates closed. */
static void check_voltage(void) {
    uint32_t initial = 0, on = 0, after = 0;
    if (requested != 4 || stopping || !bob_command(0, false, &initial) ||
        !bob_command(4, false, &on) || initial || on) return;
    say("camera-polaris: BOB idle, checking voltage only, no enable\n");
    delay_for_interval(3, NSEC_PER_SEC);
    if (stopping || !bob_command(0, false, &initial) ||
        !bob_command(4, false, &on) || initial || on) return;
    bool matched = bob_set(0, 3312);
    say("camera-polaris: BOB voltage test matched=%d\n", matched);
    delay_for_interval(3, NSEC_PER_SEC);
    if (!bob_command(4, false, &on) || on || !bob_command(0, false, &after) ||
        (after && after != 3312)) {
        say("camera-polaris: BOB state unconfirmed, no further commands\n");
        return;
    }
    bool restored = !after || bob_set(0, initial);
    say("camera-polaris: BOB final matched=%d enabled=%u restored=%d\n", matched, on, restored);
}

static bool check_switch(void) {
    /* Don't disturb the supply if another user already has it enabled.
     * Test with ALL local sensor gates closed and no camera clocks. */
    uint32_t mv = 0, on = 0;
    if (requested != 2 || stopping || !bob_command(0, false, &mv) ||
        !bob_command(4, false, &on) || mv || on) return false;
    const unsigned gates[] = {21, 29, 87, 102, 9, 80};
    for (unsigned i = 0; i < sizeof(gates)/sizeof(gates[0]); i++) {
        vm_offset_t p = pin_address(gates[i]);
        if (!p || (rd(p) & 0x23c) || (rd(p+4) & 3)) return false;
    }
    struct sensor_session supply = {.sensor=&rear};
    bool enabled = analog_source(&supply);
    bool restored = sensor_down(&supply);
    say("camera-polaris: BOB switch test enabled=%d restored=%d\n", enabled, restored);
    return enabled && restored;
}

static bool inactive_controls(const struct module *m) {
    struct sensor_session s;
    if (requested != 5 || !claim_sensor(&s, m)) return false;
    say("camera-polaris: %s testing inactive gates\n", m->name);
    delay_for_interval(3, NSEC_PER_SEC);
    const unsigned index[] = {0,1,2,6};
    for (unsigned i = 0; i < 4; i++) {
        unsigned k = index[i], n = s.pins[k];
        if (!n) continue;
        vm_offset_t p = pin_address(n);
        if (stopping || rd(p) != s.cfg[k] || (rd(p+4) & 3)) return false;
        bool ok = drive(n, false);
        wr(p, s.cfg[k]);
        wr(p+4, s.io[k]);
        if (!ok || rd(p) != s.cfg[k] || (rd(p+4) & 3)) return false;
    }
    say("camera-polaris: %s gates restored, PMIC window pending\n", m->name);
    delay_for_interval(3, NSEC_PER_SEC);
    if (stopping) return false;
    uint32_t status = rd(s.pmic+8);
    say("camera-polaris: %s PMIC channel=%u status=%#x, output-low check pending\n",
        m->name, s.channel, status);
    if (status & ~15u) return false;
    delay_for_interval(3, NSEC_PER_SEC);
    uint8_t source = 0;
    if (stopping || !pmic_read(0xbf + m->digital, 0x44, &source) || source) return false;
    bool low = digital_write(&s, 0x40, 1);
    bool restored = digital_write(&s, 0x40, 0);
    say("camera-polaris: %s PMIC low=%d restored=%d, internal clock pending\n", m->name, low, restored);
    if (!low || !restored) return false;
    delay_for_interval(3, NSEC_PER_SEC);
    if (stopping) return false;
    bool clock = power_domain(&s) && start_clock(&s);
    restored = stop_clock(&s);
    restored &= sensor_down(&s);
    say("camera-polaris: %s internal clock=%d restored=%d\n", m->name, clock, restored);
    return clock && restored;
}

#include "hakios.camera.polaris.tables.h"
#include "hakios.camera.polaris.data.h"
#include "hakios.camera.polaris.capture.h"
#include "hakios.camera.polaris.sensor.h"
#include "hakios.camera.polaris.focus.h"
#include "hakios.camera.polaris.api.h"

static void test_modules(void) {
    /* First check the simpler XO-only path. Do not overlap power cycles. */
    const struct module *list[] = {&front, &rear};
    say("camera-polaris: BOB switch check pending, sensor gates closed\n");
    delay_for_interval(3, NSEC_PER_SEC);
    if (!check_switch()) return;
    for (unsigned i = 0; i < 2 && !stopping; i++) {
        const struct module *m = list[i];
        say("camera-polaris: %s identity check pending\n", m->name);
        delay_for_interval(3, NSEC_PER_SEC);
        if (stopping) break;
        bool powered = sensor_up(&session, m);
        bool matched = powered && identify(m);
        if (matched && standby_requested) {
            struct sensor_plan plan = {0};
            const uint8_t *data = m == &rear ? imx363_table : ov5675_table;
            unsigned size = m == &rear ? sizeof(imx363_table) : sizeof(ov5675_table);
            bool configured = decode_plan(m, data, size, m == &rear ? rear_capture_mode : 0, &plan) && program_standby(m, &plan);
            say("camera-polaris: %s standby configured=%d streaming=0\n", m->name, configured);
        }
        bool restored = sensor_down(&session);
        say("camera-polaris: %s powered=%d matched=%d restored=%d\n", m->name, powered, matched, restored);
        if (!restored) break;
    }
}


static void worker(__unused void *parameter, __unused wait_result_t result) {
    bool darwin=requested==9;
    if(darwin)api_make();
    say("camera-polaris: worker started; waiting 20 seconds\n");
    delay_for_interval(20, NSEC_PER_SEC);
    if(stopping){thread_terminate(current_thread());return;}
    say("camera-polaris: mapping always-on control blocks\n");
    north = map_block("TLMM north", 0x03900000, 0x90000);
    south = map_block("TLMM south", 0x03d00000, 0x90000);
    east = map_block("TLMM east", 0x03500000, 0x58000);
    gcc = map_block("GCC", 0x00100000, 0x10000);
    arb_core = map_block("SPMI core", 0x0c440000, 0x1100);
    arb_config = map_block("SPMI config", 0x0c40a000, 0x1000);
    observer = map_block("SPMI observer", 0x0e600000, 0x10000);
    rsc = map_block("RPMh", 0x179e0000, 0x4000);
    database = map_block("command database", 0x85fe0000, 0x20000);
    if (!north || !south || !east || !gcc || !arb_core || !arb_config || !observer || !rsc || !database) {
        say("camera-polaris: hardware mapping failed\n");
        release_mappings();
        thread_terminate(current_thread());
        return;
    }
    say("camera-polaris: read-only hardware discovery, request=%u\n", requested);
    const unsigned pins[] = {13, 15, 16, 17, 18, 19, 20, 21, 9, 28, 29, 77, 79, 80, 87, 102};
    for (unsigned i = 0; i < sizeof(pins) / sizeof(pins[0]); i++) {
        vm_offset_t pin = pin_address(pins[i]);
        say("camera-polaris: GPIO%u config=%#x io=%#x\n", pins[i], rd(pin), rd(pin + 4));
    }
    /* CAMCC access can hang when the upstream camera AHB clock is gated.
     * Inspect only GCC here; enabling clocks belongs to controlled power-up. */
    const unsigned clocks[] = {0xb008, 0xb014, 0xb020, 0xb02c};
    for (unsigned i = 0; i < sizeof(clocks) / sizeof(clocks[0]); i++)
        say("camera-polaris: GCC+%#x=%#x\n", clocks[i], rd(gcc + clocks[i]));
    say("camera-polaris: CAMCC deferred until camera AHB gate is checked\n");
    say("camera-polaris: inspecting PMIC GPIOs\n");
    inspect_pmic_gpio(9);
    inspect_pmic_gpio(11);
    say("camera-polaris: inspecting command database\n");
    bob = resource("bobb1");
    resource("cx.lvl");
    resource("mx.lvl");
    if ((rd(gcc + 0xb008) & 0x80000001u) == 1) {
        camcc = map_block("CAMCC", 0x0ad00000, 0x10000);
        if (camcc) {
            const unsigned registers[] = {0xb134, 0x4004, 0x4008, 0x401c, 0x4044, 0x4048, 0x405c,
                                           0x0, 0x4, 0xc, 0x2000, 0x2004, 0x200c};
            say("camera-polaris: camera AHB enabled; reading CAMCC\n");
            for (unsigned i = 0; i < sizeof(registers) / sizeof(registers[0]); i++)
                say("camera-polaris: CAMCC+%#x=%#x\n", registers[i], rd(camcc + registers[i]));
        }
    }
    say("camera-polaris: inspecting RPMh sequencer\n");
    for (unsigned n = 0; n < 2; n++) {
        vm_offset_t tcs = rsc + 0xd00 + n * 672;
        say("camera-polaris: TCS%u control=%#x status=%#x enabled=%#x\n", n, rd(tcs + 0x14), rd(tcs + 0x18), rd(tcs + 0x1c));
    }
    say("camera-polaris: discovery complete; sensors remain off\n");
    if ((requested == 2 || requested == 6) && camcc && bob == 0x40300) {
        standby_requested = requested == 6;
        requested = 5;
        bool ready = inactive_controls(&front) && inactive_controls(&rear);
        requested = 2;
        if (ready && !stopping) test_modules();
    }
    if (requested == 3 && camcc && bob == 0x40300) check_supply();
    if (requested == 4 && bob == 0x40300) check_voltage();
    if (requested == 5 && camcc && inactive_controls(&front)) (void)inactive_controls(&rear);
    if (requested == 7 && camcc) test_capture_path();
    if (requested == 8 && camcc && bob==0x40300) test_sensor_frames();
    if (darwin && camcc && bob==0x40300) api_serve();
    release_mappings();
    say("camera-polaris: diagnostic mappings released\n");
    thread_terminate(current_thread());
}

void hakios_camera_init(void) {
    thread_t thread;
    if (!PE_parse_boot_argn("cam_polaris", &requested, sizeof(requested)) || requested < 1 || requested > 9) return;
    unsigned full=0;
    if(requested==9 && PE_parse_boot_argn("cam_full",&full,sizeof(full)) && full==1)rear_capture_mode=0;
    say("camera-polaris: init request=%u\n", requested);
    if (kernel_thread_start(worker, NULL, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}

void hakios_camera_quiesce(void) {
    stopping = true;
    if(focus_power){(void)drive(focus_gpio,false);focus_power=false;focus_ready=false;}
    if(api_running) {paths_down();sensor_phy_down();smmu_down();api_running=false;}
    /* The return path may have parked the other CPUs while they hold a
     * shared lock. Assert reset and cut the local gates without taking it. */
    if (session.acquired && session.sensor) {
        (void)drive(session.sensor->reset, false);
        (void)drive(21, false);
        if (session.sensor->custom) (void)drive(session.sensor->custom, false);
        (void)drive(session.sensor->analog, false);
    }
}
