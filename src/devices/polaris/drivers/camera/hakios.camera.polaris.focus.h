#pragma once
/* AK7372 VCM driver supporting both MIX 2S rear actuators:
 * - IMX363 (rear wide): GPIO26 VAF enable, CCI0 (&rear), slave 0x18, travel 100..600, init 240.
 * - S5K3M3 (rear tele): GPIO27 VAF enable, CCI1 (&tele), slave 0x18, travel 128..528, init 256.
 * Both share AK7372 8-bit register addresses, 10-bit DAC << 6, vendor init {0:0x3c, 1:0, 2:0}. */
static bool focus_power, focus_ready;
static uint32_t focus_cfg, focus_io, focus_position;
static const struct module *focus_bus;
static unsigned focus_gpio = 26, focus_min = 100, focus_max = 600;

static bool focus_transfer(uint8_t reg, uint8_t *data, unsigned count, bool read) {
    const struct module *bus = focus_bus ? focus_bus : &rear;
    uint8_t address[] = { 0x18, reg, 0x19 };
    bool ok = cci_start(bus);
    for (unsigned i = 0; i < 2 && ok; i++) ok = cci_byte(bus, address + i, false, false);
    if (ok && read) ok = cci_start(bus) && cci_byte(bus, address + 2, false, false);
    for (unsigned i = 0; i < count && ok; i++) ok = cci_byte(bus, data + i, read, i + 1 == count);
    cci_line(bus->scl, false);
    cci_line(bus->sda, false);
    ok &= cci_raise(bus);
    cci_line(bus->sda, true);
    return ok && (rd(pin_address(bus->sda) + 4) & 1);
}

static bool focus_move(unsigned target) {
    if (!focus_ready || stopping) return false;
    target = MIN(MAX(target, focus_min), focus_max);
    while (focus_position != target) {
        unsigned next = focus_position < target ? MIN(focus_position + 32, target) :
            (focus_position > target + 32 ? focus_position - 32 : target);
        uint16_t dac = (uint16_t)(next << 6);
        uint8_t bytes[] = { (uint8_t)(dac >> 8), (uint8_t)(dac & 255) };
        if (!focus_transfer(0, bytes, 2, false)) return false;
        focus_position = next;
        spin_us(1000);
    }
    return true;
}

static void focus_down(void) {
    if (!focus_power) return;
    if (focus_ready && !stopping) (void)focus_move(focus_min);
    focus_ready = false;
    (void)drive(focus_gpio, false);
    wr(pin_address(focus_gpio) + 4, focus_io);
    wr(pin_address(focus_gpio), focus_cfg);
    focus_power = false;
    say("camera-polaris: AK7372 (%s) supply and GPIO%u restored\n",
        focus_bus ? focus_bus->name : "?", focus_gpio);
    focus_bus = NULL;
}

static void focus_up(const struct module *bus, unsigned vaf_gpio, unsigned lo, unsigned hi, unsigned init_pos) {
    vm_offset_t pin = pin_address(vaf_gpio);
    if (!pin) return;
    focus_cfg = rd(pin);
    focus_io = rd(pin + 4);
    if ((focus_cfg & 0x3fc) || (focus_io & 2)) {
        say("camera-polaris: AK7372 GPIO%u owned, autofocus left off\n", vaf_gpio);
        return;
    }
    focus_bus = bus;
    focus_gpio = vaf_gpio;
    focus_min = lo;
    focus_max = hi;
    focus_power = true;
    if (!drive(vaf_gpio, true)) { focus_down(); return; }
    spin_us(10000);
    for (unsigned reg = 0; reg < 3; reg++) {
        uint8_t value = reg ? 0 : 0x3c;
        if (!focus_transfer(reg, &value, 1, false)) { focus_down(); return; }
        spin_us(100);
    }
    uint8_t back[3] = { 0 };
    if (!focus_transfer(0, back, 3, true) || back[0] != 0x3c || back[1] || back[2]) {
        say("camera-polaris: AK7372 (%s) readback failed %02x/%02x/%02x\n",
            bus->name, back[0], back[1], back[2]);
        focus_down();
        return;
    }
    focus_position = init_pos;
    focus_ready = true;
    /* Move gently to initial position (around hyperfocal/mid-distance). */
    uint16_t dac = (uint16_t)(init_pos << 6);
    uint8_t init_bytes[] = { (uint8_t)(dac >> 8), (uint8_t)(dac & 255) };
    (void)focus_transfer(0, init_bytes, 2, false);
    say("camera-polaris: AK7372 (%s) ready DAC=%u, travel %u..%u (GPIO%u)\n",
        bus->name, focus_position, focus_min, focus_max, vaf_gpio);
}
