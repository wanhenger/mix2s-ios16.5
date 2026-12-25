/* Phone UI indicates external power immediately; driver current stays factual. */
#pragma once
#include <stdbool.h>
#include <stdint.h>
typedef struct { uint8_t valid, soc, plugged, charging; } BatteryDisplay;
static inline BatteryDisplay
battery_display_read(int (*read_int)(const char *), BatteryDisplay previous)
{
    int misses = read_int("kern.hakios.battery_misses");
    if (misses < 0 || read_int("kern.hakios.battery_from_dsp") != 0) return (BatteryDisplay){0};
    if (misses > 0) return previous;
    if (read_int("kern.hakios.battery_present") != 1 ||
        read_int("kern.hakios.battery_soc_estimated") != 0) return (BatteryDisplay){0};
    int soc = read_int("kern.hakios.battery_soc");
    int plugged = read_int("kern.hakios.battery_charger_present");
    int charging = read_int("kern.hakios.battery_charging");
    int fresh = read_int("kern.hakios.battery_telemetry_valid");
    if (soc < 0 || soc > 100 || (unsigned)plugged > 1 || (unsigned)charging > 1 ||
        (unsigned)fresh > 1 || (!fresh && read_int("kern.hakios.battery_from_gauge") != 1))
        return (BatteryDisplay){0};
    return (BatteryDisplay){1, soc, plugged, plugged && charging && fresh && soc < 100};
}
static inline long battery_display_state(BatteryDisplay value)
{
    if (!value.valid) return 0;
    if (!value.plugged) return 1;
    return value.soc == 100 ? 3 : 2;
}
enum { BatteryLevelChanged = 1, BatteryStateChanged = 2 };
static inline unsigned battery_display_changes(BatteryDisplay old, BatteryDisplay next)
{
    if (old.valid != next.valid) return BatteryLevelChanged | BatteryStateChanged;
    if (!next.valid) return 0;
    unsigned changes = old.soc != next.soc ? BatteryLevelChanged : 0;
    if (battery_display_state(old) != battery_display_state(next)) changes |= BatteryStateChanged;
    return changes;
}
