/* Polaris battery display for SpringBoard on iOS 16.5 (20F66).
 * Extracted from the chg05 SpringBoard bridge. Compile without ARC and
 * load once, in place of the battery section of that bridge.
 */
#include <IOKit/IOKitLib.h>
#include <IOKit/IOMessage.h>
#include <dispatch/dispatch.h>
#include <pthread.h>
#include <notify.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>

#define say(...) fprintf(stderr, __VA_ARGS__)

extern const void *_dyld_get_shared_cache_range(size_t *length);

#define CACHE_BASE 0x180000000UL                /* where the cache was built to be, before the slide */

static uintptr_t slide;

/*
 * Replace -[CLASS SELECTOR] (or +[CLASS SELECTOR]: `kind` is that first character), whose code must now
 * be at the unslid address `expected` (Darwin userland 16.5, 20F66: what a replacement does depends on what the
 * original did). Returns the original.
 * (dyld interposing of the C functions underneath does not reach calls made from inside the
 * shared cache: there one library branches straight into the other.)
 */
static IMP
replace_method_of_kind(char kind, const char *class_name, const char *selector, uintptr_t expected, IMP replacement)
{
	Class cls = objc_getClass(class_name);
	Method method = cls == NULL ? NULL : kind == '+' ? class_getClassMethod(cls, sel_registerName(selector)) :
	    class_getInstanceMethod(cls, sel_registerName(selector));
	IMP original = method ? method_getImplementation(method) : NULL;

	if (original == NULL || (uintptr_t)original != expected + slide) {
		say("hakios: %c[%s %s]: found %#lx, expected %#lx; left alone\n", kind, class_name, selector,
		    original ? (uintptr_t)original - slide : 0, expected);
		return NULL;
	}
	method_setImplementation(method, replacement);
	return original;
}

static IMP
replace_method(const char *class_name, const char *selector, uintptr_t expected, IMP replacement)
{
	return replace_method_of_kind('-', class_name, selector, expected, replacement);
}

/* ---- SpringBoard's local battery display on Polaris ---------------------------------------------- */
#import <UIKit/UIKit.h>
#include <math.h>
#include <stdatomic.h>
#include "battery-display.h"

/* HakiosBattery can already be registered while UIDevice and the status bar
 * still cache an old value. Publish one consistent snapshot for all readers.
 * Only the main queue writes it or touches the weak set of attached views. */
static _Atomic(BatteryDisplay) battery_display;
static NSHashTable<UIView *> *battery_views;
static float  (*original_battery_level)(id self, SEL sel);
static long   (*original_battery_state)(id self, SEL sel);
static BOOL   (*original_battery_view_should_show_bolt)(id self, SEL sel);
static void   (*original_battery_view_set_charge_percent)(id self, SEL sel, double p);
static void   (*original_battery_view_set_charging_state)(id self, SEL sel, long state);
static void   (*original_battery_view_moved)(id self, SEL sel);
static double (*original_ring_charging_level)(id self, SEL sel);

static int
sysctl_int(const char *name)
{
	int value = -1;
	size_t size = sizeof(value);

	return sysctlbyname(name, &value, &size, NULL, 0) == 0 && size == sizeof(value) ? value : -1;
}

static float
battery_level(id self, SEL sel)
{
	BatteryDisplay value = atomic_load(&battery_display);
	if (value.valid && [(UIDevice *)self isBatteryMonitoringEnabled]) return value.soc / 100.0f;
	return original_battery_level(self, sel);
}

static long
battery_state(id self, SEL sel)
{
	BatteryDisplay value = atomic_load(&battery_display);
	if (value.valid && [(UIDevice *)self isBatteryMonitoringEnabled]) return battery_display_state(value);
	return original_battery_state(self, sel);
}

/* SpringBoard hosts the phone's regular bar in the app switcher and,
 * during dismissal, in Control Center. Match its class and direct parent
 * in those hosts so that accessory and widget views keep their own data. */
static bool
battery_phone_view(UIView *view)
{
	if (!pthread_main_np()) return false;
	UIWindow *window = view.window;
	if (!window || window.screen != UIScreen.mainScreen) return false;
	const char *host = object_getClassName(window);
	bool control = !strcmp(host, "SBControlCenterWindow");
	if (!strcmp(object_getClassName(view), "_UIBatteryView"))
		return (control || !strcmp(host, "UIStatusBarWindow") || !strcmp(host, "SBMainSwitcherWindow")) &&
		    view.superview && !strcmp(object_getClassName(view.superview), "_UIStatusBarForegroundView");
	if (!control ||
	    strcmp(object_getClassName(view), "_UIStaticBatteryView")) return false;
	UIView *ancestor = view.superview;
	for (int i = 0; i < 12 && ancestor; i++, ancestor = ancestor.superview)
		if (!strcmp(object_getClassName(ancestor), "CCUIStatusBar")) return true;
	return false;
}

static BOOL
battery_view_should_show_bolt(id self, SEL sel)
{
	BatteryDisplay value = atomic_load(&battery_display);
	if (value.valid && battery_phone_view(self)) return value.plugged ? YES : NO;
	return original_battery_view_should_show_bolt(self, sel);
}

/* Update the actual stored fraction. Leave UIKit's getter and percentage
 * preference alone, including the separate Control Center presentation. */
static void
battery_view_set_charge_percent(id self, SEL sel, double percent)
{
	BatteryDisplay value = atomic_load(&battery_display);
	if (value.valid && battery_phone_view(self)) percent = value.soc / 100.0;
	original_battery_view_set_charge_percent(self, sel, percent);
}

static void
battery_view_set_charging_state(id self, SEL sel, long state)
{
	BatteryDisplay value = atomic_load(&battery_display);
	if (value.valid && battery_phone_view(self)) state = value.plugged;
	original_battery_view_set_charging_state(self, sel, state);
}

static double
ring_charging_level(id self, SEL sel)
{
	BatteryDisplay value = atomic_load(&battery_display);
	return value.valid ? value.soc / 100.0 : original_ring_charging_level(self, sel);
}

/* Compare the real backing values, even on a quiet tick. A late stale write
 * or a newly attached status bar must recover without a new SOC transition. */
static void
battery_sync_view(UIView *view, BatteryDisplay value)
{
	if (!value.valid || !battery_phone_view(view)) return;
	bool changed = false;
	SEL percent = sel_registerName("chargePercent");
	double actual = ((double (*)(id, SEL))objc_msgSend)(view, percent);
	if (!isfinite(actual) || fabs(actual - value.soc / 100.0) > 0.0001) {
		((void (*)(id, SEL, double))objc_msgSend)(view, sel_registerName("setChargePercent:"), value.soc / 100.0);
		changed = true;
	}
	if (original_battery_view_set_charging_state &&
	    ((long (*)(id, SEL))objc_msgSend)(view, sel_registerName("chargingState")) != value.plugged) {
		((void (*)(id, SEL, long))objc_msgSend)(view, sel_registerName("setChargingState:"), (long)value.plugged);
		changed = true;
	}
	if (changed) {
		[view setNeedsLayout];
		[view setNeedsDisplay];
	}
}

static void
battery_view_moved(UIView *view, SEL sel)
{
	original_battery_view_moved(view, sel);
	if (!battery_phone_view(view)) {
		[battery_views removeObject:view];
		return;
	}
	if (!battery_views) battery_views = [[NSHashTable weakObjectsHashTable] retain];
	[battery_views addObject:view];
	battery_sync_view(view, atomic_load(&battery_display));
}

/* For inherited methods add an override to the battery class itself. Never
 * replace UIView's implementation. Only accept the checked 64-bit ABI. */
static void
battery_install_view_updates(void)
{
	Class cls = objc_getClass("_UIBatteryView");
	if (!cls || !original_battery_view_set_charge_percent) return;
	Method percent = class_getInstanceMethod(cls, sel_registerName("chargePercent"));
	Method moved = class_getInstanceMethod(cls, @selector(didMoveToWindow));
	if (!percent || (uintptr_t)method_getImplementation(percent) != 0x189a935d8UL + slide ||
	    !moved || strcmp(method_getTypeEncoding(moved), "v16@0:8")) return;
	original_battery_view_moved = (void (*)(id, SEL))method_getImplementation(moved);
	class_replaceMethod(cls, @selector(didMoveToWindow), (IMP)battery_view_moved, method_getTypeEncoding(moved));
	Method getter = class_getInstanceMethod(cls, sel_registerName("chargingState"));
	Method setter = class_getInstanceMethod(cls, sel_registerName("setChargingState:"));
	if (!getter || !setter) return;
	const char *get = method_getTypeEncoding(getter), *set = method_getTypeEncoding(setter);
	if ((strcmp(get, "q16@0:8") || strcmp(set, "v24@0:8q16")) &&
	    (strcmp(get, "Q16@0:8") || strcmp(set, "v24@0:8Q16"))) return;
	original_battery_view_set_charging_state = (void (*)(id, SEL, long))method_getImplementation(setter);
	class_replaceMethod(cls, method_getName(setter), (IMP)battery_view_set_charging_state, set);
}

static uint64_t
battery_generation(void)
{
	uint64_t generation;
	size_t size = sizeof(generation);
	return sysctlbyname("kern.hakios.battery_updates", &generation, &size, NULL, 0) == 0 &&
	    size == sizeof(generation) ? generation : 0;
}

static void
battery_refresh(void)
{
	BatteryDisplay old = atomic_load(&battery_display);
	uint64_t generation = battery_generation();
	BatteryDisplay value = battery_display_read(sysctl_int, old);
	if (generation != battery_generation()) return; /* publication crossed our reads */
	unsigned changes = battery_display_changes(old, value);
	atomic_store(&battery_display, value);
	if (changes) {
		UIDevice *device = UIDevice.currentDevice;
		if (device.batteryMonitoringEnabled) {
			NSNotificationCenter *center = NSNotificationCenter.defaultCenter;
			if (changes & BatteryLevelChanged)
				[center postNotificationName:UIDeviceBatteryLevelDidChangeNotification object:device];
			if (changes & BatteryStateChanged)
				[center postNotificationName:UIDeviceBatteryStateDidChangeNotification object:device];
		}
	}
	for (UIView *view in battery_views.allObjects) battery_sync_view(view, value);
}

static void
battery_service_changed(__unused void *context, __unused io_service_t service,
    uint32_t message, __unused void *argument)
{
	/* XNU IOPM.h's kIOPMMessageBatteryStatusHasChanged is not exported by
	 * the iOS SDK. IOPMPowerSource::updateStatus sends it after publication. */
	if (message == iokit_family_msg(sub_iokit_pmu, 0x100)) battery_refresh();
}

static bool
battery_watch_service(dispatch_queue_t main)
{
	/* HakiosBattery is registered once for the life of this boot. The
	 * notification port and interest must live as long as SpringBoard. */
	static IONotificationPortRef port;
	static io_object_t interest;
	io_service_t service = IOServiceGetMatchingService(0, IOServiceMatching("HakiosBattery"));
	if (!service) return false;
	port = IONotificationPortCreate(0);
	bool watching = port && IOServiceAddInterestNotification(port, service, kIOGeneralInterest,
	    battery_service_changed, NULL, &interest) == KERN_SUCCESS;
	IOObjectRelease(service);
	if (watching) IONotificationPortSetDispatchQueue(port, main);
	else if (port) {
		IONotificationPortDestroy(port);
		port = NULL;
	}
	return watching;
}

static void
battery_start_updates(void)
{
	if (sysctl_int("kern.hakios.battery_misses") < 0 || sysctl_int("kern.hakios.battery_from_dsp") != 0) return;
	dispatch_queue_t main = dispatch_get_main_queue();
	bool watching = battery_watch_service(main);
	say("hakios: battery UI: updates via %s\n", watching ? "HakiosBattery interest" : "powerd fallback");
	[NSNotificationCenter.defaultCenter addObserverForName:UIApplicationDidBecomeActiveNotification
	    object:nil queue:NSOperationQueue.mainQueue usingBlock:^(__unused NSNotification *note) { battery_refresh(); }];
	battery_refresh();
	if (watching) return;

	/* The percent/source notifications alone omit changes in net charge
	 * direction at fixed SOC and cable state. Only use powerd and a timer
	 * when we cannot subscribe to the local battery itself. */
	static int power_token;
	notify_register_dispatch("com.apple.system.powersources", &power_token, main, ^(__unused int token) {
		battery_refresh();
	});
	static dispatch_source_t timer;
	timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, main);
	dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC),
	    10 * NSEC_PER_SEC, 2 * NSEC_PER_SEC);
	dispatch_source_set_event_handler(timer, ^{ battery_refresh(); });
	dispatch_resume(timer);
}

__attribute__((constructor))
static void
polaris_battery_init(void)
{
	const char *name = getprogname();
	if (!name || strcmp(name, "SpringBoard") != 0) return;
	size_t length = 0;
	slide = (uintptr_t)_dyld_get_shared_cache_range(&length) - CACHE_BASE;
	/* Seed the initial snapshot before any battery view is created. */
	atomic_store(&battery_display, battery_display_read(sysctl_int, (BatteryDisplay){0}));
	original_battery_level = (float (*)(id, SEL))replace_method("UIDevice", "batteryLevel", 0x1897021b0UL, (IMP)battery_level);
	original_battery_state = (long (*)(id, SEL))replace_method("UIDevice", "batteryState", 0x189209794UL, (IMP)battery_state);
	original_battery_view_should_show_bolt = (BOOL (*)(id, SEL))replace_method("_UIBatteryView", "_shouldShowBolt",
	    0x189203e28UL, (IMP)battery_view_should_show_bolt);
	original_battery_view_set_charge_percent = (void (*)(id, SEL, double))replace_method("_UIBatteryView", "setChargePercent:",
	    0x18928d310UL, (IMP)battery_view_set_charge_percent);
	if (sysctl_int("kern.hakios.battery_misses") >= 0 && sysctl_int("kern.hakios.battery_from_dsp") == 0)
		battery_install_view_updates();
	original_ring_charging_level = (double (*)(id, SEL))replace_method("CSBatteryChargingRingView", "batteryChargingLevel",
	    0x1c48c2cf4UL, (IMP)ring_charging_level);
	say("hakios: battery UI: bolt %s, attached views %s, chargingState %s, setChargePercent %s, lockscreen ring %s\n",
	    original_battery_view_should_show_bolt ? "ok" : "NO",
	    original_battery_view_moved ? "ok" : "NO",
	    original_battery_view_set_charging_state ? "ok" : "NO",
	    original_battery_view_set_charge_percent ? "ok" : "NO",
	    original_ring_charging_level ? "ok" : "NO");
	/*
	 * UIDevice won't call batteryLevel/batteryState unless monitoring is enabled. Flip it on once
	 * SpringBoard's run loop is running (dispatch_async fires on the main queue, which means
	 * we are past UIApplication startup).
	 */
	dispatch_async(dispatch_get_main_queue(), ^{
		Class uidev = objc_getClass("UIDevice");
		SEL current = sel_registerName("currentDevice");
		SEL monitoring = sel_registerName("setBatteryMonitoringEnabled:");
		id device = uidev ? ((id (*)(Class, SEL))objc_msgSend)(uidev, current) : nil;

		if (device && class_getInstanceMethod(object_getClass(device), monitoring)) {
			((void (*)(id, SEL, BOOL))objc_msgSend)(device, monitoring, YES);
		}
		battery_start_updates();
	});
}
