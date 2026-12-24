/* USB reboot commands and Qualcomm RESET_PARAM framing. MIT licensed. */
#ifndef HAKIOS_USB_CONTROL_H
#define HAKIOS_USB_CONTROL_H

enum usb_reboot_target {
    USB_REBOOT_NONE, USB_REBOOT_SYSTEM, USB_REBOOT_BOOTLOADER, USB_REBOOT_RECOVERY
};

static int
usb_control_equal(const char *a, const char *b)
{
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

static enum usb_reboot_target
usb_reboot_parse(const char *cmd)
{
    if (usb_control_equal(cmd, "reboot") || usb_control_equal(cmd, "oem reboot"))
        return USB_REBOOT_SYSTEM;
    if (usb_control_equal(cmd, "reboot-bootloader") ||
        usb_control_equal(cmd, "oem reboot-bootloader") ||
        usb_control_equal(cmd, "oem reboot bootloader") ||
        usb_control_equal(cmd, "oem reboot fastboot"))
        return USB_REBOOT_BOOTLOADER;
    if (usb_control_equal(cmd, "reboot-recovery") ||
        usb_control_equal(cmd, "oem reboot-recovery") ||
        usb_control_equal(cmd, "oem reboot recovery"))
        return USB_REBOOT_RECOVERY;
    return USB_REBOOT_NONE;
}

/* ResetRuntimeDxe on this Polaris reads a CHAR16 RESET_PARAM string including
 * its NUL, followed by one reason byte. Its PmicPwrOn call stores reason << 1
 * with mask 0xfe. The matching Polaris kernel defines recovery=1, bootloader=2.
 * Warm reset retains the reason. No misc/BCB or partition write is needed. */
static uint64_t
usb_reboot_parameters(enum usb_reboot_target target, int *type, char16 data[13])
{
    static const char16 prefix[12] = u"RESET_PARAM";
    *type = 0; /* EfiResetCold for the ordinary system boot. */
    if (target != USB_REBOOT_BOOTLOADER && target != USB_REBOOT_RECOVERY)
        return 0;
    for (unsigned i = 0; i < 12; i++) data[i] = prefix[i];
    data[12] = target == USB_REBOOT_BOOTLOADER ? 2 : 1;
    *type = 1; /* EfiResetWarm */
    return 26;
}
#endif
