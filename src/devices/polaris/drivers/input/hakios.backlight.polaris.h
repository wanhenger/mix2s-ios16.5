/* PMI8998 WLED power, adapted from the previously tested r32 switch.
 * Included by the native Polaris buttons/SPMI owner. Only MODULE_EN bit 7
 * is changed; sink duty, CABC, current and boost configuration are retained.
 */
static vm_offset_t polaris_power_window;
static uint16_t polaris_power_channel;
static uint64_t polaris_power_timeout;
static unsigned polaris_power_request, polaris_power_applied;
static unsigned polaris_power_failures;
static uint8_t polaris_power_saved;
static uint64_t polaris_display_retry;
static unsigned polaris_retry_request;
extern bool hakios_polaris_display_power(unsigned on) __attribute__((weak_import));

static bool
polaris_power_owner(void)
{
    return ((mmio_read(arb_core, ARB_CHANNEL(polaris_power_channel)) >> 8) & 0xfff) == 0x3d8 &&
        (mmio_read(arb_config, ARB_OWNER(polaris_power_channel)) & 7) == 0;
}

static void
polaris_backlight_init(void)
{
    uint8_t identity[2], enabled;
    if (!find_channel(0x3d8, &polaris_power_channel) || !polaris_power_owner() ||
        !spmi_read(polaris_power_channel, 4, identity, 2) ||
        identity[0] != 0x17 || identity[1] != 0x10 ||
        !spmi_read(polaris_power_channel, 0x46, &enabled, 1)) {
        button_log("polaris-backlight: WLED identity/owner unavailable\n");
        return;
    }
    nanoseconds_to_absolutetime(2000ULL * NSEC_PER_USEC, &polaris_power_timeout);
    polaris_power_saved = enabled;
    polaris_power_window = ml_io_map(0x0c600000UL + 0x10000UL * polaris_power_channel, 0x1000);
    if (polaris_power_window) hakios_touch_display_set((enabled & 0x80) != 0);
    button_log("polaris-backlight: channel=%u ready=%u enable=%02x\n",
        polaris_power_channel, polaris_power_window != 0, enabled);
}

/* Called with the shared SPMI lock, or after other CPUs stop on loader return.
 * The dedicated channel is restricted to one byte at WLED control MODULE_EN.
 */
static bool
polaris_power_write(uint8_t value)
{
    if (!polaris_power_window || !polaris_power_owner()) return false;
    uint64_t start = mach_absolute_time();
    mmio_write(polaris_power_window, 0x10, value);
    mmio_write(polaris_power_window, 0, 0x46u << 4);
    uint32_t status;
    do { status = mmio_read(polaris_power_window, 8); }
    while (!(status & OBS_DONE) && mach_absolute_time() - start < polaris_power_timeout);
    return (status & OBS_DONE) && !(status & (OBS_FAILURE | OBS_DENIED | OBS_DROPPED));
}

void
hakios_polaris_backlight_set(unsigned power)
{
    if (power > 1) return;
    unsigned old = __atomic_load_n(&polaris_power_request, __ATOMIC_ACQUIRE);
    unsigned request;
    do {
        if (old & 0x80000000u) return;
        /* The low bits encode on/off. Preserve transitions even when the
         * synchronous DPU wake and a new blank both occur between polls. */
        unsigned desired = power ? 1 : 2;
        if ((old & 3u) == desired) return;
        request = ((old + 4u) & 0x7ffffffcu) | desired;
    } while (!__atomic_compare_exchange_n(&polaris_power_request, &old, request,
        false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    button_log("polaris-backlight: display power request=%u\n", power);
}

static void
polaris_backlight_poll(void)
{
    unsigned request = __atomic_load_n(&polaris_power_request, __ATOMIC_ACQUIRE);
    if (!polaris_power_window || !request || (request & 0x80000000u) ||
        request == polaris_power_applied) return;
    unsigned desired = request & 3u;
    if (request == polaris_retry_request && mach_absolute_time() < polaris_display_retry)
        return;
    if (desired == 1 && hakios_polaris_display_power &&
        !hakios_polaris_display_power(1)) {
        /* Keep the light off and retry; resuming the panel is the long step. */
        polaris_retry_request = request;
        clock_interval_to_deadline(200, NSEC_PER_MSEC, &polaris_display_retry);
        if (polaris_power_failures++ < 12)
            button_log("polaris-backlight: display pipeline not ready; retry in 200 ms\n");
        return;
    }
    if (__atomic_load_n(&polaris_power_request, __ATOMIC_ACQUIRE) != request) return;
    if (desired == 2) hakios_touch_display_set(0);
    uint8_t old, back;
    if (polaris_power_owner() && spmi_read(polaris_power_channel, 0x46, &old, 1)) {
        uint8_t value = (old & 0x7f) | (desired == 1 ? 0x80 : 0);
        polaris_power_saved = old;
        hakios_spmi_lock();
        bool ok = old == value || polaris_power_write(value);
        hakios_spmi_unlock();
        if (ok && spmi_read(polaris_power_channel, 0x46, &back, 1) && back == value) {
            polaris_power_saved = back;
            if (__atomic_load_n(&polaris_power_request, __ATOMIC_ACQUIRE) != request) return;
            if (desired == 2 && hakios_polaris_display_power && !hakios_polaris_display_power(0)) {
                /* WLED is already dark. Retry the DPU separately from the
                 * button polling cadence, without delaying a new wake. */
                polaris_retry_request = request;
                clock_interval_to_deadline(500, NSEC_PER_MSEC, &polaris_display_retry);
                if (polaris_power_failures++ < 12)
                    button_log("polaris-backlight: display pipeline power-off failed; retry in 500 ms\n");
                return;
            }
            polaris_power_applied = request;
            polaris_retry_request = 0;
            if (desired == 1) hakios_touch_display_set(1);
            button_log("polaris-backlight: %s enable=%02x readback=ok\n",
                desired == 1 ? "ON" : "OFF", back);
            return;
        }
    }
    if (polaris_power_failures++ < 8)
        button_log("polaris-backlight: request=%u failed; will retry\n", desired);
}

/* loader_return has already stopped the other CPUs. Do not acquire a lock
 * they may have held or wait for the polling thread. Restore firmware light
 * with a bounded direct transaction, including a panic while the screen is off.
 */
void
hakios_polaris_backlight_quiesce(void)
{
    __atomic_store_n(&polaris_power_request, 0x80000001u, __ATOMIC_RELEASE);
    if (polaris_power_window) polaris_power_write(polaris_power_saved | 0x80);
}
