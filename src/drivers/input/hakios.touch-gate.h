/* All calls hold touch_lock. Keep buttons and completion of an already
 * forwarded contact; suppress new touches while off and until their lift.
 */
static bool touch_screen_on = true;
static uint32_t touch_sent_fingers, touch_blocked_fingers;

static void
touch_gate_display(bool on)
{
    if (!on) touch_blocked_fingers |= touch_sent_fingers;
    touch_screen_on = on;
}

static bool
touch_gate_accept(uint32_t type, uint32_t finger)
{
    if (type < HAKIOS_TOUCH_DOWN || type > HAKIOS_TOUCH_UP) return true;
    if (finger >= 32) return false;
    uint32_t bit = 1u << finger;
    if (type == HAKIOS_TOUCH_UP) {
        bool sent = (touch_sent_fingers & bit) != 0;
        touch_sent_fingers &= ~bit;
        touch_blocked_fingers &= ~bit;
        return sent;
    }
    if (!touch_screen_on) {
        touch_blocked_fingers |= bit;
        return false;
    }
    if (touch_blocked_fingers & bit) return false;
    if (type == HAKIOS_TOUCH_DOWN) touch_sent_fingers |= bit;
    return (touch_sent_fingers & bit) != 0;
}
