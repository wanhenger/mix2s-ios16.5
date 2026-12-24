/* Read-only PMI8998 charging trace. SPMI observer access is the already
 * validated Polaris buttons driver's (master 0, 512 channels). This code
 * issues READ commands only; it never writes a charger register. Invoked on
 * core 0 inside the serialized firmware service, with charge_trace=1 only.
 * Register meanings: MiCode/polaris-o-oss, power/supply/qcom/smb-reg.h. */
static uint32_t
charge_trace_mmio(uint64_t address)
{
	uint32_t value = *(volatile uint32_t *)(uintptr_t)address;
	__asm__ volatile ("dmb oshld" ::: "memory");
	return value;
}

static int
charge_trace_channel(uint32_t sid, uint32_t peripheral)
{
	uint32_t count, id = (sid << 8) | peripheral;
	int selected = -1;

	if (sid > 15 || PLAT != &platform_polaris ||
	    (charge_trace_mmio(0x0c440000) >> 28) != 5) return -1;
	count = charge_trace_mmio(0x0c440004) & 0x7ff;
	if (count > 512) return -1;
	for (uint32_t n = 0; n < count; n++) {
		uint32_t map = charge_trace_mmio(0x0c440900 + 4 * n);
		if (map && ((map >> 8) & 0xfff) == id) {
			selected = (int)n;
			if ((charge_trace_mmio(0x0c40a700 + 4 * n) & 7) == 0) break;
		}
	}
	return selected;
}

static int
charge_trace_read(int channel, uint8_t reg)
{
	uint64_t base, started, timeout;
	uint32_t status;

	if (channel < 0 || channel >= 512) return -1;
	base = 0x0e600000 + 0x80u * (uint32_t)channel;
	started = READ_SYSREG(CNTVCT_EL0);
	timeout = READ_SYSREG(CNTFRQ_EL0) / 500; /* 2 ms, bounded even on denied channels */
	__asm__ volatile ("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(uintptr_t)base = (1u << 27) | ((uint32_t)reg << 4);
	__asm__ volatile ("dsb osh" ::: "memory");
	do {
		status = charge_trace_mmio(base + 8);
	} while (!(status & 1) && READ_SYSREG(CNTVCT_EL0) - started < timeout);
	if (!(status & 1) || (status & 0x0e)) return -1;
	return (int)(charge_trace_mmio(base + 0x18) & 0xff);
}

static void
charger_trace(void)
{
	static int channels[3] = { -1, -1, -1 }, initialized;
	static const uint8_t peripherals[] = { 0x13, 0x10, 0x16 };
	static const uint8_t usb_regs[] = { 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0e, 0x0f,
	    0x40, 0x5b, 0x60, 0x62, 0x66, 0x70, 0x80 };
	static const uint8_t battery_regs[] = { 0x06, 0x07, 0x0a, 0x0b, 0x42, 0x61, 0x70, 0x90 };
	static const uint8_t misc_regs[] = { 0x07, 0x08, 0x09, 0x0a, 0x0b };
	const uint8_t *regs[] = { usb_regs, battery_regs, misc_regs };
	const unsigned counts[] = { sizeof(usb_regs), sizeof(battery_regs), sizeof(misc_regs) };

	if (PMIC_SCHG == NULL || PMIC_SCHG->revision != 0x1000b) return;
	if (!initialized) {
		for (unsigned p = 0; p < 3; p++) channels[p] = charge_trace_channel(charger_pmic_info[1], peripherals[p]);
		initialized = 1;
	}
	for (unsigned p = 0; p < 3; p++) {
		print("charge-reg: poll=%d sid=%d peripheral=%x", (uint64_t)charger_shared.polls,
		    (uint64_t)charger_pmic_info[1], (uint64_t)peripherals[p]);
		for (unsigned r = 0; r < counts[p]; r++) {
			int value = charge_trace_read(channels[p], regs[p][r]);
			if (value < 0) { print(" %x=unreadable", (uint64_t)regs[p][r]); break; }
			print(" %x=%x", (uint64_t)regs[p][r], (uint64_t)value);
		}
		print("\n");
	}
}
