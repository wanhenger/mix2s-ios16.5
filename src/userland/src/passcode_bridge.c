/* Route the stock profiled change-secret API to the software screen-lock
 * verifier. All secret verification and state transitions remain in the kernel.
 * This bridge does not return authentication success without a committed change.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <notify.h>
#include <fcntl.h>
#include <dispatch/dispatch.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

extern int MKBKeyBagChangeSystemSecret(CFDataRef old, CFDataRef next, CFDataRef public_blob);
extern int MKBGetDeviceLockState(CFDictionaryRef options);
extern int MKBGetDeviceLockStateIndirect(CFDictionaryRef options);
/* Native 20F66 reads x0 as an optional CFDictionary; unlike the old project's
 * replacement function, the original export does take this argument. */
extern int MKBLockDeviceNow(CFDictionaryRef options);
extern int MKBDeviceUnlockedSinceBoot(void);
extern const void *_dyld_get_shared_cache_range(size_t *length);
static void (*stock_set_authentication_model)(id, SEL, id);
static void (*stock_ui_locked)(id, SEL, BOOL);
static int revoking_ui_lock;
static int (*stock_screen_type)(id, SEL);
static int (*stock_screen_details)(id, SEL, int *);
static uint32_t last_input_type;
static void report(const char *, int, int);

static uint32_t software_passcode_input_type(void)
{
    io_service_t service = IOServiceGetMatchingService(
        kIOMainPortDefault, IOServiceMatching("AppleKeyStore"));
    if (!service) return 0;
    io_connect_t connection = MACH_PORT_NULL;
    kern_return_t result = IOServiceOpen(service, mach_task_self(), 0, &connection);
    IOObjectRelease(service);
    if (result != KERN_SUCCESS) return 0;
    uint64_t value = 0;
    uint32_t count = 1;
    result = IOConnectCallScalarMethod(connection, 0xf1, NULL, 0, &value, &count);
    IOServiceClose(connection);
    return result == KERN_SUCCESS && count == 1 && value <= 4 ? (uint32_t)value : 0;
}

/* 20F66 resolves the native public-blob call through a direct cache branch.
 * Answer both presentation queries together. A fixed keyboard paired with
 * simple=-1 would trigger an exception in SpringBoardUIServices. */
static int screen_for_input(uint32_t type, int *simple)
{
    if (simple) *simple = type == 1 ? 0 : type == 2 ? 1 : -1;
    return type == 1 || type == 2 ? 0 : type == 3 ? 1 : 2;
}

static int software_screen_details(id self, SEL cmd, int *simple)
{
    uint32_t type = software_passcode_input_type();
    int screen = type ? screen_for_input(type, simple) : stock_screen_details(self, cmd, simple);
    return screen;
}

static int software_screen_type(id self, SEL cmd)
{
    uint32_t type = software_passcode_input_type();
    return type ? screen_for_input(type, NULL) : stock_screen_type(self, cmd);
}

static void refresh_input_style(void)
{
    uint32_t type = software_passcode_input_type();
    if (type && __atomic_exchange_n(&last_input_type, type, __ATOMIC_RELAXED) != type) {
        uint32_t result = notify_post("com.apple.ManagedConfiguration.unlockScreenTypeDidChange");
        report("style refresh numeric,status", type < 4, (int)result);
    }
}

/* The native keybag daemon normally relays these transitions. wifid waits
 * for lock_status before re-reading MKBUserUnlockedSinceBoot; bluetoothd
 * separately waits for first_unlock before it can load device preferences.
 * The UI transition only schedules the check. Both facts must be confirmed
 * by the live keybag, and a failed notification can retry on the next unlock. */
static void publish_keybag_transition(BOOL locked)
{
    static int sent_first_unlock;
    int state = MKBGetDeviceLockState(NULL);
    if (state != (locked ? 1 : 0) || MKBDeviceUnlockedSinceBoot() != 1) return;
    uint32_t status = notify_post("com.apple.mobile.keybagd.lock_status");
    if (!locked && !sent_first_unlock) {
        uint32_t first = notify_post("com.apple.mobile.keybagd.first_unlock");
        if (first == NOTIFY_STATUS_OK) sent_first_unlock = 1;
        report("verified unlock notices status,first", (int)status, (int)first);
    } else if (status != NOTIFY_STATUS_OK) {
        report("lock status notification error", state, (int)status);
    }
}

static void report(const char *message, int a, int b)
{
    int console = open("/dev/console", O_WRONLY | O_NOCTTY);
    if (console >= 0) {
        dprintf(console, "hakios-passcode: %s %d %d\n", message, a, b);
        close(console);
    }
}

/* Match the actual 20F66 methods before installing a private process hook. */
static int method_matches(Class cls, const char *selector, const char *type,
                          uintptr_t address, uintptr_t slide)
{
    Method method = cls ? class_getInstanceMethod(cls, sel_registerName(selector)) : NULL;
    return method && !strcmp(method_getTypeEncoding(method), type) &&
        (uintptr_t)method_getImplementation(method) == address + slide;
}


static void install_input_style(uintptr_t slide, int springboard)
{
    Class profile = objc_getClass("MCProfileConnection");
    const char *details = "unlockScreenTypeWithOutSimplePasscodeType:";
    if (!method_matches(profile, details, "i24@0:8^i16", 0x19ef9b620UL, slide) ||
        !method_matches(profile, "unlockScreenType", "i16@0:8", 0x19ef9b5e0UL, slide)) {
        report("profile presentation ABI unavailable", springboard, 0);
        return;
    }
    Method query = class_getInstanceMethod(profile, sel_registerName(details));
    Method screen = class_getInstanceMethod(profile, sel_registerName("unlockScreenType"));
    stock_screen_details = (void *)method_setImplementation(query, (IMP)software_screen_details);
    stock_screen_type = (void *)method_setImplementation(screen, (IMP)software_screen_type);
    report("native style query installed", springboard, 1);
}

/* AKS assertion operations in this port are placeholders. Native immediate
 * revocation can therefore remain in Revoking (2). Complete Revoked (0) at the
 * real unlocked->locked UI transition, using the stock setter and its cache,
 * secure-mode and observer updates. Correct-password success remains native. */
static void software_ui_locked(id manager, SEL selector, BOOL locked)
{
    BOOL was_locked = ((BOOL (*)(id, SEL))objc_msgSend)(manager, sel_registerName("isUILocked"));
    /* Startup already begins revoked. Do not invoke an external revocation
     * while SpringBoard is constructing its first lock screen. */
    if (locked && !was_locked && MKBDeviceUnlockedSinceBoot() == 1 &&
        !__atomic_exchange_n(&revoking_ui_lock, 1, __ATOMIC_ACQUIRE)) {
        int state = MKBGetDeviceLockState(NULL);
        if (state != 3) {
            int result = MKBLockDeviceNow(NULL);
            id controller = ((id (*)(id, SEL))objc_msgSend)(manager, sel_registerName("_userAuthController"));
            if (controller) {
                BOOL before = ((BOOL (*)(id, SEL))objc_msgSend)(controller, sel_registerName("isAuthenticated"));
                ((void (*)(id, SEL, id))objc_msgSend)(controller,
                    sel_registerName("revokeAuthenticationImmediatelyForPublicReason:"), (id)CFSTR("HakiOS screen locked"));
                ((void (*)(id, SEL, long))objc_msgSend)(controller, sel_registerName("_setAuthState:"), 0);
                BOOL after = ((BOOL (*)(id, SEL))objc_msgSend)(controller, sel_registerName("isAuthenticated"));
                report("UI lock authentication before, after revoke", before, after);
                report("UI lock backend result, native-state", result, MKBGetDeviceLockState(NULL));
            } else report("UI lock authentication controller missing", result, state);
        }
        stock_ui_locked(manager, selector, locked);
        __atomic_store_n(&revoking_ui_lock, 0, __ATOMIC_RELEASE);
        dispatch_async(dispatch_get_main_queue(), ^{ publish_keybag_transition(YES); });
        return;
    }
    stock_ui_locked(manager, selector, locked);
    if (!locked && was_locked) {
        dispatch_async(dispatch_get_main_queue(), ^{
            publish_keybag_transition(NO);
            refresh_input_style();
        });
    }
}

/* The port has no SEP hardware and originally selects the journaled-defaults
 * fallback. Use the stock keybag-backed policy model for our real software
 * verifier, without advertising SEP hardware or forcing authentication success.
 */
static void software_set_authentication_model(id self, SEL selector, id model)
{
    id replacement = NULL;
    Ivar keybag_ivar = class_getInstanceVariable(object_getClass(self), "_keybag");
    id keybag = keybag_ivar ? object_getIvar(self, keybag_ivar) : NULL;
    if (keybag && model && !strcmp(object_getClassName(model), "SBFUserAuthenticationModelJournaledDefaults")) {
        Class cls = objc_getClass("SBFUserAuthenticationModelSEP");
        SEL init = sel_registerName("initWithKeyBag:");
        Method method = cls ? class_getInstanceMethod(cls, init) : NULL;
        size_t size = 0;
        uintptr_t cache = (uintptr_t)_dyld_get_shared_cache_range(&size);
        if (method && cache && size && !strcmp(method_getTypeEncoding(method), "@24@0:8@16") &&
            (uintptr_t)method_getImplementation(method) == 0x18e63834cUL + cache - 0x180000000UL) {
            id allocated = ((id (*)(id, SEL))objc_msgSend)((id)cls, sel_registerName("alloc"));
            replacement = ((id (*)(id, SEL, id))objc_msgSend)(allocated, init, keybag);
        }
    }
    stock_set_authentication_model(self, selector, replacement ? replacement : model);
    Ivar model_ivar = class_getInstanceVariable(object_getClass(self), "_model");
    id installed = model_ivar ? object_getIvar(self, model_ivar) : NULL;
    report("keybag-backed authentication model selected", replacement != NULL,
           installed && !strcmp(object_getClassName(installed), "SBFUserAuthenticationModelSEP"));
    if (replacement) ((void (*)(id, SEL))objc_msgSend)(replacement, sel_registerName("release"));
}

/* A software change does not run Apple's root keybagd. Refresh the existing
 * SpringBoard keybag on its own queue after a committed change, then let its
 * authentication controller recompute policy from real kernel state. */
static void refresh_springboard_keybag(void)
{
    Class ui = objc_getClass("UIApplication");
    SEL shared = sel_registerName("sharedApplication");
    SEL authentication = sel_registerName("authenticationController");
    id application = ui ? ((id (*)(id, SEL))objc_msgSend)((id)ui, shared) : NULL;
    if (!application || !class_getInstanceMethod(object_getClass(application), authentication)) return;
    id controller = ((id (*)(id, SEL))objc_msgSend)(application, authentication);
    Ivar keybag_ivar = controller ? class_getInstanceVariable(object_getClass(controller), "_keybag") : NULL;
    id keybag = keybag_ivar ? object_getIvar(controller, keybag_ivar) : NULL;
    Ivar queue_ivar = keybag ? class_getInstanceVariable(object_getClass(keybag), "_queue") : NULL;
    SEL refresh = sel_registerName("_queue_handleKeybagStatusChanged");
    Method method = keybag ? class_getInstanceMethod(object_getClass(keybag), refresh) : NULL;
    size_t size = 0;
    uintptr_t cache = (uintptr_t)_dyld_get_shared_cache_range(&size);
    if (!method || !queue_ivar || !strstr(ivar_getTypeEncoding(queue_ivar), "OS_dispatch_queue") ||
        strcmp(method_getTypeEncoding(method), "v16@0:8") || !cache || !size ||
        (uintptr_t)method_getImplementation(method) != 0x18e60b67cUL + cache - 0x180000000UL) {
        report("keybag refresh ABI unavailable", 0, 0);
        return;
    }
    dispatch_queue_t queue = (dispatch_queue_t)object_getIvar(keybag, queue_ivar);
    if (!queue) return;
    ((id (*)(id, SEL))objc_msgSend)(keybag, sel_registerName("retain"));
    dispatch_async(queue, ^{
        ((void (*)(id, SEL))objc_msgSend)(keybag, refresh);
        ((void (*)(id, SEL))objc_msgSend)(keybag, sel_registerName("release"));
        dispatch_async(dispatch_get_main_queue(), ^{
            SEL changed = sel_registerName("_noteDeviceLockStateMayHaveChangedForExternalReasons");
            Ivar model_ivar = class_getInstanceVariable(object_getClass(controller), "_model");
            id model = model_ivar ? object_getIvar(controller, model_ivar) : NULL;
            if (model && class_getInstanceMethod(object_getClass(model), sel_registerName("refreshBlockedState")) &&
                class_getInstanceMethod(object_getClass(controller), changed))
                ((void (*)(id, SEL))objc_msgSend)(controller, changed);
            SEL has = sel_registerName("hasPasscodeSet");
            int value = class_getInstanceMethod(object_getClass(controller), has) ?
                ((BOOL (*)(id, SEL))objc_msgSend)(controller, has) : -1;
            report("refreshed keybag: native-state, has-passcode", MKBGetDeviceLockState(NULL), value);
        });
    });
}

__attribute__((constructor)) static void software_passcode_init(void)
{
    int springboard = !strcmp(getprogname(), "SpringBoard");
    if (!springboard && strcmp(getprogname(), "Preferences")) return;
    size_t size = 0;
    uintptr_t cache = (uintptr_t)_dyld_get_shared_cache_range(&size);
    if (cache && size) install_input_style(cache - 0x180000000UL, springboard);
    if (!springboard) return;
    Class cls = objc_getClass("SBFUserAuthenticationController");
    /* The normal initializer receives nil model and constructs its fallback
     * internally. Intercept its real setter, after _keybag has been assigned. */
    SEL set_model = sel_registerName("_setModel:");
    Method method = cls ? class_getInstanceMethod(cls, set_model) : NULL;
    if (method && cache && size && !strcmp(method_getTypeEncoding(method), "v24@0:8@16") &&
        (uintptr_t)method_getImplementation(method) == 0x18e617ed4UL + cache - 0x180000000UL)
        stock_set_authentication_model = (void *)method_setImplementation(method, (IMP)software_set_authentication_model);
    else report("authentication model ABI unavailable", 0, 0);
    Class manager = objc_getClass("SBLockScreenManager");
    uintptr_t slide = cache - 0x180000000UL;
    static const uint8_t lock_now_bytes[16] = {
        0xfd,0x7b,0xbf,0xa9,0xfd,0x03,0x00,0x91,0x25,0xe5,0xff,0x97,0x21,0x00,0x80,0x52
    };
    if (cache && size &&
        method_matches(manager, "_reallySetUILocked:", "v20@0:8B16", 0x1c4a6bb50UL, slide) &&
        method_matches(manager, "isUILocked", "B16@0:8", 0x1c4a09bf8UL, slide) &&
        method_matches(manager, "_userAuthController", "@16@0:8", 0x1c50abfa8UL, slide) &&
        method_matches(cls, "revokeAuthenticationImmediatelyForPublicReason:", "v24@0:8@16", 0x18e6176f8UL, slide) &&
        method_matches(cls, "_setAuthState:", "v24@0:8q16", 0x18e618204UL, slide) &&
        method_matches(cls, "isAuthenticated", "B16@0:8", 0x18e5f0ec8UL, slide) &&
        (uintptr_t)MKBLockDeviceNow == 0x1ae385bf4UL + slide &&
        !memcmp((const void *)MKBLockDeviceNow, lock_now_bytes, sizeof(lock_now_bytes))) {
        Method ui_lock = class_getInstanceMethod(manager, sel_registerName("_reallySetUILocked:"));
        stock_ui_locked = (void *)method_setImplementation(ui_lock, (IMP)software_ui_locked);
        report("UI lock revocation hook installed", 1, 0);
    } else report("UI lock revocation ABI unavailable", 0, 0);
    static int token;
    uint32_t result = notify_register_dispatch("com.hakios.passcode.changed", &token,
        dispatch_get_main_queue(), ^(int unused) {
            (void)unused;
            refresh_springboard_keybag();
            refresh_input_style();
        });
    report("SpringBoard change observer ready", (int)result, 0);
}

/* The indirect API otherwise asks absent keybagd over XPC. Use the framework's
 * direct state query, backed by the same kernel verifier used during unlock. */
static int software_indirect_state(CFDictionaryRef options)
{
    return MKBGetDeviceLockState(options);
}

static int software_change_secret(CFDataRef old, CFDataRef next, CFDataRef public_blob)
{
    (void)public_blob;
    CFDataRef inputs[2] = { old, next };
    uint8_t request[4 + 2 * (4 + 256)] = { 0 };
    uint32_t count = 2;
    memcpy(request, &count, 4);
    size_t at = 4;
    for (unsigned i = 0; i < 2; i++) {
        if (inputs[i] && CFGetTypeID(inputs[i]) != CFDataGetTypeID()) return -17;
        CFIndex length = inputs[i] ? CFDataGetLength(inputs[i]) : 0;
        if (length < 0 || length > 256) return -17;
        uint32_t n = (uint32_t)length;
        memcpy(request + at, &n, 4); at += 4;
        if (n) memcpy(request + at, CFDataGetBytePtr(inputs[i]), n);
        at += (n + 3u) & ~3u;
    }
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleKeyStore"));
    io_connect_t connection = MACH_PORT_NULL;
    kern_return_t result = service ? IOServiceOpen(service, mach_task_self(), 0, &connection) : kIOReturnNoDevice;
    if (service) IOObjectRelease(service);
    if (result == KERN_SUCCESS) {
        result = IOConnectCallStructMethod(connection, 0xf0, request, at, NULL, NULL);
        IOServiceClose(connection);
    }
    volatile uint8_t *wipe = request;
    for (size_t i = 0; i < sizeof(request); i++) wipe[i] = 0;
    int console = open("/dev/console", O_WRONLY | O_NOCTTY);
    if (console >= 0) {
        dprintf(console, "hakios-passcode: committed change result=0x%x\n", result);
        close(console);
    }
    if (result != KERN_SUCCESS) return -1;
    uint32_t native_notice = notify_post("com.apple.mobile.keybagd.lock_status");
    uint32_t software_notice = notify_post("com.hakios.passcode.changed");
    uint32_t style_notice = notify_post("com.apple.ManagedConfiguration.unlockScreenTypeDidChange");
    report("committed native-state, notification-result", MKBGetDeviceLockState(NULL), (int)(native_notice | software_notice));
    report("native passcode style notification", (int)style_notice, 0);
    return 0;
}

__attribute__((used)) static const struct { const void *replacement, *original; }
passcode_interpose[] __attribute__((section("__DATA,__interpose"))) = {
    { (const void *)software_change_secret, (const void *)MKBKeyBagChangeSystemSecret },
    { (const void *)software_indirect_state, (const void *)MKBGetDeviceLockStateIndirect }
};
