/* Root airplane-mode daemon for HakiOS MIX2S.
 *
 * Owns the two things that actually make airplane mode work on this image:
 *   1. com.apple.radios.plist's AirplaneMode (via SCPreferences), which SpringBoard's
 *      SBAirplaneModeController/_noteAirplaneModeChanged and wifid listen to;
 *   2. the writable kernel sysctl kern.hakios.cellular_airplane, which keeps the Polaris
 *      baseband driver offline while enabled and brings it back online afterwards.
 *
 * Userland (RadiosPreferences in SpringBoard/Preferences, hooked by airplane.dylib) drops a
 * small request file in /private/var/mobile/Library/Preferences; this daemon applies it.
 * SCPreferences is resolved with dlsym because the iOS SDK marks the API unavailable there.
 */
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static const char *const k_request_path = "/private/var/mobile/Library/Preferences/com.hakios.airplane.request";
static const char *const k_sysctl_name = "kern.hakios.cellular_airplane";

typedef void *(*SCPCreateFn)(CFAllocatorRef, CFStringRef, CFStringRef);
typedef Boolean (*SCPSetValueFn)(void *, CFStringRef, CFPropertyListRef);
typedef Boolean (*SCPCommitFn)(void *);
typedef Boolean (*SCPApplyFn)(void *);
typedef CFPropertyListRef (*SCPGetValueFn)(void *, CFStringRef);
typedef int (*SCErrorFn)(void);
typedef const char *(*SCErrorStringFn)(int);

static SCPCreateFn scp_create;
static SCPSetValueFn scp_set_value;
static SCPCommitFn scp_commit;
static SCPApplyFn scp_apply;
static SCPGetValueFn scp_get_value;
static SCErrorFn sc_error;
static SCErrorStringFn sc_error_string;

static void
daemon_log(const char *fmt, ...)
{
	char body[768];
	char line[896];
	va_list ap;
	int n;

	va_start(ap, fmt);
	vsnprintf(body, sizeof(body), fmt, ap);
	va_end(ap);
	n = snprintf(line, sizeof(line), "airplane-daemon: %s\n", body);
	if (n <= 0) return;
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (fd >= 0) {
		if (write(fd, line, (size_t)n) < 0) {}
		close(fd);
	}
}

static int
load_scprefs(void)
{
	if (scp_create != NULL) return 0;
	void *handle = dlopen("/System/Library/Frameworks/SystemConfiguration.framework/SystemConfiguration", RTLD_NOW | RTLD_GLOBAL);
	if (handle != NULL) {
		scp_create = (SCPCreateFn)dlsym(handle, "SCPreferencesCreate");
		scp_set_value = (SCPSetValueFn)dlsym(handle, "SCPreferencesSetValue");
		scp_commit = (SCPCommitFn)dlsym(handle, "SCPreferencesCommitChanges");
		scp_apply = (SCPApplyFn)dlsym(handle, "SCPreferencesApplyChanges");
		scp_get_value = (SCPGetValueFn)dlsym(handle, "SCPreferencesGetValue");
		sc_error = (SCErrorFn)dlsym(handle, "SCError");
		sc_error_string = (SCErrorStringFn)dlsym(handle, "SCErrorString");
	}
	if (scp_create == NULL) {
		scp_create = (SCPCreateFn)dlsym(RTLD_DEFAULT, "SCPreferencesCreate");
		scp_set_value = (SCPSetValueFn)dlsym(RTLD_DEFAULT, "SCPreferencesSetValue");
		scp_commit = (SCPCommitFn)dlsym(RTLD_DEFAULT, "SCPreferencesCommitChanges");
		scp_apply = (SCPApplyFn)dlsym(RTLD_DEFAULT, "SCPreferencesApplyChanges");
		scp_get_value = (SCPGetValueFn)dlsym(RTLD_DEFAULT, "SCPreferencesGetValue");
		sc_error = (SCErrorFn)dlsym(RTLD_DEFAULT, "SCError");
		sc_error_string = (SCErrorStringFn)dlsym(RTLD_DEFAULT, "SCErrorString");
	}
	if (scp_create == NULL || scp_set_value == NULL || scp_commit == NULL || scp_get_value == NULL) {
		daemon_log("SCPreferences symbols unavailable");
		return -1;
	}
	return 0;
}

static int
sc_error_code(int fallback)
{
	return sc_error ? sc_error() : fallback;
}

static uint64_t
monotonic_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static void
sleep_ms(long ms)
{
	struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
	nanosleep(&ts, NULL);
}

static int
sysctl_read_int(const char *name)
{
	int value = 0;
	size_t size = sizeof(value);
	if (sysctlbyname(name, &value, &size, NULL, 0) != 0) return -1;
	return value;
}

static int
sysctl_write_int(const char *name, int value)
{
	if (sysctlbyname(name, NULL, 0, &value, sizeof(value)) != 0) return -errno;
	if (sysctl_read_int(name) != value) return -EIO;
	return 0;
}

static int
plist_read_airplane(void)
{
	if (load_scprefs() != 0) return -1;
	void *prefs = scp_create(kCFAllocatorDefault, CFSTR("com.hakios.airplane"), CFSTR("com.apple.radios.plist"));
	if (prefs == NULL) {
		daemon_log("SCPreferencesCreate(read) failed: %d", sc_error_code(-1));
		return -1;
	}
	int state = 0;
	CFPropertyListRef value = scp_get_value(prefs, CFSTR("AirplaneMode"));
	if (value != NULL && CFGetTypeID(value) == CFBooleanGetTypeID()) {
		state = CFBooleanGetValue((CFBooleanRef)value) ? 1 : 0;
	} else if (value != NULL && CFGetTypeID(value) == CFNumberGetTypeID()) {
		int number = 0;
		if (CFNumberGetValue((CFNumberRef)value, kCFNumberIntType, &number)) state = number ? 1 : 0;
	}
	CFRelease(prefs);
	return state;
}

static int
plist_write_airplane(int state)
{
	int current = plist_read_airplane();
	if (current == state) return 0;
	if (load_scprefs() != 0) return -1;
	void *prefs = scp_create(kCFAllocatorDefault, CFSTR("com.hakios.airplane"), CFSTR("com.apple.radios.plist"));
	if (prefs == NULL) {
		daemon_log("SCPreferencesCreate(write) failed: %d", sc_error_code(-1));
		return -1;
	}
	int result = -1;
	if (!scp_set_value(prefs, CFSTR("AirplaneMode"), state ? kCFBooleanTrue : kCFBooleanFalse)) {
		daemon_log("SCPreferencesSetValue(%d) failed: %d", state, sc_error_code(-1));
	} else if (!scp_commit(prefs)) {
		daemon_log("SCPreferencesCommitChanges(%d) failed: %d (%s)", state, sc_error_code(-1),
		    (sc_error_string && sc_error) ? sc_error_string(sc_error()) : "?");
	} else if (scp_apply != NULL && !scp_apply(prefs)) {
		daemon_log("SCPreferencesApplyChanges(%d) failed: %d", state, sc_error_code(-1));
	} else {
		result = 0;
	}
	CFRelease(prefs);
	if (result == 0 && plist_read_airplane() != state) {
		daemon_log("plist verify failed after writing %d", state);
		result = -1;
	}
	return result;
}

static void
apply_sysctl_airplane(int state)
{
	int current = sysctl_read_int(k_sysctl_name);
	if (current == state) return;
	int result = sysctl_write_int(k_sysctl_name, state);
	if (result == 0) {
		daemon_log("kernel %s=%d", k_sysctl_name, state);
	} else {
		daemon_log("kernel %s write %d failed: %d (current %d)", k_sysctl_name, state, -result, current);
	}
}

static int
read_request(char *out, size_t capacity)
{
	int fd = open(k_request_path, O_RDONLY);
	if (fd < 0) return -1;
	ssize_t n = read(fd, out, capacity - 1);
	close(fd);
	if (n <= 0) return -1;
	out[n] = 0;
	for (ssize_t i = n - 1; i >= 0; i--) {
		if (out[i] == '\n' || out[i] == '\r' || out[i] == ' ' || out[i] == '\t') out[i] = 0;
		else break;
	}
	if (out[0] != '0' && out[0] != '1') return -1;
	return out[0] == '1' ? 1 : 0;
}

static void
remove_request_if_unchanged(const char *processed)
{
	char again[128];
	int state = read_request(again, sizeof(again));
	if (state >= 0 && strcmp(again, processed) == 0) unlink(k_request_path);
}

int
main(int argc, char **argv)
{
	(void)argc;
	(void)argv;
	@autoreleasepool {
		daemon_log("starting (uid=%d)", (int)getuid());
		int applied = -1;
		for (int attempt = 0; attempt < 600 && applied < 0; attempt++) {
			int state = plist_read_airplane();
			if (state >= 0) {
				applied = state;
				apply_sysctl_airplane(state);
				daemon_log("initial state airplane=%d", state);
				break;
			}
			sleep_ms(200);
		}
		char last_request[128] = "";
		int pending = -1;
		uint64_t pending_since = 0;
		uint64_t last_write_try = 0;
		uint64_t last_failure_log = 0;
		uint64_t last_sync = 0;
		for (;;) {
			uint64_t now = monotonic_ms();
			char request[128];
			int requested = read_request(request, sizeof(request));
			if (requested >= 0 && strcmp(request, last_request) != 0) {
				snprintf(last_request, sizeof(last_request), "%s", request);
				pending = requested;
				pending_since = now;
				last_write_try = 0;
				daemon_log("request airplane=%d (%s)", requested, request);
			}
			if (pending >= 0 && now >= last_write_try + 100) {
				last_write_try = now;
				int current = plist_read_airplane();
				int write_result = 0;
				if (current != pending) write_result = plist_write_airplane(pending);
				if (write_result == 0 && plist_read_airplane() == pending) {
					apply_sysctl_airplane(pending);
					applied = pending;
					daemon_log("applied airplane=%d", pending);
					remove_request_if_unchanged(last_request);
					pending = -1;
				} else if (now >= pending_since + 1000 && now >= last_failure_log + 2000) {
					last_failure_log = now;
					daemon_log("still trying to write airplane=%d (plist=%d)", pending, current);
				}
			}
			if (pending < 0 && now >= last_sync + 1000) {
				last_sync = now;
				int current = plist_read_airplane();
				if (current >= 0 && current != applied) {
					daemon_log("plist changed externally: airplane=%d", current);
					applied = current;
					apply_sysctl_airplane(current);
				}
			}
			sleep_ms(50);
		}
	}
	return 0;
}