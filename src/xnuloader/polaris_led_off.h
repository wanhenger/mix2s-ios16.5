/* Polaris white notification LED is PMI8998 SID3 RGB red output (DT rgb_0).
 * Read identity 19/02, then clear only RGB_EN_CTL[7] at 0xd046.
 * Called on core 0 immediately after the serialized firmware charger service:
 * XNU's SPMI callers are parked for this service, as for the existing trace.
 * Arbiter v5/channel/owner are checked before every write. No PWM, WLED,
 * flash, charger, current limit or protection register is changed.
 */
static unsigned polaris_led_writes, polaris_led_errors, polaris_led_checks;

static void
polaris_led_mmio_write(uint64_t address, uint32_t value)
{
	__asm__ volatile ("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(uintptr_t)address = value;
	__asm__ volatile ("dsb osh" ::: "memory");
}

static void
polaris_led_off(void)
{
	int channel, before, after;
	uint64_t base, started, timeout;
	uint32_t result;
	if (PLAT != &platform_polaris) return;
	channel = charge_trace_channel(3, 0xd0);
	if (channel < 0 || channel >= 512 ||
	    charge_trace_read(channel, 4) != 0x19 ||
	    charge_trace_read(channel, 5) != 0x02) return;
	before = charge_trace_read(channel, 0x46);
	if (before < 0) return;
	after = before;
	if (before & 0x80) {
		/* No channel owned by another execution environment is writable. */
		if (((charge_trace_mmio(0x0c440900 + 4u * channel) >> 8) & 0xfff) != 0x3d0 ||
		    (charge_trace_mmio(0x0c40a700 + 4u * channel) & 7) != 0) return;
		base = 0x0c600000 + 0x10000u * (uint32_t)channel;
		polaris_led_mmio_write(base + 0x10, (uint32_t)before & ~0x80u);
		polaris_led_mmio_write(base, 0x46u << 4);
		started = READ_SYSREG(CNTVCT_EL0);
		timeout = READ_SYSREG(CNTFRQ_EL0) / 500;
		do {
			result = charge_trace_mmio(base + 8);
		} while (!(result & 1) && READ_SYSREG(CNTVCT_EL0) - started < timeout);
		after = charge_trace_read(channel, 0x46);
		if (!(result & 1) || (result & 0x0e) || after != (before & ~0x80)) {
			if (polaris_led_errors++ < 3)
				print("notification-led: off failed status=%x before=%x after=%x\n",
				    (uint64_t)result, (uint64_t)before, (uint64_t)(int64_t)after);
			return;
		}
		polaris_led_writes++;
	}
	if (polaris_led_checks < 4 || (before & 0x80) || polaris_led_checks % 60 == 0)
		print("notification-led: off verified sid=3 reg=d046 before=%x after=%x writes=%d checks=%d\n",
		    (uint64_t)before, (uint64_t)after, (uint64_t)polaris_led_writes,
		    (uint64_t)polaris_led_checks);
	polaris_led_checks++;
}
