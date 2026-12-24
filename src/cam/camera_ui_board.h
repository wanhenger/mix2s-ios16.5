#pragma once
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>

/* device_type is the SoC ("sdm845"). The loader publishes polaris-buttons
 * exclusively for this board, and camera-rear only when requested. */
static inline int rear_camera_declared(void)
{
    io_registry_entry_t board = IORegistryEntryFromPath(kIOMainPortDefault, "IODeviceTree:/arm-io/polaris-buttons");
    if (!board) return 0;
    IOObjectRelease(board);
    io_registry_entry_t node = IORegistryEntryFromPath(kIOMainPortDefault, "IODeviceTree:/arm-io/isp");
    if (!node) return 0;
    CFTypeRef value = IORegistryEntryCreateCFProperty(node, CFSTR("camera-rear"), kCFAllocatorDefault, 0);
    int enabled = value && CFGetTypeID(value) == CFDataGetTypeID() &&
                  CFDataGetLength(value) == 4 && CFDataGetBytePtr(value)[0] == 1;
    if (value) CFRelease(value);
    IOObjectRelease(node);
    return enabled;
}
