/* Mapping from the stock UI's normalized manual value to PMI8998 12-bit WLED.
 * Keep the unlocked display readable at slider zero; screen-off belongs to
 * the already verified framebuffer power path. Reject NaN/Inf/out-of-range.
 */
static int hakios_brightness_level(double value, int *out)
{
    if (!(value >= 0.0 && value <= 1.0)) return 0;
    *out = 16 + (int)(value * 4079.0 + 0.5);
    return 1;
}
