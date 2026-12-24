/* Restore only Camera.app after the port starts advertising its real hardware. */
#import <Foundation/Foundation.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <dlfcn.h>
#include <dispatch/dispatch.h>
#include <fcntl.h>
#include "camera_ui_board.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static void note(const char *format, ...)
{
    char text[512];
    va_list args;
    va_start(args, format);
    int length = vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    if (length <= 0) return;
    int fd = open("/dev/console", O_WRONLY | O_CLOEXEC | O_NOCTTY);
    if (fd >= 0) {
        write(fd, text, (size_t)length < sizeof(text) ? (size_t)length : sizeof(text) - 1);
        close(fd);
    }
}

static id object(id target, NSString *selector)
{
    SEL method = NSSelectorFromString(selector);
    return [target respondsToSelector:method] ? ((id (*)(id, SEL))objc_msgSend)(target, method) : nil;
}

static id objectWith(id target, NSString *selector, id value)
{
    SEL method = NSSelectorFromString(selector);
    return [target respondsToSelector:method] ? ((id (*)(id, SEL, id))objc_msgSend)(target, method, value) : nil;
}

static BOOL boolean(id target, NSString *selector)
{
    SEL method = NSSelectorFromString(selector);
    return [target respondsToSelector:method] && ((BOOL (*)(id, SEL))objc_msgSend)(target, method);
}

static BOOL booleanWith(id target, NSString *selector, id value)
{
    SEL method = NSSelectorFromString(selector);
    return [target respondsToSelector:method] && ((BOOL (*)(id, SEL, id))objc_msgSend)(target, method, value);
}

static void restore(void)
{
    static NSString * const done = @"/private/var/mobile/Library/Preferences/com.hakios.camera-home-icon-v1";
    if (access(done.fileSystemRepresentation, F_OK) == 0) return;
    void *mg = dlopen("/usr/lib/libMobileGestalt.dylib", RTLD_LAZY);
    Boolean (*capability)(CFStringRef) = mg ? dlsym(mg, "MGGetBoolAnswer") : NULL;
    if (!capability || !capability(CFSTR("still-camera"))) return;
    id proxy = objectWith(NSClassFromString(@"LSApplicationProxy"), @"applicationProxyForIdentifier:", @"com.apple.camera");
    if (!proxy || !boolean(proxy, @"isInstalled") || boolean(proxy, @"isRestricted") || boolean(proxy, @"isRemovedSystemApp")) return;
    id controller = object(NSClassFromString(@"SBIconController"), @"sharedInstanceIfExists");
    id manager = object(controller, @"iconManager");
    id model = object(manager, @"iconModel");
    id applicationController = object(NSClassFromString(@"SBApplicationController"), @"sharedInstanceIfExists");
    id application = objectWith(applicationController, @"applicationWithBundleIdentifier:", @"com.apple.camera");
    id icon = objectWith(model, @"applicationIconForBundleIdentifier:", @"com.apple.camera");
    id visible = object(model, @"visibleIconTags"), hidden = object(model, @"hiddenIconTags");
    note("camera-ui: SpringBoard app=%d icon=%d visible-tag=%d hidden-tag=%d hidden-app=%d represented=%d ignored=%d\n",
         application != nil, icon != nil, [visible containsObject:@"still-camera"], [hidden containsObject:@"still-camera"],
         boolean(application, @"hasHiddenTag"), booleanWith(manager, @"isIconVisiblyRepresented:", icon),
         booleanWith(manager, @"isIconIgnored:", icon));
    if (!model || !application || boolean(application, @"hasHiddenTag")) return;
    if (!icon) {
        id workspace = object(NSClassFromString(@"LSApplicationWorkspace"), @"defaultWorkspace");
        BOOL registered = booleanWith(workspace, @"registerApplication:", [NSURL fileURLWithPath:@"/Applications/Camera.app"]);
        note("camera-ui: targeted Camera.app registration=%d\n", registered);
        return;
    }
    if ([visible isKindOfClass:[NSSet class]] && [hidden isKindOfClass:[NSSet class]] &&
        (![visible containsObject:@"still-camera"] || [hidden containsObject:@"still-camera"])) {
        NSMutableSet *newVisible = [NSMutableSet setWithArray:[visible allObjects] ?: @[]];
        NSMutableSet *newHidden = [NSMutableSet setWithArray:[hidden allObjects] ?: @[]];
        [newVisible addObject:@"still-camera"];
        [newHidden removeObject:@"still-camera"];
        NSMutableSet *show = [NSMutableSet set], *hide = [NSMutableSet set];
        SEL adjust = NSSelectorFromString(@"adjustIconsToShow:iconsToHide:afterChangeToVisibleIconTags:hiddenIconTags:");
        if ([model respondsToSelector:adjust]) {
            ((void (*)(id, SEL, id, id, id, id))objc_msgSend)(model, adjust, show, hide, newVisible, newHidden);
            SEL update = NSSelectorFromString(@"updateVisibleIconsToShowLeafIcons:hideLeafIcons:forceRelayout:");
            if ([manager respondsToSelector:update]) {
                ((void (*)(id, SEL, id, id, BOOL))objc_msgSend)(manager, update, show, hide, YES);
            }
        }
    }
    if (!booleanWith(model, @"isIconVisible:", icon)) {
        note("camera-ui: Camera.app still excluded by native visibility policy\n");
        return;
    }
    if (!booleanWith(manager, @"isIconVisiblyRepresented:", icon) || booleanWith(manager, @"isIconIgnored:", icon)) {
        SEL add = NSSelectorFromString(@"addIconToHomeScreen:");
        if ([controller respondsToSelector:add]) {
            ((void (*)(id, SEL, id))objc_msgSend)(controller, add, icon);
            note("camera-ui: added Camera.app using native home screen placement\n");
        }
    }
    if (booleanWith(manager, @"isIconVisiblyRepresented:", icon) && !booleanWith(manager, @"isIconIgnored:", icon)) {
        NSError *error = nil;
        BOOL saved = [@"Camera.app restored with native icon placement\n" writeToFile:done atomically:YES
                                                                      encoding:NSUTF8StringEncoding error:&error];
        note("camera-ui: Camera.app represented=1 completion-marker=%d\n", saved);
    }
}

__attribute__((constructor)) static void install(void)
{
    if (strcmp(getprogname(), "SpringBoard") || !rear_camera_declared()) return;
    for (unsigned delay = 10; delay <= 70; delay += 20) {
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)delay * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
            @autoreleasepool { restore(); }
        });
    }
#if defined(POLARIS_CAMERA_TEST) || defined(POLARIS_CAMERA_APP_TEST)
#ifdef POLARIS_CAMERA_APP_TEST
    for(unsigned activateDelay=45;activateDelay<=105;activateDelay+=30) {
#else
    /* Open before the unattended device can idle-lock. A locked or
     * inactive Camera never counts as a successful test activation. */
    unsigned activateDelay=18;{
#endif
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,(int64_t)activateDelay*NSEC_PER_SEC),dispatch_get_main_queue(),^{
        id apps=object(NSClassFromString(@"SBApplicationController"),@"sharedInstanceIfExists");
#ifdef POLARIS_CAMERA_APP_TEST
        id application=objectWith(apps,@"applicationWithBundleIdentifier:",@"org.hakios.test.camera-api");
#else
        id application=objectWith(apps,@"applicationWithBundleIdentifier:",@"com.apple.camera");
#endif
        id ui=object(NSClassFromString(@"SBUIController"),@"sharedInstanceIfExists");
        SEL activate=NSSelectorFromString(@"_activateApplicationFromAccessibility:");
        Method method=ui?class_getInstanceMethod(object_getClass(ui),activate):NULL;
        if(application && method && !strcmp(method_getTypeEncoding(method),"v24@0:8@16")) {
            ((void(*)(id,SEL,id))objc_msgSend)(ui,activate,application);
            note("camera-probe: SpringBoard requested camera test activation\n");
        } else note("camera-probe: SpringBoard activation ABI unavailable\n");
    });
    }
#endif
}
