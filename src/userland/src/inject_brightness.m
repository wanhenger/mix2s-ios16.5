/* MIX 2S manual brightness bridge for iOS 16.5 (20F66), backboardd only.
 * Preserve the stock brightness system and its preferences/notifications.
 * Restore its saved slider preference and mirror DisplayBrightness to WLED;
 * never change display power or replace the ALS/touch initialization path.
 */
#import <Foundation/Foundation.h>
#include <objc/runtime.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <dispatch/dispatch.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include "brightness_level.h"

extern const void *_dyld_get_shared_cache_range(size_t *length);
static BOOL (*original_set)(id, SEL, id, id);
typedef id (*CopyProperty)(id, SEL, id) __attribute__((ns_returns_retained));
static CopyProperty original_copy;
static unsigned reports;
static NSObject *bridge_lock;
static BOOL have_target;
static double target_brightness;
static BOOL display_on = YES;
static NSMutableSet *diagnostic_keys;
static void diagnostic_key(const char *operation,id key,id value) {
    if (![key isKindOfClass:[NSString class]]) return;
    NSString *tag=[NSString stringWithFormat:@"%s:%@",operation,key];
    @synchronized(diagnostic_keys) {
        if (diagnostic_keys.count>=48 || [diagnostic_keys containsObject:tag]) return;
        [diagnostic_keys addObject:tag];
    }
    char line[256];snprintf(line,sizeof(line),"hakios-brightness: %s key=%s value-class=%s\n",operation,
        [key UTF8String],value?class_getName([value class]):"nil");write(2,line,strlen(line));
}

static void brightness_log(const char *text)
{
    write(2, text, strlen(text));
    int fd = open("/private/var/tmp/hakios-brightness.log", O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd >= 0) { write(fd, text, strlen(text)); close(fd); }
}

/* Both the stock slider and its startup restore use SBBacklightLevel2.
 * Seed WLED from that preference before backboardd reads hardware brightness.
 * Callers serialize preference restore and manual updates with bridge_lock.
 */
static BOOL brightness_apply(double value, const char *source)
{
    int level;
    if (!hakios_brightness_level(value, &level)) return NO;
    int actual = 0; size_t size = sizeof(actual);
    /* The kernel getter caches the last successful write; an equal cached
     * value cannot establish that a later display transition kept the duty. */
    sysctlbyname("kern.mi8_brightness", &actual, &size, NULL, 0);
    int result = sysctlbyname("kern.mi8_brightness", NULL, NULL, &level, sizeof(level));
    int error = result ? errno : 0;
    if (reports++ < 20 || result) {
        char line[256];
        snprintf(line, sizeof(line), "hakios-brightness: source=%s slider=%.4f WLED=%d previous=%d result=%d errno=%d\n",
                 source, value, level, actual, result, error);
        brightness_log(line);
    }
    return result == 0;
}

static void brightness_restore(void)
{
    @synchronized(bridge_lock) {
        if (!have_target) {
            NSDictionary *preferences = [NSDictionary dictionaryWithContentsOfFile:
                @"/private/var/mobile/Library/Preferences/com.apple.springboard.plist"];
            id number = preferences[@"SBBacklightLevel2"];
            int level;
            if (![number isKindOfClass:[NSNumber class]] ||
                !hakios_brightness_level([number doubleValue], &level)) {
                brightness_log("hakios-brightness: saved slider preference unavailable; awaiting stock update\n");
                return;
            }
            target_brightness = [number doubleValue];
            have_target = YES;
        }
        if (display_on) brightness_apply(target_brightness, "startup-reconcile");
    }
}

static void brightness_wake_reconcile(void)
{
    @autoreleasepool {
        @synchronized(bridge_lock) {
            if (have_target && display_on) brightness_apply(target_brightness, "display-on");
        }
    }
}

static id __attribute__((ns_returns_retained))
brightness_copy(id object, SEL selector, id key)
{
    diagnostic_key("get",key,nil);
    if ([key isKindOfClass:[NSString class]] &&
        ([key isEqualToString:@"CBBrightnessControlAvailable"] || [key isEqualToString:@"DisplayBrightness"])) {
        int level = 0; size_t size = sizeof(level);
        if (sysctlbyname("kern.mi8_brightness", &level, &size, NULL, 0) == 0) {
            if ([key isEqualToString:@"CBBrightnessControlAvailable"]) return @YES;
            double value = level <= 16 ? 0.0 : (level - 16) / 4079.0;
            return @(value);
        }
    }
    return original_copy(object, selector, key);
}

static BOOL
brightness_set(id object, SEL selector, id property, id key)
{
    @synchronized(bridge_lock) {
        diagnostic_key("set",key,property);
        BOOL original = original_set(object, selector, property, key);
        if ([key isKindOfClass:[NSString class]] &&
            ([key isEqualToString:@"DisplayBrightnessFactorWithFade"] || [key isEqualToString:@"DisplayBrightnessFactor"]) &&
            [property isKindOfClass:[NSNumber class]]) {
            display_on = [property doubleValue] > 0.0;
            if (display_on) {
                brightness_wake_reconcile();
                dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC / 4),
                    dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{ brightness_wake_reconcile(); });
            }
        }
        if (![key isKindOfClass:[NSString class]] ||
            (!([key isEqualToString:@"DisplayBrightness"]) && ![key isEqualToString:@"DisplayInitialBrightness"])) return original;
        /* BKDisplayBrightnessController supplies {Brightness: NSNumber, Commit:
         * NSNumber}; it does not pass a bare float property for manual sliders. */
        id number = [property isKindOfClass:[NSDictionary class]] ? property[@"Brightness"] : property;
        int level;
        if (![number isKindOfClass:[NSNumber class]] ||
            !hakios_brightness_level([number doubleValue], &level)) return original;
        target_brightness = [number doubleValue];
        have_target = YES;
        return brightness_apply([number doubleValue], [key UTF8String]) ? YES : original;
    }
}

__attribute__((constructor)) static void brightness_init(void)
{
    @autoreleasepool {
        if (strcmp(getprogname(), "backboardd") != 0) return;
        if (!dlopen("/System/Library/PrivateFrameworks/CoreBrightness.framework/CoreBrightness", RTLD_NOW | RTLD_LOCAL)) return;
        Class cls = objc_getClass("BrightnessSystem");
        Method method = cls ? class_getInstanceMethod(cls, sel_registerName("setProperty:forKey:")) : NULL;
        Method getter = cls ? class_getInstanceMethod(cls, sel_registerName("copyPropertyForKey:")) : NULL;
        size_t length = 0;
        uintptr_t cache = (uintptr_t)_dyld_get_shared_cache_range(&length);
        if (!method || !getter || !cache || !length || method_getNumberOfArguments(method) != 4 ||
            strcmp(method_getTypeEncoding(method), "B32@0:8@16@24") != 0 ||
            strcmp(method_getTypeEncoding(getter), "@24@0:8@16") != 0 ||
            (uintptr_t)method_getImplementation(getter) != 0x1af0b80d0UL + cache - 0x180000000UL ||
            (uintptr_t)method_getImplementation(method) != 0x1aef900c4UL + cache - 0x180000000UL) {
            brightness_log("hakios-brightness: stock ABI differs; bridge left inactive\n");
            return;
        }
        bridge_lock=[NSObject new];
        diagnostic_keys=[NSMutableSet new];
        original_set = (void *)method_setImplementation(method, (IMP)brightness_set);
        original_copy = (CopyProperty)method_setImplementation(getter, (IMP)brightness_copy);
        brightness_log("hakios-brightness: TD32 slider restore and display-on reconciliation installed\n");
        brightness_restore();
        for (unsigned seconds = 3; seconds <= 30; seconds = seconds == 3 ? 10 : seconds + 20) {
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, seconds * NSEC_PER_SEC),
                dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{
                    @autoreleasepool { brightness_restore(); }
                });
        }
    }
}
