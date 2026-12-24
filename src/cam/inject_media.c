/*
 * libhakios.media.dylib: code of ours inside mediaserverd (see inject.c for how it gets there).
 *
 * mediaserverd is the audio server, and also the camera's: the capture stack of CMCapture lives
 * in the same process. Soon after it starts, that stack "prewarms" the Core Image filters of the
 * portrait mode, for which Core Image wants an OpenGL ES context; there is no GPU, the context
 * has no functions behind it, and the daemon jumps to address 0 -- every time launchd restarts
 * it. Nobody is going to take a portrait here: the prewarming is skipped.
 *
 * What the daemon is wanted for meanwhile is neither sound nor the camera: it is where
 * VideoToolbox decodes for everybody else (the service com.apple.coremedia.decompressionsession),
 * and a HEIC picture is HEVC inside. Without the daemon ImageIO has "no way to decode a HEIC",
 * and the stock wallpaper of Darwin userland 16, whose layers are four such pictures, is its gradient alone.
 * There is no hardware decoder here; VideoToolbox takes its software one (VCPHEVC.videocodec).
 *
 * The flashlight (only where the kernel has one: torch=3, /dev/hakios-torch): Control Center's
 * button and AVFlashlight reach FigFlashlight in here, which asks the capture stack's device vendor
 * (+[BWFigCaptureDeviceVendor sharedCaptureDeviceVendor]) for the camera device and its back
 * camera's stream, and sets the stream's "TorchLevel" (0 to 1). Without a camera there is no
 * vendor (it is nil), every message to it does nothing, and FigFlashlight says it has set the level
 * when nothing has been. So where there is no vendor, FigFlashlight -- and only FigFlashlight,
 * by where it calls from -- is given one of ours, with a device and a stream whose torch level goes
 * to the kernel (see flashlight_*() below). Everybody else still gets none, as before.
 *
 * The camera (only where the kernel has one: cam=5, /dev/hakios-camera): the vendor is made for
 * everybody, with the create function of our capture device (camera_device.c) in place of the
 * one H10ISP.mediacapture would give for the iPhone's ISP; the capture graph is built around it and
 * its frames reach Camera.app's preview (see camera_device.c). Its stream takes the torch level too,
 * so FigFlashlight would need nothing of its own then (not tried yet).
 *
 * What the capture stack asks of hardware this phone has none of is refused here: there is no ISP
 * processing session, so there can be no video stabilization (see video_stabilization_method below).
 *
 * CMCapture is not loaded yet when this library is: the methods are replaced when its image
 * arrives.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <AudioToolbox/AudioToolbox.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach/mach_time.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "camera_photo.h"
#include "camera_preview.h"
#include "camera_h264.h"
#include "camera_pxfer.h"

static void
say(const char *format, ...)
{
	char line[256];
	va_list ap;
	int n;

	va_start(ap, format);
	n = vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 1) {
		n = sizeof(line) - 1;
	}
	write(2, line, (size_t)n);
}

extern const void *_dyld_get_shared_cache_range(size_t *length);

#define CACHE_BASE 0x180000000UL                /* where the cache was built to be, before the slide */

static uintptr_t slide;

/* +[BWCoreImageFilterRenderer prewarmPortraitFilterVersion:semanticStyleFilters:] */
static void
prewarm_portrait_filter(__unused id self, __unused SEL selector, __unused int version, __unused BOOL styles)
{
}

/* ---- the flashlight ------------------------------------------------------------------------------- */

static int torch = -1;                  /* /dev/hakios-torch */
static bool camera;                     /* /dev/hakios-camera is there */
static uint64_t preview_latest_time, preview_budget_ticks, preview_age_budget_ticks, preview_timestamp_tolerance_ticks;
static void camera_runtime_configure(void);

void
hakios_camera_preview_submitted(uint64_t capture_time)
{
	__atomic_store_n(&preview_latest_time, capture_time, __ATOMIC_RELEASE);
}

/* Camera's preview can fall seconds behind its source on a CPU ISP. Discard
 * obsolete frames at the preview branch before its expensive render, so the
 * queue catches the newest submitted frame. Photos, video recording and public
 * video-data outputs do not pass through this preview-only node.
 * A source that is itself slow always keeps its newest frame eligible. */
static IMP original_preview_render;

static void
preview_render(id self, SEL selector, CMSampleBufferRef sample, id input)
{
	if (camera && sample != NULL) {
		CMTime pts = CMSampleBufferGetPresentationTimeStamp(sample);
		if (CMTIME_IS_NUMERIC(pts) && CMTimeCompare(pts, kCMTimeZero) >= 0) {
			uint64_t newest = __atomic_load_n(&preview_latest_time, __ATOMIC_ACQUIRE);
			uint64_t captured = CMClockConvertHostTimeToSystemUnits(pts);
			uint64_t now = CMClockConvertHostTimeToSystemUnits(CMClockGetTime(CMClockGetHostTimeClock()));
#ifdef CAMERA_LATENCY_TRACE
			static unsigned checks;
			unsigned checked = __atomic_add_fetch(&checks, 1, __ATOMIC_RELAXED);
			if (checked < 4 || checked % 60 == 0)
				say("hakios: camera: preview input image=%d newest=%llu captured=%llu now=%llu budget=%llu age-budget=%llu\n",
				    CMSampleBufferGetImageBuffer(sample) != NULL, newest, captured, now, preview_budget_ticks,
				    preview_age_budget_ticks);
#endif
#ifdef CAMERA_LATENCY_TRACE
			if (newest > captured && newest - captured <= preview_timestamp_tolerance_ticks && now > captured && now - captured > preview_age_budget_ticks) {
				static unsigned retained;
				unsigned n = __atomic_add_fetch(&retained, 1, __ATOMIC_RELAXED);
				if (n == 1 || n % 300 == 0) say("hakios: camera: latest preview retained after timestamp quantization (%u so far)\n", n);
			}
#endif
			if (camera_preview_stale(newest, captured, now, preview_budget_ticks, preview_age_budget_ticks,
			    preview_timestamp_tolerance_ticks)) {
				static unsigned dropped;
				unsigned count = __atomic_add_fetch(&dropped, 1, __ATOMIC_RELAXED);
				if (count == 1 || count % 300 == 0) {
					say("hakios: camera: obsolete preview skipped (%u so far, %.0f ms behind newest)\n",
					    count, (double)(newest - captured) / preview_budget_ticks * 75);
				}
				return;
			}
		}
	}
	((void (*)(id, SEL, CMSampleBufferRef, id))original_preview_render)(self, selector, sample, input);
}

static void video_compressor_render(id self, SEL selector, CMSampleBufferRef sample, id input);

#ifdef CAMERA_LATENCY_TRACE
static double
video_elapsed_ms(uint64_t from, uint64_t to)
{
	static mach_timebase_info_data_t timebase;
	if (!timebase.denom) mach_timebase_info(&timebase);
	return (double)(to - from) * timebase.numer / timebase.denom / 1e6;
}

static double
video_uptime(void)
{
	return CMTimeGetSeconds(CMClockGetTime(CMClockGetHostTimeClock()));
}

static IMP original_video_sink_render, original_video_sink_end;
static IMP original_video_compressor_drop, original_video_sink_drop;
static IMP original_video_started, original_video_stopped, original_video_stopped_before_start;
static uint64_t video_compressor_first, video_compressor_last, video_sink_first, video_sink_last;
static unsigned video_compressor_frames, video_sink_frames, video_compressor_drops, video_sink_drops;
static volatile int video_recording_active;
static double video_record_start_uptime, video_coordinator_uptime;

static void
video_started(id self, SEL selector, id writer, id settings, unsigned long long pipeline)
{
	video_compressor_frames = video_sink_frames = video_compressor_drops = video_sink_drops = 0;
	video_compressor_first = video_compressor_last = video_sink_first = video_sink_last = 0;
	video_record_start_uptime = video_uptime();
	video_recording_active = 1;
	say("hakios: camera: video recording started pipeline=%llu settings=%p uptime=%.3f coordinator_to_started=%.1f ms\n", pipeline, settings, video_record_start_uptime, video_coordinator_uptime > 0 ? (video_record_start_uptime - video_coordinator_uptime) * 1000 : 0.0);
	((void (*)(id, SEL, id, id, unsigned long long))original_video_started)(self, selector, writer, settings, pipeline);
}

static void
video_stopped(id self, SEL selector, id writer, unsigned long long pipeline, id settings, int error,
    void *thumbnail, id iris, id sidecar, BOOL succeeded)
{
	double now = video_uptime();
	say("hakios: camera: video recording stopped pipeline=%llu error=%d succeeded=%d compressor=%u sink=%u dropped=%u elapsed=%.3f uptime=%.3f\n",
	    pipeline, error, succeeded ? 1 : 0, video_compressor_frames, video_sink_frames,
	    video_compressor_drops + video_sink_drops, now - video_record_start_uptime, now);
	video_recording_active = 0;
	((void (*)(id, SEL, id, unsigned long long, id, int, void *, id, id, BOOL))original_video_stopped)(
	    self, selector, writer, pipeline, settings, error, thumbnail, iris, sidecar, succeeded);
}

static void
video_stopped_before_start(id self, SEL selector, id writer, id settings, id iris, int error)
{
	say("hakios: camera: video recording stopped before start error=%d uptime=%.3f\n", error, video_uptime());
	video_recording_active = 0;
	((void (*)(id, SEL, id, id, id, int))original_video_stopped_before_start)(self, selector, writer, settings, iris, error);
}

static void
video_compressor_drop(id self, SEL selector, id dropped, id input)
{
	if (video_recording_active) {
		unsigned n = ++video_compressor_drops;
		if (n <= 5 || n % 30 == 0)
			say("hakios: camera: video compressor dropped=%u uptime=%.3f\n", n, video_uptime());
	}
	((void (*)(id, SEL, id, id))original_video_compressor_drop)(self, selector, dropped, input);
}

static void
video_sink_render(id self, SEL selector, CMSampleBufferRef sample, id input)
{
	if (video_recording_active && sample != NULL) {
		CMFormatDescriptionRef fd = CMSampleBufferGetFormatDescription(sample);
		FourCharCode media = fd ? CMFormatDescriptionGetMediaType(fd) : 0;
		uint64_t now = mach_absolute_time();
		if (media == 'vide') {
			unsigned n = ++video_sink_frames;
			CMVideoDimensions dims = fd ? CMVideoFormatDescriptionGetDimensions(fd) : (CMVideoDimensions){0, 0};
			CMBlockBufferRef block = CMSampleBufferGetDataBuffer(sample);
			if (n == 1) {
				video_sink_first = now;
				say("hakios: camera: video sink first video frame %dx%d subtype=%#x data=%zu start_delay=%.1f ms uptime=%.3f\n",
				    dims.width, dims.height, fd ? CMFormatDescriptionGetMediaSubType(fd) : 0,
				    block ? CMBlockBufferGetDataLength(block) : 0,
				    video_elapsed_ms(video_compressor_first ? video_compressor_first : video_sink_first, now), video_uptime());
			} else if (n <= 3 || n % 30 == 0) {
				say("hakios: camera: video sink frame=%u interval=%.1f since_first=%.1f uptime=%.3f\n",
				    n, video_elapsed_ms(video_sink_last, now), video_elapsed_ms(video_sink_first, now), video_uptime());
			}
			video_sink_last = now;
		}
	}
	((void (*)(id, SEL, CMSampleBufferRef, id))original_video_sink_render)(self, selector, sample, input);
}

static void
video_sink_drop(id self, SEL selector, id dropped, id input)
{
	if (video_recording_active) {
		unsigned n = ++video_sink_drops;
		if (n <= 5 || n % 30 == 0)
			say("hakios: camera: video sink dropped=%u uptime=%.3f\n", n, video_uptime());
	}
	((void (*)(id, SEL, id, id))original_video_sink_drop)(self, selector, dropped, input);
}

static void
video_sink_end(id self, SEL selector, id input)
{
	unsigned long long size = ((unsigned long long (*)(id, SEL))objc_msgSend)(self, sel_registerName("lastFileSize"));
	CMTime duration = ((CMTime (*)(id, SEL))objc_msgSend)(self, sel_registerName("lastFileDuration"));
	say("hakios: camera: video sink end size=%llu duration=%.0f ms uptime=%.3f\n",
	    size, CMTIME_IS_NUMERIC(duration) ? CMTimeGetSeconds(duration) * 1000 : 0.0, video_uptime());
	((void (*)(id, SEL, id))original_video_sink_end)(self, selector, input);
}

static IMP original_coordinator_start, original_coordinator_stop;
static IMP original_compressor_prepare, original_compressor_live, original_sink_prepare, original_sink_live;

static int
video_coordinator_start(id self, SEL selector, id settings, id video_settings, float max_fps, CMTime stop_pts, CMTime start_after_pts)
{
	double began = video_uptime();
	video_compressor_frames = video_sink_frames = video_compressor_drops = video_sink_drops = 0;
	video_compressor_first = video_compressor_last = video_sink_first = video_sink_last = 0;
	video_coordinator_uptime = began;
	video_recording_active = 1;
	say("hakios: camera: video coordinator start recording max_fps=%.1f uptime=%.3f\n", max_fps, began);
	int result = ((int (*)(id, SEL, id, id, float, CMTime, CMTime))original_coordinator_start)(
	    self, selector, settings, video_settings, max_fps, stop_pts, start_after_pts);
	say("hakios: camera: video coordinator start returned result=%d took=%.1f ms uptime=%.3f\n", result, (video_uptime() - began) * 1000, video_uptime());
	return result;
}

static void
video_coordinator_stop(id self, SEL selector, int error_code)
{
	say("hakios: camera: video coordinator stop recording error=%d uptime=%.3f\n", error_code, video_uptime());
	((void (*)(id, SEL, int))original_coordinator_stop)(self, selector, error_code);
}

static void
video_compressor_prepare(id self, SEL selector)
{
	say("hakios: camera: video compressor prepare uptime=%.3f\n", video_uptime());
	((void (*)(id, SEL))original_compressor_prepare)(self, selector);
}

static void
video_compressor_live(id self, SEL selector)
{
	say("hakios: camera: video compressor live uptime=%.3f\n", video_uptime());
	((void (*)(id, SEL))original_compressor_live)(self, selector);
}

static IMP original_compressor_init;
/* Fig passes AVVideoCompressionPropertiesKey's dictionary through to
 * VTCompressionSessionSetProperty, so VideoToolbox's own property names work here.
 * The software HEVC encoder registered below is the only encoder on this phone;
 * these ask it for a real-time, low-latency, parallel encode instead of its
 * default quality-first (look-ahead, reordered) configuration. */
static void prop_bool(CFMutableDictionaryRef d, CFStringRef key, bool value)
{
	CFDictionarySetValue(d, key, value ? kCFBooleanTrue : kCFBooleanFalse);
}
static void prop_int(CFMutableDictionaryRef d, CFStringRef key, int value)
{
	CFNumberRef n = CFNumberCreate(NULL, kCFNumberIntType, &value);
	CFDictionarySetValue(d, key, n);
	CFRelease(n);
}
static id fast_video_compression_settings(id settings)
{
	CFMutableDictionaryRef props;
	id mutable, existing;

	if (settings == NULL) return settings;
	mutable = ((id (*)(id, SEL))objc_msgSend)(settings, sel_registerName("mutableCopy"));
	if (mutable == NULL) return settings;
	existing = ((id (*)(id, SEL, id))objc_msgSend)(mutable, sel_registerName("objectForKey:"),
	    (id)CFSTR("AVVideoCompressionPropertiesKey"));
	if (existing != NULL) {
		id copy = ((id (*)(id, SEL))objc_msgSend)(existing, sel_registerName("mutableCopy"));
		props = (CFMutableDictionaryRef)copy;
		if (props == NULL) return mutable;
	} else {
		props = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
		    &kCFTypeDictionaryValueCallBacks);
	}
	prop_bool(props, CFSTR("RealTime"), true);
	prop_bool(props, CFSTR("LowLatencyMode"), true);
	prop_bool(props, CFSTR("AllowFrameReordering"), false);
	prop_bool(props, CFSTR("PrioritizeEncodingSpeedOverQuality"), true);
	prop_bool(props, CFSTR("MaximizePowerEfficiency"), false);
	prop_int(props, CFSTR("MaxFrameDelayCount"), 1);
	prop_int(props, CFSTR("NumberOfParallelCores"), 4);
	prop_int(props, CFSTR("ExpectedFrameRate"), 15);
	prop_int(props, CFSTR("MaxKeyFrameInterval"), 30);
	((void (*)(id, SEL, id, id))objc_msgSend)(mutable, sel_registerName("setObject:forKey:"),
	    (id)props, (id)CFSTR("AVVideoCompressionPropertiesKey"));
	if (existing == NULL) CFRelease(props);
	return mutable;
}
static id video_compressor_init(id self, SEL selector, id settings, BOOL overcapture, float maxfps, BOOL delayed, int maxlossy)
{
	char buf[1400] = "";
	id modified = fast_video_compression_settings(settings);
	id desc = ((id (*)(id, SEL))objc_msgSend)(modified ? modified : settings, sel_registerName("description"));
	const char *c = desc ? ((const char *(*)(id, SEL))objc_msgSend)(desc, sel_registerName("UTF8String")) : NULL;
	snprintf(buf, sizeof(buf), "%s", c ? c : "");
	for (char *p = buf; *p; p++) if (*p == '\n' || *p == '\r' || *p == '\t') *p = ' ';
	say("hakios: camera: video compressor init overcapture=%d maxfps=%.1f delayed=%d lossy=%d settings=%s\n",
	    overcapture ? 1 : 0, maxfps, delayed ? 1 : 0, maxlossy, buf);
	return ((id (*)(id, SEL, id, BOOL, float, BOOL, int))original_compressor_init)(
	    self, selector, modified, overcapture, maxfps, delayed, maxlossy);
}
static IMP original_compressor_format;
static void
video_compressor_format(id self, SEL selector, long long configuration_id, id format, id input)
{
	long w=format?((long(*)(id,SEL))objc_msgSend)(format,sel_registerName("width")):0;
	long h=format?((long(*)(id,SEL))objc_msgSend)(format,sel_registerName("height")):0;
	long pf=format?((long(*)(id,SEL))objc_msgSend)(format,sel_registerName("pixelFormat")):0;
	id fd=format?((id(*)(id,SEL))objc_msgSend)(format,sel_registerName("formatDescription")):nil;
	IMP cur=class_getMethodImplementation(object_getClass(self),sel_registerName("renderSampleBuffer:forInput:"));
	say("hakios: camera: video compressor format config=%lld %ldx%ld pixel=%#lx desc=%s renderIMP=%p hook=%p uptime=%.3f\n",
	    configuration_id, w, h, (unsigned long)pf, fd?object_getClassName(fd):"nil",(void *)cur,(void *)video_compressor_render, video_uptime());
	((void (*)(id, SEL, long long, id, id))original_compressor_format)(self, selector, configuration_id, format, input);
}

static void
video_sink_prepare(id self, SEL selector)
{
	say("hakios: camera: video sink prepare uptime=%.3f\n", video_uptime());
	((void (*)(id, SEL))original_sink_prepare)(self, selector);
}

static void
video_sink_live(id self, SEL selector, long long configuration_id, id format, id input)
{
	say("hakios: camera: video sink live config=%lld uptime=%.3f\n", configuration_id, video_uptime());
	((void (*)(id, SEL, long long, id, id))original_sink_live)(self, selector, configuration_id, format, input);
}
#endif

extern int hakios_camera_device_create(const void *allocator, const void *options, void **out);
static Class vendor_class, device_class, stream_class;
static IMP original_shared_vendor;
static unsigned torch_said;

/*
 * FigFlashlight's functions that ask for the vendor, unslid (20F66): flashlight_IsAvailable,
 * _NotifyForCurrentState and _setupDevice lie together, _teardownDevice apart.
 */
static const struct { uintptr_t from, to; } flashlight_code[] = {
	{ 0x1a1fb0830UL, 0x1a1fb0c5cUL }, { 0x1a1eee5c0UL, 0x1a1eee6e8UL },
};

/* +[BWFigCaptureDeviceVendor sharedCaptureDeviceVendor] */
static id
shared_vendor(id self, SEL selector)
{
	uintptr_t caller = (uintptr_t)__builtin_return_address(0) - slide;
	id vendor = ((id (*)(id, SEL))original_shared_vendor)(self, selector);
	static id ours, camera_vendor;
	static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

	if (vendor != NULL) {
		return vendor;
	}
	if (!camera && access("/dev/hakios-camera", F_OK) == 0) {
		camera_runtime_configure();
		camera = true;          /* (should the kernel have made it after mediaserverd started) */
		say("hakios: mediaserverd: the kernel has a camera (/dev/hakios-camera)\n");
	}
	if (camera) {
		pthread_mutex_lock(&lock);
		if (camera_vendor == NULL) {
			id made = ((id (*)(Class, SEL))objc_msgSend)(objc_getClass("BWFigCaptureDeviceVendor"), sel_registerName("alloc"));

			camera_vendor = ((id (*)(id, SEL, void *))objc_msgSend)(made, sel_registerName("initWithDeviceCreateFunction:"),
			    (void *)hakios_camera_device_create);
			say("hakios: mediaserverd: the camera's device vendor %s\n", camera_vendor ? "made (camera_device.c)" :
			    "CANNOT BE MADE");
		}
		pthread_mutex_unlock(&lock);
		return camera_vendor;
	}
	for (size_t i = 0; torch >= 0 && i < sizeof(flashlight_code) / sizeof(flashlight_code[0]); i++) {
		if (caller >= flashlight_code[i].from && caller < flashlight_code[i].to) {
			if (ours == NULL) {
				ours = class_createInstance(vendor_class, 0);
				say("hakios: mediaserverd: no camera, so no device vendor: FigFlashlight gets the flashlight's own\n");
			}
			return ours;
		}
	}
	return NULL;
}

static void
flashlight_set(uint32_t level)
{
	ssize_t written = write(torch, &level, sizeof(level));

	if (written != (ssize_t)sizeof(level) || torch_said < 40) {
		torch_said++;
		say("hakios: mediaserverd: the flashlight at %u of 1000%s\n", level, written == (ssize_t)sizeof(level) ? "" :
		    " (NOT TAKEN by /dev/hakios-torch)");
	}
}

/* the vendor's: one client, one device, always available to it */
static int
flashlight_register(__unused id self, __unused SEL selector, __unused int pid, __unused id description, __unused int priority,
    __unused BOOL steal, __unused BOOL share, __unused id handler)
{
	return 1;
}

static id
flashlight_copy_device(__unused id self, __unused SEL selector, __unused int client, __unused BOOL inform, int *error)
{
	if (error != NULL) {
		*error = 0;
	}
	return class_createInstance(device_class, 0);
}

static id
flashlight_copy_stream(__unused id self, __unused SEL selector, __unused int position, __unused int type, id device)
{
	return device != NULL && object_getClass(device) == device_class ? class_createInstance(stream_class, 0) : NULL;
}

static void
flashlight_take_back(__unused id self, __unused SEL selector, __unused id device, __unused int client, __unused BOOL inform)
{
	flashlight_set(0);
}

static BOOL
flashlight_active_equals(__unused id self, __unused SEL selector, id device)
{
	return device == NULL || object_getClass(device) == device_class;
}

/* the stream's -supportedProperties: none that FigFlashlight looks for ("HighCurrentTorchEnabled") */
static id
flashlight_stream_properties(__unused id self, __unused SEL selector)
{
	static CFDictionaryRef none;

	if (none == NULL) {
		none = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	}
	return (id)none;
}

/* the stream's -setProperty:value: -- "TorchLevel", 0 to 1, as thousandths to the kernel */
static int
flashlight_stream_set(__unused id self, __unused SEL selector, id key, id value)
{
	float level = 0;

	if (key != NULL && CFEqual((CFTypeRef)key, CFSTR("TorchLevel"))) {
		if (value != NULL && CFGetTypeID((CFTypeRef)value) == CFNumberGetTypeID()) {
			CFNumberGetValue((CFNumberRef)value, kCFNumberFloatType, &level);
		}
		level = level < 0 ? 0 : level > 1 ? 1 : level;
		flashlight_set((uint32_t)(level * 1000 + 0.5f));
	}
	return 0;
}

/*
 * Video stabilization, of which this hardware has none: the capture graph's VIS node
 * (-[FigCaptureVISPipeline _newVISNodeWithUpstreamOutput:...]) is made with the ISP's processing
 * session, and this device has no such session, so the node comes back nil, the VIS pipeline with
 * it, the movie file sink's tail pipeline with that, and captureSession_buildGraphWithConfiguration
 * tears the whole graph down -- the preview too, for all that the preview has nothing to do with
 * stabilizing a recording. The connection's stabilization method is where the whole stack reads the
 * wish from (+[FigVideoCaptureConnectionConfiguration videoStabilizationMethods:includeIris:] ->
 * cspc_getVideoStabilizationType -> the connections' FigCaptureVideoStabilizationType), and 0 there
 * means none: the graph is then built without a VIS pipeline anywhere
 * (+[FigCaptureVISPipeline visPipelineIsRequiredForFigCaptureVideoStabilizationType:] says no to
 * every type but 2 and 3), and recordings are as steady as the hand that holds the phone.
 */
static int
video_stabilization_method(id self, SEL selector)
{
	(void)self;
	(void)selector;
	return 0;
}

/*
 * The type the stack acts on. The connection configuration arrives from the application's
 * AVFoundation with the type in it, which is read straight out of the object and not computed from
 * the method above (-[FigCaptureSessionParsedConfiguration _computeVideoStabilizationTypes] only
 * fills in what the client left out), so the wish has to be refused here as well.
 */
static int
video_stabilization_type(id self, SEL selector)
{
	(void)self;
	(void)selector;
	return 0;                       /* kFigCaptureVideoStabilizationType_None */
}

/*
 * The microphone, which the capture stack has none of here. A capture session's sound comes through
 * CoreMedia's own capture audio session -- BWAudioSourceNode's start sets its properties and reads
 * its pull format, all of it through a brokered plug-in of the audio HAL -- and that plug-in is not
 * on this phone: the node's start comes back with 'nope', the HAL's word for "no such thing".
 *
 * Camera.app's session has an audio input in it, because it is a session for photographs and for
 * video both. The graph starts its source nodes late (startDeferredSourceNodesIfNeeded) and takes
 * the first error it gets for the whole graph's, so the session reported AVCaptureSessionRuntimeError
 * to the application, which took the session down and built it again, two seconds later, for ever:
 * the camera's preview came in bursts of five frames with the sensor powering down in between.
 *
 * The node is told that it started. It then produces no sound -- which is all a phone with no
 * capture audio has to offer -- and the rest of the graph, the preview and the photograph, runs.
 * Only that one error is swallowed: a microphone that is there and fails for another reason still
 * takes the session down, as it should. (The kernel's own microphone, adsp=1 mic=4, is a different
 * path: AVAudioRecorder and Voice Memos record through it, and nothing here touches it.)
 */
#define ERROR_NO_SUCH_THING     1852797029      /* 'nope' */

static IMP original_audio_source_start;
static IMP original_audio_source_stop, original_audio_source_prepare, original_still_flash_mode, original_still_flash_get;
extern void hakios_camera_photo_flash_mode(int mode);
extern bool hakios_camera_has_flash(void);
extern bool hakios_camera_is_dark_scene(void);

static BOOL bw_device_has_flash(id self, SEL selector) {
	(void)self; (void)selector;
	return hakios_camera_has_flash() ? YES : NO;
}
static BOOL bw_device_is_flash_scene(id self, SEL selector) {
	(void)self; (void)selector;
	return hakios_camera_is_dark_scene() ? YES : NO;
}

/* Active photo-encode counter exported to camera_device.c so preview rendering
 * can throttle slightly while BWPhotoEncoderNode finishes 12MP JPEG encoding. */
static volatile int photo_encode_inflight;
bool hakios_camera_photo_encoding(void) {
	return __atomic_load_n(&photo_encode_inflight, __ATOMIC_ACQUIRE) > 0;
}

static void still_flash_mode(id self,SEL selector,int mode) {
	if(access("/polaris/camera-force-flash-test",F_OK)==0)mode=1;
	hakios_camera_photo_flash_mode(mode);
	say("hakios: camera: native still flash mode=%d\n",mode);
	((void(*)(id,SEL,int))original_still_flash_mode)(self,selector,mode);
}
static int still_flash_get(id self,SEL selector) {
	int mode=((int(*)(id,SEL))original_still_flash_get)(self,selector);
	if(access("/polaris/camera-force-flash-test",F_OK)==0)mode=1;
	hakios_camera_photo_flash_mode(mode);
	static int previous=-1;
	if(mode!=previous) {previous=mode;say("hakios: camera: native still flash selected=%d\n",mode);}
	return mode;
}

/* Camera v2 live capture audio pipeline:
 * CMCapture's brokered audio session fails with 'nope' on Polaris, leaving
 * BWAudioSourceNode's output without a live format or real audio stream.
 * On 'nope', we configure BWAudioSourceNode's BWNodeOutput with a real
 * 48 kHz mono 16-bit Linear PCM BWAudioFormat, call makeConfiguredFormatLive
 * so downstream BWAudioConverterNode (AAC) and BWQuickTimeMovieFileSinkNode
 * activate cleanly, and pump real 20 ms (960-sample) PCM buffers from
 * /dev/hakios-mic on a dedicated capture thread while recording is active. */
static pthread_mutex_t capture_mic_lock = PTHREAD_MUTEX_INITIALIZER;
static id capture_mic_node;
static id capture_mic_output;
static pthread_t capture_mic_thread;
static bool capture_mic_running;
static volatile bool capture_mic_stop_req;
static CMAudioFormatDescriptionRef capture_mic_format;
static IMP original_emit_sample_buffer;

static id capture_mic_find_output(id node) {
	if (!node) return nil;
	id out = ((id(*)(id, SEL))objc_msgSend)(node, sel_registerName("output"));
	if (out) return out;
	out = ((id(*)(id, SEL, int))objc_msgSend)(node, sel_registerName("outputForMicSourcePosition:"), 0);
	if (out) return out;
	id outs = ((id(*)(id, SEL))objc_msgSend)(node, sel_registerName("outputs"));
	if (outs && ((unsigned long(*)(id, SEL))objc_msgSend)(outs, sel_registerName("count")) > 0)
		return ((id(*)(id, SEL, unsigned long))objc_msgSend)(outs, sel_registerName("objectAtIndex:"), 0);
	return nil;
}

static void capture_mic_configure_output(id output, CMAudioFormatDescriptionRef desc) {
	if (!output || !desc) return;
	Class fmt_cls = objc_getClass("BWAudioFormat");
	if (!fmt_cls) return;
	id afmt = ((id(*)(Class, SEL, CMAudioFormatDescriptionRef))objc_msgSend)(
	    fmt_cls, sel_registerName("formatWithAudioFormatDescription:"), desc);
	if (!afmt) return;
	((void(*)(id, SEL, id))objc_msgSend)(output, sel_registerName("setFormat:"), afmt);
	((void(*)(id, SEL))objc_msgSend)(output, sel_registerName("makeConfiguredFormatLive"));
	say("hakios: camera: audio output live format configured (48000 Hz mono 16-bit PCM)\n");
}

static void *capture_mic_worker(void *arg) {
	id node = (id)arg;
	int fd = -1;
	unsigned emitted = 0;
	CMTime last_end = kCMTimeInvalid;
	int16_t pcm[960]; /* 20 ms @ 48 kHz mono */

	pthread_setname_np("hakios-cam-mic");
	pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);

	while (!__atomic_load_n(&capture_mic_stop_req, __ATOMIC_ACQUIRE)) {
		BOOL rec = ((BOOL(*)(id, SEL))objc_msgSend)(node, sel_registerName("videoRecordingEnabled"));
		BOOL live = ((BOOL(*)(id, SEL))objc_msgSend)(node, sel_registerName("livePhotoCaptureEnabled"));
		if (!rec && !live) {
			if (fd >= 0) {
				close(fd);
				fd = -1;
				last_end = kCMTimeInvalid;
				if (emitted) {
					say("hakios: camera: capture microphone paused after %u buffers\n", emitted);
					emitted = 0;
				}
			}
			usleep(20000);
			continue;
		}
		if (fd < 0) {
			fd = open("/dev/hakios-mic", O_RDONLY | O_NONBLOCK);
			if (fd < 0) {
				usleep(20000);
				continue;
			}
			/* Drain any stale samples queued before recording began. */
			uint8_t drain[4096];
			while (read(fd, drain, sizeof(drain)) > 0) {}
			last_end = kCMTimeInvalid;
			say("hakios: camera: capture microphone streaming (/dev/hakios-mic, 48000 Hz mono PCM)\n");
		}
		size_t got_bytes = 0;
		unsigned waits = 0;
		while (got_bytes < sizeof(pcm) && !__atomic_load_n(&capture_mic_stop_req, __ATOMIC_ACQUIRE) && waits < 35) {
			ssize_t r = read(fd, (uint8_t *)pcm + got_bytes, sizeof(pcm) - got_bytes);
			if (r > 0) {
				got_bytes += (size_t)r;
			} else {
				usleep(2000);
				waits++;
			}
		}
		size_t got_samples = got_bytes / sizeof(int16_t);
		if (got_samples == 0) continue;
		/* AMIC3 raw level is ~4-8% FS; apply +8 dB (2.5x) voice gain with clean int16 clamp. */
		for (size_t i = 0; i < got_samples; i++) {
			int32_t v = ((int32_t)pcm[i] * 5) >> 1;
			pcm[i] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
		}

		pthread_mutex_lock(&capture_mic_lock);
		id output = capture_mic_output;
		CMAudioFormatDescriptionRef fmt = capture_mic_format;
		if (fmt) CFRetain(fmt);
		pthread_mutex_unlock(&capture_mic_lock);
		if (!output || !fmt) {
			if (fmt) CFRelease(fmt);
			continue;
		}

		CMClockRef clk = ((CMClockRef(*)(id, SEL))objc_msgSend)(node, sel_registerName("clock"));
		if (!clk) clk = CMClockGetHostTimeClock();
		CMTime now = CMClockGetTime(clk);
		CMTime dur = CMTimeMake((int64_t)got_samples, 48000);
		CMTime pts = CMTimeConvertScale(CMTimeSubtract(now, dur), 48000, kCMTimeRoundingMethod_Default);
		if (CMTIME_IS_NUMERIC(last_end)) {
			/* Keep audio timestamps strictly monotonic and free of drift/overlap. */
			CMTime diff = CMTimeSubtract(pts, last_end);
			double dsec = CMTimeGetSeconds(diff);
			if (dsec < 0.05 && dsec > -0.15) pts = last_end;
		}
		CMBlockBufferRef block = NULL;
		CMSampleBufferRef sample = NULL;
		size_t bytes = got_samples * sizeof(int16_t);
		size_t sample_size = sizeof(int16_t);
		CMSampleTimingInfo timing = { CMTimeMake(1, 48000), pts, kCMTimeInvalid };
		OSStatus st = CMBlockBufferCreateWithMemoryBlock(NULL, NULL, bytes, NULL, NULL, 0, bytes, 0, &block);
		if (!st) st = CMBlockBufferReplaceDataBytes(pcm, block, 0, bytes);
		if (!st) st = CMSampleBufferCreate(NULL, block, true, NULL, NULL, fmt, (CMItemCount)got_samples, 1, &timing, 1, &sample_size, &sample);
		if (block) CFRelease(block);
		CFRelease(fmt);

		if (!st && sample) {
			last_end = CMTimeAdd(pts, dur);
			if (original_emit_sample_buffer) {
				((void(*)(id, SEL, CMSampleBufferRef))original_emit_sample_buffer)(
				    output, sel_registerName("emitSampleBuffer:"), sample);
			}
			CFRelease(sample);
			emitted++;
			if (emitted <= 3 || emitted % 250 == 0) {
				unsigned peak = 0;
				for (size_t i = 0; i < got_samples; i++) {
					unsigned v = pcm[i] < 0 ? (unsigned)(-(int)pcm[i]) : (unsigned)pcm[i];
					if (v > peak) peak = v;
				}
				say("hakios: camera: capture mic emitted=%u samples=%zu peak=%u\n", emitted, got_samples, peak);
			}
		} else {
			if (sample) CFRelease(sample);
			say("hakios: camera: capture mic sample error=%d\n", (int)st);
		}
	}
	if (fd >= 0) close(fd);
	return NULL;
}

static void capture_mic_stop_locked(void) {
	if (capture_mic_running) {
		__atomic_store_n(&capture_mic_stop_req, true, __ATOMIC_RELEASE);
		pthread_t t = capture_mic_thread;
		capture_mic_running = false;
		pthread_mutex_unlock(&capture_mic_lock);
		pthread_join(t, NULL);
		pthread_mutex_lock(&capture_mic_lock);
	}
	if (capture_mic_format) {
		CFRelease(capture_mic_format);
		capture_mic_format = NULL;
	}
	capture_mic_output = nil;
	capture_mic_node = nil;
}

static void audio_source_prepare(id self, SEL selector, int orientation, long long settings_id, BOOL no_interruptions, id handler) {
	pthread_mutex_lock(&capture_mic_lock);
	bool ours = (capture_mic_node == self);
	id output = capture_mic_output;
	CMAudioFormatDescriptionRef fmt = capture_mic_format;
	pthread_mutex_unlock(&capture_mic_lock);
	if (ours) {
		if (output && fmt && !((id(*)(id, SEL))objc_msgSend)(output, sel_registerName("liveFormat"))) {
			capture_mic_configure_output(output, fmt);
		}
		if (handler != nil) {
			struct { void *isa; int flags; int reserved; void (*invoke)(void *, CMTime, long long); } *blk = (void *)handler;
			CMClockRef clk = ((CMClockRef(*)(id, SEL))objc_msgSend)(self, sel_registerName("clock"));
			if (!clk) clk = CMClockGetHostTimeClock();
			CMTime now = CMClockGetTime(clk);
			blk->invoke(handler, now, settings_id);
		}
		say("hakios: camera: audio prepare completed immediately settings=%lld\n", settings_id);
		return;
	}
	((void (*)(id, SEL, int, long long, BOOL, id))original_audio_source_prepare)(
	    self, selector, orientation, settings_id, no_interruptions, handler);
}

static BOOL audio_source_stop(id self, SEL selector, id *error) {
	pthread_mutex_lock(&capture_mic_lock);
	bool ours = (capture_mic_node == self);
	if (ours) capture_mic_stop_locked();
	pthread_mutex_unlock(&capture_mic_lock);
	if (ours) {
		if (error) *error = NULL;
		return YES;
	}
	return ((BOOL(*)(id, SEL, id*))original_audio_source_stop)(self, selector, error);
}

static BOOL
audio_source_start(id self, SEL selector, id *error)
{
	BOOL started = ((BOOL (*)(id, SEL, id *))original_audio_source_start)(self, selector, error);
	id made = error != NULL ? *error : NULL;

	if (started || made == NULL || ((long (*)(id, SEL))objc_msgSend)(made, sel_registerName("code")) != ERROR_NO_SUCH_THING) {
		return started;
	}
	if (error != NULL) *error = NULL;
	pthread_mutex_lock(&capture_mic_lock);
	capture_mic_stop_locked();
	AudioStreamBasicDescription asbd = {
		.mSampleRate = 48000.0,
		.mFormatID = kAudioFormatLinearPCM,
		.mFormatFlags = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked,
		.mBytesPerPacket = 2,
		.mFramesPerPacket = 1,
		.mBytesPerFrame = 2,
		.mChannelsPerFrame = 1,
		.mBitsPerChannel = 16,
	};
	OSStatus st = CMAudioFormatDescriptionCreate(NULL, &asbd, 0, NULL, 0, NULL, NULL, &capture_mic_format);
	id output = capture_mic_find_output(self);
	if (st == 0 && capture_mic_format && output) {
		capture_mic_node = self;
		capture_mic_output = output;
		capture_mic_configure_output(output, capture_mic_format);
		__atomic_store_n(&capture_mic_stop_req, false, __ATOMIC_RELEASE);
		if (pthread_create(&capture_mic_thread, NULL, capture_mic_worker, self) == 0) {
			capture_mic_running = true;
		}
	} else {
		say("hakios: camera: audio source fallback init failed st=%d out=%p\n", (int)st, (void *)output);
	}
	pthread_mutex_unlock(&capture_mic_lock);
	return YES;
}

/*
 * A photograph's quality prioritization, "speed" at the most. Asked for "balanced" (Camera.app's) or
 * "quality", the capture device takes a scene for a low-light one whenever a frame was exposed at
 * least as long as the sensor's still image stabilization threshold
 * (-[BWFigVideoCaptureDevice _isLowLightSceneUsingFrameStatisticsByPortType:]) -- a threshold from
 * the sensor's tuning in CameraSetup.plist, 0 for a sensor it has no tuning for, as ours -- and
 * then asks the stream for a bracket of four frames for SIS fusion (captureType 4, BWSISNode), which
 * this port has nothing to fuse with: the photograph never came. With "speed" it asks for one frame
 * (-_resolveStillImageCaptureTypeFromStatisticsByPortType:..., captureType 1), which the stream
 * gives (camera_device.c, StillImageCaptureNow).
 */
static IMP original_quality_prioritization;

/* The optional filter-picker thumbnails require FigColorCubeMetalFilter.
 * Its constructor fails on this GPU, and BWMultiFilterThumbnailNode then
 * dereferences its missing state in prepareForCurrentConfigurationToBecomeLive.
 * An empty parsed sink list makes the graph omit that optional node. */
static IMP original_thumbnail_sinks;
static id thumbnail_sinks(id self, SEL selector)
{
	if (!camera) return ((id (*)(id, SEL))original_thumbnail_sinks)(self,selector);
	static CFArrayRef empty;
	/* shared_vendor's lock is separate: capture graph construction can call here. */
	static pthread_mutex_t lock=PTHREAD_MUTEX_INITIALIZER;
	pthread_mutex_lock(&lock);
	if(!empty) empty=CFArrayCreate(NULL,NULL,0,&kCFTypeArrayCallBacks);
	pthread_mutex_unlock(&lock);
	return (id)empty;
}

/* Opt-in JPEG experiment: only when the diagnostic image carries the marker
 * file does the server match a Camera client that also requests JPEG. The
 * default production path stays HEIC. */
static int still_file_type_marker = -1;

static bool
still_file_type_jpeg_test(void)
{
	int value = __atomic_load_n(&still_file_type_marker, __ATOMIC_ACQUIRE);

	if (value < 0) {
		value = access("/polaris/camera-jpeg-test", F_OK) == 0 ? 1 : 0;
		__atomic_store_n(&still_file_type_marker, value, __ATOMIC_RELEASE);
	}
	return value == 1;
}

static IMP original_still_set_file_type, original_still_file_type_get;

static void
still_file_type(id self, SEL selector, int file_type)
{
	if (still_file_type_jpeg_test() && file_type != 0) {
		static bool said;

		if (!said) {
			said = true;
			say("hakios: camera: still output file type forced JPEG from %d\n", file_type);
		}
		file_type = 0;
	}
	if (original_still_set_file_type != NULL) {
		((void (*)(id, SEL, int))original_still_set_file_type)(self, selector, file_type);
	}
}

static int
still_file_type_get(id self, SEL selector)
{
	int current = original_still_file_type_get != NULL ?
	    ((int (*)(id, SEL))original_still_file_type_get)(self, selector) : 0;

	if (still_file_type_jpeg_test() && current != 0 && original_still_set_file_type != NULL) {
		static bool said;

		if (!said) {
			said = true;
			say("hakios: camera: still output file type forced JPEG from %d\n", current);
		}
		((void (*)(id, SEL, int))original_still_set_file_type)(self, sel_registerName("setOutputFileType:"), 0);
		current = 0;
	}
	return current;
}

static int
quality_prioritization(id self, SEL selector)
{
	int asked = ((int (*)(id, SEL))original_quality_prioritization)(self, selector);
	static bool said;
#ifdef CAMERA_LATENCY_TRACE
	static unsigned traced;

	if (__atomic_fetch_add(&traced, 1, __ATOMIC_RELAXED) < 32) {
		long long settings = ((long long (*)(id, SEL))objc_msgSend)(self, sel_registerName("settingsID"));
		int file_type = ((int (*)(id, SEL))objc_msgSend)(self, sel_registerName("outputFileType"));
		unsigned format = ((unsigned (*)(id, SEL))objc_msgSend)(self, sel_registerName("outputFormat"));
		unsigned width = ((unsigned (*)(id, SEL))objc_msgSend)(self, sel_registerName("outputWidth"));
		unsigned height = ((unsigned (*)(id, SEL))objc_msgSend)(self, sel_registerName("outputHeight"));
		bool thumbnail = ((bool (*)(id, SEL))objc_msgSend)(self, sel_registerName("thumbnailEnabled"));

		say("hakios: camera: still request settings=%lld file=%d format=%u %ux%u thumbnail=%d\n", settings,
		    file_type, format, width, height, thumbnail);
	}
#endif

	if (asked > 1 && !said) {
		said = true;
		say("hakios: mediaserverd: a photograph's quality prioritization %d taken as 1 (speed): one frame, no SIS bracket\n",
		    asked);
	}
	return asked > 1 ? 1 : asked;
}

/*
 * A photograph's noise reduction (BWGNRNode, between the still image coordinator and the photo
 * encoder) is a FigSampleBufferProcessor of the iPhone's, which is handed the picture and never
 * hands one back here: the photograph stopped there, with no error, and the request with it (the
 * shutter's second press asked for nothing more). The picture goes past it to the node's output as
 * it came, as with no noise reduction to do.
 */
static void
gnr_render(id self, SEL selector, void *sample_buffer, id input)
{
	id output = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("output"));
	static bool said;

	(void)selector, (void)input;
	if (!said) {
		said = true;
		say("hakios: mediaserverd: a photograph goes past the noise reduction, which has nothing to do it with here\n");
	}
	if (output != nil) {
		((void (*)(id, SEL, void *))objc_msgSend)(output, sel_registerName("emitSampleBuffer:"), sample_buffer);
	}
}

static bool
is_node(id node, const char *name)
{
	return node != nil && strcmp(object_getClassName(node), name) == 0;
}

/* Classify an output once and keep the answer on the output object itself.
 * emitSampleBuffer: runs for every graph output frame; the old width check
 * skipped the photo checks cheaply, so classify once instead of sending
 * node/connection/input messages on every preview frame. */
enum {
	PHOTO_OUTPUT_OTHER = 1,
	PHOTO_OUTPUT_ENCODER,
	PHOTO_OUTPUT_FEEDS_ENCODER,
};
static char photo_output_kind_key;

static unsigned
photo_output_kind(id output)
{
	id cached, node, connection, input, input_node;
	unsigned kind = PHOTO_OUTPUT_OTHER;

	if (output == nil) {
		return kind;
	}
	cached = objc_getAssociatedObject(output, &photo_output_kind_key);
	if (cached != nil) {
		return (unsigned)(uintptr_t)cached;
	}
	node = ((id (*)(id, SEL))objc_msgSend)(output, sel_registerName("node"));
	if (is_node(node, "BWPhotoEncoderNode")) {
		kind = PHOTO_OUTPUT_ENCODER;
	} else {
		connection = ((id (*)(id, SEL))objc_msgSend)(output, sel_registerName("connection"));
		input = connection != nil ? ((id (*)(id, SEL))objc_msgSend)(connection, sel_registerName("input")) : nil;
		input_node = input != nil ? ((id (*)(id, SEL))objc_msgSend)(input, sel_registerName("node")) : nil;
		if (is_node(input_node, "BWPhotoEncoderNode")) {
			kind = PHOTO_OUTPUT_FEEDS_ENCODER;
		}
	}
	objc_setAssociatedObject(output, &photo_output_kind_key, (id)(uintptr_t)kind, OBJC_ASSOCIATION_ASSIGN);
	return kind;
}

/*
 * Camera's image well otherwise waits for Photos' change observer, which does
 * not refresh it here after a software-encoded photograph is imported. Once a
 * photograph has been encoded, ask Photos' camera-preview-well manager to fetch
 * the newest asset again for a bounded window. One worker is kept for the
 * lifetime of the window; later captures extend the same window and coalesce
 * their wakeups behind the same interval. notify_post's status is checked and
 * repeated failures or a failed worker creation stop the task instead of
 * leaving a background thread that wakes forever.
 */
static const char image_well_name[] = "com.apple.photos.cameraPreviewWell";
static struct camera_photo_refresh image_well_refresh_state;
static uint64_t image_well_window_ticks = 45000000000ULL;
static uint64_t image_well_interval_ticks = 300000000ULL;
static int (*image_well_post)(const char *);
static bool image_well_post_resolved;
static bool image_well_thread_running;
static bool image_well_thread_failure_said;
static pthread_mutex_t image_well_refresh_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t image_well_refresh_wake = PTHREAD_COND_INITIALIZER;
static pthread_once_t camera_runtime_once = PTHREAD_ONCE_INIT;

/* Called from both the initial camera check and shared_vendor()'s late
 * discovery path, so preview budgets and the refresh window are never left
 * zero when the kernel exposes /dev/hakios-camera after mediaserverd started. */
static void
camera_runtime_configure_once(void)
{
	mach_timebase_info_data_t timebase;

	mach_timebase_info(&timebase);
	preview_budget_ticks = 75000000ULL * timebase.denom / timebase.numer;
	/* This is the input to the stitcher. The stitcher still needs its own
	 * render time, particularly during JPEG encoding. Prefer the newer
	 * submitted image when an older one has already spent 80 ms in flight. */
	preview_age_budget_ticks = 80000000ULL * timebase.denom / timebase.numer;
	/* 1 ms is well below the physical sensors' inter-frame interval, and
	 * covers CMTime quantization observed at tens of microseconds. */
	preview_timestamp_tolerance_ticks = 1000000ULL * timebase.denom / timebase.numer;
	image_well_window_ticks = 45000000000ULL * timebase.denom / timebase.numer;
	image_well_interval_ticks = 300000000ULL * timebase.denom / timebase.numer;
	camera_photo_refresh_init(&image_well_refresh_state, image_well_window_ticks, image_well_interval_ticks, 5);
}

static void
camera_runtime_configure(void)
{
	pthread_once(&camera_runtime_once, camera_runtime_configure_once);
}

static struct timespec
ticks_to_relative(uint64_t ticks)
{
	static mach_timebase_info_data_t timebase;
	struct timespec relative;
	uint64_t ns;

	if (timebase.denom == 0) {
		mach_timebase_info(&timebase);
	}
	ns = (uint64_t)((long double)ticks * timebase.numer / timebase.denom);
	relative.tv_sec = (time_t)(ns / 1000000000ULL);
	relative.tv_nsec = (long)(ns % 1000000000ULL);
	if (relative.tv_sec == 0 && relative.tv_nsec == 0) {
		relative.tv_nsec = 1;
	}
	return relative;
}

static void *
image_well_refresh(void *unused)
{
	bool stopped = false;
	bool post_ok_said = false;
	int status = 0;
	unsigned failures = 0;
	unsigned posts = 0;
	unsigned requests = 0;

	(void)unused;
	for (;;) {
		uint64_t wait;
		struct timespec relative;
		bool announce_post = false;

		pthread_mutex_lock(&image_well_refresh_lock);
		uint64_t now = mach_absolute_time();
		/* Probe quickly while the new JPEG is being indexed, then back off
		 * to avoid a sustained Photos workload during live preview. */
		uint64_t remaining = image_well_refresh_state.deadline > now ? image_well_refresh_state.deadline - now : 0;
		image_well_refresh_state.interval_ticks = camera_photo_refresh_interval(
		    remaining, image_well_window_ticks, image_well_interval_ticks);
		if (camera_photo_refresh_due(&image_well_refresh_state, now)) {
			pthread_mutex_unlock(&image_well_refresh_lock);
			status = image_well_post(image_well_name);
			if (status == 0 && !post_ok_said) {
				announce_post = true;
			}
			pthread_mutex_lock(&image_well_refresh_lock);
			if (camera_photo_refresh_result(&image_well_refresh_state, status)) {
				stopped = true;
				failures = image_well_refresh_state.consecutive_failures;
				break;
			}
			pthread_mutex_unlock(&image_well_refresh_lock);
			if (announce_post) {
				post_ok_said = true;
				say("hakios: camera: image-well refresh post accepted\n");
			}
			continue;
		}
		if (!image_well_refresh_state.active) {
			break;
		}
		wait = camera_photo_refresh_wait(&image_well_refresh_state, now);
		if (wait == 0) {
			/* A due post was already ruled out above; do not spin if the
			 * deadline or timer granularity put us here. */
			camera_photo_refresh_cancel(&image_well_refresh_state);
			break;
		}
		relative = ticks_to_relative(wait);
		pthread_cond_timedwait_relative_np(&image_well_refresh_wake, &image_well_refresh_lock, &relative);
		pthread_mutex_unlock(&image_well_refresh_lock);
	}
	posts = image_well_refresh_state.posts;
	requests = image_well_refresh_state.requests;
	image_well_thread_running = false;
	pthread_mutex_unlock(&image_well_refresh_lock);

	if (stopped) {
		say("hakios: camera: image-well refresh stopped after notify_post status %d (%u consecutive failures, %u posts)\n",
		    status, failures, posts);
	}
	if (posts != 0) {
		say("hakios: camera: image-well refresh requested %u times for %u captures\n", posts, requests);
	}
	return NULL;
}

static void
photo_image_well_refresh(void)
{
	pthread_t thread;
	bool start;
	bool degraded = false;
	bool unavailable = false;

	pthread_mutex_lock(&image_well_refresh_lock);
	if (!image_well_post_resolved) {
		void *notify = dlopen("/usr/lib/system/libsystem_notify.dylib", RTLD_LAZY);
		image_well_post = notify != NULL ? dlsym(notify, "notify_post") : dlsym(RTLD_DEFAULT, "notify_post");
		image_well_post_resolved = true;
		unavailable = image_well_post == NULL;
	}
	if (image_well_post == NULL) {
		camera_photo_refresh_cancel(&image_well_refresh_state);
		pthread_mutex_unlock(&image_well_refresh_lock);
		if (unavailable) {
			say("hakios: camera: notify_post unavailable; image-well refresh skipped\n");
		}
		return;
	}
	start = camera_photo_refresh_request(&image_well_refresh_state, mach_absolute_time());
	if (!image_well_thread_running) {
		if (pthread_create(&thread, NULL, image_well_refresh, NULL) == 0) {
			image_well_thread_running = true;
			pthread_detach(thread);
		} else {
			camera_photo_refresh_cancel(&image_well_refresh_state);
			degraded = true;
		}
	} else {
		pthread_cond_signal(&image_well_refresh_wake);
	}
	pthread_mutex_unlock(&image_well_refresh_lock);
	if (start) {
		say("hakios: camera: image-well refresh window started\n");
	}
	if (degraded && !image_well_thread_failure_said) {
		image_well_thread_failure_said = true;
		say("hakios: camera: image-well refresh thread unavailable; thumbnail refresh degraded\n");
	}
}

/*
 * How long a photograph's encoding took, from the picture handed to the photo encoder node to the one
 * it hands on (HEVC in software, see register_hevc_encoder below: the slowest step of a photograph).
 * The stage is identified by the BWPhotoEncoderNode itself, not by pixel width or a non-empty image
 * buffer: smaller photographs, scaled captures and compressed outputs still complete the same node
 * and must trigger the image-well refresh. Timing is kept per encoder node so overlapping captures
 * do not overwrite each other's start time.
 */
static struct camera_photo_encode photo_encodes[CAMERA_PHOTO_ENCODE_SLOTS];
static pthread_mutex_t photo_encodes_lock = PTHREAD_MUTEX_INITIALIZER;

static void
time_photo_encoder(id output, CMSampleBufferRef sample_buffer)
{
	static mach_timebase_info_data_t timebase;
	unsigned kind = photo_output_kind(output);
	CVImageBufferRef image;
	CMFormatDescriptionRef format;
	unsigned format_type = 0;
	id node, connection, input, input_node;
	size_t bytes;
	size_t width = 0, height = 0;
	uint64_t began = 0;

	if (kind == PHOTO_OUTPUT_OTHER) {
		return;
	}
	node = ((id (*)(id, SEL))objc_msgSend)(output, sel_registerName("node"));
	if (kind == PHOTO_OUTPUT_ENCODER && is_node(node, "BWPhotoEncoderNode")) {
		bool timed;
		pthread_mutex_lock(&photo_encodes_lock);
		timed = camera_photo_encode_end(photo_encodes, CAMERA_PHOTO_ENCODE_SLOTS, (const void *)node, &began);
		pthread_mutex_unlock(&photo_encodes_lock);
		if (timed && __atomic_load_n(&photo_encode_inflight, __ATOMIC_ACQUIRE) > 0)
			__atomic_sub_fetch(&photo_encode_inflight, 1, __ATOMIC_RELEASE);
		bytes = sample_buffer != NULL ? CMSampleBufferGetTotalSampleSize(sample_buffer) : 0;
		image = sample_buffer != NULL ? CMSampleBufferGetImageBuffer(sample_buffer) : NULL;
		if (image != NULL) {
			width = CVPixelBufferGetWidth(image);
			height = CVPixelBufferGetHeight(image);
		}
		format = sample_buffer != NULL ? CMSampleBufferGetFormatDescription(sample_buffer) : NULL;
		if (format != NULL) {
			format_type = CMFormatDescriptionGetMediaSubType(format);
		}
		if (timebase.denom == 0) {
			mach_timebase_info(&timebase);
		}
		if (timed) {
			say("hakios: mediaserverd: a photograph of %zux%zu encoded in %.0f ms (node=%p format=%#x bytes=%zu)\n",
			    width, height, (double)(mach_absolute_time() - began) * timebase.numer / timebase.denom / 1e6,
			    (void *)node, format_type, bytes);
		} else {
#ifdef CAMERA_LATENCY_TRACE
			say("hakios: camera: photo encoder node=%p completed without a timing start (format=%#x bytes=%zu)\n",
			    (void *)node, format_type, bytes);
#endif
		}
		photo_image_well_refresh();
		return;
	}
	if (kind == PHOTO_OUTPUT_FEEDS_ENCODER) {
		connection = ((id (*)(id, SEL))objc_msgSend)(output, sel_registerName("connection"));
		input = connection != nil ? ((id (*)(id, SEL))objc_msgSend)(connection, sel_registerName("input")) : nil;
		input_node = input != nil ? ((id (*)(id, SEL))objc_msgSend)(input, sel_registerName("node")) : nil;
		if (is_node(input_node, "BWPhotoEncoderNode")) {
			pthread_mutex_lock(&photo_encodes_lock);
			camera_photo_encode_begin(photo_encodes, CAMERA_PHOTO_ENCODE_SLOTS, (const void *)input_node,
			    mach_absolute_time());
			pthread_mutex_unlock(&photo_encodes_lock);
			__atomic_add_fetch(&photo_encode_inflight, 1, __ATOMIC_RELEASE);
		}
	}
}

/*
 * Passive /dev/hakios-mic PCM tap inside mediaserverd (via __DATA,__interpose):
 * HakiosAudio.driver (loaded in the same mediaserverd process) reads continuous, drop-free
 * 48000 Hz mono int16 PCM from /dev/hakios-mic (0 reads short), whereas BWAudioSourceNode
 * downstream prepends a bogus ~468.75 s silence offset AND drops every 5th AudioUnit callback
 * (causing 9.375 Hz "puttering" silence cliffs + missing 20% of audio).
 * Tapping HakiosAudio.driver's own open/read/close on /dev/hakios-mic preserves 100% of every
 * kernel sample with zero extra kernel opens and zero overhead on unrelated fds; emit_sample_buffer
 * then drains and smoothly resamples (continuous linear phase) into BWAudioSourceNode's format.
 */
#include "camera_audio.h"

#define MIC_TAP_RING 65536u
#define MIC_TAP_OUT_FIFO 16384u
#define MIC_TAP_PKT_SAMPLES 512u
static pthread_mutex_t mic_tap_lock = PTHREAD_MUTEX_INITIALIZER;
static int mic_tap_fd = -1;
static uint32_t mic_tap_epoch;
static int16_t mic_tap_ring[MIC_TAP_RING];
static uint64_t mic_tap_wr, mic_tap_rd, mic_tap_pushed, mic_tap_drained;
static struct camera_audio_resampler mic_tap_resampler;
static uint64_t mic_tap_overflow;
static int16_t mic_tap_out_fifo[MIC_TAP_OUT_FIFO];
static size_t mic_tap_out_count;

static int
mic_tap_open(const char *path, int oflag, ...)
{
	mode_t mode = 0;
	if (oflag & O_CREAT) {
		va_list ap;
		va_start(ap, oflag);
		mode = (mode_t)va_arg(ap, int);
		va_end(ap);
	}
	int fd = (oflag & O_CREAT) ? open(path, oflag, mode) : open(path, oflag);
	if (fd >= 0 && path != NULL && strcmp(path, "/dev/hakios-mic") == 0) {
		pthread_mutex_lock(&mic_tap_lock);
		mic_tap_wr = mic_tap_rd = 0;
		mic_tap_pushed = mic_tap_drained = mic_tap_overflow = 0;
		__atomic_add_fetch(&mic_tap_epoch, 1, __ATOMIC_RELEASE);
		__atomic_store_n(&mic_tap_fd, fd, __ATOMIC_RELEASE);
		pthread_mutex_unlock(&mic_tap_lock);
		say("hakios: camera: mic tap attached to /dev/hakios-mic fd=%d\n", fd);
	}
	return fd;
}

static ssize_t
mic_tap_read(int fd, void *buf, size_t count)
{
	ssize_t r = read(fd, buf, count);
	if (r >= 2 && fd >= 0 && fd == __atomic_load_n(&mic_tap_fd, __ATOMIC_ACQUIRE)) {
		size_t ns = (size_t)r / sizeof(int16_t);
		const int16_t *src = (const int16_t *)buf;
		pthread_mutex_lock(&mic_tap_lock);
		if (fd == __atomic_load_n(&mic_tap_fd, __ATOMIC_RELAXED)) {
			for (size_t i = 0; i < ns; i++) {
				mic_tap_ring[mic_tap_wr & (MIC_TAP_RING - 1)] = src[i];
				mic_tap_wr++;
			}
			mic_tap_pushed += ns;
			/* Only discard on a real ring overrun, never on callback jitter.
			 * Every valid audio callback drains the same stream below. */
			if (mic_tap_wr - mic_tap_rd > MIC_TAP_RING) {
				mic_tap_overflow += mic_tap_wr - mic_tap_rd - MIC_TAP_RING;
				mic_tap_rd = mic_tap_wr - MIC_TAP_RING;
			}
		}
		pthread_mutex_unlock(&mic_tap_lock);
	}
	return r;
}

static int
mic_tap_close(int fd)
{
	if (fd >= 0 && fd == __atomic_load_n(&mic_tap_fd, __ATOMIC_ACQUIRE)) {
		pthread_mutex_lock(&mic_tap_lock);
		if (fd == __atomic_load_n(&mic_tap_fd, __ATOMIC_RELAXED)) {
			__atomic_store_n(&mic_tap_fd, -1, __ATOMIC_RELEASE);
			say("hakios: camera: mic tap detached fd=%d (pushed=%llu drained=%llu overflow=%llu)\n",
			    fd, (unsigned long long)mic_tap_pushed, (unsigned long long)mic_tap_drained, (unsigned long long)mic_tap_overflow);
		}
		pthread_mutex_unlock(&mic_tap_lock);
	}
	return close(fd);
}

#define HAKIOS_DYLD_INTERPOSE(_repl, _orig) \
	__attribute__((used)) static struct { const void *repl; const void *orig; } _interpose_##_orig \
	__attribute__((section("__DATA,__interpose"))) = { (const void *)(uintptr_t)&_repl, (const void *)(uintptr_t)&_orig };

HAKIOS_DYLD_INTERPOSE(mic_tap_open, open)
HAKIOS_DYLD_INTERPOSE(mic_tap_read, read)
HAKIOS_DYLD_INTERPOSE(mic_tap_close, close)

/*
 * A node's output given no sample buffer at all, which no node takes: the session's audio source
 * (-[BWAudioSourceNode _generateSamples]), whose audio unit never started here (see audio_source_start
 * above), fills the silence by a timer with buffers it fails to make and emits them all the same --
 * NULL. Live Photo's staging node added that to an array (-[BWIrisStagingNode renderSampleBuffer:forInput:])
 * and mediaserverd died of the NSInvalidArgumentException, every half a minute with Live Photo on, the
 * preview black for a second each time. A NULL is not passed on.
 */
static void
emit_sample_buffer(id self, SEL selector, CMSampleBufferRef sample_buffer)
{
	static bool said;

	if (sample_buffer == NULL) {
		if (!said) {
			said = true;
			say("hakios: mediaserverd: a node's output was given no sample buffer: not passed on\n");
		}
		return;
	}
	if (camera) {
		id node = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("node"));
		if (is_node(node, "BWAudioSourceNode")) {
			CMItemCount nsamples = CMSampleBufferGetNumSamples(sample_buffer);
			CMTime fpts = CMSampleBufferGetPresentationTimeStamp(sample_buffer);
			CMTime fdur = CMSampleBufferGetDuration(sample_buffer);
			double pts_s = CMTIME_IS_NUMERIC(fpts) ? CMTimeGetSeconds(fpts) : -1.0;
			double dur_s = CMTIME_IS_NUMERIC(fdur) ? CMTimeGetSeconds(fdur) : 0.0;
			/* Re-stamp corrupted Audio HAL buffers (e.g. 20.6M samples / 468.7s / negative PTS)
			 * using our drop-free 48 kHz /dev/hakios-mic PCM tap resampled into fixed 512-sample
			 * (1/2 AAC-LC frame) packets with zero silence insertions and exact lip sync. */
			bool has_tap = (__atomic_load_n(&mic_tap_fd, __ATOMIC_ACQUIRE) >= 0);
			if (has_tap || nsamples > 4096 || dur_s > 0.25 || (CMTIME_IS_NUMERIC(fpts) && pts_s < 0.0)) {
				CMBlockBufferRef blk = CMSampleBufferGetDataBuffer(sample_buffer);
				CMFormatDescriptionRef afd = CMSampleBufferGetFormatDescription(sample_buffer);
				const AudioStreamBasicDescription *asbd = afd ? CMAudioFormatDescriptionGetStreamBasicDescription(afd) : NULL;
				size_t blen = blk ? CMBlockBufferGetDataLength(blk) : 0;
				size_t bpf = (asbd && asbd->mBytesPerFrame > 0) ? (size_t)asbd->mBytesPerFrame : 2;
				int32_t srate = (asbd && asbd->mSampleRate >= 8000.0) ? (int32_t)(asbd->mSampleRate + 0.5) : 48000;
				bool is_float = asbd && (asbd->mFormatFlags & kAudioFormatFlagIsFloat);
				CMItemCount real_samples = (CMItemCount)(blen / bpf);
				static unsigned restamped, dropped_empty, skipped_empty_tap;
				static bool asbd_logged;
				if (asbd && !asbd_logged) {
					asbd_logged = true;
					say("hakios: camera: BWAudioSourceNode ASBD rate=%.0f fmt=%#x flags=%#x ch=%u bits=%u bpf=%u fpp=%u\n",
					    asbd->mSampleRate, (unsigned)asbd->mFormatID, (unsigned)asbd->mFormatFlags,
					    (unsigned)asbd->mChannelsPerFrame, (unsigned)asbd->mBitsPerChannel,
					    (unsigned)asbd->mBytesPerFrame, (unsigned)asbd->mFramesPerPacket);
				}
				if (blk == NULL || afd == NULL || real_samples <= 0) {
					if (++dropped_empty <= 5 || dropped_empty % 200 == 0) {
						say("hakios: camera: dropped empty/invalid BWAudioSourceNode buffer #%u (blk=%p len=%zu samples=%ld pts=%.3f dur=%.4f)\n",
						    dropped_empty, (void *)blk, blen, (long)nsamples, pts_s, dur_s);
					}
					return;
				}

				static pthread_mutex_t ap_lock = PTHREAD_MUTEX_INITIALIZER;
				static CMTime last_audio_end = { 0, 0, 0, 0 };
				static uint32_t seen_epoch;
				static id seen_output;
				CMTime now = CMClockGetTime(CMClockGetHostTimeClock());
				bool oversized = (real_samples > 4096);
				bool tap_attached = (__atomic_load_n(&mic_tap_fd, __ATOMIC_ACQUIRE) >= 0);

				bool tap_format = asbd && asbd->mFormatID == kAudioFormatLinearPCM &&
				    !(asbd->mFormatFlags & kAudioFormatFlagIsNonInterleaved) &&
				    ((asbd->mBitsPerChannel == 16 && !is_float && (bpf == 2 || bpf == 4)) ||
				     (asbd->mBitsPerChannel == 32 && is_float && bpf == 4)) && srate <= 96000;
				if (tap_attached && tap_format) {
					pthread_mutex_lock(&ap_lock);
					int16_t raw_in[4800];
					uint64_t pending_input = 0;
					size_t take = 0;
					pthread_mutex_lock(&mic_tap_lock);
					uint32_t cur_epoch = __atomic_load_n(&mic_tap_epoch, __ATOMIC_RELAXED);
					uint64_t avail = mic_tap_wr - mic_tap_rd;
					pending_input = avail;
					if (avail > 0) {
						take = avail > 4800 ? 4800 : (size_t)avail;
						for (size_t i = 0; i < take; i++) {
							raw_in[i] = mic_tap_ring[(mic_tap_rd + i) & (MIC_TAP_RING - 1)];
						}
						mic_tap_rd += take;
						mic_tap_drained += take;
					}
					pthread_mutex_unlock(&mic_tap_lock);

					if (take == 0) {
						/* Never inject synthetic 0x0000 silence holes when read thread
						 * is simply 1 ms behind; wait cleanly for the real samples. */
						skipped_empty_tap++;
						pthread_mutex_unlock(&ap_lock);
						return;
					}

					/* Drain into fixed-size 512-sample packets (<= 1024 AAC frame size)
					 * with continuous phase interpolation and strictly contiguous PTS. */
					uint8_t pkt_buf[MIC_TAP_PKT_SAMPLES * 4];
					CMSampleBufferRef emit_list[24];
					unsigned emit_n = 0;
					unsigned batch_peak = 0;
					double first_pts_out = 0.0;

					if (seen_epoch != cur_epoch || seen_output != self || mic_tap_resampler.rate != (uint32_t)srate) {
						seen_epoch = cur_epoch;
						seen_output = self;
						mic_tap_resampler = (struct camera_audio_resampler){ .rate = (uint32_t)srate };
						mic_tap_out_count = 0;
						last_audio_end = kCMTimeInvalid;
					}
					/* Integer phase, with the next read supplying the interpolation
					 * endpoint. No duplicated edge sample at each HAL callback. */
					size_t room = MIC_TAP_OUT_FIFO - mic_tap_out_count;
					size_t needed = ((uint64_t)take * srate + 47999) / 48000 + 1;
					if (room < needed) {
						pthread_mutex_unlock(&ap_lock);
						say("hakios: camera: audio FIFO full (%zu samples)\n", mic_tap_out_count);
						return;
					}
					size_t out_n = camera_audio_resample(&mic_tap_resampler, raw_in, take,
					    mic_tap_out_fifo + mic_tap_out_count, room);
					for (size_t i = 0; i < out_n; i++) {
						int32_t value = (int32_t)mic_tap_out_fifo[mic_tap_out_count + i] * 3;
						mic_tap_out_fifo[mic_tap_out_count + i] = (int16_t)(value > 32767 ? 32767 : value < -32768 ? -32768 : value);
					}
					mic_tap_out_count += out_n;
					if (!CMTIME_IS_NUMERIC(last_audio_end)) {
						/* Timestamp the OLDEST sample in this batch, including queued
						 * input. Anchoring every batch to now discards accumulated time. */
						CMTime queued = CMTimeMake((int64_t)pending_input, 48000);
						last_audio_end = CMTimeConvertScale(CMTimeSubtract(now, queued), srate, kCMTimeRoundingMethod_Default);
					}
					while (mic_tap_out_count >= MIC_TAP_PKT_SAMPLES && emit_n < 24) {
						for (size_t i = 0; i < MIC_TAP_PKT_SAMPLES; i++) {
							int16_t sv = mic_tap_out_fifo[i];
							unsigned av = sv < 0 ? (unsigned)(-(int)sv) : (unsigned)sv;
							if (av > batch_peak) batch_peak = av;
							if (bpf == 2) {
								((int16_t *)pkt_buf)[i] = sv;
							} else if (is_float) {
								((float *)pkt_buf)[i] = (float)sv * (1.0f / 32768.0f);
							} else {
								((int16_t *)pkt_buf)[2 * i] = sv;
								((int16_t *)pkt_buf)[2 * i + 1] = sv;
							}
						}
						memmove(mic_tap_out_fifo, mic_tap_out_fifo + MIC_TAP_PKT_SAMPLES,
						    (mic_tap_out_count - MIC_TAP_PKT_SAMPLES) * sizeof(int16_t));
						mic_tap_out_count -= MIC_TAP_PKT_SAMPLES;

						CMTime dur = CMTimeMake((int64_t)MIC_TAP_PKT_SAMPLES, srate);
						CMTime pts = last_audio_end;
						last_audio_end = CMTimeAdd(pts, dur);
						if (emit_n == 0) first_pts_out = CMTimeGetSeconds(pts);

						size_t pkt_bytes = MIC_TAP_PKT_SAMPLES * bpf;
						CMBlockBufferRef pblk = NULL;
						CMSampleBufferRef psb = NULL;
						CMSampleTimingInfo timing = { CMTimeMake(1, srate), pts, kCMTimeInvalid };
						size_t sample_size = bpf;
						OSStatus cst = CMBlockBufferCreateWithMemoryBlock(NULL, NULL, pkt_bytes, NULL, NULL, 0, pkt_bytes, 0, &pblk);
						if (cst == 0 && pblk != NULL) cst = CMBlockBufferReplaceDataBytes(pkt_buf, pblk, 0, pkt_bytes);
						if (cst == 0 && pblk != NULL) {
							cst = CMSampleBufferCreate(NULL, pblk, true, NULL, NULL, afd,
							    (CMItemCount)MIC_TAP_PKT_SAMPLES, 1, &timing, 1, &sample_size, &psb);
						}
						if (pblk) CFRelease(pblk);
						if (cst == 0 && psb != NULL) {
							emit_list[emit_n++] = psb;
						} else if (psb) {
							CFRelease(psb);
						}
					}
					for (unsigned k = 0; k < emit_n; k++) {
						if (++restamped <= 6 || restamped % 400 == 0) {
							say("hakios: camera: audio tap pkt #%u (%u samples @ %d Hz, batch=%u skip=%u pk=%u pending=%llu, pts=%.3f->%.3f)\n",
							    restamped, MIC_TAP_PKT_SAMPLES, srate, emit_n, skipped_empty_tap, batch_peak, (unsigned long long)pending_input, pts_s, first_pts_out);
						}
						time_photo_encoder(self, emit_list[k]);
						((void (*)(id, SEL, CMSampleBufferRef))original_emit_sample_buffer)(self, selector, emit_list[k]);
						CFRelease(emit_list[k]);
					}
					pthread_mutex_unlock(&ap_lock);
					return;
				}

				/* Fallback if mic tap wasn't attached: slice at most 1 hardware callback (~21.3 ms) */
				CMBlockBufferRef out_blk = blk;
				CMBlockBufferRef sliced_blk = NULL;
				CMItemCount chunk_samples = real_samples;
				unsigned tail_peak = 0;
				if (oversized && bpf <= 8) {
					CMItemCount single_cb = (CMItemCount)(((int64_t)srate * 1024 + 24000) / 48000);
					if (single_cb < 256) single_cb = 256;
					if (single_cb > real_samples) single_cb = real_samples;
					chunk_samples = single_cb;
					size_t chunk_bytes = (size_t)chunk_samples * bpf;
					uint8_t *pcm = (uint8_t *)malloc(chunk_bytes);
					if (pcm == NULL) return;
					OSStatus cst = CMBlockBufferCopyDataBytes(blk, blen - chunk_bytes, chunk_bytes, pcm);
					if (cst == 0 && bpf == 2) {
						int16_t *s16 = (int16_t *)pcm;
						for (CMItemCount i = 0; i < chunk_samples; i++) {
							int32_t v = (int32_t)s16[i] * 3;
							s16[i] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
							unsigned av = s16[i] < 0 ? (unsigned)(-(int)s16[i]) : (unsigned)s16[i];
							if (av > tail_peak) tail_peak = av;
						}
					}
					if (cst == 0) {
						cst = CMBlockBufferCreateWithMemoryBlock(NULL, NULL, chunk_bytes, NULL, NULL, 0, chunk_bytes, 0, &sliced_blk);
						if (cst == 0 && sliced_blk != NULL) {
							cst = CMBlockBufferReplaceDataBytes(pcm, sliced_blk, 0, chunk_bytes);
						}
					}
					free(pcm);
					if (cst != 0 || sliced_blk == NULL) {
						if (sliced_blk) CFRelease(sliced_blk);
						return;
					}
					out_blk = sliced_blk;
				}

				pthread_mutex_lock(&ap_lock);
				CMTime dur = CMTimeMake(chunk_samples, srate);
				CMTime pts = CMTimeConvertScale(CMTimeSubtract(now, dur), srate, kCMTimeRoundingMethod_Default);
				if (CMTIME_IS_NUMERIC(last_audio_end) && last_audio_end.timescale == srate) {
					double gap = CMTimeGetSeconds(CMTimeSubtract(pts, last_audio_end));
					if (gap < 0.50 && gap > -0.50) pts = last_audio_end;
				}
				last_audio_end = CMTimeAdd(pts, dur);
				pthread_mutex_unlock(&ap_lock);

				CMSampleTimingInfo timing = { CMTimeMake(1, srate), pts, kCMTimeInvalid };
				size_t sample_size = bpf;
				CMSampleBufferRef fixed = NULL;
				OSStatus st = CMSampleBufferCreate(NULL, out_blk, true, NULL, NULL, afd,
				    chunk_samples, 1, &timing, 1, &sample_size, &fixed);
				if (sliced_blk) CFRelease(sliced_blk);
				if (st == 0 && fixed != NULL) {
					if (++restamped <= 5 || restamped % 200 == 0) {
						say("hakios: camera: re-stamped BWAudioSourceNode #%u (%ld/%ld samples @ %d Hz, tap=0 pk=%u, pts=%.3f->%.3f)\n",
						    restamped, (long)chunk_samples, (long)real_samples, srate, tail_peak, pts_s, CMTimeGetSeconds(pts));
					}
					time_photo_encoder(self, fixed);
					((void (*)(id, SEL, CMSampleBufferRef))original_emit_sample_buffer)(self, selector, fixed);
					CFRelease(fixed);
					return;
				}
				if (fixed) CFRelease(fixed);
				return;
			}
		}
	}
#if defined(POLARIS_CAMERA_TRACE) || defined(CAMERA_LATENCY_TRACE)
	if(camera) {
		id node=((id (*)(id,SEL))objc_msgSend)(self,sel_registerName("node"));
		const char *name=node?object_getClassName(node):NULL;
		CVImageBufferRef image=CMSampleBufferGetImageBuffer(sample_buffer);
		CMFormatDescriptionRef sfd=CMSampleBufferGetFormatDescription(sample_buffer);
		size_t iw=image?CVPixelBufferGetWidth(image):0,ih=image?CVPixelBufferGetHeight(image):0;
		unsigned ifmt=image?CVPixelBufferGetPixelFormatType(image):0;
		unsigned stype=sfd?CMFormatDescriptionGetMediaSubType(sfd):0;
		static char seen[128][96];static unsigned count;
		static pthread_mutex_t lock=PTHREAD_MUTEX_INITIALIZER;
		char key[96];snprintf(key,sizeof(key),"%s|%zu|%zu|%#x|%#x",name?name:"?",iw,ih,ifmt,stype);
		bool first=name!=NULL;
		pthread_mutex_lock(&lock);
		for(unsigned i=0;i<count;i++)if(!strcmp(key,seen[i])){first=false;break;}
		if(first&&count<128)snprintf(seen[count++],sizeof(seen[0]),"%s",key);else if(first)first=false;
		pthread_mutex_unlock(&lock);
		if(first)say("hakios: camera: graph output %s image=%zux%zu format=%#x subtype=%#x\n",name,iw,ih,ifmt,stype);
#ifdef CAMERA_LATENCY_TRACE
		if(video_recording_active&&name){
			static struct { const void *out; const char *name; unsigned count; } flows[48];static unsigned nflows;
			unsigned idx=0;for(;idx<nflows;idx++)if(flows[idx].out==self)break;
			if(idx==nflows&&nflows<48){flows[nflows].out=self;flows[nflows].name=name;flows[nflows].count=0;idx=nflows++;}
			if(idx<48){unsigned c=++flows[idx].count;if(c<=2||c%60==0){
				CMTime fpts=CMSampleBufferGetPresentationTimeStamp(sample_buffer);
				CMTime fdur=CMSampleBufferGetDuration(sample_buffer);
				say("hakios: camera: graph flow out=%p %s count=%u image=%zux%zu subtype=%#x pts=%.3f dur=%.4f uptime=%.3f\n",self,name,c,iw,ih,stype,CMTIME_IS_NUMERIC(fpts)?CMTimeGetSeconds(fpts):-1.0,CMTIME_IS_NUMERIC(fdur)?CMTimeGetSeconds(fdur):-1.0,video_uptime());}}
		}
#endif
	}
#endif
	time_photo_encoder(self, sample_buffer);
	((void (*)(id, SEL, CMSampleBufferRef))original_emit_sample_buffer)(self, selector, sample_buffer);
}

/*
 * The photograph's encoder. Camera.app asks for HEIC -- HEVC inside a HEIF file, which CMPhoto makes
 * through VideoToolbox -- and VideoToolbox here has no HEVC encoder but the iPhone's hardware ones
 * (com.apple.videotoolbox.videoencoder.hevc and .hevc.gva, behind its AVE): the photo encoder node
 * failed with kVTCouldNotFindVideoEncoderErr (-12908). Apple's software HEVC codec is in the system
 * all the same, VCPHEVC.videocodec, whose decoder VideoToolbox takes here for every HEIC picture (see
 * the top), and there is an encoder in it, HEVCVideoEncoder_CreateInstance, that Darwin never registers:
 * the codec's VCPHEVCRegisterEncoder is an empty function. It is registered here, as the codec
 * registers its decoder (VTRegisterVideoDecoderWithInfo, not hardware accelerated).
 */
static void
register_hevc_encoder(void)
{
	void *codec = dlopen("/System/Library/VideoCodecs/VCPHEVC.videocodec", RTLD_NOW | RTLD_LOCAL);
	void *vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_NOW | RTLD_GLOBAL);
	void *create = codec != NULL ? dlsym(codec, "HEVCVideoEncoder_CreateInstance") : NULL;
	int (*register_encoder)(uint32_t, CFDictionaryRef, void *) = vt != NULL ? dlsym(vt, "VTRegisterVideoEncoderWithInfo") : NULL;
	CFStringRef *id_key = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_EncoderID") : NULL;
	CFStringRef *name_key = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_EncoderName") : NULL;
	CFStringRef *hardware_key = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_IsHardwareAccelerated") : NULL;
	int status;

	if (create == NULL || register_encoder == NULL || id_key == NULL || name_key == NULL || hardware_key == NULL) {
		say("hakios: mediaserverd: no software HEVC encoder to register (%s)\n", codec == NULL ? "no VCPHEVC.videocodec" :
		    create == NULL ? "no HEVCVideoEncoder_CreateInstance" : "VideoToolbox without VTRegisterVideoEncoderWithInfo");
		return;
	}
	const void *keys[] = { *id_key, *name_key, *hardware_key };
	const void *values[] = { CFSTR("com.apple.videotoolbox.videoencoder.hevc.vcp"), CFSTR("HEVC (VCPHEVC, software)"),
		kCFBooleanFalse };
	CFDictionaryRef info = CFDictionaryCreate(NULL, keys, values, 3, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);

	status = register_encoder('hvc1', info, create);
	CFRelease(info);
	say("hakios: mediaserverd: the software HEVC encoder of VCPHEVC.videocodec registered for 'hvc1' (%d)\n", status);
#ifdef CAMERA_VIDEO_TRACE
	{
		/* OSStatus VTCopyVideoEncoderList(CFDictionaryRef options, CFArrayRef *encodersOut).
		 * Used by earlier diagnostics with a wrong signature (third argument), which
		 * crashed mediaserverd every five seconds. */
		int (*copy_list)(CFDictionaryRef, CFArrayRef *) = dlsym(vt, "VTCopyVideoEncoderList");
		CFArrayRef list = NULL;
		int list_status = copy_list != NULL ? copy_list(NULL, &list) : -1;
		say("hakios: mediaserverd: video encoder list status=%d count=%ld\n", list_status,
		    list != NULL ? (long)CFArrayGetCount(list) : -1L);
		if (list != NULL) {
			for (CFIndex i = 0; i < CFArrayGetCount(list) && i < 16; i++) {
				CFStringRef description = CFCopyDescription(CFArrayGetValueAtIndex(list, i));
				char b[700] = "";
				if (description != NULL) {
					CFStringGetCString(description, b, sizeof(b), kCFStringEncodingUTF8);
					CFRelease(description);
				}
				for (char *p = b; *p; p++) if (*p == '\n' || *p == '\r' || *p == '\t') *p = ' ';
				say("hakios: mediaserverd: video encoder[%ld]=%s\n", (long)i, b);
			}
			CFRelease(list);
		}
	}
#endif
}

struct method_spec {
	const char *selector, *types;
	IMP imp;
};

static Class
make_class(const char *name, const struct method_spec *methods, size_t count)
{
	Class cls = objc_allocateClassPair(objc_getClass("NSObject"), name, 0);

	for (size_t i = 0; i < count; i++) {
		class_addMethod(cls, sel_registerName(methods[i].selector), methods[i].imp, methods[i].types);
	}
	objc_registerClassPair(cls);
	return cls;
}

static void
flashlight_classes(void)
{
	static const struct method_spec vendor[] = {
		{ "registerClientWithPID:clientDescription:clientPriority:canStealFromClientsWithSamePriority:"
		  "deviceSharingWithOtherClientsAllowed:deviceAvailabilityChangedHandler:", "i@:i@iBB@", (IMP)flashlight_register },
		{ "copyDeviceForClient:informClientWhenDeviceAvailableAgain:error:", "@@:iB^i", (IMP)flashlight_copy_device },
		{ "copyStreamForFlashlightWithPosition:deviceType:forDevice:", "@@:ii@", (IMP)flashlight_copy_stream },
		{ "takeBackDevice:forClient:informClientWhenDeviceAvailableAgain:", "v@:@iB", (IMP)flashlight_take_back },
		{ "activeDeviceEquals:", "B@:@", (IMP)flashlight_active_equals },
	}, stream[] = {
		{ "supportedProperties", "@@:", (IMP)flashlight_stream_properties },
		{ "setProperty:value:", "i@:@@", (IMP)flashlight_stream_set },
	};

	vendor_class = make_class("HakiosFlashlightVendor", vendor, sizeof(vendor) / sizeof(vendor[0]));
	device_class = make_class("HakiosFlashlightDevice", NULL, 0);
	stream_class = make_class("HakiosFlashlightStream", stream, sizeof(stream) / sizeof(stream[0]));
}

/*
 * The class methods replaced, each as soon as its class exists. `expected` is the unslid address
 * of the code in Darwin userland 16.5 (20F66): a method that is not what it was is left alone. `original`, where
 * there is one, keeps what was there (the vendor's: given as it is wherever there is one, and where
 * there is none, ours only with the kernel's camera or flashlight).
 */
static BOOL video_speed_over_quality(id self, SEL selector)
{
	(void)self; (void)selector;
	return YES;
}

/*
 * Video recording encoder.
 *
 * The only video encoder this phone has is VCPHEVC's software HEVC reference encoder, which takes
 * 1.7-2.3 s per 720p frame; with it recording lagged seconds behind and dropped almost everything.
 * Camera frames arrive here as NV12 (420f) pixel buffers; they are encoded with the small built-in
 * H.264 Baseline encoder (camera_h264.h: all-IDR Intra_16x16, 4 slices, ~15 ms/frame on the host) and
 * the resulting avc1 sample is emitted directly to this node's output. VideoToolbox is not involved.
 */
static IMP original_video_compressor_render;
static cam_h264_t *video_h264;
static int video_h264_w, video_h264_h;
static CMFormatDescriptionRef video_h264_format;
static pthread_mutex_t video_h264_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned video_h264_frames, video_h264_bytes, video_h264_failures;

#define VIDEO_H264_QP_INIT 24
#define VIDEO_H264_QP_MIN  20
#define VIDEO_H264_QP_MAX  34
#define VIDEO_H264_SLICES  4
static int video_h264_qp = VIDEO_H264_QP_INIT;

static double
video_h264_ms(uint64_t from, uint64_t to)
{
	static mach_timebase_info_data_t timebase;
	if (!timebase.denom) mach_timebase_info(&timebase);
	return (double)(to - from) * timebase.numer / timebase.denom / 1e6;
}

static void
video_h264_reset_locked(void)
{
	if (video_h264 != NULL) { cam_h264_destroy(video_h264); video_h264 = NULL; }
	if (video_h264_format != NULL) { CFRelease(video_h264_format); video_h264_format = NULL; }
	video_h264_w = video_h264_h = 0;
}

static int
video_h264_prepare_locked(int w, int h)
{
	CFDataRef avcc;
	CFMutableDictionaryRef atoms, ext;
	OSStatus st;
	int cfglen = 0;
	const uint8_t *cfg;

	if (video_h264 != NULL && video_h264_w == w && video_h264_h == h) return 0;
	video_h264_reset_locked();
	video_h264_qp = VIDEO_H264_QP_INIT;
	video_h264 = cam_h264_create(w, h, video_h264_qp, VIDEO_H264_SLICES);
	if (video_h264 == NULL) return -1;
	/* Enable H.264 in-loop deblocking in the slice header (zero encoder cost on all-IDR,
	 * eliminates visible 16x16 macroblock boundary squares on playback). */
	video_h264->deblock = 1;
	cfg = cam_h264_avcc_config(video_h264, &cfglen);
	avcc = CFDataCreate(kCFAllocatorDefault, cfg, cfglen);
	atoms = CFDictionaryCreateMutable(kCFAllocatorDefault, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	CFDictionarySetValue(atoms, CFSTR("avcC"), avcc);
	ext = CFDictionaryCreateMutable(kCFAllocatorDefault, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	CFDictionarySetValue(ext, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms, atoms);
	st = CMVideoFormatDescriptionCreate(kCFAllocatorDefault, kCMVideoCodecType_H264, w, h, ext, &video_h264_format);
	CFRelease(ext); CFRelease(atoms); CFRelease(avcc);
	if (st != 0 || video_h264_format == NULL) { video_h264_reset_locked(); return -1; }
	video_h264_w = w; video_h264_h = h;
	say("hakios: camera: video h264 encoder ready %dx%d qp=%d slices=%d avcc=%d\n", w, h, video_h264_qp, VIDEO_H264_SLICES, cfglen);
	return 0;
}

/* Encode one sample and emit the avc1 result. Returns 1 if the sample was emitted. */
static int
video_h264_encode_sample(id self, CMSampleBufferRef sample)
{
	CVImageBufferRef image = CMSampleBufferGetImageBuffer(sample);
	int w, h, ok = 0, len = -1;
	size_t ys, uvs, ph0, ph1;
	const uint8_t *y, *uv;
	uint64_t t0, t1;

	if (image == NULL || CVPixelBufferGetPixelFormatType(image) != '420f' || CVPixelBufferGetPlaneCount(image) < 2)
		return 0;
	w = (int)CVPixelBufferGetWidth(image);
	h = (int)CVPixelBufferGetHeight(image);
	if (w < 32 || h < 32 || w > 4096 || h > 4096 || (w & 1) || (h & 1)) return 0;
	if (CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) return 0;
	y = CVPixelBufferGetBaseAddressOfPlane(image, 0);
	uv = CVPixelBufferGetBaseAddressOfPlane(image, 1);
	ys = CVPixelBufferGetBytesPerRowOfPlane(image, 0);
	uvs = CVPixelBufferGetBytesPerRowOfPlane(image, 1);
	ph0 = CVPixelBufferGetHeightOfPlane(image, 0);
	ph1 = CVPixelBufferGetHeightOfPlane(image, 1);
	if (y != NULL && uv != NULL && (int)ph0 >= h && (int)ph1 >= h / 2 && ys >= (size_t)w && uvs >= (size_t)w) {
		pthread_mutex_lock(&video_h264_lock);
		if (video_h264_prepare_locked(w, h) == 0) {
			t0 = mach_absolute_time();
			len = cam_h264_encode(video_h264, y, (int)ys, uv, (int)uvs);
			t1 = mach_absolute_time();
			if (len > 0) {
				const uint8_t *data = cam_h264_frame(video_h264, NULL);
				CMBlockBufferRef block = NULL;
				if (CMBlockBufferCreateWithMemoryBlock(kCFAllocatorDefault, NULL, (size_t)len, kCFAllocatorDefault,
				    NULL, 0, (size_t)len, kCMBlockBufferAssureMemoryNowFlag, &block) == 0 && block != NULL &&
				    CMBlockBufferReplaceDataBytes(data, block, 0, (size_t)len) == 0) {
					CMTime pts = CMSampleBufferGetPresentationTimeStamp(sample);
					CMTime dur = CMSampleBufferGetDuration(sample);
					CMSampleTimingInfo timing;
					CMSampleBufferRef out = NULL;
					size_t sample_size = (size_t)len;
					if (!CMTIME_IS_NUMERIC(pts) || CMTIME_IS_INDEFINITE(pts))
						pts = CMSampleBufferGetOutputPresentationTimeStamp(sample);
					static CMTime prev_video_pts = { 0, 0, 0, 0 };
					if (!CMTIME_IS_NUMERIC(dur) || CMTIME_IS_INDEFINITE(dur) || dur.value <= 0) {
						dur = CMTimeMake(1, 30);
						if (CMTIME_IS_NUMERIC(pts) && CMTIME_IS_NUMERIC(prev_video_pts)) {
							double dt = CMTimeGetSeconds(CMTimeSubtract(pts, prev_video_pts));
							if (dt >= 0.015 && dt <= 0.12) {
								dur = CMTimeMake((int64_t)(dt * 600.0 + 0.5), 600);
							}
						}
					}
					if (CMTIME_IS_NUMERIC(pts)) prev_video_pts = pts;
					memset(&timing, 0, sizeof(timing));
					timing.duration = dur;
					timing.presentationTimeStamp = pts;
					timing.decodeTimeStamp = kCMTimeInvalid;
					if (CMSampleBufferCreate(kCFAllocatorDefault, block, true, NULL, NULL, video_h264_format, 1, 1,
					    &timing, 1, &sample_size, &out) == 0 && out != NULL) {
						id output;
						CMSetAttachment(out, kCMSampleAttachmentKey_NotSync, kCFBooleanFalse, kCMAttachmentMode_ShouldPropagate);
						CMSetAttachment(out, kCMSampleAttachmentKey_DependsOnOthers, kCFBooleanFalse, kCMAttachmentMode_ShouldPropagate);
						output = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("output"));
						if (output != nil)
							((void (*)(id, SEL, CMSampleBufferRef))objc_msgSend)(output, sel_registerName("emitSampleBuffer:"), out);
						CFRelease(out);
						ok = 1;
					}
				}
				if (block != NULL) CFRelease(block);
			}
			if (ok) {
				unsigned n = ++video_h264_frames;
				video_h264_bytes += (unsigned)len;
				/* Smooth per-frame adaptive QP rate control:
				 * Target ~55 KB/frame (~13.2 Mbps) at 720p, ~90 KB/frame (~21.6 Mbps) at 1080p. */
				int target = (w * h >= 1920 * 1080) ? 90000 : (w * h >= 1280 * 720) ? 55000 : 30000;
				int next_qp = video_h264_qp;
				if (len > target * 3 / 2) next_qp += 2;
				else if (len > target * 6 / 5) next_qp += 1;
				else if (len < target * 7 / 10) next_qp -= 1;
				if (next_qp < VIDEO_H264_QP_MIN) next_qp = VIDEO_H264_QP_MIN;
				if (next_qp > VIDEO_H264_QP_MAX) next_qp = VIDEO_H264_QP_MAX;
				if (next_qp != video_h264_qp) {
					video_h264_qp = next_qp;
					cam_h264_set_qp(video_h264, video_h264_qp);
				}
				if (n <= 3 || n % 30 == 0)
					say("hakios: camera: video h264 frame=%u qp=%d bytes=%d encode=%.1f ms total_bytes=%u\n",
					    n, video_h264_qp, len, video_h264_ms(t0, t1), video_h264_bytes);
			} else {
				video_h264_failures++;
				if (video_h264_failures <= 5)
					say("hakios: camera: video h264 encode failed (%d) frame=%u len=%d\n", video_h264_failures, video_h264_frames + 1, len);
			}
		}
		pthread_mutex_unlock(&video_h264_lock);
	}
	CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
	return ok;
}

static void
video_compressor_render(id self, SEL selector, CMSampleBufferRef sample, id input)
{
	/* Only drop severely backed-up video frames (>500 ms stale) after recording has
	 * emitted its first frame, so the sink never starves or stalls the stop button. */
	if (camera && sample && video_h264_frames > 0 && CMSampleBufferGetImageBuffer(sample)) {
		CMTime pts = CMSampleBufferGetPresentationTimeStamp(sample);
		if (CMTIME_IS_NUMERIC(pts) && CMTimeCompare(pts, kCMTimeZero) >= 0) {
			uint64_t newest = __atomic_load_n(&preview_latest_time, __ATOMIC_ACQUIRE);
			uint64_t captured = CMClockConvertHostTimeToSystemUnits(pts), now = mach_absolute_time();
			static mach_timebase_info_data_t tb;
			if (!tb.denom) mach_timebase_info(&tb);
			uint64_t budget = (uint64_t)(500e6 * tb.denom / tb.numer);
			if (camera_preview_stale(newest, captured, now, budget, budget, preview_timestamp_tolerance_ticks)) {
				static unsigned skipped;
				if (++skipped < 4 || skipped % 60 == 0) say("hakios: camera: stale video input skipped=%u\n", skipped);
				return;
			}
		}
	}
#ifdef CAMERA_LATENCY_TRACE
	{
		static unsigned total_calls;
		unsigned call = ++total_calls;
		if (!video_recording_active && (call <= 3 || call % 300 == 0)) {
			CMFormatDescriptionRef idle_fd = sample ? CMSampleBufferGetFormatDescription(sample) : NULL;
			say("hakios: camera: video compressor idle call=%u sample=%p media=%#x uptime=%.3f\n", call, sample,
			    idle_fd ? CMFormatDescriptionGetMediaType(idle_fd) : 0, video_uptime());
		}
		if (video_recording_active) {
			uint64_t now = mach_absolute_time();
			CMFormatDescriptionRef fd = sample ? CMSampleBufferGetFormatDescription(sample) : NULL;
			CVImageBufferRef image = sample ? CMSampleBufferGetImageBuffer(sample) : NULL;
			CMBlockBufferRef block = sample ? CMSampleBufferGetDataBuffer(sample) : NULL;
			unsigned n = ++video_compressor_frames;
			if (n == 1) {
				video_compressor_first = now;
				say("hakios: camera: video compressor first args sample=%p input=%p inputClass=%s sampleType=%lu expectedType=%lu\n",sample,input,input?object_getClassName(input):"nil",sample?(unsigned long)CFGetTypeID(sample):0UL,(unsigned long)CMSampleBufferGetTypeID());
				say("hakios: camera: video compressor first frame sample=%p image=%zux%zu format=%#x media=%#x subtype=%#x samples=%zu data=%zu start_delay=%.1f ms uptime=%.3f\n",
				    sample,
				    image ? CVPixelBufferGetWidth(image) : 0, image ? CVPixelBufferGetHeight(image) : 0,
				    image ? CVPixelBufferGetPixelFormatType(image) : 0,
				    fd ? CMFormatDescriptionGetMediaType(fd) : 0, fd ? CMFormatDescriptionGetMediaSubType(fd) : 0,
				    sample ? CMSampleBufferGetNumSamples(sample) : 0, block ? CMBlockBufferGetDataLength(block) : 0,
				    video_elapsed_ms(video_compressor_first, now), video_uptime());
			} else if (n <= 3 || n % 30 == 0) {
				say("hakios: camera: video compressor frame=%u interval=%.1f since_first=%.1f uptime=%.3f\n",
				    n, video_elapsed_ms(video_compressor_last, now), video_elapsed_ms(video_compressor_first, now), video_uptime());
			}
			video_compressor_last = now;
		}
	}
#endif
	if (sample != NULL && video_h264_encode_sample(self, sample))
		return;
	((void (*)(id, SEL, CMSampleBufferRef, id))original_video_compressor_render)(self, selector, sample, input);
}

static IMP original_pxfer_render;

struct pxfer_job {
	struct pxfer_plan plan;
	uint32_t strips;
};

static void
pxfer_apply_strip(void *ctx, size_t idx)
{
	struct pxfer_job *j = (struct pxfer_job *)ctx;
	uint32_t h = j->plan.dst_h;
	/* Round strip height UP to an even row count so consecutive strips meet
	 * seamlessly on NV12 chroma boundaries (no unwritten 2-row green gaps!). */
	uint32_t rows = (((h + j->strips - 1) / j->strips) + 1u) & ~1u;
	uint32_t r0 = (uint32_t)idx * rows;
	uint32_t r1 = r0 + rows;
	if (r1 > h) r1 = h;
	if (r0 < r1) pxfer_run_slice(&j->plan, r0, r1);
}

static void
pxfer_node_render(id self, SEL selector, CMSampleBufferRef sample, id input)
{
	if (!camera || sample == NULL) {
		((void (*)(id, SEL, CMSampleBufferRef, id))original_pxfer_render)(self, selector, sample, input);
		return;
	}
	CVImageBufferRef src_pb = CMSampleBufferGetImageBuffer(sample);
	if (src_pb == NULL) {
		((void (*)(id, SEL, CMSampleBufferRef, id))original_pxfer_render)(self, selector, sample, input);
		return;
	}
	uint32_t src_pf = CVPixelBufferGetPixelFormatType(src_pb);
	if (src_pf != 0x34323066 && src_pf != 0x34323076) {
		((void (*)(id, SEL, CMSampleBufferRef, id))original_pxfer_render)(self, selector, sample, input);
		return;
	}
	id out_obj = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("output"));
	id pool = out_obj != nil ? ((id (*)(id, SEL))objc_msgSend)(out_obj, sel_registerName("livePixelBufferPool")) : nil;
	if (pool == nil) {
		((void (*)(id, SEL, CMSampleBufferRef, id))original_pxfer_render)(self, selector, sample, input);
		return;
	}
	CVPixelBufferRef dst_pb = ((CVPixelBufferRef (*)(id, SEL))objc_msgSend)(pool, sel_registerName("newPixelBuffer"));
	if (dst_pb == NULL) {
		/* Pool exhausted: drop cleanly rather than stalling the graph. */
		return;
	}
	uint32_t dst_pf = CVPixelBufferGetPixelFormatType(dst_pb);
	bool dst_bgra = (dst_pf == 0x42475241);
	if (!dst_bgra && dst_pf != src_pf) {
		CVPixelBufferRelease(dst_pb);
		((void (*)(id, SEL, CMSampleBufferRef, id))original_pxfer_render)(self, selector, sample, input);
		return;
	}
	uint32_t sw = (uint32_t)CVPixelBufferGetWidth(src_pb);
	uint32_t sh = (uint32_t)CVPixelBufferGetHeight(src_pb);
	uint32_t dw = (uint32_t)CVPixelBufferGetWidth(dst_pb);
	uint32_t dh = (uint32_t)CVPixelBufferGetHeight(dst_pb);
	if (sw < 2 || sh < 2 || dw < 2 || dh < 2 || (sw & 1) || (sh & 1) || (dw & 1) || (dh & 1)) {
		CVPixelBufferRelease(dst_pb);
		((void (*)(id, SEL, CMSampleBufferRef, id))original_pxfer_render)(self, selector, sample, input);
		return;
	}
	int rot = ((int (*)(id, SEL))objc_msgSend)(self, sel_registerName("rotationDegrees"));
	rot = ((rot % 360) + 360) % 360;
	if (rot != 0 && rot != 90 && rot != 180 && rot != 270) {
		CVPixelBufferRelease(dst_pb);
		((void (*)(id, SEL, CMSampleBufferRef, id))original_pxfer_render)(self, selector, sample, input);
		return;
	}
	bool fh = ((BOOL (*)(id, SEL))objc_msgSend)(self, sel_registerName("flipHorizontal")) != NO;
	bool fv = ((BOOL (*)(id, SEL))objc_msgSend)(self, sel_registerName("flipVertical")) != NO;
	int crop_mode = ((int (*)(id, SEL))objc_msgSend)(self, sel_registerName("cropMode"));
	typedef struct { double x, y, w, h; } pxfer_rect_t;
	pxfer_rect_t icrop = ((pxfer_rect_t (*)(id, SEL))objc_msgSend)(
	    self, sel_registerName("inputCropRect"));
	bool has_icrop = (icrop.w > 0.01 && icrop.h > 0.01 && (icrop.w < 0.999 || icrop.h < 0.999 || icrop.x > 0.001 || icrop.y > 0.001));

	CVPixelBufferLockBaseAddress(src_pb, kCVPixelBufferLock_ReadOnly);
	CVPixelBufferLockBaseAddress(dst_pb, 0);
	struct pxfer_job job;
	memset(&job, 0, sizeof(job));
	job.plan.src_y = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(src_pb, 0);
	job.plan.src_uv = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(src_pb, 1);
	job.plan.src_y_stride = CVPixelBufferGetBytesPerRowOfPlane(src_pb, 0);
	job.plan.src_uv_stride = CVPixelBufferGetBytesPerRowOfPlane(src_pb, 1);
	job.plan.src_w = sw;
	job.plan.src_h = sh;
	job.plan.dst_y = dst_bgra ? (uint8_t *)CVPixelBufferGetBaseAddress(dst_pb)
	                          : (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(dst_pb, 0);
	job.plan.dst_uv = dst_bgra ? NULL : (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(dst_pb, 1);
	job.plan.dst_y_stride = dst_bgra ? CVPixelBufferGetBytesPerRow(dst_pb)
	                                 : CVPixelBufferGetBytesPerRowOfPlane(dst_pb, 0);
	job.plan.dst_uv_stride = dst_bgra ? 0 : CVPixelBufferGetBytesPerRowOfPlane(dst_pb, 1);
	job.plan.dst_w = dw;
	job.plan.dst_h = dh;
	job.plan.rot_deg = rot;
	job.plan.flip_h = fh;
	job.plan.flip_v = fv;
	job.plan.dst_bgra = dst_bgra;
	job.plan.src_video_range = (src_pf == 0x34323076);
	pxfer_resolve_crop(&job.plan, crop_mode, has_icrop, icrop.x, icrop.y, icrop.w, icrop.h);

	bool ok = job.plan.src_y != NULL && job.plan.src_uv != NULL && job.plan.dst_y != NULL &&
	          (dst_bgra || job.plan.dst_uv != NULL);
	if (ok) {
		if ((uint64_t)dw * dh >= 640ULL * 480ULL) {
			job.strips = 8;
			dispatch_apply_f(job.strips, dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0),
			    &job, pxfer_apply_strip);
		} else {
			pxfer_run_slice(&job.plan, 0, dh);
		}
	}
	CVPixelBufferUnlockBaseAddress(dst_pb, 0);
	CVPixelBufferUnlockBaseAddress(src_pb, kCVPixelBufferLock_ReadOnly);
	if (!ok) {
		CVPixelBufferRelease(dst_pb);
		((void (*)(id, SEL, CMSampleBufferRef, id))original_pxfer_render)(self, selector, sample, input);
		return;
	}

	CVBufferPropagateAttachments(src_pb, dst_pb);
	CMVideoFormatDescriptionRef out_fd = NULL;
	CMSampleBufferRef out_sb = NULL;
	CMSampleTimingInfo timing;
	if (CMSampleBufferGetSampleTimingInfo(sample, 0, &timing) != 0) {
		timing.duration = CMSampleBufferGetDuration(sample);
		timing.presentationTimeStamp = CMSampleBufferGetPresentationTimeStamp(sample);
		timing.decodeTimeStamp = CMSampleBufferGetDecodeTimeStamp(sample);
	}
	OSStatus st = CMVideoFormatDescriptionCreateForImageBuffer(NULL, dst_pb, &out_fd);
	if (st == 0 && out_fd != NULL) {
		st = CMSampleBufferCreateReadyWithImageBuffer(NULL, dst_pb, out_fd, &timing, &out_sb);
	}
	if (out_fd != NULL) CFRelease(out_fd);
	if (st == 0 && out_sb != NULL) {
		CMPropagateAttachments(sample, out_sb);
		((void (*)(id, SEL, CMSampleBufferRef))objc_msgSend)(out_obj, sel_registerName("emitSampleBuffer:"), out_sb);
		CFRelease(out_sb);
		CVPixelBufferRelease(dst_pb);
		static uint64_t px_count;
		uint64_t n = __atomic_add_fetch(&px_count, 1, __ATOMIC_RELAXED);
		if (n == 1 || n % 300 == 0) {
			say("hakios: camera: pxfer-fast #%llu %ux%u->%ux%u rot=%d fh=%d fv=%d crop=%d bgra=%d\n",
			    (unsigned long long)n, sw, sh, dw, dh, rot, fh ? 1 : 0, fv ? 1 : 0, crop_mode, dst_bgra ? 1 : 0);
		}
		return;
	}
	if (out_sb != NULL) CFRelease(out_sb);
	CVPixelBufferRelease(dst_pb);
	((void (*)(id, SEL, CMSampleBufferRef, id))original_pxfer_render)(self, selector, sample, input);
}

static struct replacement {
	const char *class_name, *selector;
	uintptr_t expected;
	IMP replacement, *original;
	bool instance;                  /* an instance method, not a class method */
	bool done;
	const char *encoding;
} replacements[] = {
	{ "BWCoreImageFilterRenderer", "prewarmPortraitFilterVersion:semanticStyleFilters:", 0x1a2115c0cUL,
	  (IMP)prewarm_portrait_filter, NULL, false, false },
	{ "BWFigCaptureDeviceVendor", "sharedCaptureDeviceVendor", 0x1a1ef0d04UL,
	  (IMP)shared_vendor, &original_shared_vendor, false, false },
	{ "BWAudioSourceNode", "start:", 0x1a1eefa18UL, (IMP)audio_source_start, &original_audio_source_start, true, false },
	{ "BWAudioSourceNode", "stop:", 0x1a1f4dc70UL, (IMP)audio_source_stop, &original_audio_source_stop, true, false, "B24@0:8^@16" },
	{ "BWAudioSourceNode", "prepareToStartRecordingWithOrientation:recordingSettingsID:prefersNoInterruptionsByRingtonesAndAlerts:completionHandler:", 0x1a2120118UL,
	  (IMP)audio_source_prepare, &original_audio_source_prepare, true, false, "v40@0:8i16q20B28@?32" },
	{ "FigCaptureStillImageSettings", "setFlashMode:", 0x1a2002aa8UL,
	  (IMP)still_flash_mode, &original_still_flash_mode, true, false, "v20@0:8i16" },
	{ "FigCaptureStillImageSettings", "flashMode", 0x1a1edcad8UL,
	  (IMP)still_flash_get, &original_still_flash_get, true, false, "i16@0:8" },
	{ "BWFigVideoCaptureDevice", "hasFlash", 0x1a1f53584UL,
	  (IMP)bw_device_has_flash, NULL, true, false, "B16@0:8" },
	{ "BWFigVideoCaptureDevice", "isFlashScene", 0x1a214da58UL,
	  (IMP)bw_device_is_flash_scene, NULL, true, false, "B16@0:8" },
	{ "FigVideoCaptureConnectionConfiguration", "videoStabilizationMethod", 0x1a1e99ef8UL,
	  (IMP)video_stabilization_method, NULL, true, false },
	{ "FigVideoCaptureConnectionConfiguration", "videoStabilizationType", 0x1a20d8f48UL,
	  (IMP)video_stabilization_type, NULL, true, false },
	{ "FigCaptureStillImageSettings", "qualityPrioritization", 0x1a1f533dcUL,
	  (IMP)quality_prioritization, &original_quality_prioritization, true, false },
	{ "FigCaptureStillImageSettings", "setOutputFileType:", 0x1a1edc150UL,
	  (IMP)still_file_type, &original_still_set_file_type, true, false, "v20@0:8i16" },
	{ "FigCaptureStillImageSettings", "outputFileType", 0x1a1ebdcd0UL,
	  (IMP)still_file_type_get, &original_still_file_type_get, true, false, "i16@0:8" },
	{ "FigCaptureSessionParsedConfiguration", "videoThumbnailSinkConfigurations", 0x1a1f41c54UL,
	  (IMP)thumbnail_sinks, &original_thumbnail_sinks, true, false },
	{ "BWGNRNode", "renderSampleBuffer:forInput:", 0x1a1ec83b8UL, (IMP)gnr_render, NULL, true, false },
	{ "BWNodeOutput", "emitSampleBuffer:", 0x1a1ea37e0UL, (IMP)emit_sample_buffer, &original_emit_sample_buffer, true, false },
	{ "BWPreviewStitcherNode", "renderSampleBuffer:forInput:", 0x1a1fcee34UL,
	  (IMP)preview_render, &original_preview_render, true, false, "v32@0:8^{opaqueCMSampleBuffer=}16@24" },
	{ "BWPixelTransferNode", "renderSampleBuffer:forInput:", 0x1a1ea6d4cUL,
	  (IMP)pxfer_node_render, &original_pxfer_render, true, false, "v32@0:8^{opaqueCMSampleBuffer=}16@24" },
	{ "BWVideoCompressorNode", "prioritizeEncodingSpeedOverQuality", 0x1a20ef6acUL,
	  (IMP)video_speed_over_quality, NULL, true, false, "B16@0:8" },
	{ "BWVideoCompressorNode", "renderSampleBuffer:forInput:", 0x1a20edb8cUL,
	  (IMP)video_compressor_render, &original_video_compressor_render, true, false, "v32@0:8^{opaqueCMSampleBuffer=}16@24" },
#ifdef CAMERA_VIDEO_TRACE
#ifdef CAMERA_LATENCY_TRACE
	{ "BWVideoCompressorNode", "handleDroppedSample:forInput:", 0x1a20ef0bcUL,
	  (IMP)video_compressor_drop, &original_video_compressor_drop, true, false, "v32@0:8@16@24" },
	{ "BWQuickTimeMovieFileSinkNode", "renderSampleBuffer:forInput:", 0x1a1fe75e8UL,
	  (IMP)video_sink_render, &original_video_sink_render, true, false, "v32@0:8^{opaqueCMSampleBuffer=}16@24" },
	{ "BWQuickTimeMovieFileSinkNode", "handleDroppedSample:forInput:", 0x1a1fe9b0cUL,
	  (IMP)video_sink_drop, &original_video_sink_drop, true, false, "v32@0:8@16@24" },
	{ "BWQuickTimeMovieFileSinkNode", "didReachEndOfDataForInput:", 0x1a1f46ef4UL,
	  (IMP)video_sink_end, &original_video_sink_end, true, false, "v24@0:8@16" },
	{ "BWFigCaptureSession", "fileWriter:startedRecordingForSettings:writerPipelineIndex:", 0x1a2092008UL,
	  (IMP)video_started, &original_video_started, true, false, "v40@0:8@16@24Q32" },
	{ "BWFigCaptureSession", "fileWriter:writerPipelineIndex:stoppedRecordingForSettings:withError:thumbnailSurface:irisMovieInfo:debugMetadataSidecarFileURL:recordingSucceeded:", 0x1a2092358UL,
	  (IMP)video_stopped, &original_video_stopped, true, false, "v72@0:8@16Q24@32i40^{__IOSurface=}44@52@60B68" },
	{ "BWFigCaptureSession", "fileCoordinator:stoppedBeforeStartedRecordingForSettings:pendingIrisMovieInfos:errorCode:", 0x1a2091b30UL,
	  (IMP)video_stopped_before_start, &original_video_stopped_before_start, true, false, "v44@0:8@16@24@32i40" },
	{ "BWVideoCompressorNode", "prepareForCurrentConfigurationToBecomeLive", 0x1a1f20af0UL,
	  (IMP)video_compressor_prepare, &original_compressor_prepare, true, false, "v16@0:8" },
	{ "BWVideoCompressorNode", "makeCurrentConfigurationLive", 0x1a20eda90UL,
	  (IMP)video_compressor_live, &original_compressor_live, true, false, "v16@0:8" },
	{ "BWVideoCompressorNode", "configurationWithID:updatedFormat:didBecomeLiveForInput:", 0x1a1f450fcUL,
	  (IMP)video_compressor_format, &original_compressor_format, true, false, "v40@0:8q16@24@32" },
	{ "BWVideoCompressorNode", "initWithCompressionSettings:overCaptureEnabled:maxVideoFrameRate:delayedCompressorCleanupEnabled:maxLossyCompressionLevel:", 0x1a1f599a8UL,
	  (IMP)video_compressor_init, &original_compressor_init, true, false, "@40@0:8@16B24f28B32i36" },
	{ "BWQuickTimeMovieFileSinkNode", "prepareForCurrentConfigurationToBecomeLive", 0x1a1f2f890UL,
	  (IMP)video_sink_prepare, &original_sink_prepare, true, false, "v16@0:8" },
	{ "BWQuickTimeMovieFileSinkNode", "configurationWithID:updatedFormat:didBecomeLiveForInput:", 0x1a1f81dc8UL,
	  (IMP)video_sink_live, &original_sink_live, true, false, "v40@0:8q16@24@32" },
#endif
#endif
};

static void
image_added(__unused const struct mach_header *header, __unused intptr_t image_slide)
{
	for (size_t i = 0; i < sizeof(replacements) / sizeof(replacements[0]); i++) {
		struct replacement *r = &replacements[i];
		Class cls;
		Method method;
		IMP original;

		if (r->done || (cls = objc_getClass(r->class_name)) == NULL) {
			continue;
		}
		r->done = true;
		method = r->instance ? class_getInstanceMethod(cls, sel_registerName(r->selector)) :
		    class_getClassMethod(cls, sel_registerName(r->selector));
		original = method ? method_getImplementation(method) : NULL;
		if (r->encoding && method && strcmp(method_getTypeEncoding(method), r->encoding) != 0) {
			say("hakios: camera: %s preview method encoding differs; left alone\n", r->class_name);
			continue;
		}
		if (original == NULL || (uintptr_t)original != r->expected + slide) {
			say("hakios: %c[%s %s]: found %#lx, expected %#lx; left alone\n", r->instance ? '-' : '+', r->class_name,
			    r->selector,
			    original ? (uintptr_t)original - slide : 0, r->expected);
			continue;
		}
		if (r->original != NULL) {
			*r->original = original;
		}
		method_setImplementation(method, r->replacement);
		say("hakios: mediaserverd: %c[%s %s] replaced\n", r->instance ? '-' : '+', r->class_name, r->selector);
	}
}

__attribute__((constructor))
static void
hakios_media_init(void)
{
	const char *name = getprogname();
	size_t length = 0;

	if (name == NULL || strcmp(name, "mediaserverd") != 0) {
		return;
	}
	slide = (uintptr_t)_dyld_get_shared_cache_range(&length) - CACHE_BASE;
	torch = open("/dev/hakios-torch", O_WRONLY);
	camera = access("/dev/hakios-camera", F_OK) == 0;
	if (torch >= 0) {
		flashlight_classes();
		say("hakios: mediaserverd: the kernel has a flashlight (/dev/hakios-torch)\n");
	}
	if (camera) {
		camera_runtime_configure();
		say("hakios: mediaserverd: the kernel has a camera (/dev/hakios-camera)\n");
		register_hevc_encoder();
	}
	_dyld_register_func_for_add_image(image_added);         /* also called for every image already there */
}
