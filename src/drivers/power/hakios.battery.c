/*
 * Battery telemetry and the Darwin power-source report.
 *
 * With battery=1, xnuloader polls Qualcomm's ChargerEx/QcomCharger UEFI
 * protocols on core 0 and publishes a read-only cache; XNU consumes it and
 * reports it as HakiosBattery, an IOPMPowerSource. The Polaris profile keeps
 * QcomCharger's reinitialize call disabled, as in the old Polaris loader
 * configuration. Charger limits and JEITA protection remain firmware-owned.
 *
 * When battery=1 is absent, the audio DSP battery manager can report through
 * hakios_battery_report() instead (adsp=1, unless battmgr=0).
 */
#include <stdint.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/hakios.input.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);

#define LOADER_BATTERY_MAGIC            0x2154544142574452ULL
#define LOADER_BATTERY_VERSION          1
#define LOADER_BATTERY_VALID            (1u << 0)
#define LOADER_BATTERY_PRESENT          (1u << 1)
#define LOADER_BATTERY_CHARGER_PRESENT  (1u << 2)
#define LOADER_BATTERY_VOLTAGE_VALID    (1u << 3)
#define LOADER_BATTERY_CHARGING         (1u << 4)
#define LOADER_BATTERY_SOC_ESTIMATED    (1u << 5)
#define LOADER_BATTERY_PRESENCE_UNKNOWN (1u << 6)
#define LOADER_BATTERY_CABLE_UNKNOWN    (1u << 7)
#define LOADER_BATTERY_FULL (1u << 8)
#define LOADER_PAGE_SIZE                0x4000UL

struct loader_battery {
	uint64_t magic;
	uint32_t version, size;
	volatile uint32_t sequence;
	uint32_t flags;
	int32_t soc_percent, voltage_mv, current_ma, temperature_c;
	uint32_t charger_action, polls, failures, reserved;
};

static volatile struct loader_battery *shared_battery;
static int battery_soc_percent = -1, battery_voltage_mv = -1, battery_current_ma;
static int battery_temperature_c = -273, battery_present, battery_charger_present;
static int battery_charging, battery_soc_estimated, battery_charger_action = -1;
static uint64_t battery_updates, battery_failures, battery_stale_reads;
static int battery_poll_error, battery_misses;
static int battery_fg_raw = -1, battery_fw_soc = -1, battery_from_gauge, battery_telemetry_valid;
static int battery_presence_unknown, battery_cable_unknown;
static uint64_t battery_presence_errors;
static uint32_t battery_last_poll;
static bool battery_have_poll;
static int battery_full_uah, battery_design_uah, battery_cycles, battery_source_dsp;

extern void HakiosBatteryReport(const void *state, unsigned size);
extern int hakios_ufs_charger_poll(void);

/* for others in the kernel (the flashlight's thermal guard): -273 while it is not known */
int
hakios_battery_temperature(void)
{
	return battery_temperature_c;
}

/*
 * For the guard that stops a run left on its own (drivers/power/hakios.battguard.c): the last reading, and whether
 * it is one to act on -- a charge between 0 and 100 with a battery present. (Through this function rather than the
 * sysctls: the guard runs early and the sysctl tree is not what it reads.)
 */
bool
hakios_battery_guard(int * soc, int * present, int * charger)
{
	*soc = battery_soc_percent;
	*present = battery_present;
	/* A retained cable indication may not suppress low-battery protection
	 * if the last presence query failed while the pack was discharging. */
	*charger = battery_charger_present && (!battery_cable_unknown || battery_charging);
	return battery_soc_percent >= 0 && battery_soc_percent <= 100 && battery_present;
}

SYSCTL_DECL(_kern_hakios);              /* the node is drivers/core/hakios.platform.c's: every driver hangs its sysctls there */
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_soc, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_soc_percent, 0, "battery state of charge, 0..100 percent, or -1 if unknown");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_voltage_mv, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_voltage_mv, 0, "battery voltage in millivolts, or -1 if unknown");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_current_ma, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_current_ma, 0, "battery current reported by Qualcomm firmware, in milliamps");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_temperature_c, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_temperature_c, 0, "battery temperature reported by Qualcomm firmware, in Celsius");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_present, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_present, 0, "1 if Qualcomm firmware reports a battery");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_charger_present, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_charger_present, 0, "1 if Qualcomm firmware reports an attached charger");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_charging, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_charging, 0, "1 while an attached charger is charging a non-full battery");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_soc_estimated, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_soc_estimated, 0, "1 only when SOC had to be estimated from voltage");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_charger_action, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_charger_action, 0, "last Qualcomm charger action, for diagnostics");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_poll_error, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_poll_error, 0, "last charger mailbox return code (independent of cache validity)");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_misses, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_misses, 0, "consecutive polls without a new valid battery sample");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_fg_raw, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_fg_raw, 0, "last snapshot's verified monotonic SOC byte, -1 when unavailable");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_fw_soc, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_fw_soc, 0, "last snapshot's Qualcomm charger SOC, -1 when unavailable");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_from_gauge, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_from_gauge, 0, "1 if the reported SOC came directly from PMI8998");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_telemetry_valid, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_telemetry_valid, 0, "1 for fresh firmware current and temperature, 0 for retained or unknown");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_cable_unknown, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_cable_unknown, 0, "1 if the current cable query failed and the last known state was retained");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_presence_unknown, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_presence_unknown, 0, "1 if the battery presence query failed");
SYSCTL_QUAD(_kern_hakios, OID_AUTO, battery_presence_errors, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_presence_errors, "snapshots with a failed battery or charger presence query");
SYSCTL_QUAD(_kern_hakios, OID_AUTO, battery_updates, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_updates, "new battery samples reported to IOKit");
SYSCTL_QUAD(_kern_hakios, OID_AUTO, battery_failures, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_failures, "polls without a new valid battery sample");
SYSCTL_QUAD(_kern_hakios, OID_AUTO, battery_stale_reads, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_stale_reads, "polls that returned an already consumed firmware sample");

static bool
battery_snapshot(struct loader_battery *out)
{
	uint32_t before, after;

	for (unsigned retry = 0; retry < 4; retry++) {
		before = shared_battery->sequence;
		if (before & 1) continue;
		__asm__ volatile ("dmb ishld" ::: "memory");
		memcpy(out, (const void *)(uintptr_t)shared_battery, sizeof(*out));
		__asm__ volatile ("dmb ishld" ::: "memory");
		after = shared_battery->sequence;
		if (before == after && !(after & 1)) return true;
	}
	return false;
}

static int32_t
battery_scaled(int32_t value, int32_t scale)
{
	int64_t result = (int64_t)value * scale;

	if (result > INT32_MAX) return INT32_MAX;
	if (result < INT32_MIN) return INT32_MIN;
	return (int32_t)result;
}

/*
 * A successful mailbox request only confirms that the loader ran. Conversely,
 * an older loader can refresh its cache independently of the mailbox. Use the
 * firmware poll counter, not SOC or the return code, to identify a new sample.
 * Equality handles counter wrap and repeated percentages with new measurements.
 */
static bool
battery_read_new(struct loader_battery *sample)
{
	for (unsigned attempt = 0; attempt < 2; attempt++) {
		/* Give an in-flight publication one chance to complete. Only reread
		 * memory here: repeating the UFS request also runs charger actions. */
		if (attempt) delay_for_interval(20, NSEC_PER_MSEC);
		if (!battery_snapshot(sample)) continue;
		if (sample->magic != LOADER_BATTERY_MAGIC || sample->version != LOADER_BATTERY_VERSION ||
		    sample->size < sizeof(*sample)) return false;
		if (battery_have_poll && sample->polls == battery_last_poll) {
			if (attempt) battery_stale_reads++;
			continue;
		}
		battery_have_poll = true;
		battery_last_poll = sample->polls;
		return true;
	}
	return false;
}

/* Gen3 monotonic SOC reserves the two endpoints. The loader encodes raw+1
 * in the former zero-filled reserved word after matching both copies. */
static int
battery_fg_percent(int raw)
{
	if (raw < 0 || raw > 255) return -1;
	if (raw == 0 || raw == 255) return raw == 0 ? 0 : 100;
	return 1 + ((raw - 1) * 98 + 126) / 253;
}

static int
battery_select_soc(const struct loader_battery *s)
{
	static int previous = -1, anchor = -1, direction;
	static unsigned unchanged, divergent;
	static bool use_gauge;
	static unsigned endpoint_reads;
	static bool endpoint_selected;
	int fw = (s->flags & LOADER_BATTERY_VALID) && s->soc_percent >= 0 &&
	    s->soc_percent <= 100 ? s->soc_percent : -1;
	int raw = (s->flags & LOADER_BATTERY_PRESENT) && s->reserved >= 1 &&
	    s->reserved <= 256 ? (int)s->reserved - 1 : -1;
	int fg = battery_fg_percent(raw);

	battery_fg_raw = raw;
	battery_fw_soc = fw;
	battery_telemetry_valid = fw >= 0;
	if (fw < 0 || fw != previous) {
		previous = fw;
		anchor = fg;
		unchanged = divergent = 0;
		use_gauge = false;
	} else if (fg < 0) {
		divergent = 0;
	} else {
		if (anchor < 0) anchor = fg;
		if (unchanged < 60) unchanged++;
		/* A fixed calibration offset or one point of rounding is normal.
		 * Require a minute of identical firmware readings AND three
		 * successive observations of independent movement away from it. */
		int delta = (fg <= fw - 2 && fg <= anchor - 2) ? -1 :
		    (fg >= fw + 2 && fg >= anchor + 2) ? 1 : 0;
		if (!delta || delta != direction) divergent = 0;
		direction = delta;
		if (delta && divergent < 3) divergent++;
		if (unchanged >= 60 && divergent >= 3) use_gauge = true;
		if (fg == fw) use_gauge = false;
	}
	/* A verified MSOC byte of 255 is exactly 100%, not a calibration
	 * offset. The normal >=2-point divergence rule can never fix fw=99,
	 * fg=100. Require three valid endpoint reads before selecting it with
	 * valid firmware. Once a missing-fw fallback already selected that
	 * same endpoint, do not undo it when the unchanged fw=99 comes back.
	 * A new real gauge value below 255 or firmware below 99 ends selection. */
	if ((fw >= 0 && fw < 99) || (raw >= 0 && raw < 255)) {
		endpoint_reads = 0;
		endpoint_selected = false;
	} else if (raw == 255) {
		if (endpoint_reads < 3) endpoint_reads++;
		if (fw < 0 || endpoint_reads >= 3) endpoint_selected = true;
	}
	if (endpoint_selected && (fw == 99 || raw == 255)) {
		battery_from_gauge = 1;
		return 100;
	}
	if (fg >= 0 && (fw < 0 || use_gauge)) {
		battery_from_gauge = 1;
		return fg;
	}
	if (fw >= 0) battery_from_gauge = 0;
	return fw;
}

static void
battery_poll(void)
{
	struct loader_battery sample;
	struct hakios_battery_state report = { .size = sizeof(report) };
	bool voltage_valid;

	battery_poll_error = hakios_ufs_charger_poll();
	int soc = -1;
	if (battery_read_new(&sample)) {
		battery_presence_unknown = (sample.flags & LOADER_BATTERY_PRESENCE_UNKNOWN) != 0;
		battery_cable_unknown = (sample.flags & LOADER_BATTERY_CABLE_UNKNOWN) != 0;
		if (battery_presence_unknown || battery_cable_unknown) battery_presence_errors++;
		soc = battery_select_soc(&sample);
		if (soc >= 99 && (sample.flags & LOADER_BATTERY_FULL) &&
		    (sample.flags & LOADER_BATTERY_VALID) &&
		    (sample.flags & LOADER_BATTERY_PRESENT) &&
		    (sample.flags & LOADER_BATTERY_CHARGER_PRESENT) &&
		    !battery_presence_unknown && !battery_cable_unknown) soc = 100;
	}
	if (soc < 0) {
		/* Preserve the last valid SOC and temperature, including for the
		 * low-battery and torch guards. Never infer charge from voltage. */
		if (battery_misses < INT32_MAX) battery_misses++;
		battery_failures++;
		battery_telemetry_valid = 0;
		return;
	}
	voltage_valid = (sample.flags & LOADER_BATTERY_VOLTAGE_VALID) != 0 && sample.voltage_mv >= 2500 &&
	    sample.voltage_mv <= 5000;
	battery_soc_percent = soc;
	battery_voltage_mv = voltage_valid ? sample.voltage_mv : -1;
	if (battery_telemetry_valid) {
		battery_current_ma = sample.current_ma;
		battery_temperature_c = sample.temperature_c;
	}
	/* A failed protocol call leaves a zero-initialized output byte. Sending
	 * that as an unplug wakes SpringBoard even while current flows in.
	 * A successful unplug is always reflected on the very first sample. */
	if (!battery_presence_unknown) battery_present = (sample.flags & LOADER_BATTERY_PRESENT) != 0;
	if (!battery_cable_unknown) battery_charger_present = (sample.flags & LOADER_BATTERY_CHARGER_PRESENT) != 0;
	battery_charging = battery_telemetry_valid && battery_charger_present && battery_present &&
	    soc < 100 && sample.current_ma < 0;
	battery_soc_estimated = !battery_from_gauge && (sample.flags & LOADER_BATTERY_SOC_ESTIMATED) != 0;
	battery_charger_action = (int)sample.charger_action;
	report.percent_hundredths = soc * 100;
	report.voltage_uv = voltage_valid ? sample.voltage_mv * 1000 : 0;
	/* Qualcomm: negative into the battery. Darwin: positive into the battery. */
	/* INT32_MIN means unavailable to HakiosBattery::report. Do not replace
	 * a real reading with zeros on a gauge-only sample, even at boot. */
	report.current_ua = battery_telemetry_valid ?
	    battery_scaled(sample.current_ma == INT32_MIN ? INT32_MAX : -sample.current_ma, 1000) : INT32_MIN;
	report.temperature_hundredths = battery_telemetry_valid ? battery_scaled(sample.temperature_c, 100) : INT32_MIN;
	report.present = battery_present;
	report.external = battery_charger_present;
	report.status = battery_charging ? 1 : battery_charger_present ?
	    (soc == 100 ? 4 : 3) : 2;
	/* Already decoded above: the DSP entry point would overwrite the source,
	 * estimated-SOC flag, firmware action and unknown-voltage sentinel. */
	battery_source_dsp = 0;
	battery_misses = 0;
	battery_updates++;
	HakiosBatteryReport(&report, sizeof(report));
}

/*
 * What the audio DSP's battery manager says (drivers/audio/hakios.adsp.c, with adsp=1 unless battmgr=0),
 * when the loader's UEFI cache is not selected with battery=1. These values are kept here for sysctls
 * and passed on to the power source that Darwin reads (drivers/power/hakios.battery.cpp).
 */

SYSCTL_INT(_kern_hakios, OID_AUTO, battery_full_uah, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_full_uah, 0, "the battery's full charge as the fuel gauge has learnt it, in uAh (0 if unknown)");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_design_uah, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_design_uah, 0, "the battery's charge as designed, in uAh (0 if unknown)");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_cycles, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_cycles, 0, "the battery's charge cycles (0 if unknown)");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_from_dsp, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_source_dsp, 0, "1 when the values come from the audio DSP's battery manager");

void
hakios_battery_report(const struct hakios_battery_state *b)
{
	/* (rounded in 64 bits: the DSP's value near INT32_MAX plus 50 would overflow an int, and a full battery would read 0%) */
	int percent = (int)(((int64_t)b->percent_hundredths + 50) / 100);

	battery_soc_percent = percent < 0 ? 0 : percent > 100 ? 100 : percent;
	battery_voltage_mv = b->voltage_uv / 1000;
	battery_current_ma = b->current_ua / 1000;
	/* (in 64 bits for the same reason: an overflow here would make a hot battery read as cold) */
	battery_temperature_c = (int)(((int64_t)b->temperature_hundredths + 50) / 100);
	battery_present = b->present != 0;
	battery_charger_present = b->external != 0;
	battery_charging = b->status == 1;      /* POWER_SUPPLY_STATUS_CHARGING */
	battery_soc_estimated = 0;
	battery_charger_action = b->status;
	if (b->full_uah > 0) {
		battery_full_uah = b->full_uah;
	}
	if (b->design_uah > 0) {
		battery_design_uah = b->design_uah;
	}
	if (b->cycles > 0) {
		battery_cycles = b->cycles;
	}
	battery_source_dsp = 1;
	battery_telemetry_valid = 1;
	battery_updates++;
	HakiosBatteryReport(b, sizeof(*b));
}

static void
battery_thread(__unused void *parameter, __unused wait_result_t result)
{
	for (unsigned tick = 0;; tick++) {
		int old_soc = battery_soc_percent, old_charger = battery_charger_present;
		int old_source = battery_from_gauge, old_valid = battery_telemetry_valid;
		int old_unknown = battery_cable_unknown | (battery_presence_unknown << 1);
		bool recovering = battery_misses != 0;

		battery_poll();
		if (battery_misses) {
			if (!recovering || tick % 60 == 0) {
				printf("battery: no fresh sample, misses=%d poll=%u ufs=%d stale=%llu\n",
				    battery_misses, battery_last_poll, battery_poll_error, battery_stale_reads);
			}
		} else if (tick % 60 == 0 || recovering || old_soc != battery_soc_percent ||
		    old_charger != battery_charger_present || old_source != battery_from_gauge ||
		    old_valid != battery_telemetry_valid ||
		    old_unknown != (battery_cable_unknown | (battery_presence_unknown << 1))) {
			printf("battery: SOC=%d%%%s, V=%d mV, I=%d mA, T=%d C, battery=%d charger=%d charging=%d "
			    "action=%d (%llu reads, %llu failed) poll=%u ufs=%d fw=%d fg_raw=%d src=%s telemetry=%s "
			    "cable_unknown=%d present_unknown=%d presence_errors=%llu\n", battery_soc_percent,
			    battery_soc_estimated ? " (voltage estimate)" : "", battery_voltage_mv,
			    battery_current_ma, battery_temperature_c, battery_present, battery_charger_present,
			    battery_charging, battery_charger_action, battery_updates, battery_failures,
			    battery_last_poll, battery_poll_error, battery_fw_soc, battery_fg_raw,
			    battery_from_gauge ? "gauge" : "firmware", battery_telemetry_valid ? "fresh" : "retained",
			    battery_cable_unknown, battery_presence_unknown, battery_presence_errors);
		}
		delay_for_interval(1000, NSEC_PER_MSEC);
	}
}

void
hakios_battery_init(void)
{
	uint32_t enabled = 0;
	uint64_t shared_pa = 0;
	vm_offset_t page;
	thread_t thread;

	if (!PE_parse_boot_argn("battery", &enabled, sizeof(enabled)) || !enabled) return;
	if (!PE_parse_boot_argn("battery_shared_pa", &shared_pa, sizeof(shared_pa)) || shared_pa == 0) {
		printf("battery: xnuloader did not provide battery_shared_pa\n");
		return;
	}
	/* The cache must lie inside the one page that is mapped: an address near its end would be read past the mapping. */
	if ((shared_pa & (LOADER_PAGE_SIZE - 1)) + sizeof(struct loader_battery) > LOADER_PAGE_SIZE) {
		printf("battery: battery_shared_pa %#llx: the cache would cross the end of its page\n", shared_pa);
		return;
	}
	page = ml_io_map((vm_offset_t)(shared_pa & ~(LOADER_PAGE_SIZE - 1)), LOADER_PAGE_SIZE);
	shared_battery = (volatile struct loader_battery *)(page + (shared_pa & (LOADER_PAGE_SIZE - 1)));
	if (shared_battery->magic != LOADER_BATTERY_MAGIC || shared_battery->version != LOADER_BATTERY_VERSION ||
	    shared_battery->size < sizeof(struct loader_battery)) {
		printf("battery: bad xnuloader cache at %#llx (magic %#llx version %u size %u)\n", shared_pa,
		    shared_battery->magic, shared_battery->version, shared_battery->size);
		return;
	}
	printf("battery: Qualcomm UEFI cache at pa %#llx; polling every second\n", shared_pa);
	if (kernel_thread_start(battery_thread, NULL, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
