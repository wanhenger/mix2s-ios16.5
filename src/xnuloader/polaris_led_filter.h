/* Filter white-output ON requests before the native PMIC function runs.
 * ABI verified against the device's PmicDxeLa RGB protocol revision 0x10002:
 * GUID 3ccead8e-b24c-403b-a0b2-fd4c56b46c9f, table RVA 0x2e620.
 * Only the resident protocol's three RGB request pointers are wrapped.
 * Firmware code and files are untouched; reset discards the wrappers.
 */
typedef efi_status (*polaris_rgb_enable_fn)(uint32_t, uint32_t, uint8_t, uint8_t);
typedef efi_status (*polaris_rgb_config_fn)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint8_t);
typedef struct {
	uint64_t revision;
	polaris_rgb_enable_fn enable, atc;
	void *source;
	efi_status (*status)(uint32_t, uint32_t, uint32_t *);
	polaris_rgb_config_fn configure;
	efi_status (*pmic_index)(uint32_t, uint32_t *);
} polaris_rgb_protocol;
static polaris_rgb_protocol *polaris_rgb;
static polaris_rgb_enable_fn polaris_rgb_enable_original, polaris_rgb_atc_original;
static polaris_rgb_config_fn polaris_rgb_config_original;
static uint32_t polaris_rgb_pmic = 0xffffffffu;
static unsigned polaris_led_filtered, polaris_led_filter_errors;

static uint8_t
polaris_rgb_white(uint32_t pmic, uint32_t index, uint32_t mask, uint8_t enable)
{
	return pmic == polaris_rgb_pmic && index == 0 && (mask & 4) && enable;
}

static efi_status
polaris_rgb_enable_filter(uint32_t pmic, uint32_t index, uint8_t mask, uint8_t enable)
{
	if (polaris_rgb_white(pmic, index, mask, enable)) {
		efi_status s = polaris_rgb_enable_original(pmic, index, 4, 0);
		polaris_led_filtered++;
		if (s || !(mask & ~4u)) return s;
		mask &= ~4u;
	}
	return polaris_rgb_enable_original(pmic, index, mask, enable);
}

static efi_status
polaris_rgb_atc_filter(uint32_t pmic, uint32_t index, uint8_t mask, uint8_t enable)
{
	if (polaris_rgb_white(pmic, index, mask, enable)) {
		efi_status s = polaris_rgb_atc_original(pmic, index, 4, 0);
		polaris_led_filtered++;
		if (s || !(mask & ~4u)) return s;
		mask &= ~4u;
	}
	return polaris_rgb_atc_original(pmic, index, mask, enable);
}

static efi_status
polaris_rgb_config_filter(uint32_t pmic, uint32_t index, uint32_t mask,
    uint32_t source, uint32_t brightness, uint8_t enable)
{
	if (polaris_rgb_white(pmic, index, mask, enable)) {
		efi_status s = polaris_rgb_config_original(pmic, index, 4, source, brightness, 0);
		polaris_led_filtered++;
		if (s || !(mask & ~4u)) return s;
		mask &= ~4u;
	}
	return polaris_rgb_config_original(pmic, index, mask, source, brightness, enable);
}

static void
polaris_led_filter_start(void)
{
	static const efi_guid guid = { 0x3ccead8e, 0xb24c, 0x403b,
	    { 0xa0, 0xb2, 0xfd, 0x4c, 0x56, 0xb4, 0x6c, 0x9f } };
	polaris_rgb_protocol *p = NULL;
	if (PLAT != &platform_polaris || polaris_rgb) return;
	efi_status s = BS->locate_protocol(&guid, NULL, (void **)&p);
	if (s || !p || p->revision != 0x10002 || !p->enable || !p->atc ||
	    !p->configure || !p->pmic_index ||
	    p->pmic_index(0, &polaris_rgb_pmic) || polaris_rgb_pmic != 1) {
		print("notification-led: filter unavailable status=%x\n", s);
		return;
	}
	polaris_rgb_enable_original = p->enable;
	polaris_rgb_atc_original = p->atc;
	polaris_rgb_config_original = p->configure;
	/* Clear inherited white enables before replacing the native ON paths. */
	s = p->enable(polaris_rgb_pmic, 0, 4, 0);
	s |= p->atc(polaris_rgb_pmic, 0, 4, 0);
	if (s) {
		print("notification-led: filter initial off failed=%x\n", s);
		return;
	}
	p->enable = polaris_rgb_enable_filter;
	p->atc = polaris_rgb_atc_filter;
	p->configure = polaris_rgb_config_filter;
	clean_dcache((uint64_t)(uintptr_t)p, (uint64_t)(uintptr_t)p + sizeof(*p));
	polaris_rgb = p;
	print("notification-led: source filter installed pmic=%d revision=%x\n",
	    (uint64_t)polaris_rgb_pmic, p->revision);
}

static void
polaris_led_filter_report(void)
{
	if (PLAT != &platform_polaris || !polaris_rgb) return;
	int channel = charge_trace_channel(3, 0xd0);
	int value = channel < 0 ? -1 : charge_trace_read(channel, 0x46);
	if (value < 0 || (value & 0x80)) polaris_led_filter_errors++;
	if (polaris_led_checks < 5 || polaris_led_checks % 20 == 0)
		print("notification-led: source filter blocked=%d errors=%d reg=%x checks=%d\n",
		    (uint64_t)polaris_led_filtered, (uint64_t)polaris_led_filter_errors,
		    (uint64_t)(int64_t)value, (uint64_t)polaris_led_checks);
}
