/* PMI8998 observation only. All changes go through the native START action.
 * Register definitions: MiCode/polaris-o-oss, power/supply/qcom/smb-reg.h.
 * Included after charger_negotiate(), on the serialized core-0 service. */
static unsigned charger_recovery_streak, charger_recovery_attempted;

static int
charger_cable_confirm(void)
{
	if (PLAT != &platform_polaris || PMIC_SCHG == NULL || PMIC_SCHG->revision != 0x1000b) return 0;
	int usb = charge_trace_channel(charger_pmic_info[1], 0x13);
	int rt = charge_trace_read(usb, 0x10);
	int cc = charge_trace_read(usb, 0x0e);
	/* VBUS present without OV/UV/collapse, debounced sink, no accessory or
	 * VCONN fault. Do not mistake USB data enumeration for an input supply. */
	return rt >= 0 && (rt & 0x1f) == 0x10 && cc >= 0 && (cc & 0xdd) == 0x51;
}

static int
charger_recovery_needed(uint32_t action, const struct qcom_battery_status *b, int plugged)
{
	int chgr, usb, command, phase, thermal, pd, suspend, jeita;
	if (!plugged) {
		charger_recovery_streak = charger_recovery_attempted = 0;
		return 0;
	}
	if (PLAT != &platform_polaris || !charger_manage || !charger_active ||
	    QCOM_CHARGER == NULL || QCOM_CHARGER->revision != 0x10007 ||
	    PMIC_SCHG == NULL || PMIC_SCHG->revision != 0x1000b ||
	    (action != 0 && action != 3) || b->rest[0] != 2 ||
	    b->state_of_charge < 5 || b->state_of_charge > 95 ||
	    b->battery_voltage_mv < 3300 || b->battery_voltage_mv > 4300 ||
	    b->battery_temperature_c < 16 || b->battery_temperature_c > 40) goto wait;
	chgr = charge_trace_channel(charger_pmic_info[1], 0x10);
	command = charge_trace_read(chgr, 0x42);
	phase = charge_trace_read(chgr, 0x06);
	/* A real running charger rearms recovery for a future missed detach. */
	if (command >= 0 && (command & 1) && phase >= 0 && (phase & 7) <= 4) {
		charger_recovery_attempted = 0;
		goto wait;
	}
	/* INHIBIT=6 and TERMINATE=5 are legitimate native policy decisions.
	 * Only DISABLE=7 with a cleared enable command contradicts our cache. */
	if (command < 0 || (command & 1) || phase < 0 || (phase & 7) != 7 ||
	    b->charge_current_ma < 0 || !charger_cable_confirm()) goto wait;
	usb = charge_trace_channel(charger_pmic_info[1], 0x13);
	suspend = charge_trace_read(usb, 0x40);
	thermal = charge_trace_read(chgr, 0x07);
	jeita = charge_trace_read(chgr, 0x90);
	pd = charge_trace_read(charge_trace_channel(charger_pmic_info[1], 0x17), 0x46);
	if (suspend < 0 || (suspend & 1) || thermal < 0 || (thermal & 0x7f) ||
	    jeita != 0x1f || pd != 0) goto wait;
	if (charger_recovery_attempted) return 0;
	if (++charger_recovery_streak < 3) return 0;
	charger_recovery_streak = 0;
	charger_recovery_attempted = 1;
	print("charge-recovery: cached active, hardware disabled; native START\n");
	return 1;
wait:
	charger_recovery_streak = 0;
	return 0;
}
