/* Airplane-mode bridge for HakiOS MIX2S (injected into SpringBoard and Preferences).
 *
 * Their user-level airplane switch goes through -[RadiosPreferences setAirplaneMode:], whose
 * own persistence path is broken on this image (it updates its cache and posts notifications
 * but never writes com.apple.radios.plist).  The root airplane-daemon owns the real switch:
 * this hook only records the requested state in a request file and waits briefly for the
 * daemon to commit com.apple.radios.plist, which is what SpringBoard and wifid listen to.
 */
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static const char *g_proc = "?";
static const char *const g_request = "/private/var/mobile/Library/Preferences/com.hakios.airplane.request";

static void
airplane_log(const char *fmt, ...)
{
	char body[512];
	char line[640];
	va_list ap;
	int n;

	va_start(ap, fmt);
	vsnprintf(body, sizeof(body), fmt, ap);
	va_end(ap);
	n = snprintf(line, sizeof(line), "airplane[%s]: %s\n", g_proc, body);
	if (n <= 0) return;
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (fd >= 0) {
		if (write(fd, line, (size_t)n) < 0) {}
		close(fd);
	}
}

static BOOL
fresh_airplane_mode(void)
{
	Class cls = objc_getClass("RadiosPreferences");
	if (cls == Nil) return NO;
	id obj = ((id (*)(id, SEL))objc_msgSend)((id)cls, sel_registerName("alloc"));
	if (obj == nil) return NO;
	obj = ((id (*)(id, SEL))objc_msgSend)(obj, sel_registerName("init"));
	if (obj == nil) return NO;
	BOOL value = ((BOOL (*)(id, SEL))objc_msgSend)(obj, sel_registerName("airplaneMode"));
	((void (*)(id, SEL))objc_msgSend)(obj, sel_registerName("release"));
	return value;
}

static void
submit_airplane_request(BOOL enabled)
{
	char temp[256];
	char payload[64];
	int fd;
	int length;

	snprintf(temp, sizeof(temp), "%s.tmp.%d", g_request, (int)getpid());
	fd = open(temp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0) {
		airplane_log("cannot create request %s: errno %d", temp, errno);
		return;
	}
	length = snprintf(payload, sizeof(payload), "%d %lld\n", enabled ? 1 : 0, (long long)time(NULL) * 1000LL + (long long)(getpid() % 1000));
	if (write(fd, payload, (size_t)length) != length) {
		airplane_log("request write failed: errno %d", errno);
		close(fd);
		unlink(temp);
		return;
	}
	close(fd);
	if (rename(temp, g_request) != 0) {
		airplane_log("request rename failed: errno %d", errno);
		unlink(temp);
		return;
	}
	airplane_log("requested airplane mode %d; waiting for daemon", enabled ? 1 : 0);
	for (int i = 0; i < 40; i++) {
		if (fresh_airplane_mode() == enabled) {
			airplane_log("airplane mode %d committed", enabled ? 1 : 0);
			return;
		}
		usleep(50000);
	}
	airplane_log("airplane mode %d not confirmed after 2s", enabled ? 1 : 0);
}

static void (*original_set_airplane)(id, SEL, BOOL);
static void (*original_set_airplane_without_mirroring)(id, SEL, BOOL);
static __thread int hook_depth;

static void
hook_set_airplane(id self, SEL sel, BOOL enabled)
{
	if (original_set_airplane == NULL) return;
	hook_depth++;
	original_set_airplane(self, sel, enabled);
	hook_depth--;
	if (hook_depth == 0) submit_airplane_request(enabled);
}

static void
hook_set_airplane_without_mirroring(id self, SEL sel, BOOL enabled)
{
	if (original_set_airplane_without_mirroring == NULL) return;
	hook_depth++;
	original_set_airplane_without_mirroring(self, sel, enabled);
	hook_depth--;
	if (hook_depth == 0) submit_airplane_request(enabled);
}

__attribute__((constructor)) static void
airplane_hook_initialize(void)
{
	const char *name = getprogname();
	if (name != NULL) g_proc = name;
	Class cls = objc_getClass("RadiosPreferences");
	if (cls == Nil) {
		dlopen("/System/Library/PrivateFrameworks/AppSupport.framework/AppSupport", RTLD_NOW | RTLD_GLOBAL);
		cls = objc_getClass("RadiosPreferences");
	}
	if (cls == Nil) {
		airplane_log("RadiosPreferences class not found");
		return;
	}
	Method set_method = class_getInstanceMethod(cls, sel_registerName("setAirplaneMode:"));
	if (set_method != NULL) {
		original_set_airplane = (void (*)(id, SEL, BOOL))method_setImplementation(set_method, (IMP)hook_set_airplane);
	} else {
		airplane_log("setAirplaneMode: not found");
	}
	Method without_method = class_getInstanceMethod(cls, sel_registerName("setAirplaneModeWithoutMirroring:"));
	if (without_method != NULL) {
		original_set_airplane_without_mirroring = (void (*)(id, SEL, BOOL))method_setImplementation(without_method,
		    (IMP)hook_set_airplane_without_mirroring);
	}
	airplane_log("loaded (set=%p withoutMirroring=%p)", (void *)original_set_airplane, (void *)original_set_airplane_without_mirroring);
}