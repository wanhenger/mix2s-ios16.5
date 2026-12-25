/* Read-only charge-done observation. MiCode Polaris smb-lib.c identifies
 * TERMINATE_CHARGE (STATUS_1[2:0] == 5) as POWER_SUPPLY_PROP_CHARGE_DONE.
 * The original FG holds full at >=99% only after that event and good health.
 * Observe before TakeAction, which may subsequently disable the charger. */
#define LOADER_BATTERY_FULL (1u << 8)
static int charger_full_phase = -1, charger_full_health = -1;
static unsigned charger_full_confirmed;

static void
charger_full_observe(void)
{
	charger_full_phase = charger_full_health = -1;
	if (PLAT != &platform_polaris || PMIC_SCHG == NULL || PMIC_SCHG->revision != 0x1000b) return;
	int channel = charge_trace_channel(charger_pmic_info[1], 0x10);
	charger_full_phase = charge_trace_read(channel, 6);
	charger_full_health = charge_trace_read(channel, 7);
}

static uint32_t
charger_full_flags(uint32_t flags)
{
	const uint32_t needed = LOADER_BATTERY_VALID | LOADER_BATTERY_PRESENT |
	    LOADER_BATTERY_CHARGER_PRESENT;
	/* Every publication must carry fresh, sane telemetry and known presence.
	 * No full inference from voltage, zero current, INHIBIT, or 99% alone. */
	int good = (flags & needed) == needed &&
	    !(flags & (LOADER_BATTERY_PRESENCE_UNKNOWN | LOADER_BATTERY_CABLE_UNKNOWN)) &&
	    charger_shared.soc_percent >= 99 && charger_shared.soc_percent <= 100 &&
	    charger_shared.reserved >= 254 && charger_shared.reserved <= 256 &&
	    charger_shared.temperature_c >= 0 && charger_shared.temperature_c < 45 &&
	    charger_full_phase >= 0 && charger_full_health >= 0 && !(charger_full_health & 0x7f);
	if (!good || (charger_full_phase & 7) <= 4) charger_full_confirmed = 0;
	else if ((charger_full_phase & 7) == 5) charger_full_confirmed = 1;
	/* A subsequent native disable may retain a confirmed completion only
	 * during the same near-full attachment. Any recharge, detach, invalid
	 * observation, thermal error or drop in SOC revokes it immediately. */
	return charger_full_confirmed ? LOADER_BATTERY_FULL : 0;
}
