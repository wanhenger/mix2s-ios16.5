/*
 * The phone's cameras as Darwin's capture stack wants them: a FigCaptureDevice with two FigCaptureStreams,
 * the wide camera as the back camera and the front one as the front camera, made for mediaserverd's
 * BWFigCaptureDeviceVendor in place of the device Apple's H10ISP.mediacapture makes of the iPhone's ISP
 * (part of libhakios.media.dylib; inject_media.c gives the vendor our device's create function when
 * the kernel has a camera: cam=5).
 *
 * Both are CoreMedia "derived objects" (CMDerivedObjectCreate): a table of functions for the base
 * class (properties) and one for the device or stream class, as H10ISP's are laid out in Darwin userland 16.5:
 *   device  RequestStreams, RelinquishStreams (and a processing session and Pearl calibration, not here)
 *   stream  Start, Stop, AddAttachmentsToSampleBuffer
 * A stream's frames go to the capture graph through the blocks it is given in its property
 * "VideoOutputHandlers" ({ output: { PixelBufferHandler: ^(CVPixelBufferRef, CMTime) } }), for the
 * outputs "VideoOutputConfigurations" describes (the graph's own buffer pools) and "VideoOutputsEnabled"
 * switches on. A frame: read from the kernel's /dev/hakios-camera (RAW10), made into a picture by
 * camera_isp.c (exposure, white balance kept to the sensor's reference lights, the colour matrix and
 * lens shading of the camera's own tuning, gamma, zoom), one pixel buffer for each output, with the
 * metadata the graph keeps its frame statistics and its zoom by. The kernel gives one sensor's frames
 * at a time: a stream that starts stops the other's frames and has the kernel change sensors.
 *
 * The formats the streams offer are named as the iPhone X's cameras' are in CMCapture's
 * D22/AVCaptureSession.plist (FigCaptureStreamFormats, by the sensor sizes and frame rates the plist
 * matches them by), so that their AVCaptureDevice formats and session presets resolve: the pictures
 * are scaled from the sensor's frames to whatever size is asked for.
 *
 * The shutter: StillImageCaptureNow asks for one frame of the whole sensor on the StillImage output
 * (the time machine's TimeMachineSuspendNow/ResumeNow are taken and ignored). Focus, where there is
 * a lens motor (the wide camera's): by contrast, continuous, and on the window a tap gives (af_frame()).
 *
 * Everything asked of the device and the streams that is not answered here is said in mediaserverd's
 * log ("hakios: camera: ..."), once per property.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <IOSurface/IOSurfaceRef.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "camera_isp.h"
#include "camera_quicklook.h"

void hakios_camera_say(const char *format, ...) __attribute__((format(printf, 1, 2)));
void hakios_camera_preview_submitted(uint64_t capture_time);
bool hakios_camera_photo_encoding(void);

void
hakios_camera_say(const char *format, ...)
{
	char line[400];
	va_list ap;
	int n = snprintf(line, sizeof(line), "hakios: camera: ");

	va_start(ap, format);
	n += vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 2) {
		n = sizeof(line) - 2;
	}
	line[n++] = '\n';
	write(2, line, (size_t)n);
}
#define say hakios_camera_say

/* ---- CoreMedia's derived objects, as Darwin userland 16.5 lays them out ---------------------------------------- */

typedef struct OpaqueCMBaseObject *CMBaseObjectRef;
typedef const void *CMBaseClassID;

struct base_class {
	uint64_t        version;
	uint64_t        storage_size;
	Boolean         (*equal)(CMBaseObjectRef, CMBaseObjectRef);
	OSStatus        (*invalidate)(CMBaseObjectRef);
	void            (*finalize)(CMBaseObjectRef);
	CFStringRef     (*copy_debug_description)(CMBaseObjectRef);
	OSStatus        (*copy_property)(CMBaseObjectRef, CFStringRef, CFAllocatorRef, void *);
	OSStatus        (*set_property)(CMBaseObjectRef, CFStringRef, CFTypeRef);
	OSStatus        (*notification_barrier)(CMBaseObjectRef);
	const void *    protocols;
	const void *    reserved;
};
struct device_class {
	uint64_t        version;                /* 3 */
	void *          processing_session_create;
	OSStatus        (*request_streams)(CMBaseObjectRef, CFArrayRef, CFDictionaryRef);
	OSStatus        (*relinquish_streams)(CMBaseObjectRef, CFArrayRef, CFDictionaryRef);
	void *          pearl_calibration;
};
struct stream_class {
	uint64_t        version;                /* 2 */
	OSStatus        (*start)(CMBaseObjectRef);
	OSStatus        (*stop)(CMBaseObjectRef);
	OSStatus        (*add_attachments)(CMBaseObjectRef, CMSampleBufferRef, CFDictionaryRef);
};
struct vtable {
	const void *    reserved;
	const struct base_class *base;
	const void *    derived;
};

#define ERR_PARAM               (-12780)
#define ERR_NOT_AVAILABLE       (-12783)
#define ERR_UNSUPPORTED         (-12782)

static OSStatus (*derived_create)(CFAllocatorRef, const struct vtable *, CMBaseClassID, CMBaseObjectRef *);
static void *(*derived_storage)(CMBaseObjectRef);
static CMBaseClassID (*device_class_id)(void);
static CMBaseClassID (*stream_class_id)(void);
static CFStringRef port_back;           /* kFigCapturePortType_BackFacingCamera */
static CFStringRef port_front;          /* kFigCapturePortType_FrontFacingCamera */
static CFStringRef port_tele;           /* kFigCapturePortType_BackFacingTelephotoCamera */

/*
 * The frames' metadata: what H10ISP's stream attaches to every frame (a dictionary under
 * kFigCaptureSampleBufferAttachmentKey_MetadataDictionary, through the stream's
 * AddAttachmentsToSampleBuffer when the graph defers it), and what the capture device keeps its frame
 * statistics of. -[BWFrameStatisticsByPortType updateWithFrameMetadata:updateFocusDistance:] counts
 * a frame only for a buffer that has it, and -[BWFigVideoCaptureDevice
 * _stillImageCaptureInProgressSubstateForFrameStatisticsByPortType:...] puts a standard photograph
 * off until more than four frames have been counted (then only while AFStatus is 2, a coarse focus
 * scan): without it the shutter's capture was put off on every frame (the retry in
 * _updateStateUsingVideoSampleBuffer:fromCaptureStream:), for ever, and StillImageCaptureNow never
 * came. The dictionary goes on the pixel buffer too, and mutable, as the ISP's does: FigImageControl_Focus
 * (the device's camera controls, on every frame once the sample buffer has metadata) reads it from
 * the pixel buffer with no check that it is there -- CFDictionaryGetValue(NULL, ...): mediaserverd
 * died of SIGSEGV -- and adds its own keys to it. The keys are CoreMedia's; the values come from the
 * frame's header and our ISP's levels, in Apple's units where they are known (the exposure in seconds,
 * gains with 256 for 1x); lux and SNR are rough.
 */
enum {
	MD_PORT, MD_PTS, MD_EXPOSURE, MD_AGC, MD_ISP_DGAIN, MD_SENSOR_DGAIN, MD_ISO_BASE, MD_FRAME_RATE, MD_LUX, MD_SNR,
	MD_AF_STATUS, MD_FOCUSING, MD_AE_STABLE, MD_AE_LOCKED, MD_AWB_STABLE, MD_AWB_LOCKED, MD_AF_LOCKED, MD_ZOOM, MD_KEYS
};
static const char *const md_names[MD_KEYS] = {
	"kFigCaptureStreamMetadata_PortType", "kFigCaptureSampleBufferAttachmentKey_OriginalPresentationTimeStamp",
	"kFigCaptureStreamMetadata_ExposureTime", "kFigCaptureStreamMetadata_AGC", "kFigCaptureStreamMetadata_ispDGain",
	"kFigCaptureStreamMetadata_sensorDGain", "kFigCaptureStreamMetadata_ISOBase", "kFigCaptureStreamMetadata_CurrentFrameRate",
	"kFigCaptureStreamMetadata_LuxLevel", "kFigCaptureStreamMetadata_NormalizedSNR", "kFigCaptureStreamMetadata_AFStatus",
	"kFigCaptureStreamMetadata_FocusingMethod", "kFigCaptureStreamMetadata_AEStable", "kFigCaptureStreamMetadata_AELocked",
	"kFigCaptureStreamMetadata_AWBStable", "kFigCaptureStreamMetadata_AWBLocked", "kFigCaptureStreamMetadata_AFLocked",
	"kFigCaptureStreamMetadata_ZoomFactor",
};
static CFStringRef md_key[MD_KEYS];
static CFStringRef md_attachment;       /* kFigCaptureSampleBufferAttachmentKey_MetadataDictionary */

static bool
find_functions(void)
{
	CFStringRef *port;

	derived_create = dlsym(RTLD_DEFAULT, "CMDerivedObjectCreate");
	derived_storage = dlsym(RTLD_DEFAULT, "CMBaseObjectGetDerivedStorage");
	device_class_id = dlsym(RTLD_DEFAULT, "FigCaptureDeviceGetClassID");
	stream_class_id = dlsym(RTLD_DEFAULT, "FigCaptureStreamGetClassID");
	port = dlsym(RTLD_DEFAULT, "kFigCapturePortType_BackFacingCamera");
	port_back = port != NULL ? *port : NULL;
	port = dlsym(RTLD_DEFAULT, "kFigCapturePortType_FrontFacingCamera");
	port_front = port != NULL ? *port : NULL;
	port = dlsym(RTLD_DEFAULT, "kFigCapturePortType_BackFacingTelephotoCamera");
	port_tele = port != NULL ? *port : NULL;
	port = dlsym(RTLD_DEFAULT, "kFigCaptureSampleBufferAttachmentKey_MetadataDictionary");
	md_attachment = port != NULL ? *port : NULL;
	for (int i = 0; i < MD_KEYS; i++) {
		port = dlsym(RTLD_DEFAULT, md_names[i]);
		md_key[i] = port != NULL ? *port : NULL;
		if (md_key[i] == NULL) {
			say("%s is not there: the frames' metadata go without it", md_names[i]);
		}
	}
	if (md_attachment == NULL || md_key[MD_PORT] == NULL) {
		say("kFigCaptureSampleBufferAttachmentKey_MetadataDictionary or the port's key is not there: frames without "
		    "metadata, and the shutter will wait for ever");
		md_attachment = NULL;
	}
	if (derived_create == NULL || derived_storage == NULL || device_class_id == NULL || stream_class_id == NULL || port_back == NULL ||
	    port_front == NULL) {
		say("CoreMedia's or CMCapture's functions are not there: no camera");
		return false;
	}
	return true;
}

/* ---- what is asked and not answered: said once per name ------------------------------------------- */

static CFMutableSetRef said_names;
static pthread_mutex_t said_lock = PTHREAD_MUTEX_INITIALIZER;

static void
say_value(const char *what, CFStringRef key, CFTypeRef value)
{
	char name[160] = "?", text[300] = "";

	CFStringGetCString(key, name, sizeof(name), kCFStringEncodingUTF8);
	if (value != NULL) {
		CFStringRef d = CFCopyDescription(value);

		CFStringGetCString(d, text, sizeof(text), kCFStringEncodingUTF8);
		CFRelease(d);
		for (char *c = text; *c; c++) {
			*c = *c == '\n' ? ' ' : *c;
		}
	}
	say("%s %s%s%s", what, name, value ? " = " : "", text);
}

static void
say_once(const char *what, CFStringRef key, CFTypeRef value)
{
	CFStringRef tag = CFStringCreateWithFormat(NULL, NULL, CFSTR("%s %@"), what, key);

	pthread_mutex_lock(&said_lock);
	if (said_names == NULL) {
		said_names = CFSetCreateMutable(NULL, 0, &kCFTypeSetCallBacks);
	}
	bool first = !CFSetContainsValue(said_names, tag);

	CFSetAddValue(said_names, tag);
	pthread_mutex_unlock(&said_lock);
	CFRelease(tag);
	if (first) {
		say_value(what, key, value);
	}
}

/* ---- numbers and dictionaries ---------------------------------------------------------------------- */

static CFNumberRef
number_i(int64_t v)
{
	return CFNumberCreate(NULL, kCFNumberSInt64Type, &v);
}

static CFNumberRef
number_f(double v)
{
	return CFNumberCreate(NULL, kCFNumberDoubleType, &v);
}

static void
put(CFMutableDictionaryRef d, const char *key, CFTypeRef value)
{
	CFStringRef k = CFStringCreateWithCString(NULL, key, kCFStringEncodingUTF8);

	CFDictionarySetValue(d, k, value);
	CFRelease(k);
	CFRelease(value);
}

static CFDictionaryRef
new_dict(void)
{
	return CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
}

static bool
key_is(CFStringRef key, const char *name)
{
	char buffer[128];

	return CFStringGetCString(key, buffer, sizeof(buffer), kCFStringEncodingUTF8) && strcmp(buffer, name) == 0;
}

/* CMCaptureCore's FigCaptureFlashMode is a string, unlike AVCaptureFlashMode.
 * The still request may override the stream's preview flash setting. */
static bool
flash_mode_value(CFTypeRef value,int32_t *mode)
{
	if (value && CFGetTypeID(value)==CFNumberGetTypeID()) {
		int32_t n=-1; CFNumberGetValue(value,kCFNumberSInt32Type,&n);
		if(n<0 || n>2)return false; *mode=n; return true;
	}
	if(!value || CFGetTypeID(value)!=CFStringGetTypeID())return false;
	if(key_is(value,"ForceFlashOff"))*mode=0;
	else if(key_is(value,"ForceFlashOn"))*mode=1;
	else if(key_is(value,"Auto") || key_is(value,"AutoFlash"))*mode=2;
	else return false;
	return true;
}

/* The native still settings carry flash selection even when the stream never
 * receives a FlashMode property. Consumed by this process's still request. */
static int native_flash_mode = -1;
static volatile int active_camera_sensor = 1;
static volatile int active_camera_dark_scene = 0;

void hakios_camera_photo_flash_mode(int mode) {
	if(mode>=0 && mode<=2)__atomic_store_n(&native_flash_mode,mode,__ATOMIC_RELEASE);
}
bool hakios_camera_has_flash(void) {
	int s = __atomic_load_n(&active_camera_sensor, __ATOMIC_ACQUIRE);
	return s == 1 || s == 3;
}
bool hakios_camera_is_dark_scene(void) {
	return hakios_camera_has_flash() && __atomic_load_n(&active_camera_dark_scene, __ATOMIC_ACQUIRE) != 0;
}

/* ---- what the device and the stream say they have ---------------------------------------------------- */

/*
 * The capture stack asks only for the properties an object lists in its "SupportedPropertiesDictionary"
 * ({ name: { PropertyType, ReadWriteStatus } }). Listed here: what is answered, and what is taken
 * (and, for now, mostly not acted on) without failing the graph that sets it.
 */
struct prop {
	const char *name, *type, *access;
};

static const struct prop stream_props[] = {
	{ "PortType", "String", "ReadOnly" }, { "UniqueID", "String", "ReadOnly" }, { "NonLocalizedName", "String", "ReadOnly" },
	{ "SupportedFormatsArray", "Collection", "ReadOnly" }, { "FocalLength", "Number", "ReadOnly" },
	{ "LensFNumber", "Number", "ReadOnly" }, { "PixelSize", "Number", "ReadOnly" },
	{ "MaxZoomFactor", "Number", "ReadOnly" }, { "SupportedColorSpaces", "Collection", "ReadOnly" },
	{ "HasAutoFocusPositionSensor", "Boolean", "ReadOnly" }, { "Clock", "Clock", "ReadOnly" },
	{ "FormatIndex", "Number", "ReadWrite" }, { "MinimumFrameRate", "Number", "ReadWrite" }, { "MaximumFrameRate", "Number", "ReadWrite" },
	{ "MaximumAllowedFrameRate", "Number", "ReadWrite" }, { "VideoOutputConfigurations", "Collection", "ReadWrite" },
	{ "VideoOutputsEnabled", "Collection", "ReadWrite" }, { "VideoOutputHandlers", "Collection", "WriteOnly" },
	{ "DeferAdditionOfAttachments", "Boolean", "ReadWrite" }, { "TorchLevel", "Number", "ReadWrite" },
	{ "HighCurrentTorchEnabled", "Boolean", "ReadWrite" }, { "ColorSpace", "Number", "ReadWrite" }, { "ZoomFactor", "Number", "ReadWrite" },
	{ "ExposureBias", "Number", "ReadWrite" }, { "DeviceOrientation", "Number", "ReadWrite" }, { "FlashMode", "String", "ReadWrite" },
	{ "StillImageCaptureNow", "Collection", "WriteOnly" }, { "LockAENow", "Boolean", "WriteOnly" }, { "UnlockAENow", "Boolean", "WriteOnly" },
	{ "LockAWBNow", "Boolean", "WriteOnly" }, { "UnlockAWBNow", "Boolean", "WriteOnly" }, { "MaxIntegrationTime", "Number", "ReadWrite" },
	{ "AEMaxGain", "Number", "ReadWrite" }, { "AEMinGain", "Number", "ReadWrite" }, { "FaceDetectionEnabled", "Boolean", "ReadWrite" },
	{ "VideoRecordingInProgress", "Boolean", "ReadWrite" }, { "MemoryPoolID", "Number", "ReadWrite" },
	{ "ChromaNoiseReductionEnabled", "Boolean", "ReadWrite" }, { "TemporalNoiseReductionEnabled", "Boolean", "ReadWrite" },
	{ "MultipleOutputSupportEnabled", "Boolean", "ReadWrite" }, { "VideoOutputsColorInfo", "Collection", "ReadWrite" },
	{ "RegionOfInterestForCameraControls", "Collection", "ReadWrite" }, { "AEMeteringMode", "Number", "ReadWrite" },
	{ "MaxFrameCoalescingDuration", "Number", "ReadWrite" }, { "LimitAERange", "Boolean", "ReadWrite" },
	{ "TimeMachineSuspendNow", "Boolean", "WriteOnly" }, { "TimeMachineResumeNow", "Boolean", "WriteOnly" },
	/* focus (the wide camera's lens motor; see af_frame()) */
	{ "AutoFocusNow", "Collection", "WriteOnly" }, { "ContinuousAutoFocusNow", "Collection", "WriteOnly" },
	{ "FocusNow", "Collection", "WriteOnly" }, { "PeakTrackingFocusNow", "Collection", "WriteOnly" },
	{ "LockAFNow", "Boolean", "WriteOnly" }, { "ManualFocusNow", "Collection", "WriteOnly" },
	{ "AFWindowParams", "Collection", "ReadWrite" }, { "AutoFocusMode", "Number", "ReadWrite" },
}, device_props[] = {
	{ "StreamArray", "Collection", "ReadOnly" }, { "Clock", "Clock", "ReadOnly" }, { "ClientIsActive", "Boolean", "ReadWrite" },
	{ "SupportedSynchronizedStreamsGroups", "Collection", "ReadOnly" }, { "MemoryPoolID", "Number", "ReadWrite" },
};

static CFDictionaryRef
supported(const struct prop *p, size_t n)
{
	CFMutableDictionaryRef all = (CFMutableDictionaryRef)new_dict();

	for (size_t i = 0; i < n; i++) {
		CFMutableDictionaryRef one = (CFMutableDictionaryRef)new_dict();

		put(one, "PropertyType", CFStringCreateWithCString(NULL, p[i].type, kCFStringEncodingUTF8));
		put(one, "ReadWriteStatus", CFStringCreateWithCString(NULL, p[i].access, kCFStringEncodingUTF8));
		put(all, p[i].name, one);
	}
	return all;
}

/* ---- the formats ----------------------------------------------------------------------------------- */

#define PF_420F         0x34323066      /* '420f' */
#define PF_420V         0x34323076      /* '420v' */
#define PF_BGRA         0x42475241      /* 'BGRA' */

static CFDictionaryRef
output_info(int width, int height)
{
	CFMutableDictionaryRef o = (CFMutableDictionaryRef)new_dict();
	CFNumberRef pf[3] = { number_i(PF_420F), number_i(PF_420V), number_i(PF_BGRA) };
	CFArrayRef pfs = CFArrayCreate(NULL, (const void **)pf, 3, &kCFTypeArrayCallBacks);

	for (int i = 0; i < 3; i++) {
		CFRelease(pf[i]);
	}
	put(o, "SupportedPixelFormats", pfs);
	put(o, "NativeWidth", number_i(width));
	put(o, "NativeHeight", number_i(height));
	put(o, "MaxDownscaleFactor", number_f(32));
	put(o, "MaxScaleFactor", number_f(1));
	put(o, "MinScaleFactor", number_f(1.0 / 32));
	put(o, "OutputWidthAlignmentRequirement", number_i(16));
	return o;
}

static CFDictionaryRef
format(int sensor_width, int sensor_height, int max_fps, bool binned, double fov)
{
	CFMutableDictionaryRef f = (CFMutableDictionaryRef)new_dict(), outputs = (CFMutableDictionaryRef)new_dict();
	CMVideoFormatDescriptionRef fd = NULL;

	CMVideoFormatDescriptionCreate(NULL, PF_420F, sensor_width, sensor_height, NULL, &fd);
	if (fd != NULL) {
		put(f, "FormatDescription", fd);
	}
	put(f, "VideoMinFrameRate", number_f(2));
	put(f, "VideoMaxFrameRate", number_f(max_fps));
	put(f, "VideoIsBinned", CFRetain(binned ? kCFBooleanTrue : kCFBooleanFalse));
	put(f, "VideoBinningFactorHorizontal", number_i(binned ? 2 : 1));
	put(f, "VideoBinningFactorVertical", number_i(binned ? 2 : 1));
	put(f, "VideoFieldOfView", number_f(fov));
	put(f, "VideoMinIntegrationTime", number_i(100));
	put(f, "VideoMaxIntegrationTime", number_i(1000000 / 15));
	put(f, "VideoRawBitDepth", number_i(10));
	put(f, "VideoMaxWidth", number_i(sensor_width));
	put(f, "VideoMaxHeight", number_i(sensor_height));
	put(f, "Experimental", CFRetain(kCFBooleanFalse));
	put(f, "SensorWidth", number_i(sensor_width));
	put(f, "SensorHeight", number_i(sensor_height));
	put(f, "ISOBase", number_f(32));
	put(f, "DefaultAEMaxGain", number_f(64));

	/*
	 * The sensor crop geometry the capture-graph builder reads off this format to resolve non-zero
	 * output dimensions (confirmed by a hook: -[FigCaptureSourceVideoFormat sensorCropDimensions] /
	 * postGDCCropDimensions] return these). Everything spans the full sensor: no GDC crop.
	 */
	put(f, "SensorCropWidth", number_i(sensor_width));
	put(f, "SensorCropHeight", number_i(sensor_height));
	put(f, "PreGDCSensorCropWidth", number_i(sensor_width));
	put(f, "PreGDCSensorCropHeight", number_i(sensor_height));
	put(f, "PostGDCCropWidth", number_i(sensor_width));
	put(f, "PostGDCCropHeight", number_i(sensor_height));
	put(f, "GeometricDistortionCorrectedNativeWidth", number_i(sensor_width));
	put(f, "GeometricDistortionCorrectedNativeHeight", number_i(sensor_height));

	put(outputs, "PrimaryScaler", output_info(sensor_width, sensor_height));
	put(outputs, "SecondaryScaler", output_info(sensor_width, sensor_height));
	put(outputs, "StillImage", output_info(sensor_width, sensor_height));
	put(f, "SupportedOutputs", outputs);
	return f;
}

/* ---- the stream ------------------------------------------------------------------------------------- */

#define HELD    3               /* the moving pictures kept from the pool after they are given (see deliver) */

struct output {
	const char *    name;
	CFDictionaryRef config;                 /* from VideoOutputConfigurations */
	bool            enabled;
	void *          handler;                /* a block: ^(CVPixelBufferRef, CMTime) */
	bool            said_shape;
	uint64_t        delivered, refused;
	CVPixelBufferRef held[HELD];            /* the pictures given last, kept from the pool (see deliver) */
	unsigned        held_next;
	bool            said_pool;
};

static void let_go(struct output *out);

#define OUTPUTS 3
static const char *const output_names[OUTPUTS] = { "PrimaryScaler", "SecondaryScaler", "StillImage" };

#define MAX_ZOOM        16              /* (the most the iPhone X's wide camera zooms digitally) */

/*
 * The device's cameras, a stream each, matched to CMCapture's D22/D52g AVCaptureSession.plist:
 *   0: Back Camera (IMX363 wide, plus seamless optical 2x switch to S5K3M3 at zoom >= 1.95x)
 *   1: Front Camera (OV5675 bottom-chin, 180-degree rotated)
 *   2: Back Telephoto Camera (S5K3M3 2x optical telephoto)
 */
static const struct camera {
	uint32_t        sensor;         /* kernel sensor ID (HAKIOS_CAMERA_SENSOR) */
	const char      *name, *unique_id;
	bool            turned;         /* 180-degree rotated sensor (MIX 2S chin front camera) */
	double          focal_length, f_number, pixel_size, fov;
	int             format_count;
	int             formats[4][4];  /* { sensor_w, sensor_h, max_fps, binned } */
} cameras[3] = {
	{ 1, "Back Camera", "com.apple.avfoundation.avcapturedevice.built-in_video:0", false, 4.0, 1.8, 1.4, 65.0, 4,
	  { { 4032, 3024, 30, 0 },      /* Photo (IMX363 4032x3024@30) */
	    { 4224, 2376, 60, 0 },      /* Video-60 (IMX363 binned 1920x1080@60) */
	    { 4224, 2376, 120, 0 },     /* Video-120 / Slo-Mo (IMX363 binned 1280x720@120) */
	    { 2112, 1512, 60, 1 } } },  /* LowPower-Binned-4by3 / Pano / Time-Lapse */
	{ 2, "Front Camera", "com.apple.avfoundation.avcapturedevice.built-in_video:1", true, 2.87, 2.2, 1.12, 70.0, 2,
	  { { 3088, 2320, 30, 0 },      /* Photo */
	    { 3840, 2160, 30, 0 } } },  /* Video-30 */
	{ 3, "Back Telephoto Camera", "com.apple.avfoundation.avcapturedevice.built-in_video:2", false, 6.0, 2.4, 1.0, 38.0, 2,
	  { { 4032, 3024, 30, 0 },      /* Photo (S5K3M3 4208x3120@30) */
	    { 4224, 2376, 60, 0 } } },  /* Video-60 (S5K3M3 2104x1560@30) */
};

struct stream {
	CFArrayRef      formats;
	CFDictionaryRef supported;
	CFDictionaryRef colour_info;    /* from VideoOutputsColorInfo */
	CFDictionaryRef metadata;       /* the last frame's (frame_metadata()), for a buffer that has none of its own */
	pthread_mutex_t metadata_lock;  /* (not `lock': AddAttachmentsToSampleBuffer may come while a frame is given out) */
	unsigned        stills_wanted;  /* photographs asked for by StillImageCaptureNow, not yet given */
	int32_t         flash_mode;     /* AVFoundation: 0 off, 1 on, 2 automatic */
	bool            flash_pending;
	int32_t         pending_flash_mode;
	int             format_index;
	double          min_fps, max_fps;
	unsigned        startup_frames;
	float           zoom;           /* ZoomFactor: the picture is the middle 1/zoom of the sensor each way */
	float           reported_zoom, exposure_scale;
	bool            ae_locked, awb_locked;
	bool            ae_roi_active;
	float           ae_roi[4];      /* tap-to-expose ROI (x0, y0, x1, y1 in 0..1) */
	const struct camera *camera;
	CFStringRef     port;
	bool            af_now;         /* a focus asked for (AutoFocusNow and the like): a search at the next frame */
	bool            af_locked;      /* LockAFNow: no search but one asked for */
	float           af_window[4];   /* AFWindowParams: where to focus, as fractions of the frame (x0, y0, x1, y1) */
	struct output   out[OUTPUTS];
	pthread_mutex_t lock;
	pthread_t       worker;
	volatile bool   running;
	volatile bool   graph_running;  /* the capture graph has started this stream: frames may be given out */
	bool            worker_started;
	int             torch;
	uint32_t        torch_level;
	bool            flash_illuminating;
	uint64_t        frames, stills_given;
};

static struct stream *
stream_of(CMBaseObjectRef o)
{
	return derived_storage(o);
}

static int
output_index(CFStringRef name)
{
	for (int i = 0; i < OUTPUTS; i++) {
		if (key_is(name, output_names[i])) {
			return i;
		}
	}
	return -1;
}

static OSStatus
stream_copy_property(CMBaseObjectRef o, CFStringRef key, CFAllocatorRef allocator, void *out)
{
#ifdef POLARIS_CAMERA_TRACE
	say_once("stream: get",key,NULL);
#endif
	struct stream *s = stream_of(o);
	CFTypeRef value = NULL;

	(void)allocator;
	if (key_is(key, "PortType")) {
		value = CFRetain(s->port);
	} else if (key_is(key, "UniqueID") || key_is(key, "ModelID")) {
		value = CFStringCreateWithCString(NULL, s->camera->unique_id, kCFStringEncodingUTF8);
	} else if (key_is(key, "NonLocalizedName") || key_is(key, "LocalizedName")) {
		value = CFStringCreateWithCString(NULL, s->camera->name, kCFStringEncodingUTF8);
	} else if (key_is(key, "Manufacturer")) {
		value = CFRetain(CFSTR("Apple Inc."));
	} else if (key_is(key, "SupportedFormatsArray")) {
		value = CFRetain(s->formats);
	} else if (key_is(key, "FormatIndex")) {
		value = number_i(s->format_index);
	} else if (key_is(key, "MinimumFrameRate")) {
		value = number_f(s->min_fps);
	} else if (key_is(key, "MaximumFrameRate")) {
		value = number_f(s->max_fps);
	} else if (key_is(key, "Clock")) {
		value = CFRetain(CMClockGetHostTimeClock());
	} else if (key_is(key, "TorchLevel")) {
		pthread_mutex_lock(&s->lock);
		value = number_f((double)s->torch_level / 1000.0);
		pthread_mutex_unlock(&s->lock);
	} else if (key_is(key, "VideoOutputConfigurations") || key_is(key, "VideoOutputsEnabled")) {
		/*
		 * ReadWrite, but the capture-graph builder READS these back while it builds the graph
		 * (BWMultiStreamCameraSourceNode's _updateOutputsStorage does a getProperty: for
		 * VideoOutputConfigurations, not IfSupported:), and a failed read tears the graph down. Return
		 * what each output holds now.
		 */
		bool configs = key_is(key, "VideoOutputConfigurations");
		CFMutableDictionaryRef d = (CFMutableDictionaryRef)new_dict();

		pthread_mutex_lock(&s->lock);
		for (int i = 0; i < OUTPUTS; i++) {
			CFStringRef name = CFStringCreateWithCString(NULL, output_names[i], kCFStringEncodingUTF8);

			if (configs) {
				if (s->out[i].config != NULL) {
					CFDictionarySetValue(d, name, s->out[i].config);
				}
			} else {
				CFDictionarySetValue(d, name, s->out[i].enabled ? kCFBooleanTrue : kCFBooleanFalse);
			}
			CFRelease(name);
		}
		pthread_mutex_unlock(&s->lock);
		value = d;
	} else if (key_is(key, "VideoOutputsColorInfo")) {
		/*
		 * ReadWrite, and the capture graph READS it before it starts the session:
		 * -[BWMultiStreamCameraSourceNode _verifyColorSpacePropertiesForAllOutputs] does a
		 * getProperty:error: for it, and an error there fails the session's transition to running
		 * and tears the whole graph down again. What it holds matters only for an output whose
		 * colour space is not sRGB (_verifyColorSpacePropertiesForOutputID: returns at once when
		 * the output's colour space is 0), and sRGB is the only one this stream offers, so what
		 * the graph set is given back as it is.
		 */
		pthread_mutex_lock(&s->lock);
		value = s->colour_info != NULL ? CFRetain(s->colour_info) : new_dict();
		pthread_mutex_unlock(&s->lock);
	} else if (key_is(key, "SupportedPropertiesDictionary")) {
		value = CFRetain(s->supported);
	} else if (key_is(key, "FocalLength")) {
		value = number_f(s->camera->focal_length);     /* (the iPhone X's cameras', in millimetres) */
	} else if (key_is(key, "LensFNumber")) {
		value = number_f(s->camera->f_number);
	} else if (key_is(key, "PixelSize")) {
		/*
		 * The capture-graph builder REQUIRES this of the stream: -[BWFigVideoCaptureStream
		 * initWithCaptureStream:...] does a getProperty: (not IfSupported:) for it, and without it the
		 * init fails, so FigVideoCaptureSourcesActivateAndCreateDevices errors and the graph is never
		 * built. The sensor's pixel pitch in micrometres (the iPhone X cameras'); any value in
		 * (0, 100) is accepted.
		 */
		value = number_f(s->camera->pixel_size);
	} else if (key_is(key, "MaxZoomFactor")) {
		value = number_f(MAX_ZOOM);
	} else if (key_is(key, "ZoomFactor")) {
		pthread_mutex_lock(&s->lock);
		value = number_f(s->reported_zoom);
		pthread_mutex_unlock(&s->lock);
	} else if (key_is(key, "ExposureBias")) {
		pthread_mutex_lock(&s->lock);
		value = number_i((int)(s->exposure_scale * 256));
		pthread_mutex_unlock(&s->lock);
	} else if (key_is(key, "SupportedColorSpaces")) {
		CFNumberRef srgb = number_i(0);

		value = CFArrayCreate(NULL, (const void **)&srgb, 1, &kCFTypeArrayCallBacks);
		CFRelease(srgb);
	} else if (key_is(key, "FlashMode")) {
		value = CFRetain(s->flash_mode==1?CFSTR("ForceFlashOn"):s->flash_mode==2?CFSTR("Auto"):CFSTR("ForceFlashOff"));
	} else if (key_is(key, "AEMaxGain")) {
		value = number_f(64.0);
	} else if (key_is(key, "AEMinGain")) {
		value = number_f(1.0);
	} else if (key_is(key, "MaxIntegrationTime")) {
		value = number_i(1000000 / 15);
	} else if (key_is(key, "ColorSpace") || key_is(key, "DeviceOrientation")) {
		value = number_i(0);
	} else if (key_is(key, "HasAutoFocusPositionSensor") || key_is(key, "HighCurrentTorchEnabled") ||
	    key_is(key, "DeferAdditionOfAttachments")) {
		value = CFRetain(kCFBooleanFalse);
	} else {
		say_once("stream: no answer for", key, NULL);
		return ERR_NOT_AVAILABLE;
	}
	*(CFTypeRef *)out = value;
	return 0;
}

static void torch_set(struct stream *s, CFTypeRef value);

static double
dict_number(CFDictionaryRef d, const char *name, double otherwise)
{
	CFStringRef k = CFStringCreateWithCString(NULL, name, kCFStringEncodingUTF8);
	CFTypeRef v = CFDictionaryGetValue(d, k);
	double n = otherwise;

	CFRelease(k);
	if (v != NULL && CFGetTypeID(v) == CFNumberGetTypeID()) {
		CFNumberGetValue(v, kCFNumberDoubleType, &n);
	}
	return n;
}

/* AFWindowParams: the first window, as fractions of the frame; none (or not one) is the middle */
static void
af_window(struct stream *s, CFTypeRef value)
{
	CFDictionaryRef w = NULL;
	double x0, y0, width, height;

	if (value != NULL && CFGetTypeID(value) == CFDictionaryGetTypeID()) w = value;
	else if (value != NULL && CFGetTypeID(value) == CFArrayGetTypeID() && CFArrayGetCount(value) > 0) {
		w = CFArrayGetValueAtIndex(value, 0);
	}
	if (w == NULL || CFGetTypeID(w) != CFDictionaryGetTypeID() || (width = dict_number(w, "width", 0)) <= 0 ||
	    (height = dict_number(w, "height", 0)) <= 0) {
		s->af_window[0] = s->af_window[1] = 0.3f;
		s->af_window[2] = s->af_window[3] = 0.7f;
		s->ae_roi_active = false;
		return;
	}
	x0 = dict_number(w, "hStart", 0) / 1000;
	y0 = dict_number(w, "vStart", 0) / 1000;
	width /= 1000;
	height /= 1000;
	/* (at least a tenth of the frame each way, about the middle of what was asked) */
	if (width < 0.1) {
		x0 -= (0.1 - width) / 2;
		width = 0.1;
	}
	if (height < 0.1) {
		y0 -= (0.1 - height) / 2;
		height = 0.1;
	}
	x0 = x0 < 0 ? 0 : x0 + width > 1 ? 1 - width : x0;
	y0 = y0 < 0 ? 0 : y0 + height > 1 ? 1 - height : y0;
	s->af_window[0] = (float)x0;
	s->af_window[1] = (float)y0;
	s->af_window[2] = (float)(x0 + width);
	s->af_window[3] = (float)(y0 + height);
	s->ae_roi[0] = s->af_window[0];
	s->ae_roi[1] = s->af_window[1];
	s->ae_roi[2] = s->af_window[2];
	s->ae_roi[3] = s->af_window[3];
	s->ae_roi_active = true;
}

static void
ae_roi_set(struct stream *s, CFTypeRef value)
{
	CFDictionaryRef w = NULL;
	if (value != NULL && CFGetTypeID(value) == CFDictionaryGetTypeID()) w = value;
	else if (value != NULL && CFGetTypeID(value) == CFArrayGetTypeID() && CFArrayGetCount(value) > 0)
		w = CFArrayGetValueAtIndex(value, 0);
	if (w == NULL || CFGetTypeID(w) != CFDictionaryGetTypeID()) {
		s->ae_roi_active = false;
		return;
	}
	double x0 = dict_number(w, "X", -1), y0 = dict_number(w, "Y", -1);
	double width = dict_number(w, "Width", -1), height = dict_number(w, "Height", -1);
	if (width <= 0 || height <= 0) {
		x0 = dict_number(w, "hStart", 0) / 1000.0;
		y0 = dict_number(w, "vStart", 0) / 1000.0;
		width = dict_number(w, "width", 0) / 1000.0;
		height = dict_number(w, "height", 0) / 1000.0;
	}
	if (width <= 0 || height <= 0 || width >= 0.95 && height >= 0.95) {
		s->ae_roi_active = false;
		return;
	}
	if (width < 0.1) { x0 -= (0.1 - width) / 2; width = 0.1; }
	if (height < 0.1) { y0 -= (0.1 - height) / 2; height = 0.1; }
	x0 = x0 < 0 ? 0 : x0 + width > 1 ? 1 - width : x0;
	y0 = y0 < 0 ? 0 : y0 + height > 1 ? 1 - height : y0;
	s->ae_roi[0] = (float)x0;
	s->ae_roi[1] = (float)y0;
	s->ae_roi[2] = (float)(x0 + width);
	s->ae_roi[3] = (float)(y0 + height);
	s->ae_roi_active = true;
}

static OSStatus
stream_set_property(CMBaseObjectRef o, CFStringRef key, CFTypeRef value)
{
	struct stream *s = stream_of(o);

	if (key_is(key, "FormatIndex")) {
		int64_t i = 0;

		if (value != NULL && CFGetTypeID(value) == CFNumberGetTypeID()) {
			CFNumberGetValue(value, kCFNumberSInt64Type, &i);
		}
		if (i < 0 || i >= CFArrayGetCount(s->formats)) {
			return ERR_PARAM;
		}
		pthread_mutex_lock(&s->lock);
		s->format_index = (int)i;
		s->startup_frames=10;
		pthread_mutex_unlock(&s->lock);
		say("stream: format %lld", (long long)i);
		return 0;
	}
	if (key_is(key, "ZoomFactor")) {
		/*
		 * The zoom: the camera's pictures -- moving and still alike -- made of the middle of the sensor
		 * (src/camera_isp.c, crop()), as the iPhone's ISP crops for it. Digital: no more detail than
		 * that part of the sensor has.
		 */
		double zoom = 1;

		if (value != NULL && CFGetTypeID(value) == CFNumberGetTypeID()) {
			CFNumberGetValue(value, kCFNumberDoubleType, &zoom);
		}
		if(!isfinite(zoom))return ERR_PARAM;
		zoom = zoom < 1 ? 1 : zoom > MAX_ZOOM ? MAX_ZOOM : zoom;
		pthread_mutex_lock(&s->lock);
		s->reported_zoom = (float)zoom;
		/* Camera's photo preset installs a crop just after stream start.
		 * Only suppress that startup request, leaving later pinch zoom active. */
		double preset = s->camera->sensor == 1 ? 2.0 : 1.31;
		if (s->startup_frames && fabs(zoom - preset) < 0.01)
			zoom = 1;
		if (fabs(zoom - s->zoom) >= 0.25 || (zoom == 1) != (s->zoom == 1)) {
			say("stream: zoom %.2fx (graph %.2fx format=%d)", zoom,s->reported_zoom,s->format_index);
		}
		s->zoom = (float)zoom;
		pthread_mutex_unlock(&s->lock);
		return 0;
	}
	if (key_is(key, "ExposureBias")) {
		double bias=256;
		if (!value || CFGetTypeID(value)!=CFNumberGetTypeID() ||
		    !CFNumberGetValue(value,kCFNumberDoubleType,&bias) || !isfinite(bias) || bias<=0) return ERR_PARAM;
		pthread_mutex_lock(&s->lock);
		s->exposure_scale=(float)fmax(1.0/16,fmin(16,bias/256));
		pthread_mutex_unlock(&s->lock);
		say("exposure bias raw=%.2f multiplier=%.3f",bias,bias/256);
		return 0;
	}
	if (key_is(key,"LockAENow") || key_is(key,"UnlockAENow") ||
	    key_is(key,"LockAWBNow") || key_is(key,"UnlockAWBNow")) {
		pthread_mutex_lock(&s->lock);
		if(key_is(key,"LockAENow"))s->ae_locked=true;
		if(key_is(key,"UnlockAENow"))s->ae_locked=false;
		if(key_is(key,"LockAWBNow"))s->awb_locked=true;
		if(key_is(key,"UnlockAWBNow"))s->awb_locked=false;
		pthread_mutex_unlock(&s->lock); return 0;
	}
	if (key_is(key, "MinimumFrameRate") || key_is(key, "MaximumFrameRate")) {
		double fps = 0;

		if (value != NULL && CFGetTypeID(value) == CFNumberGetTypeID()) {
			CFNumberGetValue(value, kCFNumberDoubleType, &fps);
		}
		if (!isfinite(fps) || fps<0 || fps>240) return ERR_PARAM;
		pthread_mutex_lock(&s->lock);
		*(key_is(key, "MinimumFrameRate") ? &s->min_fps : &s->max_fps) = fps;
		pthread_mutex_unlock(&s->lock);
		say_once("stream: set", key, value);
		return 0;
	}
	if (key_is(key, "VideoOutputConfigurations") || key_is(key, "VideoOutputsEnabled") || key_is(key, "VideoOutputHandlers")) {
		bool configs = key_is(key, "VideoOutputConfigurations"), enabled = key_is(key, "VideoOutputsEnabled");

		say_once("stream: set", key, value);
		if (value == NULL || CFGetTypeID(value) != CFDictionaryGetTypeID()) {
			return 0;
		}
		pthread_mutex_lock(&s->lock);
		CFIndex n = CFDictionaryGetCount(value);
		const void **keys = calloc((size_t)n + 1, sizeof(void *)), **values = calloc((size_t)n + 1, sizeof(void *));

		CFDictionaryGetKeysAndValues(value, keys, values);
		for (CFIndex i = 0; i < n; i++) {
			int k = CFGetTypeID(keys[i]) == CFStringGetTypeID() ? output_index(keys[i]) : -1;
			struct output *out;

			if (k < 0) {
				say_once("stream: an output not here:", keys[i], NULL);
				continue;
			}
			out = &s->out[k];
			if (configs) {
				if (out->config != NULL) {
					CFRelease(out->config);
				}
				let_go(out);
				out->config = CFGetTypeID(values[i]) == CFDictionaryGetTypeID() ? CFRetain(values[i]) : NULL;
			} else if (enabled) {
				int64_t on = 1;

				if (CFGetTypeID(values[i]) == CFBooleanGetTypeID()) {
					on = CFBooleanGetValue(values[i]);
				} else if (CFGetTypeID(values[i]) == CFNumberGetTypeID()) {
					CFNumberGetValue(values[i], kCFNumberSInt64Type, &on);
				}
				out->enabled = on != 0;
			} else {
				CFTypeRef h = CFGetTypeID(values[i]) == CFDictionaryGetTypeID() ?
				    CFDictionaryGetValue(values[i], CFSTR("PixelBufferHandler")) : NULL;

				if (out->handler != NULL) {
					CFRelease(out->handler);
				}
				out->handler = h != NULL ? (void *)CFRetain(h) : NULL;
			}
#ifdef CAMERA_LATENCY_TRACE
			say("stream: %s %s=%d config=%d handler=%d", configs ? "config" : enabled ? "enabled" : "handler",
			    output_names[k], configs ? (out->config != NULL) : enabled ? out->enabled : (out->handler != NULL),
			    out->config != NULL, out->handler != NULL);
#endif
		}
		free(keys);
		free(values);
		pthread_mutex_unlock(&s->lock);
		return 0;
	}
	if (key_is(key, "StillImageCaptureNow")) {
		/*
		 * The shutter: the capture graph's still image coordinator asks for a photograph by writing
		 * this, with what it wants of it (how many pictures, the flash, the settings' number by which
		 * it will know the frames again). One frame of the sensor goes to the StillImage output for
		 * each ask.
		 */
		pthread_mutex_lock(&s->lock);
		s->stills_wanted++;
		int32_t mode=s->flash_mode;
		int selected=__atomic_load_n(&native_flash_mode,__ATOMIC_ACQUIRE);
		if(selected>=0)mode=selected;
		if(value && CFGetTypeID(value)==CFDictionaryGetTypeID())
			(void)flash_mode_value(CFDictionaryGetValue(value,CFSTR("FlashMode")),&mode);
		s->pending_flash_mode=mode;
		s->flash_pending = (s->camera->sensor == 1 || s->camera->sensor == 3) && mode != 0;
		pthread_mutex_unlock(&s->lock);
		say_value("stream: a photograph asked for", key, value);
		say("still flash selection mode=%d rear=%d",mode,s->camera->sensor==1 || s->camera->sensor==3);
		return 0;
	}
	if (key_is(key, "RegionOfInterestForCameraControls")) {
		pthread_mutex_lock(&s->lock);
		ae_roi_set(s, value);
		pthread_mutex_unlock(&s->lock);
		return 0;
	}
	if (key_is(key, "VideoOutputsColorInfo")) {
		pthread_mutex_lock(&s->lock);
		if (s->colour_info != NULL) {
			CFRelease(s->colour_info);
		}
		s->colour_info = value != NULL && CFGetTypeID(value) == CFDictionaryGetTypeID() ? CFRetain(value) : NULL;
		pthread_mutex_unlock(&s->lock);
		return 0;
	}
	if (key_is(key, "TorchLevel")) {
		torch_set(s, value);
		return 0;
	}
	if (key_is(key,"FlashMode")) {
		say_value("stream: flash mode value",key,value);
		int32_t mode=0;
		if(!flash_mode_value(value,&mode)) return ERR_PARAM;
		pthread_mutex_lock(&s->lock);s->flash_mode=mode;pthread_mutex_unlock(&s->lock);
		say("flash mode=%d",mode);return 0;
	}
	if (key_is(key, "AutoFocusNow") || key_is(key, "ContinuousAutoFocusNow") || key_is(key, "FocusNow") ||
	    key_is(key, "PeakTrackingFocusNow") || key_is(key, "LockAFNow") || key_is(key, "ManualFocusNow") ||
	    key_is(key, "AFWindowParams") || key_is(key, "AutoFocusMode")) {
		/*
		 * Camera.app's tap: AutoFocusMode "AutoFocusModeWeightedSum", AFWindowParams an array of
		 * { hStart, vStart, width, height, weight } in thousandths of the frame (the first window is
		 * the one taken here; an empty value is the middle), then AutoFocusNow (true). LockAFNow
		 * keeps the lens where it is until focus is asked for again.
		 */
		if (!key_is(key, "AFWindowParams") || (value != NULL && CFGetTypeID(value) == CFArrayGetTypeID() &&
		    CFArrayGetCount(value) > 0)) {
			say_value("stream: focus:", key, value);        /* (an empty window, the middle: often, unsaid) */
		}
		pthread_mutex_lock(&s->lock);
		if (key_is(key, "AFWindowParams")) {
			af_window(s, value);
			/* This OS sends the new window without a separate AutoFocusNow on a tap. */
			bool selected=value && (CFGetTypeID(value)==CFDictionaryGetTypeID() ||
			    (CFGetTypeID(value)==CFArrayGetTypeID() && CFArrayGetCount(value)>0));
			if(selected){s->af_now=true;s->af_locked=false;}
		} else if (key_is(key, "LockAFNow")) {
			s->af_locked = true;
		} else if (key_is(key, "AutoFocusNow") || key_is(key, "ContinuousAutoFocusNow") || key_is(key, "FocusNow") ||
		    key_is(key, "PeakTrackingFocusNow")) {
			s->af_locked = false;
			s->af_now = true;
		}
		pthread_mutex_unlock(&s->lock);
		return 0;
	}
	say_once("stream: set (not used)", key, value);
	return 0;
}

/* the flashlight: TorchLevel (0 to 1) as thousandths to the kernel's /dev/hakios-torch (torch=3) */
static void
torch_set(struct stream *s, CFTypeRef value)
{
	float level = 0;
	uint32_t thousandths;

	if (value != NULL && CFGetTypeID(value) == CFNumberGetTypeID()) {
		CFNumberGetValue(value, kCFNumberFloatType, &level);
	}
	level = level < 0 ? 0 : level > 1 ? 1 : level;
	thousandths = (uint32_t)(level * 1000 + 0.5f);
	pthread_mutex_lock(&s->lock);
	s->torch_level=thousandths;
	if(s->flash_illuminating){pthread_mutex_unlock(&s->lock);return;}
	if (s->torch < 0) {
		s->torch = open("/dev/hakios-torch", O_WRONLY);
	}
	if (s->torch < 0 || write(s->torch, &thousandths, sizeof(thousandths)) != (ssize_t)sizeof(thousandths)) {
		say("the flashlight at %u of 1000 NOT TAKEN (no /dev/hakios-torch)", thousandths);
	} else {
		say("the flashlight at %u of 1000", thousandths);
	}
	pthread_mutex_unlock(&s->lock);
}

/* Synchronous high-brightness flash capture via /dev/hakios-flash (500 mA x 2
 * LEDs = 1000 mA with hardware safety timer + instant onset readback), falling
 * back to /dev/hakios-torch on older kernels. */
static void capture_light_restore(struct stream *s, int *lamp, bool *is_flash) {
	if (*lamp < 0) return;
	pthread_mutex_lock(&s->lock);
	s->flash_illuminating = false;
	if (*is_flash) {
		uint32_t off = 0;
		(void)write(*lamp, &off, sizeof(off));
		close(*lamp);
		*lamp = -1;
		*is_flash = false;
		if (s->torch_level > 0) {
			if (s->torch < 0) s->torch = open("/dev/hakios-torch", O_WRONLY);
			if (s->torch >= 0) (void)write(s->torch, &s->torch_level, sizeof(s->torch_level));
		}
	} else {
		uint32_t level = s->torch_level;
		(void)write(*lamp, &level, sizeof(level));
		close(*lamp);
		*lamp = -1;
	}
	pthread_mutex_unlock(&s->lock);
}
static bool capture_light_begin(struct stream *s, int *lamp, bool *is_flash) {
	*is_flash = false;
	*lamp = open("/dev/hakios-flash", O_RDWR);
	if (*lamp >= 0) {
		uint32_t ms = 350, actual = 0;
		pthread_mutex_lock(&s->lock);
		s->flash_illuminating = true;
		bool queued = write(*lamp, &ms, sizeof(ms)) == (ssize_t)sizeof(ms);
		pthread_mutex_unlock(&s->lock);
		*is_flash = true;
		for (unsigned attempt = 0; queued && attempt < 80; attempt++) {
			if (read(*lamp, &actual, sizeof(actual)) == (ssize_t)sizeof(actual) && actual == 1) {
				say("still capture flash (1000 mA) acknowledged on after %u ms", attempt);
				return true;
			}
			usleep(1000);
		}
		capture_light_restore(s, lamp, is_flash);
	}
	*lamp = open("/dev/hakios-torch", O_RDWR);
	if (*lamp < 0) return false;
	uint32_t level = 1000, actual = 0;
	pthread_mutex_lock(&s->lock);
	s->flash_illuminating = true;
	bool queued = write(*lamp, &level, sizeof(level)) == (ssize_t)sizeof(level);
	pthread_mutex_unlock(&s->lock);
	for (unsigned attempt = 0; queued && attempt < 75; attempt++) {
		if (read(*lamp, &actual, sizeof(actual)) == (ssize_t)sizeof(actual) && actual == level) {
			say("still capture torch fallback acknowledged on after %u ms", attempt * 2);
			return true;
		}
		usleep(2000);
	}
	capture_light_restore(s, lamp, is_flash);
	return false;
}

/* ---- the frames ------------------------------------------------------------------------------------- */

struct render_job {
	const struct isp *isp;
	const struct hakios_camera_frame *f;
	const uint8_t *raw;
	CVPixelBufferRef pb;
	uint32_t format, width, height, pieces;
	bool still;                     /* the photograph: every pixel of the sensor (isp_render_still_nv12) */
	const struct preview_x *map;
	bool compact_preview;
};


static void
render_piece(void *context, size_t i)
{
	struct render_job *j = context;
	uint32_t rows = (j->height + j->pieces - 1) / j->pieces, first = (uint32_t)i * rows, end = first + rows;

	first &= ~1u;
	end = i + 1 == j->pieces ? j->height : end & ~1u;
	if (j->format == PF_BGRA) {
		isp_render_bgra_planned(j->isp, j->f, j->raw, CVPixelBufferGetBaseAddress(j->pb), CVPixelBufferGetBytesPerRow(j->pb), j->width,
		    j->height, first, end, j->map);
	} else if (j->compact_preview) {
		isp_render_viewfinder_hq(j->isp, j->f, j->raw, CVPixelBufferGetBaseAddressOfPlane(j->pb, 0),
		    CVPixelBufferGetBytesPerRowOfPlane(j->pb, 0), CVPixelBufferGetBaseAddressOfPlane(j->pb, 1),
		    CVPixelBufferGetBytesPerRowOfPlane(j->pb, 1), j->width, j->height, first, end, j->map);
	} else if (j->still) {
		isp_render_still_nv12(j->isp, j->f, j->raw, CVPixelBufferGetBaseAddressOfPlane(j->pb, 0),
		    CVPixelBufferGetBytesPerRowOfPlane(j->pb, 0), CVPixelBufferGetBaseAddressOfPlane(j->pb, 1),
		    CVPixelBufferGetBytesPerRowOfPlane(j->pb, 1), j->width, j->height, first, end, j->format == PF_420V);
	} else {
		isp_render_nv12_planned(j->isp, j->f, j->raw, CVPixelBufferGetBaseAddressOfPlane(j->pb, 0), CVPixelBufferGetBytesPerRowOfPlane(j->pb, 0),
		    CVPixelBufferGetBaseAddressOfPlane(j->pb, 1), CVPixelBufferGetBytesPerRowOfPlane(j->pb, 1), j->width, j->height, first, end,
		    j->format == PF_420V, j->map);
	}
}

/* ---- v2.3 clarity: second pass over the finished still luma plane ---------------
 * Two strip-parallel dispatches: first a horizontal blur of the Y rows into a
 * scratch plane, then the vertical blur + cored detail boost applied in place.
 * Running after every render piece is done means the pass reads final pixels and
 * stays bit-exact no matter how the 64-row strips fall. */
struct clarity_job {
	uint8_t *y;
	size_t stride;
	uint8_t *hb;
	uint32_t width, height, pieces;
	int strength_q8, coring;
	bool apply;
};

static void
clarity_piece(void *context, size_t i)
{
	struct clarity_job *j = context;
	uint32_t rows = (j->height + j->pieces - 1) / j->pieces, first = (uint32_t)i * rows, end = first + rows;

	if (end > j->height) end = j->height;
	if (first >= end) return;
	if (j->apply) {
		isp_clarity_apply(j->y, j->stride, j->hb, j->width, j->height, first, end, j->strength_q8, j->coring);
	} else {
		isp_clarity_hblur(j->hb, j->y, j->stride, j->width, first, end);
	}
}

static CVPixelBufferRef
output_buffer(struct output *out)
{
	CVPixelBufferPoolRef pool = NULL;
	CVPixelBufferRef pb = NULL;
	CFTypeRef value = out->config != NULL ? CFDictionaryGetValue(out->config, CFSTR("BufferPool")) : NULL;

	/*
	 * The graph makes the pool itself and hands it over in the output's configuration
	 * (kFigCaptureStreamVideoOutputConfigurationKey_BufferPool), sized and laid out as the node
	 * behind the output wants it (an IOSurface each, extra rows at the bottom where a scaler wants
	 * them, as few buffers as the node holds at once) -- there is nothing for this side to choose,
	 * and a buffer of our own making is not one the graph would take. The configuration carries no
	 * width or height: the pool's buffers have them.
	 */
	if (value != NULL && CFGetTypeID(value) == CVPixelBufferPoolGetTypeID()) {
		pool = (CVPixelBufferPoolRef)value;
	}
	if (pool == NULL) {
		if (!out->said_shape) {
			out->said_shape = true;
			say("%s: no pool of the graph's in the configuration: no pictures", out->name);
		}
		return NULL;
	}
	CVReturn status=kCVReturnSuccess;
	for (unsigned i = 0; (status=CVPixelBufferPoolCreatePixelBuffer(NULL, pool, &pb)) != kCVReturnSuccess && i < HELD; i++) {
		/* a pool that will not grow that far: the oldest picture kept is the one to have */
		unsigned oldest = (out->held_next + i) % HELD;

		if (out->held[oldest] != NULL) {
			CVPixelBufferRelease(out->held[oldest]);
			out->held[oldest] = NULL;
		}
		if (!out->said_pool) {
			out->said_pool = true;
			say("%s: the graph's pool will not grow by %u: fewer pictures kept", out->name, HELD);
		}
	}
	if (pb == NULL) {
		/*
		 * The preview pool holds one buffer (MinimumBufferCount 1): while the graph still has it,
		 * there is none to be had, and this frame is not given out. Said at most every 300th frame.
		 */
		if (out->refused++ % 300 == 0) {
			say("%s: the graph's pool has no buffer to spare (%llu frames so, status %d)", out->name,
			    (unsigned long long)out->refused,status);
		}
		return NULL;
	}
	return pb;
}

typedef void (^pixel_buffer_handler)(CVPixelBufferRef, CMTime);

static void
let_go(struct output *out)
{
	for (unsigned i = 0; i < HELD; i++) {
		if (out->held[i] != NULL) {
			CVPixelBufferRelease(out->held[i]);
			out->held[i] = NULL;
		}
	}
}

static void
md_put(CFMutableDictionaryRef m, int key, CFTypeRef value)
{
	if (md_key[key] != NULL && value != NULL) {
		CFDictionarySetValue(m, md_key[key], value);
	}
	if (value != NULL) {
		CFRelease(value);
	}
}

/* the frame's metadata, as H10ISP's stream gives them (see md_names) */
static CFDictionaryRef
frame_metadata(const struct isp *isp, const struct hakios_camera_frame *f, const struct isp_stats *st, CFStringRef port)
{
	CFMutableDictionaryRef m;
	double exposure = f->exposure_lines * (double)f->line_ns / 1e9, analog = f->gain_unity ? (double)f->gain / f->gain_unity : 1;
	double total = analog * isp->digital, fps = f->frame_lines && f->line_ns ? 1e9 / ((double)f->frame_lines * f->line_ns) : 30;
	/* (green's level for a second at 1x, a quarter of it: a room's 70 or so, daylight's tens of thousands) */
	double lux = exposure > 0 && total > 0 ? st->mean[1] / (exposure * total) / 4 : 0;

	if (md_attachment == NULL) {
		return NULL;
	}
	m = (CFMutableDictionaryRef)new_dict();
	md_put(m, MD_PORT, CFRetain(port));
	md_put(m, MD_PTS, CMTimeCopyAsDictionary(CMClockMakeHostTimeFromSystemUnits(f->time), NULL));
	md_put(m, MD_EXPOSURE, number_f(exposure));
	md_put(m, MD_AGC, number_i((int64_t)(analog * 256 + 0.5)));
	md_put(m, MD_ISP_DGAIN, number_i((int64_t)(isp->digital * 256 + 0.5)));
	md_put(m, MD_SENSOR_DGAIN, number_i(256));
	md_put(m, MD_ISO_BASE, number_f(32));
	md_put(m, MD_FRAME_RATE, number_f(fps));
	md_put(m, MD_LUX, number_i((int64_t)(lux + 0.5)));
	/* Report realistic NormalizedSNR that drops below Apple's autoFlashNormalizedSNRThreshold (16.0)
	 * in dim indoor / night scenes so iOS Camera.app enables Auto-Flash natively. */
	double ev_ratio = (exposure > 0 ? exposure / 0.015 : 1.0) * (total < 1 ? 1 : total);
	double snr = 32.0 - 15.0 * log10(ev_ratio < 1.0 ? 1.0 : ev_ratio);
	if (snr < 0.0) snr = 0.0;
	md_put(m, MD_SNR, number_f(snr));
	md_put(m, MD_AF_STATUS, number_i(isp->af_searching ? 2 : 0));
	md_put(m, MD_FOCUSING, number_i(isp->af_searching ? 1 : 0));
	md_put(m, MD_AE_STABLE, CFRetain(kCFBooleanTrue));
	md_put(m, MD_AE_LOCKED, CFRetain(isp->ae_locked ? kCFBooleanTrue : kCFBooleanFalse));
	md_put(m, MD_AWB_STABLE, CFRetain(kCFBooleanTrue));
	md_put(m, MD_AWB_LOCKED, CFRetain(isp->awb_locked ? kCFBooleanTrue : kCFBooleanFalse));
	md_put(m, MD_AF_LOCKED, CFRetain(isp->af_locked ? kCFBooleanTrue : kCFBooleanFalse));
	/*
	 * The zoom the picture was made with: the source node takes it for what the ISP applied
	 * (-[BWMultiStreamCameraSourceNode _ispAppliedZoomFactorFromSampleBufferMetadataDictionary:outputIndex:])
	 * and would make up the rest of what was asked for itself; without it, a zoomed preview stood still.
	 */
	md_put(m, MD_ZOOM, number_f(isp->reported_zoom > 0 ? isp->reported_zoom : isp->zoom));
	return m;
}

/* A fixed pthread pool for preview/video tiles. The GCD global queue ran the
 * tiles with little parallelism here (one or two cores busy at 97%), while
 * seven dedicated workers cut 1080p video frames to a few milliseconds.
 * The full-resolution photograph uses the same pool: dispatch_apply_f with
 * four GCD workers took 514-534 ms for 12 MP, while this pool keeps the
 * USER_INTERACTIVE workers on the big cores. Calls are serialized so a still
 * and a preview frame never share the pool's single job slot. */
#define RENDER_WORKERS 6
static struct {
	pthread_once_t once;
	pthread_mutex_t lock, call_lock;
	pthread_cond_t work_cv, done_cv;
	pthread_t threads[RENDER_WORKERS];
	bool stop;
	uint64_t gen;
	void (*fn)(void *, size_t);
	void *ctx;
	size_t count, next;
	int active, workers;
} render_pool = { .once = PTHREAD_ONCE_INIT, .lock = PTHREAD_MUTEX_INITIALIZER,
	.call_lock = PTHREAD_MUTEX_INITIALIZER,
	.work_cv = PTHREAD_COND_INITIALIZER, .done_cv = PTHREAD_COND_INITIALIZER };

static void *
render_pool_worker(void *role)
{
	uint64_t seen = 0;
	pthread_setname_np("hakios-render");
	/* Without an explicit high QoS the pool threads land on the little
	 * cluster and 1080p video frames take 30 ms; USER_INTERACTIVE puts
	 * them on the big cores. */
	pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
	for (;;) {
		pthread_mutex_lock(&render_pool.lock);
		while (render_pool.gen == seen && !render_pool.stop)
			pthread_cond_wait(&render_pool.work_cv, &render_pool.lock);
		if (render_pool.stop) {
			pthread_mutex_unlock(&render_pool.lock);
			return NULL;
		}
		seen = render_pool.gen;
		void (*fn)(void *, size_t) = render_pool.fn;
		void *ctx = render_pool.ctx;
		size_t count = render_pool.count;
		pthread_mutex_unlock(&render_pool.lock);
		for (;;) {
			size_t i = __atomic_fetch_add(&render_pool.next, 1, __ATOMIC_RELAXED);
			if (i >= count) break;
			fn(ctx, i);
		}
		pthread_mutex_lock(&render_pool.lock);
		if (--render_pool.active == 0) pthread_cond_signal(&render_pool.done_cv);
		pthread_mutex_unlock(&render_pool.lock);
	}
}

static void
render_pool_init(void)
{
	for (int i = 0; i < RENDER_WORKERS; i++) {
		if (pthread_create(&render_pool.threads[i], NULL, render_pool_worker, (void *)(intptr_t)i) == 0)
			render_pool.workers++;
	}
	say("render pool created workers=%d", render_pool.workers);
}

static void
render_parallel(void (*fn)(void *, size_t), void *ctx, size_t count)
{
	pthread_mutex_lock(&render_pool.call_lock);
	pthread_once(&render_pool.once, render_pool_init);
	{
		static bool said;
		if (!said) { said = true; say("render parallel count=%zu workers=%d", count, render_pool.workers); }
	}
	if (render_pool.workers == 0) {
		for (size_t i = 0; i < count; i++) fn(ctx, i);
		pthread_mutex_unlock(&render_pool.call_lock);
		return;
	}
	pthread_mutex_lock(&render_pool.lock);
	render_pool.fn = fn;
	render_pool.ctx = ctx;
	render_pool.count = count;
	render_pool.next = 0;
	render_pool.active = render_pool.workers + 1;
	render_pool.gen++;
	pthread_cond_broadcast(&render_pool.work_cv);
	pthread_mutex_unlock(&render_pool.lock);
	for (;;) {
		size_t i = __atomic_fetch_add(&render_pool.next, 1, __ATOMIC_RELAXED);
		if (i >= count) break;
		fn(ctx, i);
	}
	pthread_mutex_lock(&render_pool.lock);
	if (--render_pool.active == 0) pthread_cond_signal(&render_pool.done_cv);
	while (render_pool.active > 0) pthread_cond_wait(&render_pool.done_cv, &render_pool.lock);
	pthread_mutex_unlock(&render_pool.lock);
	pthread_mutex_unlock(&render_pool.call_lock);
}

static void
render_buffer(struct render_job *job)
{
	uint32_t width = job->width, height = job->height;
	uint64_t began = mach_absolute_time();
	if (job->compact_preview) job->map = isp_preview_prepare(job->isp, job->f, width / 2, height / 2);
	else if (!job->still) job->map = isp_preview_prepare(job->isp, job->f, width, height);
#ifdef CAMERA_LATENCY_TRACE
	uint64_t map_done = mach_absolute_time();
#endif

	if (job->still) job->pieces = (height + 63) / 64;
	render_parallel(render_piece, job, job->pieces);
	if (job->still && job->format != PF_BGRA) {
		uint8_t *yp = CVPixelBufferGetBaseAddressOfPlane(job->pb, 0);
		size_t ys = CVPixelBufferGetBytesPerRowOfPlane(job->pb, 0);
		float gain = job->f->gain_unity ? (float)job->f->gain / (float)job->f->gain_unity : 1.0f;
		int strength, coring;
		uint8_t *hb;

		gain *= job->isp->digital;
		/* v2.4: now that Catmull-Rom 2x upscaling, partial-blend bilateral, 3x3 Gaussian USM,
		 * and the black-toe S-curve preserve native micro-detail, apply a tasteful 7-tap clarity
		 * accent without double-sharpening halos. */
		strength = gain <= 2.0f ? 72 : gain <= 5.0f ? 56 : 36;
		coring = gain <= 2.0f ? 3 : gain <= 5.0f ? 5 : 8;
		/* The front camera is only 1.19x upscaled (2592 -> 3088): it does not need the
		 * full 2x-upscale correction, so halos stay out of its picture. */
		if ((float)width < (float)job->f->width * 1.5f) strength = strength * 3 / 4;
		hb = yp != NULL ? malloc((size_t)width * height) : NULL;
		if (hb != NULL) {
			struct clarity_job cj = { yp, ys, hb, width, height, (height + 63) / 64, strength, coring, false };

			render_parallel(clarity_piece, &cj, cj.pieces);
			cj.apply = true;
			render_parallel(clarity_piece, &cj, cj.pieces);
			free(hb);
		}
	}
	free((void *)job->map);
#ifdef CAMERA_LATENCY_TRACE
	uint64_t dispatch_done = mach_absolute_time();
	{
		static mach_timebase_info_data_t ptb;
		static unsigned pc;
		if (ptb.denom == 0) mach_timebase_info(&ptb);
		if (!job->still && (pc++ % 60 == 0))
			say("render phases %s %ux%u pieces=%u map=%.1f ms dispatch=%.1f ms uptime=%.3f", "x", width, height,
			    job->pieces, (double)(map_done - began) * ptb.numer / ptb.denom / 1e6,
			    (double)(dispatch_done - map_done) * ptb.numer / ptb.denom / 1e6,
			    (double)dispatch_done * ptb.numer / ptb.denom / 1e9);
	}
#endif
	if (job->still) {
		static mach_timebase_info_data_t tb;

		if (tb.denom == 0) {
			mach_timebase_info(&tb);
		}
		say("%s: %ux%u made of every pixel in %.0f ms", "StillImage", width, height,
		    (double)(mach_absolute_time() - began) * tb.numer / tb.denom / 1e6);
	}
	CVPixelBufferUnlockBaseAddress(job->pb, 0);
}

/* Only the stream worker calls into the graph, under the stream lock. */
static bool
publish_buffer(struct stream *s, struct output *out, const struct hakios_camera_frame *f,
    CFDictionaryRef metadata, CVPixelBufferRef pb, uint32_t pf, uint32_t width, uint32_t height)
{
	(void)s;
#ifdef POLARIS_CAMERA_TRACE
	if(out->delivered==0) {
		CVPixelBufferLockBaseAddress(pb,kCVPixelBufferLock_ReadOnly);
		const uint8_t *pixels=CVPixelBufferIsPlanar(pb)?CVPixelBufferGetBaseAddressOfPlane(pb,0):CVPixelBufferGetBaseAddress(pb);
		size_t pitch=CVPixelBufferIsPlanar(pb)?CVPixelBufferGetBytesPerRowOfPlane(pb,0):CVPixelBufferGetBytesPerRow(pb);
		unsigned total=0,count=0;
		if(pixels)for(unsigned y=0;y<height;y+=32)for(unsigned x=0;x<width;x+=32){total+=pixels[(size_t)y*pitch+(pf==PF_BGRA?4*x:x)];count++;}
		say("%s pixel check mean=%u pitch=%zu surface=%u",out->name,count?total/count:0,pitch,CVPixelBufferGetIOSurface(pb)?IOSurfaceGetID(CVPixelBufferGetIOSurface(pb)):0);
		CVPixelBufferUnlockBaseAddress(pb,kCVPixelBufferLock_ReadOnly);
	}
#endif
	CVBufferSetAttachment(pb, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_601_4, kCVAttachmentMode_ShouldPropagate);
	CVBufferSetAttachment(pb, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
	CVBufferSetAttachment(pb, kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_ITU_R_709_2,
	    kCVAttachmentMode_ShouldPropagate);

	if (metadata != NULL) {
		CFMutableDictionaryRef m = CFDictionaryCreateMutableCopy(NULL, 0, metadata);

		CVBufferSetAttachment(pb, md_attachment, m, kCVAttachmentMode_ShouldPropagate);
		CFRelease(m);
	}

	CMTime pts = CMClockMakeHostTimeFromSystemUnits(f->time);
#ifdef CAMERA_LATENCY_TRACE
	uint64_t handler_began = mach_absolute_time();
#endif
	((pixel_buffer_handler)out->handler)(pb, pts);
#ifdef CAMERA_LATENCY_TRACE
	{
		static mach_timebase_info_data_t tb;
		if (tb.denom == 0) mach_timebase_info(&tb);
		if (out->delivered < 4 || out->delivered % 30 == 0)
			say("publish %s handler took %.1f ms (frame %llu delivered=%llu)", out->name,
			    (double)(mach_absolute_time() - handler_began) * tb.numer / tb.denom / 1e6,
			    (unsigned long long)f->sequence, (unsigned long long)out->delivered);
	}
#endif
	/*
	 * The moving picture's buffers are kept for HELD frames after they are given. The preview's pool
	 * would otherwise hand a buffer straight back -- the graph lets go of it as soon as it has passed
	 * it on -- while it is still on its way to the screen (the preview sink, Camera.app's image queue,
	 * the window server copying it), and the next frame drawn into it showed as bands of two frames,
	 * torn across. Kept, they make the pool take others. (One kept was not enough.)
	 */
	if (strcmp(out->name, "StillImage") != 0) {
		if (out->held[out->held_next] != NULL) {
			CVPixelBufferRelease(out->held[out->held_next]);
		}
		out->held[out->held_next] = pb;
		out->held_next = (out->held_next + 1) % HELD;
	} else {
		CVPixelBufferRelease(pb);
	}
	if (out->delivered == 0) {
		say("%s: the first picture given (%ux%u %c%c%c%c)", out->name, width, height, pf >> 24, pf >> 16 & 255,
		    pf >> 8 & 255, pf & 255);
	}
	out->delivered++;
#ifdef CAMERA_LATENCY_TRACE
	if (out->delivered % 30 == 1)
		say("delivered %s %ux%u count=%llu (frame %llu)", out->name, width, height, (unsigned long long)out->delivered,
		    (unsigned long long)f->sequence);
#endif
	return true;
}

/* A single in-flight photo owns its RAW snapshot and locked graph buffer.
 * Keep the graph objects alive until publication or stream cancellation. */
struct still_task {
	dispatch_group_t group;
	struct render_job job;
	struct isp isp;
	struct hakios_camera_frame frame;
	uint8_t *raw;
	CFDictionaryRef metadata, config;
	CFTypeRef handler;
	struct output *output;
};

static void
wait_for_shutter_reader(void *ctx)
{
	/* LOCAL_PEERPID needs a connected peer. Closing immediately after
	 * send can make it fail before Camera gets scheduled to accept. Keep
	 * the socket alive until the reader closes, off both render queues. */
	int fd = (int)(intptr_t)ctx;
	struct pollfd wait = { .fd = fd, .events = POLLIN };
	(void)poll(&wait, 1, 500);
	close(fd);
}

static bool
send_quick_preview(const struct isp *isp, const struct hakios_camera_frame *frame, const uint8_t *raw, bool solid)
{
	if (access(quick_address.sun_path, F_OK) != 0) return false;
	int fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0) return false;
	int one = 1;
	int capacity = 65536;
	if (setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &capacity, sizeof(capacity)) ||
	    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)) ||
	    fcntl(fd, F_SETFL, O_NONBLOCK) ||
	    connect(fd, (const struct sockaddr *)&quick_address, sizeof(quick_address)) ||
	    !quick_peer(fd, "/Applications/Camera.app/Camera")) {
#ifdef CAMERA_LATENCY_TRACE
		say("shutter preview unavailable errno=%d", errno);
#endif
		close(fd);
		return false;
	}
	struct quick_frame *out = malloc(sizeof(*out));
	if (out) {
		if (solid || !isp || !frame || !raw) memset(out, 0xff, sizeof(*out));
		else isp_render_bgra(isp, frame, raw, (uint8_t *)out, sizeof(out->bgra[0]),
		    QUICK_WIDTH, QUICK_HEIGHT, 0, QUICK_HEIGHT);
		size_t sent = 0;
		while (sent < sizeof(*out)) {
			ssize_t n = send(fd, (uint8_t *)out + sent, sizeof(*out) - sent, 0);
			if (n <= 0) break;
			sent += (size_t)n;
		}
#ifdef CAMERA_LATENCY_TRACE
		say("shutter preview sent=%zu", sent);
#endif
		bool delivered = sent == sizeof(*out);
		free(out);
		if (delivered) {
			dispatch_async_f(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0),
			    (void *)(intptr_t)fd, wait_for_shutter_reader);
			return true;
		}
	}
	close(fd);
	return false;
}

static void
send_shutter_preview(const struct still_task *task)
{
	(void)send_quick_preview(task ? &task->isp : NULL, task ? &task->frame : NULL, task ? task->raw : NULL, task == NULL);
}

static void
render_photo(void *context)
{
	struct still_task *task = context;
	send_shutter_preview(task);
	render_buffer(&task->job);
}

static void
finish_photo(struct stream *s, struct still_task *task, bool cancel)
{
	if (!task->raw) return;
	if (dispatch_group_wait(task->group, cancel ? DISPATCH_TIME_FOREVER : DISPATCH_TIME_NOW)) return;
	struct output *out = task->output;
	struct render_job *job = &task->job;
	if (!cancel && s->graph_running && out->config == task->config && out->handler == task->handler && out->enabled) {
		publish_buffer(s, out, &task->frame, task->metadata, job->pb, job->format, job->width, job->height);
		say("the photograph is given (%llu so far)", (unsigned long long)++s->stills_given);
	} else {
		CVPixelBufferRelease(job->pb);
	}
	if (task->metadata) CFRelease(task->metadata);
	CFRelease(task->config);
	CFRelease(task->handler);
	free(task->raw);
	task->raw = NULL;
}

static bool
deliver(struct stream *s, struct output *out, const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw,
    CFDictionaryRef metadata, struct still_task *task)
{
	CVPixelBufferRef pb = output_buffer(out);
	uint32_t pf, width, height;

	(void)s;
	if (pb == NULL) {
		return false;
	}
	pf = CVPixelBufferGetPixelFormatType(pb);
	width = (uint32_t)CVPixelBufferGetWidth(pb);
	height = (uint32_t)CVPixelBufferGetHeight(pb);
	if (width == 0 || height == 0 || (pf != PF_420F && pf != PF_420V && pf != PF_BGRA)) {
		if (out->delivered == 0 && out->said_shape == false) {
			out->said_shape = true;
			say("%s: %ux%u %c%c%c%c buffers are not for this ISP", out->name, width, height, pf >> 24, pf >> 16 & 255,
			    pf >> 8 & 255, pf & 255);
		}
		CVPixelBufferRelease(pb);
		return false;
	}
	CVPixelBufferLockBaseAddress(pb, 0);

	struct render_job job = { isp, f, raw, pb, pf, width, height, 8, strcmp(out->name, "StillImage") == 0 && pf != PF_BGRA, NULL, false };
	/* Small preview tiles let faster cores take more work. Eight equal strips
	 * make every frame wait for the slowest strip on the little CPU cluster.
	 * Keep the full-resolution photograph's existing rendering path. */
	if (strcmp(out->name, "StillImage") != 0) {
		job.pieces = (height + 31) / 32;
	}
	if (strcmp(out->name, "PrimaryScaler") == 0) {
		/* Publish when rendering starts, not when it finishes: while an older
		 * rendered frame waits in the capture graph, this frame is already
		 * the newer one and lets the preview node discard that stale wait. */
		hakios_camera_preview_submitted(f->time);
	}
	/* Use isp_render_viewfinder_hq (fast integer path + Catmull-Rom horizontal reconstruction +
	 * high-ISO UV denoise + light USM) for Photo preview (1654x1240) and Video (1280x720) so
	 * worker() finishes in ~6-10 ms (well inside 33.3 ms) and never misses 30 fps VSYNCs. */
	if (!job.still && (s->format_index == 0 || s->format_index == 1)) {
		uint32_t min_w = s->format_index == 1 ? 1200u : 1400u;
		job.compact_preview = pf == PF_420F && width >= min_w && height >= 2 && !(width & 1) && !(height & 1);
		if (job.compact_preview) job.pieces = (height + 47) / 48;
	}
	if (job.still && task->group) {
		size_t bytes = (size_t)f->stride * f->height;
		task->raw = malloc(bytes);
		if (task->raw) {
			memcpy(task->raw, raw, bytes);
			task->isp = *isp;
			task->frame = *f;
			task->metadata = metadata ? CFRetain(metadata) : NULL;
			task->config = CFRetain(out->config);
			task->handler = CFRetain(out->handler);
			task->output = out;
			task->job = job;
			task->job.raw = task->raw;
			task->job.f = &task->frame;
			task->job.isp = &task->isp;
			dispatch_group_async_f(task->group, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0),
			    task, render_photo);
			return true;
		}
	}
#ifdef CAMERA_LATENCY_TRACE
	uint64_t render_began = mach_absolute_time();
#endif
	render_buffer(&job);
#ifdef CAMERA_LATENCY_TRACE
	{
		static mach_timebase_info_data_t tb;
		if (tb.denom == 0) mach_timebase_info(&tb);
		if (out->delivered < 4 || out->delivered % 30 == 0)
			say("render %s %ux%u took %.1f ms (frame %llu delivered=%llu uptime=%.3f)", out->name, width, height,
			    (double)(mach_absolute_time() - render_began) * tb.numer / tb.denom / 1e6,
			    (unsigned long long)f->sequence, (unsigned long long)out->delivered,
			    (double)mach_absolute_time() * tb.numer / tb.denom / 1e9);
	}
#endif
	return publish_buffer(s, out, f, metadata, pb, pf, width, height);
}

/*
 * The scene's light as the cameras' tuning measures it (Qualcomm's lux index, higher is darker): about
 * 46 a doubling of exposure times gain, 197 at a 33 ms exposure and 1x -- the black level's ranges in
 * the tuning of the wide camera pair lux indexes with gains, 195-200 with 1-1.1x and 380-385 with
 * 15.9-16x, at the longest exposure a frame at 30 a second allows.
 */
static float
lux_index(const struct isp *isp, const struct hakios_camera_frame *f)
{
	double exposure = f->exposure_lines * (double)f->line_ns / 1e9 * f->gain / f->gain_unity * isp->digital;

	return (float)(197 + 46 * log2(exposure > 1e-6 ? exposure / 0.0333 : 1e-6 / 0.0333));
}

/*
 * The light's colour temperature: where the white balance is on the line of the tuning's reference
 * lights; without them, guessed from how much more the blue is raised than the red, by what is typical of a phone's sensor --
 * blue's gain over red's about 0.8 in daylight (6500 K), 1.3 under a fluorescent tube (4000 K), 2 under
 * a filament lamp (2850 K) -- between those on the logarithm of the ratio, and no further.
 */
static float
colour_temperature(const struct isp *isp)
{
	static const float ratio[3] = { 0.8f, 1.3f, 2.0f }, kelvin[3] = { 6500, 4000, 2850 };
	float r = isp->wb[0] > 0 ? isp->wb[2] / isp->wb[0] : 1, cct = isp_cct(isp);

	if (cct > 0) {
		return cct;     /* (by the tuning's reference lights) */
	}

	if (r <= ratio[0]) {
		return kelvin[0];
	}
	for (int i = 1; i < 3; i++) {
		if (r <= ratio[i]) {
			float t = logf(r / ratio[i - 1]) / logf(ratio[i] / ratio[i - 1]);

			return kelvin[i - 1] + t * (kelvin[i] - kelvin[i - 1]);
		}
	}
	return kelvin[2];
}

/*
 * Focus, where the camera has a lens motor (the frames' focus is a position, not HAKIOS_CAMERA_NO_FOCUS:
 * the wide camera's): by contrast, as there is nothing else to go by -- the sensor's phase-detection
 * pixels are not read. A search climbs from where the lens is: a step of AF_STEP one way, on that way
 * while the middle of the picture gets sharper, back the other way if the first step was not, until
 * two steps in a row are less sharp than the sharpest (or the travel, AF_NEAR to AF_FAR, ends); then
 * around the sharpest in steps of AF_FINE, and there it stays. Each place is measured two frames after
 * the lens was told to go there (it settles in less than one). The lens is only ever moved a step at a
 * time: thrown across its travel it knocked, audibly, against its stop at 0. In focus, it stays until
 * the middle has been a good deal less sharp or quite differently lit for a second, and then until
 * the picture has kept still for a third of one: no searching while the phone is being moved.
 * A focus asked for (a tap: AutoFocusNow, on the window AFWindowParams gave) sweeps instead: the
 * lens is walked to the nearer end of its travel, then measured towards the other in steps of
 * AF_STEP until it is past the sharpest (two steps in a row well under it), then around the sharpest
 * -- it finds what was tapped however far out of focus it was, where the climb gave up on the flat
 * of the curve.
 */
enum { AF_WATCH, AF_STEADY, AF_CLIMB, AF_SWEEP, AF_FINE_SEARCH, AF_SETTLE };
#define AF_STEP         64
#define AF_FINE         8
#define AF_MICRO        6

struct af {
	int             state;
	uint32_t        near_dac, far_dac; /* sensor-specific AK7372 bounds */
	uint32_t        at, target;     /* where the lens was told to go; where it is going a step at a time */
	unsigned        wait;           /* frames before the next measurement */
	int             way;            /* +1 nearer, -1 further */
	bool            turned;
	unsigned        worse;          /* steps in a row less sharp than the sharpest */
	uint32_t        start, best, fine_to, fine_step;
	float           best_sharpness;
	/* Fine-search samples for 3-point parabolic sub-step peak interpolation */
	uint32_t        fine_pos[8];
	float           fine_val[8];
	unsigned        fine_n;
	float           sharpness, level;       /* in focus: the middle's, to watch */
	float           last_sharpness, last_level;
	unsigned        unlike, steady, steps;
	bool            now;            /* asked for: no waiting for the picture to keep still */
	bool            sweep;          /* ... and the whole travel measured */
	unsigned        watch_skip;
	float           sum_sharpness, sum_level;
	unsigned        measured;
};

static void
af_go(int device, struct af *af, uint32_t target)
{
	struct hakios_camera_command c = { .command = HAKIOS_CAMERA_FOCUS };

	af->target = target < af->near_dac ? af->near_dac : target > af->far_dac ? af->far_dac : target;
	c.a = af->at < af->target ? (af->target - af->at > AF_STEP ? af->at + AF_STEP : af->target) :
	    (af->at - af->target > AF_STEP ? af->at - AF_STEP : af->target);
	af->at = c.a;
	/*
	 * The lens settles in a few milliseconds; what is spoilt is the frame being exposed while it moved
	 * (written at a frame's end, the next one's exposure has begun): one frame let go by before a
	 * measurement, none on the way.
	 */
	af->wait = af->at == af->target ? 1 : 0;
	af->steps++;
	af->sum_sharpness = af->sum_level = 0;
	af->measured = 0;
	(void)write(device, &c, sizeof(c));
}

static void
af_start_fine(int device, struct af *af)
{
	uint32_t span = 3 * AF_FINE;
	uint32_t lo = af->best > span + af->near_dac ? af->best - span : af->near_dac;
	uint32_t hi = af->best + span > af->far_dac ? af->far_dac : af->best + span;
	af->state = AF_FINE_SEARCH;
	af->fine_step = AF_FINE;
	af->fine_to = hi;
	af->fine_n = 0;
	af_go(device, af, lo);
}

static void
af_start_micro_cdaf(int device, struct af *af, float cur_sharpness)
{
	uint32_t lo = af->at > AF_MICRO + af->near_dac ? af->at - AF_MICRO : af->near_dac;
	uint32_t hi = af->at + AF_MICRO > af->far_dac ? af->far_dac : af->at + AF_MICRO;
	af->best = af->at;
	af->best_sharpness = cur_sharpness;
	af->steps = 0;
	af->state = AF_FINE_SEARCH;
	af->fine_step = AF_MICRO;
	af->fine_to = hi;
	af->fine_n = 0;
	af_go(device, af, lo);
}

static void
af_frame(int device, struct af *af, const struct hakios_camera_frame *f, const uint8_t *raw, const float window[4], bool locked)
{
	float level, sharpness;
	unsigned needed = f->gain >= 16 * f->gain_unity ? 2 : 1;      /* (in the dark, two frames to a measurement) */

	if (f->focus == HAKIOS_CAMERA_NO_FOCUS) {
		return;
	}
	if (af->near_dac == 0 && af->far_dac == 0) {
		/* IMX363 AK7372: 100..600 (matching Polaris-v4 near-focus headroom); S5K3M3 tele: 128..528 */
		af->near_dac = f->sensor == 3 ? 128 : 100;
		af->far_dac = f->sensor == 3 ? 528 : 600;
	}
	if (af->at == 0 && af->target == 0) {
		af->at = af->target = f->focus;         /* (where the kernel put it) */
	}
	if (af->wait > 0) {
		af->wait--;
		return;
	}
	if (af->at != af->target) {
		af_go(device, af, af->target);          /* (the next step of a longer way) */
		return;
	}
	/* While in focus, sample sharpness every fourth frame: a 15 Hz
	 * scene-change watch is enough and frees CPU on every frame. */
	if (af->state == AF_WATCH && !af->now) {
		if (++af->watch_skip < 4) return;
		af->watch_skip = 0;
	}
	sharpness = isp_sharpness(f, raw, window[0], window[1], window[2], window[3], &level);
	af->sum_sharpness += sharpness;
	af->sum_level += level;
	if (++af->measured < needed) {
		return;
	}
	sharpness = af->sum_sharpness / af->measured;
	level = af->sum_level / af->measured;
	af->sum_sharpness = af->sum_level = 0;
	af->measured = 0;
	switch (af->state) {
	case AF_WATCH:
		if (locked || (af->sharpness > 0 && sharpness > af->sharpness * 0.6f && level > af->level * 0.7f &&
		    level < af->level * 1.4f)) {
			af->unlike = 0;
			return;
		}
		if (af->sharpness > 0 && ++af->unlike < 24) {
			return;
		}
		af->state = AF_STEADY;
		af->steady = 0;
		af->last_sharpness = sharpness;
		af->last_level = level;
		return;
	case AF_STEADY:
		if (fabsf(sharpness - af->last_sharpness) < 0.15f * af->last_sharpness && fabsf(level - af->last_level) < 0.1f * af->last_level) {
			af->steady++;
		} else {
			af->steady = 0;
		}
		af->last_sharpness = sharpness;
		af->last_level = level;
		if (af->steady < 8 && !af->now) {
			return;
		}
		af->now = false;
		if (af->sweep) {
			af->sweep = false;
			af->state = AF_SWEEP;
			af->best_sharpness = -1;
			af->worse = 0;
			af->steps = 0;
			af->way = af->at - af->near_dac < af->far_dac - af->at ? 1 : -1;
			af_go(device, af, af->way > 0 ? af->near_dac : af->far_dac);
			return;
		}
		af->state = AF_CLIMB;
		af->best = af->start = af->at;
		af->best_sharpness = sharpness;
		af->way = af->at + AF_STEP > af->far_dac ? -1 : 1;
		af->turned = false;
		af->worse = 0;
		af->steps = 0;
		af_go(device, af, (uint32_t)((int)af->at + af->way * AF_STEP));
		return;
	case AF_CLIMB: {
		int next = (int)af->at + af->way * AF_STEP;
		bool end = next < (int)af->near_dac || next > (int)af->far_dac;

		if (sharpness > af->best_sharpness * 1.02f) {
			af->best = af->at;
			af->best_sharpness = sharpness;
			af->worse = 0;
		} else {
			af->worse++;
		}
		if (af->worse < 2 && !end) {
			af_go(device, af, (uint32_t)next);
			return;
		}
		next = (int)af->best - af->way * AF_STEP;
		if (!af->turned && af->best == af->start && next >= (int)af->near_dac && next <= (int)af->far_dac) {
			af->turned = true;
			af->way = -af->way;
			af->worse = 0;
			af_go(device, af, (uint32_t)next);
			return;
		}
		af_start_fine(device, af);
		return;
	}
	case AF_SWEEP:
		say("focus: sweep s%u: %u %.4f", f->sensor, af->at, sharpness);
		if (sharpness > af->best_sharpness) {
			af->best = af->at;
			af->best_sharpness = sharpness;
			af->worse = 0;
		} else if (sharpness < af->best_sharpness * 0.85f) {
			af->worse++;
		}
		if (af->worse < 2 && (int)af->at + af->way * AF_STEP >= (int)af->near_dac &&
		    (int)af->at + af->way * AF_STEP <= (int)af->far_dac) {
			af_go(device, af, (uint32_t)((int)af->at + af->way * AF_STEP));
			return;
		}
		af_start_fine(device, af);
		return;
	case AF_FINE_SEARCH: {
		uint32_t step = af->fine_step ? af->fine_step : AF_FINE;
		if (af->fine_n < 8) {
			af->fine_pos[af->fine_n] = af->at;
			af->fine_val[af->fine_n] = sharpness;
			af->fine_n++;
		}
		if (sharpness > af->best_sharpness) {
			af->best = af->at;
			af->best_sharpness = sharpness;
		}
		if (af->at + step <= af->fine_to) {
			af_go(device, af, af->at + step);
			return;
		}
		/* 3-point parabolic interpolation around the peak fine sample */
		uint32_t peak = af->best;
		unsigned best_i = 0;
		for (unsigned k = 0; k < af->fine_n; k++) {
			if (af->fine_val[k] > af->fine_val[best_i]) best_i = k;
		}
		if (best_i > 0 && best_i + 1 < af->fine_n) {
			float y0 = af->fine_val[best_i - 1], y1 = af->fine_val[best_i], y2 = af->fine_val[best_i + 1];
			float denom = (y0 - 2.0f * y1 + y2);
			if (denom < -1e-6f) {
				float delta = 0.5f * (y0 - y2) / denom;
				if (delta > -0.5f && delta < 0.5f) {
					int est = (int)lroundf((float)af->fine_pos[best_i] + delta * (float)step);
					if (est < (int)af->near_dac) est = (int)af->near_dac;
					if (est > (int)af->far_dac) est = (int)af->far_dac;
					peak = (uint32_t)est;
				}
			}
		}
		af->best = peak;
		af->state = AF_SETTLE;
		af_go(device, af, af->best);
		return;
	}
	case AF_SETTLE:
		af->state = AF_WATCH;
		af->sharpness = sharpness;
		af->level = level;
		af->unlike = 0;
		say("focus: s%u lens at %u after %u moves (sharpness %.3f)", f->sensor, af->at, af->steps, sharpness);
		return;
	}
}

/* the sensor's colour tuning, when the image has one (fw/camera-<sensor>.isp, tools/camtuning.py) */
static void
load_tuning(struct isp *isp, uint32_t sensor)
{
	static const char *const names[] = { "ov02b10", "imx363", "ov5675", "s5k3m3" };
	char path[96];

	if (sensor >= sizeof(names) / sizeof(names[0])) {
		return;
	}
	snprintf(path, sizeof(path), "/polaris/fw/camera-%s.isp", names[sensor]);
	if (isp_load_tuning(isp, path)) {
		say("the %s's colour tuning from %s: %u colour matrices' lights, %u lens shadings'", names[sensor], path,
		    isp->tuning->ccm.lights, isp->tuning->lsc.lights);
	} else {
		say("no colour tuning for the %s (%s): no colour matrix, no lens shading", names[sensor], path);
		isp_set_ccm(isp, (const float[9]){ 1, 0, 0, 0, 1, 0, 0, 0, 1 });
		isp->lsc.on = false;
	}
}

/* Check whether a kernel frame header matches the requested sensor and mode. */
static bool
mode_matches_header(uint32_t want_sensor, uint32_t want_mode, const struct hakios_camera_frame *h)
{
	if (h->sensor != want_sensor) return false;
	if (want_sensor == 1) {
		if (want_mode == 0) return h->width >= 4000;
		if (want_mode == 2) return h->width == 1920 && h->height == 1080;
		if (want_mode == 5) return h->width == 1280 && h->height == 720;
		if (want_mode == 8) return h->width == 2016 && h->height == 1512;
	} else if (want_sensor == 3) {
		if (want_mode == 0) return h->width >= 4000;
		if (want_mode == 1) return h->width == 2104 && h->height == 1560;
	}
	return true;
}

static void
desired_sensor_mode(const struct stream *s, float zoom, float lux, bool using_tele, bool tele_failed,
    uint32_t active_sensor, uint32_t active_mode, uint32_t *out_sensor, uint32_t *out_mode)
{
	uint32_t base = s->camera->sensor;
	int fmt = s->format_index;

	if (base == 1) {
		if (fmt == 2) { *out_sensor = 1; *out_mode = 5; return; }            /* Slo-Mo 720p@120 */
		if (fmt == 1 || fmt == 3) {
			/* IMX363 mode 2 (1920x1080, real line_ns=20.39 us -> 40 fps max) reaches true 30 fps
			 * with compact_preview; mode 8 (2016x1512, real line_ns=34.39 us) caps at 18.2 fps. */
			*out_sensor = 1; *out_mode = 2; return;
		}
		/* Photo mode 2x+ strategy:
		 * 1) Outdoor daylight & bright indoor lighting (IMX363 lux <= 260, S5K3M3 exit > 380
		 *    to absorb the +83 lux offset of f/2.4 1.0um vs f/1.8 1.4um plus ~0.8 stop
		 *    hysteresis with zero ping-pong):
		 *    use S5K3M3 mode 0 (true 4208x3120 12MP — NOT vertical-line-skipping mode 1!).
		 * 2) Dim indoor / normal night at >= 1.5x zoom (including 2x):
		 *    stay on IMX363 (f/1.8 + 1.4um + OIS = 3.5x more light than S5K3M3 mode 0) in
		 *    mode 0 (full 4032x3024) for In-Sensor 2x Crop = true 2016x1512 Bayer pixels,
		 *    matching 1x sharpness and noise!
		 * 3) Pitch dark (lux > 355) or 1x (< 1.5x): IMX363 mode 8 (2016x1512 2x2 hw binning). */
		if (!tele_failed) {
			if (!using_tele && zoom >= 1.95f && lux >= 0.0f && lux <= 260.0f) {
				*out_sensor = 3; *out_mode = 0; return;
			}
			if (using_tele && zoom >= 1.88f && (lux < 0.0f || lux <= 380.0f)) {
				*out_sensor = 3; *out_mode = 0; return;
			}
		}
		if (using_tele && zoom >= 1.50f) {
			/* Stepping down from S5K3M3 due to low light: go directly to IMX363 mode 0
			 * (In-Sensor 2x), not mode 8, because lux here is S5K3M3's (+83 higher). */
			*out_sensor = 1; *out_mode = 0; return;
		}
		bool on_wide_full = (active_sensor == 1 && active_mode == 0);
		if (on_wide_full) {
			if (zoom >= 1.40f && (lux < 0.0f || lux <= 355.0f)) {
				*out_sensor = 1; *out_mode = 0; return;
			}
		} else {
			if (zoom >= 1.50f && (lux < 0.0f || lux <= 315.0f)) {
				*out_sensor = 1; *out_mode = 0; return;
			}
		}
		*out_sensor = 1; *out_mode = 8;
		return;
	}
	if (base == 3) {
		*out_sensor = 3;
		*out_mode = 0; /* S5K3M3 full 4208x3120@30 (avoid vertical-line-skipping mode 1) */
		return;
	}
	*out_sensor = base;
	*out_mode = 0;
}

/* Warm-start 3A/AF cache per sensor (1=IMX363, 2=OV5675, 3=S5K3M3),
 * inspired by Polaris-iOS26.5-v4 cam_warm_save: restores exposure, WB, and focus
 * within 180s across lens switches or re-opens for instant startup without flash. */
struct cam_warm_entry {
	bool valid;
	uint64_t saved_ns;
	uint32_t lines, gain, frame_lines, line_ns, focus;
	float wb[3], lux, cct;
};
static struct cam_warm_entry cam_warm[4];
static pthread_mutex_t cam_warm_lock = PTHREAD_MUTEX_INITIALIZER;

static uint64_t
cam_now_ns(void)
{
	static mach_timebase_info_data_t tb;
	if (tb.denom == 0) mach_timebase_info(&tb);
	return (uint64_t)((long double)mach_absolute_time() * tb.numer / tb.denom);
}

static void
cam_warm_save(uint32_t sensor, const struct hakios_camera_frame *f, const struct isp *isp, const struct af *af, float lux, float cct)
{
	if (sensor == 0 || sensor >= 4 || !f || !f->exposure_lines || !f->gain) return;
	pthread_mutex_lock(&cam_warm_lock);
	struct cam_warm_entry *w = &cam_warm[sensor];
	w->valid = true;
	w->saved_ns = cam_now_ns();
	w->lines = f->exposure_lines;
	w->gain = f->gain;
	w->frame_lines = f->frame_lines ? f->frame_lines : f->frame_lines_min;
	w->line_ns = f->line_ns;
	w->focus = (af && af->at > 0) ? af->at : f->focus;
	w->wb[0] = isp->wb[0]; w->wb[1] = isp->wb[1]; w->wb[2] = isp->wb[2];
	w->lux = lux;
	w->cct = cct;
	pthread_mutex_unlock(&cam_warm_lock);
}

static bool
cam_warm_apply(uint32_t sensor, int device, const struct hakios_camera_frame *head, struct isp *isp, struct af *af, float *lux, float *cct)
{
	if (sensor == 0 || sensor >= 4 || !head) return false;
	struct cam_warm_entry copy;
	pthread_mutex_lock(&cam_warm_lock);
	copy = cam_warm[sensor];
	pthread_mutex_unlock(&cam_warm_lock);
	uint64_t now = cam_now_ns();
	if (!copy.valid || now < copy.saved_ns || (now - copy.saved_ns) > 180000000000ULL) return false;
	uint64_t age_ns = now - copy.saved_ns;
	isp->wb[0] = copy.wb[0]; isp->wb[1] = copy.wb[1]; isp->wb[2] = copy.wb[2];
	/* Never restore stale lux across a sensor/mode switch: a cached lux from an earlier
	 * scene can immediately trigger a false lens ping-pong before AE measures the live frame. */
	(void)lux;
	if (copy.cct > 0) *cct = copy.cct;
	uint32_t lines = copy.lines, gain = copy.gain;
	/* Only restore cached exposure/gain when fresh (<= 3s, e.g. instant s1 m8<->m0 switch);
	 * older exposure (e.g. 40s-old dark maxed-out gain) causes a bright flash on lens switch. */
	bool applied_ae = false;
	if (age_ns <= 3000000000ULL) {
		if (copy.line_ns && head->line_ns && copy.line_ns != head->line_ns) {
			uint64_t scaled = ((uint64_t)lines * copy.line_ns + head->line_ns / 2) / head->line_ns;
			lines = scaled > 65000 ? 65000 : (uint32_t)scaled;
		}
		uint32_t fl = lines + head->margin > head->frame_lines_min ? lines + head->margin : head->frame_lines_min;
		if (fl > 2 * head->frame_lines_min) fl = 2 * head->frame_lines_min;
		if (lines < 4) lines = 4;
		if (head->margin && lines > fl - head->margin) lines = fl - head->margin;
		gain = copy.gain < head->gain_unity ? head->gain_unity : copy.gain;
		if (head->gain_max && gain > head->gain_max) gain = head->gain_max;
		struct hakios_camera_command ce = { .command = HAKIOS_CAMERA_EXPOSURE, .a = lines, .b = gain, .c = fl };
		(void)write(device, &ce, sizeof(ce));
		isp->asked_lines = lines;
		isp->asked_gain = gain;
		isp->asked_frame_lines = fl;
		isp->asked = true;
		applied_ae = true;
	}
	if (head->focus != HAKIOS_CAMERA_NO_FOCUS && copy.focus != HAKIOS_CAMERA_NO_FOCUS && copy.focus > 0) {
		struct hakios_camera_command cf = { .command = HAKIOS_CAMERA_FOCUS, .a = copy.focus };
		(void)write(device, &cf, sizeof(cf));
		af->at = af->target = copy.focus;
	}
	say("stream: warm-start s%u (age=%.1fs ae=%d lines=%u gain=%u focus=%u wb=%.2f/%.2f)",
	    sensor, (double)age_ns / 1e9, applied_ae ? 1 : 0, lines, gain, copy.focus, copy.wb[0], copy.wb[2]);
	return true;
}

static bool
preflash_torch_begin(struct stream *s, int *lamp)
{
	*lamp = open("/dev/hakios-torch", O_RDWR);
	if (*lamp < 0) return false;
	uint32_t level = 1000, actual = 0;
	pthread_mutex_lock(&s->lock);
	s->flash_illuminating = true;
	bool queued = write(*lamp, &level, sizeof(level)) == (ssize_t)sizeof(level);
	pthread_mutex_unlock(&s->lock);
	for (unsigned attempt = 0; queued && attempt < 50; attempt++) {
		if (read(*lamp, &actual, sizeof(actual)) == (ssize_t)sizeof(actual) && actual == level) {
			return true;
		}
		usleep(2000);
	}
	bool dummy = false;
	capture_light_restore(s, lamp, &dummy);
	return false;
}

static void *
worker(void *context)
{
	CMBaseObjectRef o = context;
	struct stream *s = stream_of(o);
	struct hakios_camera_frame head;
	struct isp isp;
	struct isp_stats st;
	uint8_t *buffer = NULL;
	size_t bytes = 0;
	uint32_t tuned_for = ~0u;
	uint32_t active_sensor = ~0u, active_mode = ~0u;
	uint32_t pending_sensor = ~0u, pending_mode = 0;
	bool switched = false, quick_pending = false, using_tele = false, tele_failed = false;
	unsigned switch_wait = 0, switch_settle = 0, ae_cooldown = 0;
	float lux = -1, cct = -1;
	unsigned flash_phase = 0, flash_wait = 0, af_still_wait = 0;
	bool af_micro_checked = false;
	int flash_lamp = -1;
	bool flash_is_strobe = false;
	uint64_t flash_started = 0;
	uint64_t front_previous_time = 0;
	float preflash_amb_g = 0.0f;
	uint32_t preflash_amb_lines = 0, preflash_amb_gain = 0;
	struct af af = { 0 };
	int device = open(HAKIOS_CAMERA_DEVICE, O_RDWR), failures = 0;

	pthread_setname_np("hakios-camera");
	pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
	if (device < 0) {
		say("no %s (%s): no frames", HAKIOS_CAMERA_DEVICE, strerror(errno));
		return NULL;
	}
	struct still_task photo = { .group = dispatch_group_create() };
#ifdef CAMERA_LATENCY_TRACE
	bool test_tile = access("/polaris/camera-native-preview-test", F_OK) == 0;
#endif
	isp_init(&isp);
	/* Pre-select desired sensor & mode BEFORE the first read() so the kernel opens
	 * straight into the target mode (e.g. IMX363 2016x1512 binned) with zero wasted start. */
	{
		uint32_t init_sensor = s->camera->sensor, init_mode = 0;
		desired_sensor_mode(s, s->zoom, -1.0f, false, false, ~0u, ~0u, &init_sensor, &init_mode);
		struct hakios_camera_command c0 = { .command = HAKIOS_CAMERA_SENSOR, .a = init_sensor, .b = init_mode };
		(void)write(device, &c0, sizeof(c0));
		__atomic_store_n(&active_camera_sensor, (int)init_sensor, __ATOMIC_RELEASE);
	}
	while (s->running && failures < 5) {
		ssize_t n;
#ifdef CAMERA_LATENCY_TRACE
		uint64_t loop_began = mach_absolute_time(), read_done = 0;
#endif
		pthread_mutex_lock(&s->lock);
		float cur_zoom = s->zoom;
		int cur_fmt = s->format_index;
		pthread_mutex_unlock(&s->lock);
		(void)cur_fmt;

		uint32_t want_sensor = s->camera->sensor, want_mode = 0;
		if (switched && buffer == NULL && pending_sensor != ~0u) {
			/* Keep waiting for the in-flight sensor/mode switch even though lux was reset to -1. */
			want_sensor = pending_sensor;
			want_mode = pending_mode;
		} else if (!flash_phase && !photo.raw) {
			float mode_lux = switch_settle > 0 ? -1.0f : lux;
			desired_sensor_mode(s, cur_zoom, mode_lux, using_tele, tele_failed, active_sensor, active_mode, &want_sensor, &want_mode);
		} else if (active_sensor != ~0u) {
			want_sensor = active_sensor;
			want_mode = active_mode;
		}

		/* Dynamic sensor or resolution mode switch (e.g. Photo -> Video-60 binned, or 1x -> 2x optical tele). */
		if (buffer != NULL && (want_sensor != active_sensor || want_mode != active_mode)) {
			struct hakios_camera_command c = { .command = HAKIOS_CAMERA_SENSOR, .a = want_sensor, .b = want_mode };
			say("camera switch: s%u m%u -> s%u m%u (%s, zoom=%.2fx, fmt=%d)",
			    active_sensor, active_mode, want_sensor, want_mode, s->camera->name, cur_zoom, s->format_index);
			if (write(device, &c, sizeof(c)) != (ssize_t)sizeof(c)) {
				if (want_sensor == 3 && s->camera->sensor == 1) {
					say("telephoto S5K3M3 switch command failed (errno=%d); staying on wide digital zoom", errno);
					tele_failed = true;
				}
			} else {
				if (buffer != NULL && s->frames > 0) {
					cam_warm_save(active_sensor, (const struct hakios_camera_frame *)buffer, &isp, &af, lux, cct);
				}
				free(buffer);
				buffer = NULL;
				bytes = 0;
				switched = true;
				pending_sensor = want_sensor;
				pending_mode = want_mode;
				switch_wait = 0;
				isp.asked = false;
				isp.awb_frames = 0;
				ae_cooldown = 0;
				memset(&af, 0, sizeof(af));
				af_micro_checked = false;
				lux = -1;
				cct = -1;
			}
		}

		if (buffer == NULL) {
			n = read(device, &head, sizeof(head));
			if (n != (ssize_t)sizeof(head)) {
				failures += n < 0 && errno == EAGAIN ? 0 : 1;
				if (n < 0 && errno == EIO) {
					if (want_sensor == 3 && s->camera->sensor == 1) {
						say("telephoto S5K3M3 fault; falling back to wide IMX363");
						tele_failed = true;
						switched = false;
						pending_sensor = ~0u;
						failures = 0;
						continue;
					}
					say("the kernel's camera has had a fault: no frames");
					break;
				}
				continue;
			}
			if (!mode_matches_header(want_sensor, want_mode, &head)) {
				if (!switched) {
					struct hakios_camera_command c = { .command = HAKIOS_CAMERA_SENSOR, .a = want_sensor, .b = want_mode };
					switched = true;
					pending_sensor = want_sensor;
					pending_mode = want_mode;
					switch_wait = 0;
					say("kernel frames s%u %ux%u -> requesting s%u m%u (%s)",
					    head.sensor, head.width, head.height, want_sensor, want_mode, s->camera->name);
					if (write(device, &c, sizeof(c)) != (ssize_t)sizeof(c) &&
					    want_sensor == 3 && s->camera->sensor == 1) {
						tele_failed = true;
						switched = false;
						pending_sensor = ~0u;
					}
				} else if (++switch_wait > 25) {
					if (want_sensor == 3 && s->camera->sensor == 1) {
						say("telephoto S5K3M3 did not arrive; falling back to wide IMX363");
						tele_failed = true;
						switched = false;
						pending_sensor = ~0u;
						switch_wait = 0;
					} else {
						/* Older kernel that ignores mode_idx: accept same sensor's default size. */
						if (head.sensor == want_sensor) {
							active_sensor = head.sensor;
							active_mode = want_mode;
							bytes = sizeof(head) + (size_t)head.stride * head.height;
							buffer = malloc(bytes);
							switched = false;
							pending_sensor = ~0u;
							say("frames of %ux%u from kernel s%u (%s)", head.width, head.height, head.sensor, s->camera->name);
						} else {
							switched = false;
							pending_sensor = ~0u;
							switch_wait = 0;
						}
					}
				}
				continue;
			}
			bool sensor_changed = (active_sensor != ~0u && head.sensor != active_sensor);
			bool mode_changed = (active_sensor == head.sensor && active_mode != ~0u && active_mode != want_mode);
			active_sensor = head.sensor;
			active_mode = want_mode;
			using_tele = (s->camera->sensor == 1 && head.sensor == 3);
			switched = false;
			pending_sensor = ~0u;
			switch_wait = 0;
			if (sensor_changed) switch_settle = 30;
			else if (mode_changed) switch_settle = 12;
			bytes = sizeof(head) + (size_t)head.stride * head.height;
			buffer = malloc(bytes);
			(void)cam_warm_apply(head.sensor, device, &head, &isp, &af, &lux, &cct);
			say("frames of %ux%u from kernel s%u m%u (%s%s)", head.width, head.height,
			    head.sensor, active_mode, s->camera->name, using_tele ? " [optical 2x S5K3M3]" : "");
			continue;
		}
		pthread_mutex_lock(&s->lock);
		struct output *still_output = &s->out[2];
		if (s->flash_pending && !s->stills_wanted) s->flash_pending = false;
		bool flash_asked = s->flash_pending && s->stills_wanted && !photo.raw && !flash_phase && s->graph_running &&
		    still_output->enabled && still_output->handler && still_output->config;
		/* The capture request can precede the still output's pool/config.
		 * Allocate its first buffer before illuminating the scene. */
		if (flash_asked) {
			CVPixelBufferRef warm = output_buffer(still_output);
			if (warm) CVPixelBufferRelease(warm); else flash_asked = false;
		}
		int32_t flash_mode = s->pending_flash_mode;
		if (flash_asked) s->flash_pending = false;
		pthread_mutex_unlock(&s->lock);
		if (flash_asked && (flash_mode == 1 || (flash_mode == 2 && lux > 210))) {
			/* 2-phase flash (Polaris-iOS26.5-v4 pattern):
			 * Phase 1: short 75 mA torch pre-flash to measure subject LED reflectance,
			 * Phase 3: solve exact main-flash exposure & fire 1000 mA /dev/hakios-flash. */
			preflash_amb_g = (float)st.mean[1];
			const struct hakios_camera_frame *prev_f = (const void *)buffer;
			preflash_amb_lines = prev_f->exposure_lines ? prev_f->exposure_lines : head.frame_lines_min / 2;
			preflash_amb_gain = prev_f->gain ? prev_f->gain : head.gain_unity;
			if (preflash_torch_begin(s, &flash_lamp)) {
				flash_is_strobe = false;
				flash_phase = 1;
				flash_wait = 3;
				flash_started = mach_absolute_time();
				say("still flash PRE-FLASH lit (amb_g=%.1f lines=%u gain=%u)",
				    preflash_amb_g, preflash_amb_lines, preflash_amb_gain);
			} else {
				uint32_t fl_lines = head.frame_lines_min / 3;
				if (fl_lines < 64) fl_lines = head.frame_lines_min / 2;
				uint32_t fl_gain = lux > 300.0f ? head.gain_unity * 2 : (uint32_t)(head.gain_unity * 1.25f);
				if (fl_gain < head.gain_unity) fl_gain = head.gain_unity;
				struct hakios_camera_command exposure = { .command = HAKIOS_CAMERA_EXPOSURE,
					.a = fl_lines, .b = fl_gain, .c = head.frame_lines_min };
				if (write(device, &exposure, sizeof(exposure)) == (ssize_t)sizeof(exposure) &&
				    capture_light_begin(s, &flash_lamp, &flash_is_strobe)) {
					flash_phase = 3; flash_wait = 3; flash_started = mach_absolute_time();
				}
			}
		}
		n = read(device, buffer, bytes);
		if (n != (ssize_t)bytes) {
			if (n < 0 && errno == EIO) {
				say("the kernel's camera has had a fault: no more frames");
				break;
			}
			if (n > 0 && (size_t)n != bytes) {
				/* Kernel changed frame dimensions mid-stream: re-probe header. */
				free(buffer);
				buffer = NULL;
				bytes = 0;
				continue;
			}
			failures += n < 0 && errno == EAGAIN ? 0 : 1;
			continue;
		}
		failures = 0;
		if (flash_lamp >= 0) {
			uint64_t elapsed = mach_absolute_time() - flash_started; mach_timebase_info_data_t tb; mach_timebase_info(&tb);
			double elapsed_ms = (double)elapsed * tb.numer / tb.denom / 1e6;
#ifdef CAMERA_LATENCY_TRACE
			say("still capture light staging phase=%u elapsed=%.1f ms discard=%u wanted=%u graph=%d photo_busy=%d strobe=%d",
			    flash_phase, elapsed_ms, flash_wait, s->stills_wanted, s->graph_running, photo.raw != NULL, flash_is_strobe ? 1 : 0);
#endif
			if (elapsed_ms > 1800) {
				say("still capture light timed out before RAW retention");
				capture_light_restore(s, &flash_lamp, &flash_is_strobe);
				flash_phase = 0;
			}
		}
		if (flash_phase == 1) {
			if (flash_wait && --flash_wait) continue;
			/* Measure pre-flash illuminated frame and solve main-flash exposure/gain. */
			const struct hakios_camera_frame *pf = (const void *)buffer;
			const uint8_t *praw = buffer + pf->header_bytes;
			struct isp_stats pst;
			isp_measure(&isp, pf, praw, &pst);
			float pre_g = (float)pst.mean[1];
			float led_delta = pre_g - preflash_amb_g;
			if (led_delta < 1.0f) led_delta = 1.0f;
			/* Main flash is 500 mA x2 vs 75 mA x2 pre-flash (~6.7x luminous flux). */
			float est_main_g = preflash_amb_g + led_delta * 6.7f;
			float target_g = 190.0f;
			float scale = target_g / (est_main_g > 1.0f ? est_main_g : 1.0f);
			double cur_ev = (double)preflash_amb_lines * ((double)preflash_amb_gain / (head.gain_unity ? head.gain_unity : 1));
			double want_ev = cur_ev * (double)scale;
			uint32_t min_lines = head.frame_lines_min / 10;
			if (min_lines < 32) min_lines = 32;
			uint32_t max_lines = head.frame_lines_min / 2;
			uint32_t fl_lines = head.frame_lines_min / 3;
			uint32_t fl_gain = head.gain_unity;
			if (want_ev < (double)fl_lines) {
				fl_lines = (uint32_t)want_ev;
				if (fl_lines < min_lines) fl_lines = min_lines;
				fl_gain = head.gain_unity;
			} else {
				double g = want_ev / (double)fl_lines;
				if (g > 3.0) {
					fl_lines = max_lines;
					g = want_ev / (double)fl_lines;
				}
				if (g < 1.0) g = 1.0;
				if (g > 4.0) g = 4.0;
				fl_gain = (uint32_t)(g * head.gain_unity + 0.5);
			}
			say("still flash PRE-FLASH metered: amb=%.1f pre=%.1f led_delta=%.1f -> main lines=%u gain=%u (est=%.1f)",
			    preflash_amb_g, pre_g, led_delta, fl_lines, fl_gain, est_main_g);
			capture_light_restore(s, &flash_lamp, &flash_is_strobe);
			struct hakios_camera_command exposure = { .command = HAKIOS_CAMERA_EXPOSURE,
				.a = fl_lines, .b = fl_gain, .c = head.frame_lines_min };
			if (write(device, &exposure, sizeof(exposure)) == (ssize_t)sizeof(exposure) &&
			    capture_light_begin(s, &flash_lamp, &flash_is_strobe)) {
				flash_phase = 3; flash_wait = 3; flash_started = mach_absolute_time();
			} else {
				flash_phase = 0;
			}
			continue;
		}
		if (flash_phase == 3 && flash_wait && --flash_wait) continue;
#ifdef CAMERA_LATENCY_TRACE
		read_done = mach_absolute_time();
#endif

		const struct hakios_camera_frame *f = (const void *)buffer;
		const uint8_t *raw = buffer + f->header_bytes;
		struct hakios_camera_command c;
		double front_delta_ms = 0.0;
		if (f->sensor == 2) {
			mach_timebase_info_data_t timebase; mach_timebase_info(&timebase);
			if (f->sequence > 1 && front_previous_time && f->time > front_previous_time)
				front_delta_ms = (double)(f->time - front_previous_time) * timebase.numer / timebase.denom / 1e6;
			front_previous_time = f->time;
		}

		pthread_mutex_lock(&s->lock);
		isp.zoom = using_tele ? (s->zoom >= 2.0f ? s->zoom * 0.5f : 1.0f) : s->zoom;
		isp.reported_zoom = s->reported_zoom;
		isp.exposure_scale = s->exposure_scale;
		isp.ae_locked = s->ae_locked;
		isp.awb_locked = s->awb_locked;
		isp.turned = s->camera->turned;
		isp.ae_roi_active = s->ae_roi_active;
		if (s->ae_roi_active) {
			for (unsigned k = 0; k < 4; k++) isp.ae_roi[k] = 0.5f + (s->ae_roi[k] - 0.5f) / isp.zoom;
			if (isp.turned) {
				float x = isp.ae_roi[0], y = isp.ae_roi[1];
				isp.ae_roi[0] = 1 - isp.ae_roi[2]; isp.ae_roi[1] = 1 - isp.ae_roi[3];
				isp.ae_roi[2] = 1 - x; isp.ae_roi[3] = 1 - y;
			}
		}
		/* Respect requested cadence using sensor timing, not consumer read cadence. */
		isp.max_frame_lines = s->min_fps > 0 && f->line_ns ?
		    (uint32_t)fmax(f->frame_lines_min, fmin(2.0 * f->frame_lines_min, 1e9 / (s->min_fps * f->line_ns))) : f->frame_lines_min;
		if (s->startup_frames) s->startup_frames--;
		pthread_mutex_unlock(&s->lock);

#ifdef CAMERA_LATENCY_TRACE
		uint64_t prof0 = mach_absolute_time();
#endif
		bool meter = f->sensor == 2 || s->frames < 2 || (s->frames % 2 == 0);
		if (meter) isp_measure(&isp, f, raw, &st);
#ifdef CAMERA_LATENCY_TRACE
		uint64_t prof1 = mach_absolute_time();
#endif
		if (meter && !flash_phase && !isp.awb_locked) isp_awb(&isp, &st);
#ifdef CAMERA_LATENCY_TRACE
		uint64_t prof2 = mach_absolute_time();
#endif
		if (f->sensor != tuned_for) {
			tuned_for = f->sensor;
			load_tuning(&isp, f->sensor);
		}
		/*
		 * Slowly, a second or so: the colour temperature is guessed from the white balance, the tuning it
		 * picks changes what the white balance sees, and the colour matrix makes every swing of it plain.
		 */
		float cur_lux = lux_index(&isp, f);
		if (lux < 0 || switch_settle > 15) {
			/* During the first 15 frames of a physical lens switch, track live lux directly
			 * without EMA drag while AE converges to the real scene brightness. */
			lux = cur_lux;
		} else {
			lux = lux * 0.9f + cur_lux * 0.1f;
		}
		if (switch_settle > 0) switch_settle--;
		__atomic_store_n(&active_camera_sensor, (int)f->sensor, __ATOMIC_RELEASE);
		__atomic_store_n(&active_camera_dark_scene, (lux > 210.0f) ? 1 : 0, __ATOMIC_RELEASE);
		cct = cct < 0 ? colour_temperature(&isp) : cct * 0.97f + colour_temperature(&isp) * 0.03f;
		isp_tune(&isp, lux, cct);
#ifdef CAMERA_LATENCY_TRACE
		uint64_t prof3 = mach_absolute_time();
		uint64_t prof4 = prof3;
#endif
		/* Run AE strictly on metered frames with a 3-frame pipeline-latency cooldown
		 * so CMOS N+2 exposure writes finish settling in the pixels before re-metering. */
		if (ae_cooldown > 0) ae_cooldown--;
		if (meter && ae_cooldown == 0 && !flash_phase && isp_ae(&isp, f, &st, &c)) {
			ssize_t written = write(device, &c, sizeof(c));
			ae_cooldown = f->sensor == 2 ? 4 : 3;
#ifdef POLARIS_CAMERA_TRACE
			if (s->frames < 8) say("AE request lines=%u gain=%u frame=%u written=%ld errno=%d", c.a, c.b, c.c, (long)written, written < 0 ? errno : 0);
#else
			(void)written;
#endif
		}
#ifdef CAMERA_LATENCY_TRACE
		uint64_t prof5 = mach_absolute_time();
#endif
		float focus_window[4]; bool focus_locked;
		pthread_mutex_lock(&s->lock);
		memcpy(focus_window, s->af_window, sizeof(focus_window)); focus_locked = s->af_locked;
		if (s->af_now) {
			s->af_now = false;
			/* (whatever it was doing: at once, from the next frame) */
			af.state = AF_STEADY;
			af.now = true;
			af.sweep = true;
		}
		pthread_mutex_unlock(&s->lock);
		/* The controls describe the visible crop; AF measures the RAW sensor. */
		for (unsigned k = 0; k < 4; k++) focus_window[k] = 0.5f + (focus_window[k] - 0.5f) / isp.zoom;
		if (isp.turned) {
			float x = focus_window[0], y = focus_window[1];
			focus_window[0] = 1 - focus_window[2]; focus_window[1] = 1 - focus_window[3];
			focus_window[2] = 1 - x; focus_window[3] = 1 - y;
		}
		af_frame(device, &af, f, raw, focus_window, focus_locked);
		isp.af_searching = f->focus != HAKIOS_CAMERA_NO_FOCUS && af.state != AF_WATCH;
		isp.af_locked = focus_locked;
#ifdef CAMERA_LATENCY_TRACE
		uint64_t prof6 = mach_absolute_time();
#endif
		s->frames++;
#ifdef CAMERA_LATENCY_TRACE
		/* A solid test tile exercises both endpoints without invoking
		 * the shutter or sending camera pixels. */
		if (test_tile && !access(quick_address.sun_path, F_OK))
			send_shutter_preview(NULL);
		else
#endif
		{
			/* Camera's shutter tile must not wait for the still capture
			 * pipeline (front capture took over a second to reach the
			 * stream). Serve it from the live preview frame as soon as
			 * the listener appears; the still-task path stays as a
			 * fallback for a stopped preview. */
			if (!quick_pending) {
				if (!access(quick_address.sun_path, F_OK) &&
				    send_quick_preview(&isp, f, raw, false))
					quick_pending = true;
			} else if (access(quick_address.sun_path, F_OK) != 0) {
				quick_pending = false;
			}
		}

		CFDictionaryRef metadata = frame_metadata(&isp, f, &st, s->port);

		/*
		 * Only once the graph has started the stream. Its PixelBufferHandler blocks hand the buffer
		 * to multiStreamCameraSourceNode_sendBufferToBufferServicingThread, which reaches into the
		 * source node's innards: called before the graph is started (or after it has been torn down)
		 * it walks a pointer that is not there yet and mediaserverd dies of SIGSEGV. The frames
		 * before that are read and thrown away, which is also what settles the exposure.
		 */
		if (metadata != NULL) {
			pthread_mutex_lock(&s->metadata_lock);
			if (s->metadata != NULL) {
				CFRelease(s->metadata);
			}
			s->metadata = CFRetain(metadata);
			pthread_mutex_unlock(&s->metadata_lock);
		}
		bool encoding_still = photo.raw != NULL || hakios_camera_photo_encoding();
		pthread_mutex_lock(&s->lock);
		finish_photo(s, &photo, false);
		for (int output_number = 0; s->graph_running && output_number < OUTPUTS; output_number++) {
			int i = flash_lamp >= 0 ? (output_number + 2) % OUTPUTS : output_number;
			struct output *out = &s->out[i];

			/*
			 * The scalers' outputs are the moving picture and are given every frame. The still image
			 * output is the whole sensor (4032x3024) and is the photograph: a frame goes to it only
			 * when the graph has asked for one, which is not something to make thirty times a second.
			 */
			bool still = strcmp(out->name, "StillImage") == 0;

			if (out->handler == NULL || out->config == NULL || !(out->enabled || i == 0)) {
				continue;
			}
			/* Give 12 MP still ISP/JPEG encoding big-core headroom by halving preview cadence while busy. */
			if (!still && encoding_still && (s->frames & 1u) != 0) {
				continue;
			}
			if (still && (photo.raw || s->stills_wanted == 0)) {
				continue;
			}
			/* A shutter request may arrive during this iteration's read or
			 * preview render. Let the next iteration prepare its illumination
			 * before consuming the pending photograph. */
			if (still && s->flash_pending) continue;
			if (still && flash_phase && flash_phase < 3) continue;
			/* Pre-shutter sharpness check & micro-CDAF (matching Polaris-v4): if focus
			 * drifted since lock, run a fast +/-6 DAC 3-point micro-CDAF before snapping. */
			if (still && !flash_phase && !focus_locked && !af_micro_checked &&
			    f->focus != HAKIOS_CAMERA_NO_FOCUS && af.state == AF_WATCH && af.sharpness > 0.0f) {
				af_micro_checked = true;
				float cur_lv = 0.0f;
				float cur_sh = isp_sharpness(f, raw, focus_window[0], focus_window[1], focus_window[2], focus_window[3], &cur_lv);
				if (cur_sh < af.sharpness * 0.85f && cur_lv > af.level * 0.6f && cur_lv < af.level * 1.6f) {
					say("still capture pre-shutter sharpness drop at %u (%.3f vs locked %.3f) -> +/-%u DAC micro-CDAF",
					    af.at, cur_sh, af.sharpness, AF_MICRO);
					af_start_micro_cdaf(device, &af, cur_sh);
					isp.af_searching = true;
					af_still_wait++;
					continue;
				}
			}
			/* Pre-shutter AF settle wait: if AF or micro-CDAF is active, wait up to 16 frames
			 * (~530 ms) for focus lock before retaining the still RAW frame. */
			if (still && !flash_phase && isp.af_searching && af_still_wait < 16) {
				af_still_wait++;
				continue;
			}
			if (!deliver(s, out, &isp, f, raw, metadata, &photo)) continue;
			if (still) {
				af_still_wait = 0;
				af_micro_checked = false;
				s->stills_wanted--;
				/* s->lock is held; restore after leaving the publication loop. */
				if (flash_phase) isp.asked = false; /* resume AE after the fixed flash exposure */
				flash_phase = 0;
				if (!photo.raw) say("the photograph is given (%llu so far)", (unsigned long long)++s->stills_given);
			}
		}
		pthread_mutex_unlock(&s->lock);
		if (!flash_phase && flash_lamp >= 0) {
			say("still capture RAW retained while flash on; restoring lamp");
			capture_light_restore(s, &flash_lamp, &flash_is_strobe);
		}
#ifdef CAMERA_LATENCY_TRACE
		uint64_t prof7 = mach_absolute_time();
#endif
		if (metadata != NULL) {
			CFRelease(metadata);
		}
		if (s->frames == 1 || s->frames == 30 || s->frames % 120 == 0 ||
		    (f->sensor == 2 && s->frames <= 60)) {
			uint32_t disp_line_ns = f->line_ns;
			if (f->sensor == 1 && f->width == 2016 && f->height == 1512) disp_line_ns = 34393u;
			else if (f->sensor == 1 && f->width == 1920 && f->height == 1080) disp_line_ns = 20390u;
			else if (f->sensor == 2 && f->width == 2592 && f->height == 1944) disp_line_ns = 16458u;
			say("frame %llu (s%u %ux%u): exposure %.1f ms, gain %.1fx, digital %.2fx, green %.1f above black (br %.1f); WB R %.2f "
			    "B %.2f, lux %.0f, %.0f K dt=%.3f ms lines=%u vts=%u", f->sequence, f->sensor, f->width, f->height,
			    f->exposure_lines * (double)disp_line_ns / 1e6,
			    (double)f->gain / f->gain_unity, isp.digital, st.mean[1], st.bright, isp.wb[0], isp.wb[2], lux, cct, front_delta_ms, f->exposure_lines, f->frame_lines);
		}
#ifdef CAMERA_LATENCY_TRACE
		if (s->frames <= 3 || s->frames % 30 == 0) {
			static mach_timebase_info_data_t ltb;
			if (ltb.denom == 0) mach_timebase_info(&ltb);
			uint64_t loop_end = mach_absolute_time();
			double scale = (double)ltb.numer / ltb.denom / 1e6;
			say("frame timing seq=%llu s%u %ux%u read=%.1f ms process=%.1f ms total=%.1f ms uptime=%.3f [measure=%.1f awb=%.1f tune=%.1f ae=%.1f af=%.1f deliver=%.1f]",
			    (unsigned long long)f->sequence, f->sensor, f->width, f->height, (double)(read_done - loop_began) * scale,
			    (double)(loop_end - read_done) * scale, (double)(loop_end - loop_began) * scale,
			    (double)loop_end * ltb.numer / ltb.denom / 1e9,
			    (double)(prof1 - prof0) * scale, (double)(prof2 - prof1) * scale, (double)(prof3 - prof2) * scale,
			    (double)(prof4 - prof3) * scale, (double)(prof6 - prof5) * scale, (double)(prof7 - prof4) * scale);
		}
#endif
	}
	if (buffer != NULL && s->frames > 0) {
		cam_warm_save(active_sensor, (const struct hakios_camera_frame *)buffer, &isp, &af, lux, cct);
	}
	capture_light_restore(s, &flash_lamp, &flash_is_strobe);
	finish_photo(s, &photo, true);
	if (photo.group) dispatch_release(photo.group);
	free(buffer);
	close(device);
	say("the frames stopped (%llu)", s->frames);
	return NULL;
}

/*
 * Reading frames from the kernel and giving them to the graph are two things: the first begins when
 * the capture graph reserves the stream (`graph` false, from the device's RequestStreams: the sensor
 * takes a moment to settle and the exposure longer), the second only when the graph starts the
 * stream itself (`graph` true, the FigCaptureStream start method).
 */
static CMBaseObjectRef all_streams[3];  /* the device's: back wide, front, back telephoto */
static OSStatus stream_stop(CMBaseObjectRef o);

static OSStatus
stream_begin(CMBaseObjectRef o, bool graph)
{
	struct stream *s = stream_of(o);

	if (graph) {
		pthread_mutex_lock(&s->lock);
		if (!s->graph_running) {
			s->zoom = 1;
			s->reported_zoom = 1;
			s->startup_frames = 10;
		}
		s->graph_running = true;
		pthread_mutex_unlock(&s->lock);
		say("stream: the graph starts the stream (format %d)", s->format_index);
	}
	if (s->running) {
		return 0;
	}
	/* one camera at a time: the kernel gives one sensor's frames (any other stream's worker stopped first) */
	for (int i = 0; i < 3; i++) {
		if (all_streams[i] != NULL && all_streams[i] != o && stream_of(all_streams[i])->running) {
			say("stream: the %s's frames stop for the %s's", stream_of(all_streams[i])->camera->name, s->camera->name);
			(void)stream_stop(all_streams[i]);
		}
	}
	s->running = true;
	s->frames = 0;
	say("stream: frames begin (format %d)", s->format_index);
	if (pthread_create(&s->worker, NULL, worker, o) != 0) {
		s->running = false;
		return ERR_UNSUPPORTED;
	}
	s->worker_started = true;
	return 0;
}

static OSStatus
stream_start(CMBaseObjectRef o)
{
	return stream_begin(o, true);
}

static OSStatus
stream_stop(CMBaseObjectRef o)
{
	struct stream *s = stream_of(o);

	say("stream: stop (%llu frames, %llu pictures given)", (unsigned long long)s->frames,
	    (unsigned long long)s->out[0].delivered);
	pthread_mutex_lock(&s->lock);
	s->graph_running = false;
	for (int i = 0; i < OUTPUTS; i++) {
		let_go(&s->out[i]);
	}
	pthread_mutex_unlock(&s->lock);
	s->running = false;
	if (s->worker_started) {
		pthread_join(s->worker, NULL);
		s->worker_started = false;
	}
	return 0;
}

static void
add_absent(const void *key, const void *value, void *context)
{
	if (!CFDictionaryContainsKey(context, key)) {
		CFDictionarySetValue(context, key, value);
	}
}

/*
 * The frame's metadata into the sample buffer the graph made of our pixel buffer: the pixel buffer's
 * own dictionary (deliver()), the same object, else the last frame's; whatever the graph has put in a
 * dictionary of the sample buffer's already stays as it is.
 */
static OSStatus
stream_add_attachments(CMBaseObjectRef o, CMSampleBufferRef sbuf, CFDictionaryRef options)
{
	struct stream *s = stream_of(o);
	static bool said;
	CVImageBufferRef image = sbuf != NULL ? CMSampleBufferGetImageBuffer(sbuf) : NULL;
	CFTypeRef ours = image != NULL && md_attachment != NULL ? CVBufferGetAttachment(image, md_attachment, NULL) : NULL, theirs;
	CFMutableDictionaryRef m;

	if (!said) {
		said = true;
		say("stream: AddAttachmentsToSampleBuffer (options %s): the frames' metadata %s", options ? "given" : "none",
		    md_attachment != NULL ? "attached" : "NOT THERE");
	}
	if (md_attachment == NULL || sbuf == NULL) {
		return 0;
	}
	if (ours != NULL && CFGetTypeID(ours) == CFDictionaryGetTypeID()) {
		CFRetain(ours);
	} else {
		pthread_mutex_lock(&s->metadata_lock);
		ours = s->metadata != NULL ? CFDictionaryCreateMutableCopy(NULL, 0, s->metadata) : NULL;
		pthread_mutex_unlock(&s->metadata_lock);
	}
	if (ours == NULL) {
		return 0;
	}
	theirs = CMGetAttachment(sbuf, md_attachment, NULL);
	if (theirs == ours) {
		CFRelease(ours);
		return 0;
	}
	if (theirs != NULL && CFGetTypeID(theirs) == CFDictionaryGetTypeID()) {
		m = CFDictionaryCreateMutableCopy(NULL, 0, theirs);
		CFDictionaryApplyFunction(ours, add_absent, m);
	} else {
		m = (CFMutableDictionaryRef)CFRetain(ours);
	}
	CMSetAttachment(sbuf, md_attachment, m, kCMAttachmentMode_ShouldPropagate);
	CFRelease(m);
	CFRelease(ours);
	return 0;
}

static OSStatus
stream_invalidate(CMBaseObjectRef o)
{
	(void)stream_stop(o);
	return 0;
}

static void
stream_finalize(CMBaseObjectRef o)
{
	struct stream *s = stream_of(o);

	(void)stream_stop(o);
	for (int i = 0; i < OUTPUTS; i++) {
		if (s->out[i].config) {
			CFRelease(s->out[i].config);
		}
		if (s->out[i].handler) {
			CFRelease(s->out[i].handler);
		}
	}
	if (s->formats) {
		CFRelease(s->formats);
	}
	if (s->supported) {
		CFRelease(s->supported);
	}
	if (s->colour_info) {
		CFRelease(s->colour_info);
	}
	if (s->metadata) {
		CFRelease(s->metadata);
	}
	if (s->torch >= 0) {
		close(s->torch);
	}
}

static CFStringRef
stream_description(CMBaseObjectRef o)
{
	struct stream *s = stream_of(o);
	return CFStringCreateWithFormat(NULL, NULL, CFSTR("<HakiosCaptureStream: %s>"), s && s->camera ? s->camera->name : "camera");
}

static const struct base_class stream_base = {
	1, sizeof(struct stream), NULL, stream_invalidate, stream_finalize, stream_description, stream_copy_property, stream_set_property,
	NULL, NULL, NULL
};
static const struct stream_class stream_derived = { 2, stream_start, stream_stop, stream_add_attachments };
static const struct vtable stream_vtable = { NULL, &stream_base, &stream_derived };

static CMBaseObjectRef
stream_create(CFAllocatorRef allocator, const struct camera *camera, CFStringRef port)
{
	CMBaseObjectRef o = NULL;
	struct stream *s;

	if (derived_create(allocator, &stream_vtable, stream_class_id(), &o) != 0 || o == NULL) {
		say("the stream cannot be made");
		return NULL;
	}
	s = stream_of(o);
	memset(s, 0, sizeof(*s));
	pthread_mutex_init(&s->lock, NULL);
	pthread_mutex_init(&s->metadata_lock, NULL);
	s->torch = -1;
	s->min_fps = 2;
	s->zoom = 1;
	s->reported_zoom = 1; s->exposure_scale = 1;
	s->af_window[0] = s->af_window[1] = 0.3f;
	s->af_window[2] = s->af_window[3] = 0.7f;
	s->max_fps = 30;
	s->camera = camera;
	s->port = port;
	for (int i = 0; i < OUTPUTS; i++) {
		s->out[i].name = output_names[i];
	}

	CFDictionaryRef f[4];
	int fc = camera->format_count;
	for (int i = 0; i < fc; i++) {
		f[i] = format(camera->formats[i][0], camera->formats[i][1], camera->formats[i][2],
		    camera->formats[i][3] != 0, camera->fov);
	}
	s->formats = CFArrayCreate(NULL, (const void **)f, fc, &kCFTypeArrayCallBacks);
	s->supported = supported(stream_props, sizeof(stream_props) / sizeof(stream_props[0]));
	for (int i = 0; i < fc; i++) {
		CFRelease(f[i]);
	}
	return o;
}

/* ---- the device ------------------------------------------------------------------------------------- */

struct device {
	CFArrayRef      streams;
	CFDictionaryRef supported;
};

static OSStatus
device_copy_property(CMBaseObjectRef o, CFStringRef key, CFAllocatorRef allocator, void *out)
{
#ifdef POLARIS_CAMERA_TRACE
	say_once("device: get",key,NULL);
#endif
	struct device *d = derived_storage(o);
	CFTypeRef value = NULL;

	(void)allocator;
	if (key_is(key, "StreamArray")) {
		value = CFRetain(d->streams);
	} else if (key_is(key, "Clock")) {
		value = CFRetain(CMClockGetHostTimeClock());
	} else if (key_is(key, "SupportedPropertiesDictionary")) {
		value = CFRetain(d->supported);
	} else if (key_is(key, "SupportedSynchronizedStreamsGroups")) {
		value = CFArrayCreate(NULL, NULL, 0, &kCFTypeArrayCallBacks);
	} else {
		say_once("device: no answer for", key, NULL);
		return ERR_NOT_AVAILABLE;
	}
	*(CFTypeRef *)out = value;
	return 0;
}

static OSStatus
device_set_property(CMBaseObjectRef o, CFStringRef key, CFTypeRef value)
{
	(void)o;
	say_once("device: set (not used)", key, value);
	return 0;
}

static unsigned requests, relinquishes;

static OSStatus
device_request_streams(CMBaseObjectRef o, CFArrayRef streams, CFDictionaryRef options)
{
	(void)o;
	if (requests++ < 3) {
		say("device: streams asked for (%ld)%s", streams ? (long)CFArrayGetCount(streams) : 0L, options ? ", with options" : "");
		if (options != NULL) {
			say_once("device: the request's options", CFSTR("RequestStreams"), options);
		}
	}
	/*
	 * Requesting a stream is this device's cue to begin producing: mediaserverd's capture graph
	 * configures the stream (it installs the PrimaryScaler PixelBufferHandler) and then reserves the
	 * streams through here, but it never calls the FigCaptureStream start method, so start the stream's
	 * frame worker from the reservation. stream_start is idempotent (it no-ops when already running),
	 * and relinquish does not stop the worker, so the reservation thrash does not tear it down.
	 */
	if (streams != NULL) {
		CFIndex n = CFArrayGetCount(streams);

		for (CFIndex i = 0; i < n; i++) {
			CMBaseObjectRef st = (CMBaseObjectRef)CFArrayGetValueAtIndex(streams, i);

			if (st != NULL) {
				(void)stream_begin(st, false);
			}
		}
	}
	return 0;
}

static OSStatus
device_relinquish_streams(CMBaseObjectRef o, CFArrayRef streams, CFDictionaryRef options)
{
	(void)o;
	(void)options;
	if (relinquishes++ < 3) {
		say("device: streams given back (%ld)", streams ? (long)CFArrayGetCount(streams) : 0L);
	} else if (relinquishes % 1000 == 0) {
		say("device: streams given back %u times", relinquishes);
	}
	return 0;
}

static OSStatus
device_invalidate(CMBaseObjectRef o)
{
	(void)o;
	return 0;
}

static void
device_finalize(CMBaseObjectRef o)
{
	struct device *d = derived_storage(o);

	if (d->streams) {
		CFRelease(d->streams);
	}
	if (d->supported) {
		CFRelease(d->supported);
	}
}

static CFStringRef
device_description(CMBaseObjectRef o)
{
	(void)o;
	return CFRetain(CFSTR("<HakiosCaptureDevice: Mi MIX 2S camera stack v2>"));
}

static const struct base_class device_base = {
	1, sizeof(struct device), NULL, device_invalidate, device_finalize, device_description, device_copy_property, device_set_property,
	NULL, NULL, NULL
};
static const struct device_class device_derived = { 3, NULL, device_request_streams, device_relinquish_streams, NULL };
static const struct vtable device_vtable = { NULL, &device_base, &device_derived };

/* The vendor's device create function (as H10ISPCaptureDeviceCreate is called). */
OSStatus hakios_camera_device_create(CFAllocatorRef allocator, CFDictionaryRef options, CMBaseObjectRef *out);

OSStatus
hakios_camera_device_create(CFAllocatorRef allocator, CFDictionaryRef options, CMBaseObjectRef *out)
{
	static bool found, usable;
	CMBaseObjectRef device = NULL, stream[3] = { NULL, NULL, NULL };
	CFIndex count = 2;
	struct device *d;

	(void)options;
	if (!found) {
		found = true;
		usable = find_functions();
	}
	if (!usable || out == NULL) {
		return ERR_UNSUPPORTED;
	}
	if ((stream[0] = stream_create(allocator, &cameras[0], port_back)) == NULL) {
		return ERR_UNSUPPORTED;
	}
	if ((stream[1] = stream_create(allocator, &cameras[1], port_front)) == NULL) {
		CFRelease(stream[0]);
		return ERR_UNSUPPORTED;
	}
	if (port_tele != NULL && (stream[2] = stream_create(allocator, &cameras[2], port_tele)) != NULL) {
		count = 3;
	}
	if (derived_create(allocator, &device_vtable, device_class_id(), &device) != 0 || device == NULL) {
		for (CFIndex i = 0; i < count; i++) CFRelease(stream[i]);
		say("the device cannot be made");
		return ERR_UNSUPPORTED;
	}
	d = derived_storage(device);
	memset(d, 0, sizeof(*d));
	d->streams = CFArrayCreate(NULL, (const void **)stream, count, &kCFTypeArrayCallBacks);
	for (CFIndex i = 0; i < 3; i++) all_streams[i] = i < count ? stream[i] : NULL;
	d->supported = supported(device_props, sizeof(device_props) / sizeof(device_props[0]));
	for (CFIndex i = 0; i < count; i++) CFRelease(stream[i]);
	*out = device;
	say("the device made: %ld streams (back wide, front%s)", (long)count, count == 3 ? ", back telephoto" : "");
	return 0;
}
