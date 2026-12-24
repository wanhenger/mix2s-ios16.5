/*
 * MiniIOMobileFramebuffer: a stand-in for Apple's display driver family, as seen by
 * IOMobileFramebuffer.framework (and through it by CoreAnimation's window server).
 *
 * The display is the framebuffer the boot loader left us (the one the kernel's text console
 * draws on). On Polaris, an optional SDM845 DPU path presents completed frames from reserved
 * scanout buffers; otherwise swaps are copied into the boot framebuffer and "vsync" is a timer.
 *
 * The protocol (selectors and the layout of the swap request) was worked out from the
 * user-space side of Darwin userland 16.5. Everything not implemented is logged once.
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <kern/thread_call.h>
#include <sys/sysctl.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include <sys/proc.h>

extern "C" {
#include <console/video_console.h>
extern struct vc_info vinfo;            /* the boot framebuffer, as the text console knows it */
}

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMapTypes.h>
/* (a cached mapping of the display's reserved memory: ml_io_map_unmappable() with VM_WIMG_DEFAULT) */
#include <vm/memory_types.h>
#include <arm/memory_types.h>

#include "MiniIOSurface.h"
#include "MiniDisplayAlpha.h"
#include "MiniDisplayState.h"

extern "C" void hakios_tl(const char * format, ...) __printflike(1, 2);
extern "C" void hakios_polaris_backlight_set(unsigned power) __attribute__((weak_import));

/* IOConnectCallMethod selectors of the framebuffer user client (Darwin userland 16.5) */
enum {
	kFBMethodGetLayerDefaultSurface = 3,
	kFBMethodSwapBegin              = 4,
	kFBMethodSwapEnd                = 5,
	kFBMethodSwapWait               = 6,
	kFBMethodGetID                  = 7,
	kFBMethodGetDisplaySize         = 8,
	kFBMethodRequestPowerChange     = 12,
	kFBMethodSwapSignal             = 20,
	kFBMethodGetDigitalOutState     = 25,
	kFBMethodGetDotPitch            = 28,
	kFBMethodGetDisplayArea         = 29,
	kFBMethodSwapCancel             = 52,
	kFBMethodGetColorRemapMode      = 57,
	kFBMethodNotifications          = 72,
	kFBMethodChangeFrameInfo        = 73,
	kFBMethodSupportedFrameInfo     = 74,
	kFBMethodGetCurrentAbsoluteTime = 77,
	kFBMethodGetBlock               = 79,
	kFBMethodSwapCancelAll          = 81,
	kFBMethodGetProtectionOptions   = 82,
};

/* The swap request (IOMobileFramebufferSwapEnd): 0x46c bytes, of which we read these. */
#define SWAP_SIZE               0x46c
#define SWAP_ID                 0x50
#define SWAP_SURFACE(layer)     (0x54 + 4 * (layer))    /* surface number, 0 = none */
#define SWAP_SOURCE(layer)      (0x64 + 16 * (layer))   /* x, y, width, height in the surface */
#define SWAP_ENABLED(layer)     (0xa4 + 4 * (layer))
#define SWAP_DEST(layer)        (0xc4 + 16 * (layer))   /* x, y, width, height on the display */
#define SWAP_LAYERS_SET         0x104                   /* bit per layer given in this swap */
#define SWAP_LAYERS_CLEARED     0x108
#define SWAP_LAYERS             4

#define kFBNotifyVSync          5
#define kFBNotifyTypes          8
#define kFBRefreshHz            60                      /* unless boot-arg fb_hz says otherwise */

#define FRAME_TIMES             64                      /* milliseconds told apart between two frames */
#define FRAME_PAUSE             90                      /* from so many on, nothing was moving: not a slow frame */
#define SWAP_GPU_MS             500                     /* a frame the GPU has not drawn by then is shown as it is */
#define SWAP_HELD_MS            700                     /* a swap that cannot be taken by then is not shown at all */

#define FOURCC(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))

static uint64_t gFBLogged[2];           /* selectors already reported */
static uint8_t  gFBCalls[128];          /* how many calls of each selector were traced */

/*
 * The display user space is told about. The system carries the identity of the iPhone X
 * (see the loader), and Darwin knows what screen that phone has: with any other size
 * MobileGestalt reports an unknown screen class and the user interface has no layout for it.
 * So the display is always the iPhone's, and a swap scales the picture to the panel that is
 * really there (in QEMU the loader makes the panel exactly this size and nothing is scaled).
 * Boot-args fbwidth= and fbheight= change the size reported.
 */
#define kFBDefaultWidth         1125
#define kFBDefaultHeight        2436
#define kFBDotsPerInch          458

static TUNABLE(uint32_t, gFBWidth, "fbwidth", kFBDefaultWidth);
static TUNABLE(uint32_t, gFBHeight, "fbheight", kFBDefaultHeight);
/*
 * Boot-arg fbscale=2: the same 375 x 812 points drawn at two pixels a point instead of three.
 * Everything that is drawn is drawn by the processor, and this is 2.25 times fewer pixels to
 * draw; the picture is then enlarged to the panel and is that much less sharp.
 */
#define kFBPointsWide           375
#define kFBPointsHigh           812
#define kFBDefaultScale         3
static TUNABLE(uint32_t, gFBScale, "fbscale", 0);
/* fbsubtype, fbscale and framebuffer geometry together define the display class presented to UIKit. */
static TUNABLE(uint32_t, gFBSubtype, "fbsubtype", 0);
/* Boot-arg fbtrace=N: log the first N calls of every selector (default 3). */
static TUNABLE(uint32_t, gFBTrace, "fbtrace", 3);

/* rec_ring wraps the capture buffer. rec_step controls spatial sampling and rec_mb bounds the memory reserved at boot. */
static TUNABLE(uint32_t, gRecSeconds, "rec_secs", 0);
static TUNABLE(uint32_t, gRecStart, "rec_start", 0);
static TUNABLE(uint32_t, gRecMegabytes, "rec_mb", 480);
static TUNABLE(uint32_t, gRecRing, "rec_ring", 0);
static TUNABLE(uint32_t, gRecStep, "rec_step", 3);
static TUNABLE(uint32_t, gDiff, "fb_diff", 0);
/*
 * Boot-arg fb_filter=0: the picture is scaled to the panel nearest neighbour, as it once was. The
 * iPhone's 1125 x 2436 on this panel's 1080 x 2400 is 45 columns and 36 rows fewer: nearest
 * neighbour leaves out every 25th column and every 67th row, and where one of them goes through a
 * letter or a slanting line, that is a step in it or a stroke a pixel thinner -- text and lines a
 * little crooked, here and there and never in the same places twice. By default every pixel of the
 * panel is worked out from the four of the picture around where it falls (bilinear).
 */
static TUNABLE(uint32_t, gFilter, "fb_filter", 2);
/* fb_filter=2 selects nearest-neighbour scaling while frames arrive rapidly, then redraws the settled frame with bilinear filtering. */
#define SETTLE_MS       40
#define FAST_FRAMES     2
static TUNABLE(uint32_t, gRefreshHz, "fb_hz", kFBRefreshHz);
/* fb_ca_hz overrides the refresh rate reported to CoreAnimation. The physical panel uses fb_hz. */
static TUNABLE(uint32_t, gCARefreshHz, "fb_ca_hz", 0);
static TUNABLE(uint32_t, gOnTheBeat, "fb_beat", 1);
/* fb_threads selects one to eight workers for drawRows(). */
static TUNABLE(uint32_t, gThreads, "fb_threads", 3);
/* fb_pri sets the presenter and helper thread priority. Zero uses the kernel default. */
static TUNABLE(uint32_t, gThreadPriority, "fb_pri", 92);
extern "C" kern_return_t kernel_thread_start_priority(thread_continue_t continuation, void * parameter, integer_t priority,
    thread_t * new_thread);
/* a thread of the panel's, at fb_pri */
static kern_return_t
panel_thread_start(thread_continue_t continuation, void * parameter, thread_t * thread)
{
	if (gThreadPriority >= 1 && gThreadPriority <= 95) {
		return kernel_thread_start_priority(continuation, parameter, (integer_t) gThreadPriority, thread);
	}
	return kernel_thread_start(continuation, parameter, thread);
}
/* kern.hakios.fb_surface: the IOSurface on the panel, for a picture of what is there (SpringBoard's wallpaper_freeze=1) */
SYSCTL_DECL(_kern_hakios);
static uint32_t gShownSurface;
SYSCTL_UINT(_kern_hakios, OID_AUTO, fb_surface, CTLFLAG_RD | CTLFLAG_LOCKED, &gShownSurface, 0, "the IOSurface last put on the panel");

#define SWAP_QUEUE              2                       /* frames that may wait for the panel at most (fb_queue) */
static TUNABLE(uint32_t, gQueue, "fb_queue", 2);
static inline unsigned
swapQueue(void)
{
	return gQueue >= 1 && gQueue <= SWAP_QUEUE ? gQueue : 1;
}
/*
 * Boot-arg touch_lat=1: a line for every swap handed over ("tl: s ID at US") and for every frame
 * put on the panel ("tl: v ID ready US shown US done US": the GPU done with it, its beat come, the
 * pixels in the panel's memory), in microseconds of mach_absolute_time, for measuring how long a
 * touch takes to show (tools/latency.py; the touch's own lines: drivers/input/hakios.input.c).
 */
static TUNABLE(uint32_t, gTouchLat, "touch_lat", 0);

static inline uint64_t
micros(uint64_t absolute)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(absolute, &ns);
	return ns / 1000;
}

/*
 * Boot-arg fb_measure=1: how often the panel is really refreshed. The boot loader leaves the display controller running
 * and this driver only writes into the memory it scans, so fb_hz says how often frames are made, not how often the
 * panel shows one. The frame counter of the controller's DSI interface (SM7325's DPU: INTF_1 at 0x0ae36000,
 * INTF_FRAME_COUNT at 0xac, as Linux's catalogue for sc7280 has them) is read twice, a second apart, and the
 * difference printed. Reads only, once, a minute after the driver starts (what the kernel says in its first minute
 * does not come back with the phone's log), in a thread of its own; off by default.
 */
static TUNABLE(uint32_t, gMeasure, "fb_measure", 0);
#define DPU_SC7280_INTF1        0x0ae36000UL            /* SM7325 (sc7280): INTF_1, what the panel of redwood is on */
#define INTF_TIMING_ENGINE_EN   0x000
#define INTF_FRAME_COUNT        0x0ac
#define INTF_LINE_COUNT         0x0b0                   /* the line the interface is scanning (Linux's dpu_hw_intf.c) */
/* fb_beam schedules row updates behind the scan line when a valid interface line counter is available. */
static TUNABLE(uint32_t, gBeam, "fb_beam", 1);
extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
/* (osfmk/arm/machine_routines.h keeps this behind PEXPERT_KERNEL_PRIVATE) */
extern "C" vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, uint32_t flags);
static inline uint32_t refreshHz(void);

/*
 * Boot-arg fb_intf=PHYSICAL: the registers of the display interface the panel is on, for a port. Without it the SoC the kernel
 * was configured for says (hakios_kver, CONFIG_SOC): SM7325's address read on another SoC is somebody else's registers, or an
 * abort a minute after boot, so on a SoC not known here nothing is read and frames stay on their beat.
 */
static TUNABLE(uint64_t, gIntfPhysical, "fb_intf", 0);

/* DPU register offsets and the FLUSH scanout sequence follow Dipper's SDM845 bring-up (commit 5fcd752). */
/* fb_flip=1: enable two-buffer scanout with the Polaris SDM845 DPU. */
static TUNABLE(uint32_t, gFBFlip, "fb_flip", 0);
/* fb_filter=2 selects nearest-neighbour scaling while frames arrive rapidly, then redraws the settled frame with bilinear filtering. */
static TUNABLE(uint32_t, gFBPace, "fb_pace", 0);   /* Optional frame pacing. */
/*
 * fb_native=2: a frame that is one full-panel surface is not copied into a scanout buffer at all --
 * the DPU is pointed at the surface's own pixels (the Mi 8's fb_native=2, without its pool: here the
 * surface must already be one physically contiguous run, see MiniIOSurfacePhysical()).
 */
static TUNABLE(uint32_t, gFBNative, "fb_native", 0);
static uint32_t gFBNativeFrames;
static uint32_t gFBNativeMisses;
/*
 * fb_native=2: what became of the full-panel frames since the summary was last written -- scanned where they
 * are, or why not: not one run of pages, above 4 GiB (the pipe's source address is 32 bits), a row longer
 * than the pixels. And what flipSetup() decided, in a few words: its own line has left the log by the time
 * anyone reads it, and without it the counts below cannot be read.
 */
static uint32_t gNativeAsked, gNativeHits, gNativeNotOne, gNativeHigh, gNativeStride;
static const char * gFlipWhy = "fb_flip=0: the driver draws into the boot framebuffer";

/* The pixels the GPU wrote are read by the display, which is not in their cache: drop the lines the processor may still hold. */
static void
nativeInvalidate(uint8_t * start, size_t bytes)
{
	uintptr_t line = (uintptr_t) start & ~(uintptr_t) 63;
	uintptr_t end = (uintptr_t) start + bytes;

	for (; line < end; line += 64) {
		__asm__ volatile ("dc cvac, %0" : : "r" (line) : "memory");
	}
	__asm__ volatile ("dsb sy" ::: "memory");
}
#define POLARIS_DPU_MDSS       0x0ae00000ull
#define POLARIS_DPU_VERSION    0x40000001u
#define POLARIS_DPU_SSPP0      0x5000
#define POLARIS_DPU_CTL0       0x2000
#define POLARIS_DPU_SRC_SIZE   0x00
#define POLARIS_DPU_SRC_ADDR   0x14
#define POLARIS_DPU_YSTRIDE    0x24
#define POLARIS_DPU_FLUSH      0x18
#define POLARIS_DISPLAY_BASE   0x9d400000ull
#define POLARIS_DISPLAY_BYTES  0x02400000ull
#define DPU_FLUSH_TIMEOUT_NS   (40 * NSEC_PER_MSEC)

extern "C" uint64_t kvtophys(vm_offset_t va);
extern "C" void loader_log_putc(char c);
static volatile uint32_t * gFlipPipe, * gFlipCtl;
static uint32_t gFlipBoot;

static bool
dpuWaitFlush(volatile uint32_t * ctl)
{
	uint64_t began = mach_absolute_time(), ns = 0;

	while ((ctl[POLARIS_DPU_FLUSH / 4] & 1) != 0) {
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
		if (ns >= DPU_FLUSH_TIMEOUT_NS) {
			return false;
		}
	}
	return true;
}

/* fb_filter=2 selects nearest-neighbour scaling while frames arrive rapidly, then redraws the settled frame with bilinear filtering. */
static bool
dpuWaitFlushSleeping(volatile uint32_t * ctl)
{
	uint64_t began = mach_absolute_time(), ns = 0;

	while ((ctl[POLARIS_DPU_FLUSH / 4] & 1) != 0) {
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
		if (ns >= DPU_FLUSH_TIMEOUT_NS) {
			return false;
		}
		IOSleep(1);
	}
	return true;
}

/* Called after the other CPUs have stopped and before the loader reuses kernel memory. */
extern "C" void
MiniIOFlipQuiesce(void)
{
	if (gFlipPipe == NULL || gFlipCtl == NULL || gFlipBoot == 0) {
		return;
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	gFlipPipe[POLARIS_DPU_SRC_ADDR / 4] = gFlipBoot;
	__asm__ volatile ("dsb sy" ::: "memory");
	gFlipCtl[POLARIS_DPU_FLUSH / 4] = 1;
	__asm__ volatile ("dsb sy" ::: "memory");
	(void) dpuWaitFlush(gFlipCtl);
	static const char line[] = "MiniIOMobileFramebuffer: DPU returned to the boot framebuffer\n";
	for (const char * p = line; *p != '\0'; p++) {
		loader_log_putc(*p);
	}
}

static vm_offset_t
panelInterface(void)
{
	char version[128] = "";
	uint64_t physical = gIntfPhysical;

	if (physical == 0 && PE_parse_boot_argn("hakios_kver", version, sizeof(version)) && strnstr(version, "-sc7280-", sizeof(version)) != NULL) {
		physical = DPU_SC7280_INTF1;
	}
	return physical != 0 ? ml_io_map((vm_offset_t) (physical & ~0x3fffULL), 0x4000) + (vm_offset_t) (physical & 0x3fffULL) : 0;
}

static void
measurePanel(__unused void * arg, __unused wait_result_t wr)
{
	vm_offset_t intf;
	uint32_t on, first, second;

	IOSleep(60000);
	intf = panelInterface();
	if (intf == 0) {
		IOLog("MiniIOMobileFramebuffer: fb_measure: no display interface known for this SoC (fb_intf=)\n");
		return;
	}
	on = *(volatile uint32_t *)(intf + INTF_TIMING_ENGINE_EN);
	first = *(volatile uint32_t *)(intf + INTF_FRAME_COUNT);
	IOSleep(1000);
	second = *(volatile uint32_t *)(intf + INTF_FRAME_COUNT);
	IOLog("MiniIOMobileFramebuffer: the panel: DSI interface's timing engine %s, %u refreshes in one second "
	    "(frames are made at %u a second: fb_hz)\n", (on & 1) ? "on" : "OFF", second - first, refreshHz());
}

static inline uint32_t
refreshHz(void)
{
	return gRefreshHz >= 1 && gRefreshHz <= 240 ? gRefreshHz : kFBRefreshHz;
}
static inline uint32_t
recStep(void)
{
	return gRecStep >= 2 && gRecStep <= 8 ? gRecStep : 3;
}
#define REC_STEP        recStep()

struct rec_header {
	char     magic[8];              /* "RWREC003" */
	uint32_t width, height;
	uint32_t frames;
	uint32_t oldest;                /* the place of the oldest frame (rec_ring; 0 until the memory has once been full) */
	uint64_t began;                 /* when the first frame was recorded, in nanoseconds of the kernel's time */
};
struct rec_frame {
	uint64_t nanoseconds;           /* since the first frame of the recording */
};

extern "C" uint64_t loader_recording[3];        /* { physical address, bytes, kernel address }: osfmk/arm64/loader_return.c */

static uint32_t
swapWord(const uint8_t * swap, unsigned offset)
{
	uint32_t value;

	memcpy(&value, swap + offset, sizeof(value));
	return value;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

struct RowJob;

class IOMobileFramebuffer : public IOService
{
	OSDeclareDefaultStructors(IOMobileFramebuffer);

public:
	IOLock *        fLock;
	uint8_t *       fBase;                  /* the boot framebuffer: the panel */
	bool            fFlipOn;                /* Polaris fb_flip: fBase is the backbuffer; the DPU scans fFlipFront */
	uint8_t *       fFlipBuffer[2];
	uint32_t        fFlipPhysical[2];
	IOMemoryDescriptor * fFlipDescriptor;
	IOMemoryMap *   fFlipMap;
	IOBufferMemoryDescriptor * fShadowBuffer; /* fb_flip: the picture is drawn here, cached, then written to the scanout buffer */
	uint8_t *       fShadow;
	uint8_t fLayerState[SWAP_SIZE];
	MiniIOSurface *fLayerHold[SWAP_LAYERS]; /* retained until replaced or explicitly cleared */
	bool fVideoAlpha; /* RGB layers above another display layer use premultiplied source-over */
	/*
	 * A frame of one surface that fills the panel leaves nothing of the buffer behind it, so it is
	 * drawn straight into the scanout buffer that is not being read (fDirect): the copy of it into
	 * that buffer is left out, which is 9 MB less read and 9 MB less written for every frame. The
	 * shadow is then a frame behind, and is cleared before a frame that needs what is under it
	 * (fShadowValid). A frame that is scaled is drawn again, filtered, once it stands still
	 * (fb_filter=2): that one needs the shadow, and is not drawn so (see settle()).
	 */
	bool            fDirect;
	bool            fShadowValid;
	bool            fScaledFrame;
	/*
	 * fb_native=2: the surfaces the DPU has been pointed at. Each is held until the panel has moved off it --
	 * a newer address flush has completed and the interface has advanced. The shared use count, not just an
	 * object reference, keeps CoreAnimation from drawing into pixels the display is still reading.
	 */
	MiniIOSurface * fNativeHeld[3];
	uint32_t        fNativeHeldFrame[3];    /* the interface's frame count when it was latched */
	unsigned        fNativeHeldCount;
	bool            fNativeReading;        /* the last submitted address is the newest native hold, else a copy buffer */
	volatile uint32_t * fIntf;              /* the DSI interface's counters (INTF0..3), when one of them is the live one */
	unsigned        fFlipFront;
	uint32_t        fFlipCount;
	uint32_t        fPanelWidth, fPanelHeight, fRowBytes;
	uint32_t        fWidth, fHeight;        /* the display as user space sees it */
	MiniIOSurface * fDefaultSurface;
	uint32_t        fSwapID;
	uint32_t        fSwapsShown;
	uint32_t        fLayersShown;           /* which layers the last swap had a surface in */
	bool            fGraphics;              /* the text console has been told to stop */
	/*
	 * A frame goes to the panel when the GPU is done with it: a thread of ours waits for that
	 * and copies it there, and whoever made the frame is back at the next one meanwhile. One
	 * frame waits at a time: the swap after it is held, in SwapEnd, until this one is being
	 * copied to the panel. Whoever draws is so at most two frames ahead of the panel, and
	 * needs a third surface to be that: CoreAnimation makes itself a new one for every frame.
	 * By default two frames may wait (boot-arg fb_queue=1: one, as before): CoreAnimation draws on a
	 * clock of its own, and a SwapEnd held past its next tick makes that tick late, the clock going
	 * on from there (rc.jobs.fps: 28% of the frames over 16.7 ms with two, 33% with one).
	 */
	IOLock *        fSwapLock;              /* around the next five */
	uint8_t         fSwap[SWAP_QUEUE][SWAP_SIZE];   /* the swaps on their way to the panel (fb_queue), from fSwapFirst on */
	MiniIOSurface * fSwapSurfaces[SWAP_QUEUE][SWAP_LAYERS]; /* ... their surfaces, held from SwapEnd on: their maker may let go of them */
	unsigned        fSwapFirst, fSwapsWaiting;
	/*
	 * ... and not whenever the GPU happens to be done, but on a beat of the refresh rate
	 * (boot-arg fb_beat=0: at once): frames then follow each other at an even pace whatever
	 * each took to draw, as long as there is one for every beat. The beat is this driver's own.
	 * (CoreAnimation does not go by the refresh notifications of this driver -- it never asks
	 * for them -- but by a clock of its own at the rate it reads here; and where the panel's
	 * scan is nobody can read: the display block's register clock is off.) It starts with a
	 * frame that comes later than a beat and a half after the one before -- the first after a
	 * pause, or every one of a renderer that does not keep up, the software one: such a frame
	 * is shown at once, a beat would only make it later still -- and gives way by an eighth of
	 * what a frame is early or late, so that frames are ready some six milliseconds before
	 * their beat: neither a slow one nor a quick one then lands on the wrong side of it.
	 */
	uint64_t        fBeat;                  /* the beat the last frame was shown on */
	vm_offset_t     fBeamIntf;              /* fb_beam: the DSI interface's registers, once they were seen to count */
	uint32_t        fBeamLines;             /* ... lines of a scan, blanking included */
	uint64_t        fBeamPeriod;            /* ... how long a scan takes */
	uint64_t        fBeamScan;              /* ... when the scan that shows the frame being written begins */
	uint64_t        fBeamShare;             /* ... how long a thread's share of the rows takes to write */
	uint32_t        fStatScans, fStatScansMissed;   /* ... frames in time for the next scan, and those that were not */
	/* ... for each thread's share of the rows: how many, their time, begun after the scan reached them or not done before it left them, and done after it reached them */
	uint64_t        fStatShareTime[8];
	uint32_t        fStatShares[8], fStatShareTorn[8], fStatShareClose[8];
	uint32_t        fStatSettleReused;      /* ... frames not drawn again filtered: the GPU had their surface for the next frame */
	uint64_t        fReady;                 /* when the last frame was ready to be shown */
	uint32_t        fStatOnBeat;            /* frames that waited for a refresh, and for how long together */
	uint32_t        fStatSettled;           /* frames drawn again, filtered, once they stood still (fb_filter=2) */
	uint64_t        fStatBeatWait;
	uint32_t        fStatSurfaces[8];       /* the first different surfaces the bottom layer was given */
	uint32_t        fStatHeld, fStatLost;   /* swaps that waited for the one before; that gave up waiting */
	uint32_t        fStatShadowRebuilt;     /* frames whose layers do not cover the panel: their shadow was cleared first */
	uint64_t        fSwapTime;              /* when the last swap was handed over */
	uint32_t        fStatSwapsLate;         /* swaps that came more than a refresh and a quarter after the one before (and no pause) */
	uint64_t        fStatWaiting;           /* how long frames waited for the GPU here */
	/* how the display is doing: frames and time spent drawing them here since fStatSince */
	uint32_t        fStatFrames;
	uint64_t        fStatSince, fStatDrawing;
	uint64_t        fStatDraw, fStatFlip;   /* ... of which: drawing the layers, and putting the frame in the scanout buffer */
	/* ... and how evenly: the time from each frame to the next, counted by the millisecond (the last count: longer) */
	uint64_t        fLastFrame;
	uint32_t        fFrameTimes[FRAME_TIMES + 1], fFramePauses, fFrameLongest;
	/* boot-arg fb_diff=1: which pixels of the panel each frame changed (it costs: the panel's memory is slow to read) */
	bool            fDiff;
	uint64_t        fDiffPixels;
	uint32_t        fDiffLeft, fDiffTop, fDiffRight, fDiffBottom;
	/* the screen recording, if one was asked for */
	uint32_t *      fColumn;                /* drawLayer(): source column for every panel column */
	uint16_t *      fColumnWeight;          /* ... with fb_filter: how much of the column after it, of 256 */
	uint32_t *      fBlendRow;              /* ... and a row of the picture blended from two (fBlendRowSize pixels) */
	uint32_t        fBlendRowSize;
	uint8_t *       fRecBase;
	uint64_t        fRecSize, fRecUsed;
	uint64_t        fFirstFrame, fRecFirst; /* when the first frame was shown, and the first recorded */
	bool            fRecDone;
	bool            fRecWrapped;            /* (rec_ring) the memory has been full once: frames go over the oldest */
	uint64_t        fRecCost, fRecCostMax;  /* what copying the recorded frames took (mach_absolute_time), and the worst */
	uint32_t        fRecCosted;             /* ... of how many frames: a line every 120 */

	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	void flipSetup(void);
	void flipPresent(void);
	bool nativeHold(uint32_t sid);
	void nativeRelease(void);
	void nativeReleaseAll(void);
	void flipDisable(void);
	void publishModes(void);
	void publishRefresh(void);
	MiniIOSurface * defaultSurface(void);
	void present(const uint8_t * swap);
	void show(const uint8_t * swap, MiniIOSurface ** surfaces);
	void settle(const uint8_t * swap, MiniIOSurface ** surfaces);
	bool fSettling;                 /* drawing the last frame again, filtered (fb_filter=2) */
	bool fFilterFrame;              /* this frame came slowly: filtered as it is (fb_filter=2) */
	void presenter(void);
	static void presenterMain(void * self, wait_result_t result);
	void reportFrameTimes(void);
	void drawLayer(MiniIOSurface * s, const int32_t * src, const int32_t * dst);
	void drawRows(const struct RowJob * job, int32_t y0, int32_t y1, uint32_t * blendRow);
	static void helperMain(void * self, wait_result_t result);
	static void beamProbeMain(void * self, wait_result_t result);
	void beamProbe(void);
	uint64_t beamNextScan(uint64_t now);
	void beamWait(const struct RowJob * job, int32_t lastRow);
	void beamShareDone(const struct RowJob * job, unsigned share, int32_t firstRow, int32_t lastRow, uint64_t began);
	/* the scaling shared out (fb_threads): fThreads drawers, the presenter and fThreads - 1 helpers */
	unsigned        fThreads;
	IOLock *        fHelperLock;
	const struct RowJob * fHelperJob;
	uint64_t        fHelperGeneration;
	unsigned        fHelpersBusy, fHelpersStarted;
	uint32_t *      fHelperBlend[7];
	void record(MiniIOSurface * s);
};

OSDefineMetaClassAndStructors(IOMobileFramebuffer, IOService);

static void
setNumber(OSDictionary * dict, const char * key, uint64_t value)
{
	OSNumber * n = OSNumber::withNumber(value, 32);

	if (n != NULL) {
		dict->setObject(key, n);
		n->release();
	}
}

/*
 * The modes of the display, the way CoreAnimation reads them (the properties TimingElements
 * and ColorElements; without a mode it draws nothing). One timing, the panel's size at
 * 60 Hz (boot-arg fb_hz=N: at N), with one colour mode, 8-bit RGB. The identifiers are what "the current mode"
 * (block 0x40) answers with.
 */
#define kFBTimingID     1
#define kFBColorID      1

/* IOMFBDisplayRefresh uses 32.32 fixed-point seconds, except for the MachTime step. A fixed-rate panel uses a single interval. */
void
IOMobileFramebuffer::publishRefresh(void)
{
	OSDictionary * refresh = OSDictionary::withCapacity(4);
	uint32_t told = gCARefreshHz >= 1 && gCARefreshHz <= 480 ? gCARefreshHz : refreshHz();
	uint64_t interval = (1ULL << 32) / told, ticks;

	if (refresh == NULL) {
		return;
	}
	nanoseconds_to_absolutetime(NSEC_PER_SEC / told, &ticks);
	setNumber(refresh, "displayMinRefreshInterval", interval);
	setNumber(refresh, "displayMaxRefreshInterval", interval);
	setNumber(refresh, "displayRefreshStep", interval);
	setNumber(refresh, "displayRefreshStepMachTime", ticks);
	setProperty("IOMFBDisplayRefresh", refresh);
	refresh->release();
	IOLog("MiniIOMobileFramebuffer: IOMFBDisplayRefresh: %u Hz (the panel: %u), an interval of %llu (2^-32 s), %llu ticks\n",
	    told, refreshHz(), interval, ticks);
}

void
IOMobileFramebuffer::publishModes(void)
{
	OSDictionary * timing = OSDictionary::withCapacity(8);
	OSDictionary * horizontal = OSDictionary::withCapacity(4);
	OSDictionary * vertical = OSDictionary::withCapacity(4);
	OSDictionary * color = OSDictionary::withCapacity(8);
	OSArray * timings = OSArray::withCapacity(1);
	OSArray * colors = OSArray::withCapacity(1);
	const uint32_t rate = refreshHz() << 16;                /* 16.16 fixed point */

	if (timing == NULL || horizontal == NULL || vertical == NULL || color == NULL || timings == NULL || colors == NULL) {
		return;
	}
	setNumber(color, "ID", kFBColorID);
	setNumber(color, "PixelEncoding", 0);                   /* RGB 4:4:4 */
	setNumber(color, "Depth", 8);
	setNumber(color, "Colorimetry", 1);
	setNumber(color, "EOTF", 1);
	setNumber(color, "DynamicRange", 0);
	setNumber(color, "Score", 1);
	color->setObject("IsVirtual", kOSBooleanFalse);
	colors->setObject(color);

	setNumber(horizontal, "Active", fWidth);
	setNumber(horizontal, "Total", fWidth);
	setNumber(horizontal, "SyncRate", rate);
	setNumber(horizontal, "PreciseSyncRate", rate);
	setNumber(vertical, "Active", fHeight);
	setNumber(vertical, "Total", fHeight);
	setNumber(vertical, "SyncRate", rate);
	setNumber(vertical, "PreciseSyncRate", rate);
	setNumber(timing, "ID", kFBTimingID);
	setNumber(timing, "Score", 1);
	timing->setObject("IsVirtual", kOSBooleanFalse);
	timing->setObject("IsOverscanned", kOSBooleanFalse);
	timing->setObject("HorizontalAttributes", horizontal);
	timing->setObject("VerticalAttributes", vertical);
	timing->setObject("ColorModes", colors);
	timings->setObject(timing);

	setProperty("TimingElements", timings);
	setProperty("ColorElements", colors);
	publishRefresh();
	OSSafeReleaseNULL(timings);
	OSSafeReleaseNULL(colors);
	OSSafeReleaseNULL(timing);
	OSSafeReleaseNULL(horizontal);
	OSSafeReleaseNULL(vertical);
	OSSafeReleaseNULL(color);
}

void
IOMobileFramebuffer::flipSetup(void)
{
	vm_offset_t mdss, scanout;
	volatile uint32_t * top, * pipe, * ctl;
	uint64_t physical, bytes, slotSize, slotPhysical;
	uint32_t source, expectedSize;
	IOBufferMemoryDescriptor * fallback;
	IOPhysicalAddress fallbackPhysical;
	IOByteCount fallbackSegment;
	bool native;

	if (gFBFlip == 0) {
		return;
	}
	if (gFBFlip != 1) {
		gFlipWhy = "fb_flip is not 1";
		IOLog("MiniIOMobileFramebuffer: fb_flip=%u is unsupported; using the boot framebuffer\n", gFBFlip);
		return;
	}
	mdss = ml_io_map((vm_offset_t) POLARIS_DPU_MDSS, 0x10000);
	if (mdss == 0) {
		gFlipWhy = "MDSS cannot be mapped";
		IOLog("MiniIOMobileFramebuffer: fb_flip: cannot map SDM845 MDSS; using the boot framebuffer\n");
		return;
	}
	top = (volatile uint32_t *) mdss;
	if (top[0] != POLARIS_DPU_VERSION) {
		gFlipWhy = "MDSS is not DPU 4.0";
		IOLog("MiniIOMobileFramebuffer: fb_flip: MDSS version %#x is not DPU 4.0; using the boot framebuffer\n", top[0]);
		return;
	}
	pipe = (volatile uint32_t *) (mdss + POLARIS_DPU_SSPP0);
	ctl = (volatile uint32_t *) (mdss + POLARIS_DPU_CTL0);
	/*
	 * fb_native=2: the interface's own frame counter, for knowing when the panel has moved off a surface. The four
	 * interfaces follow the DPU's control blocks (SDM845: 0xae94000, one every 0x1000); the one whose timing engine
	 * is on and whose frame count moves is the panel's.
	 */
	if (gFBNative == 2) {
		vm_offset_t intfs = ml_io_map((vm_offset_t) (POLARIS_DPU_MDSS + 0x94000), 0x4000);

		for (unsigned i = 0; intfs != 0 && i < 4; i++) {
			volatile uint32_t * p = (volatile uint32_t *) (intfs + i * 0x1000);
			uint32_t first;

			if ((p[INTF_TIMING_ENGINE_EN / 4] & 1) == 0) {
				continue;
			}
			first = p[INTF_FRAME_COUNT / 4];
			for (unsigned look = 0; look < 20 && p[INTF_FRAME_COUNT / 4] == first; look++) {
				IOSleep(1);
			}
			if (p[INTF_FRAME_COUNT / 4] != first) {
				fIntf = p;
				IOLog("MiniIOMobileFramebuffer: fb_native=2: interface %u counts frames (%u in 20 ms); a surface is let go of when the panel has moved on\n",
				    i, p[INTF_FRAME_COUNT / 4] - first);
				break;
			}
		}
		if (fIntf == NULL) {
			IOLog("MiniIOMobileFramebuffer: fb_native=2: no interface counts frames; a surface is let go of two latches later\n");
		}
	}
	expectedSize = (fPanelHeight << 16) | fPanelWidth;
	if (pipe[POLARIS_DPU_SRC_SIZE / 4] != expectedSize || pipe[POLARIS_DPU_YSTRIDE / 4] != fRowBytes) {
		gFlipWhy = "SSPP0 size or stride is not the loader's";
		IOLog("MiniIOMobileFramebuffer: fb_flip: SSPP0 size %#x stride %#x do not match %ux%u stride %u; using the boot framebuffer\n",
		    pipe[POLARIS_DPU_SRC_SIZE / 4], pipe[POLARIS_DPU_YSTRIDE / 4], fPanelWidth, fPanelHeight, fRowBytes);
		return;
	}
	physical = kvtophys((vm_offset_t) fBase);
	bytes = (uint64_t) fRowBytes * fPanelHeight;
	if (physical != POLARIS_DISPLAY_BASE || bytes == 0 || bytes > POLARIS_DISPLAY_BYTES || physical > UINT32_MAX) {
		gFlipWhy = "the framebuffer is not at the start of the reserved region";
		IOLog("MiniIOMobileFramebuffer: fb_flip: framebuffer %#llx (%ux%u, %llu bytes) is outside the Polaris reserved scanout region\n",
		    (unsigned long long) physical, fPanelWidth, fPanelHeight, (unsigned long long) bytes);
		return;
	}
	slotSize = round_page(bytes);
	slotPhysical = physical + slotSize;
	if (slotSize == 0 || slotPhysical + slotSize > POLARIS_DISPLAY_BASE + POLARIS_DISPLAY_BYTES ||
	    slotPhysical > UINT32_MAX) {
		gFlipWhy = "the reserved region does not take two slots";
		IOLog("MiniIOMobileFramebuffer: fb_flip: two %llu-byte scanout slots do not fit the 36 MiB reserved region\n",
		    (unsigned long long) slotSize);
		return;
	}
	if (!dpuWaitFlush(ctl)) {
		gFlipWhy = "the DPU flush stayed busy for 40 ms";
		IOLog("MiniIOMobileFramebuffer: fb_flip: DPU flush stayed busy for 40 ms; using the boot framebuffer\n");
		return;
	}
	source = pipe[POLARIS_DPU_SRC_ADDR / 4];
	if (source != (uint32_t) physical) {
		/* Recover from a zero or stale SRC0_ADDR left by a previous failed scanout attempt. */
		IOLog("MiniIOMobileFramebuffer: fb_flip: restoring SSPP0 source %#x to firmware framebuffer %#llx\n", source,
		    (unsigned long long) physical);
		pipe[POLARIS_DPU_SRC_ADDR / 4] = (uint32_t) physical;
		__asm__ volatile ("dsb sy" ::: "memory");
		ctl[POLARIS_DPU_FLUSH / 4] = 1;
		__asm__ volatile ("dsb sy" ::: "memory");
		if (!dpuWaitFlush(ctl)) {
			gFlipWhy = "the DPU did not latch the firmware framebuffer";
			IOLog("MiniIOMobileFramebuffer: fb_flip: DPU did not latch firmware framebuffer; not enabling flips\n");
			return;
		}
	}
	/*
	 * fb_native=2: one scanout buffer -- the loader's, which the panel starts on -- and three slots after it for the
	 * pixels of full-panel surfaces, each held until the panel has moved off it (nativeHold()). Three, because one
	 * is on the panel, one is the frame that was just latched and read by the scan after this one, and the window
	 * server is drawing the next into a third.
	 */
	native = false;
	if (gFBNative == 2) {
		uint64_t slot = round_page((uint64_t) PAGE_SIZE + (uint64_t) 4352 * 2160);

		if (physical + slotSize + slot * 3 <= POLARIS_DISPLAY_BASE + POLARIS_DISPLAY_BYTES) {
			native = true;
		} else {
			gFlipWhy = "no room for three native slots in the 36 MiB region";
			IOLog("MiniIOMobileFramebuffer: fb_native=2: three %llu-byte slots after the framebuffer do not fit the 36 MiB region; copying\n",
			    (unsigned long long) slot);
		}
	}
	/*
	 * A frame with partial layers cannot scan its IOSurfaces directly. Keep two independent fallback buffers for it:
	 * aliasing both slots to the firmware framebuffer means flipPresent() rewrites the very memory the DPU is scanning,
	 * which tears on transitions such as the lock screen. These live outside the reserved IOSurface pool so the three
	 * native surfaces keep their existing lifetime and the full-screen fast path stays direct.
	 */
	if (native) {
		fallback = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
		    kIODirectionInOut | kIOMemoryPhysicallyContiguous, (mach_vm_size_t) (slotSize * 2), 0xffffffffULL);
		fallbackSegment = 0;
		fallbackPhysical = fallback != NULL ? fallback->getPhysicalSegment(0, &fallbackSegment, 0) : 0;
		if (fallback == NULL || fallbackPhysical == 0 || fallbackSegment < slotSize * 2 ||
		    fallbackPhysical + slotSize * 2 > 0x100000000ull || fallback->getBytesNoCopy() == NULL) {
			if (fallback != NULL) {
				fallback->release();
			}
			/* XNU's window can have too little contiguous RAM below 4 GiB. The loader may have
			 * claimed two buffers from UEFI outside that window, before the kernel started. */
			uint64_t reserved[2] = { 0, 0 };
			IORegistryEntry * chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
			if (chosen != NULL) {
				OSData * property = OSDynamicCast(OSData, chosen->getProperty("polaris-scanout-fallback"));
				if (property != NULL && property->getLength() == sizeof(reserved)) {
					memcpy(reserved, property->getBytesNoCopy(), sizeof(reserved));
				}
				chosen->release();
			}
			scanout = 0;
			if (reserved[0] >= 0x80000000ULL && (reserved[0] & PAGE_MASK) == 0 &&
			    reserved[1] >= slotSize * 2 && reserved[0] <= 0xf0000000ULL - slotSize * 2 &&
			    (reserved[0] + slotSize * 2 <= POLARIS_DISPLAY_BASE ||
			    reserved[0] >= POLARIS_DISPLAY_BASE + POLARIS_DISPLAY_BYTES)) {
				scanout = ml_io_map_unmappable((vm_offset_t) reserved[0], (vm_size_t) (slotSize * 2), VM_WIMG_DEFAULT);
			}
			if (scanout != 0) {
				fFlipBuffer[0] = (uint8_t *) scanout;
				fFlipBuffer[1] = fFlipBuffer[0] + slotSize;
				fFlipPhysical[0] = (uint32_t) reserved[0];
				fFlipPhysical[1] = (uint32_t) (reserved[0] + slotSize);
				IOLog("MiniIOMobileFramebuffer: fb_native=2: using loader-reserved copy buffers at %#llx, %llu bytes\n",
				    (unsigned long long) reserved[0], (unsigned long long) (slotSize * 2));
			} else {
				native = false;
				gFlipWhy = "no low-memory fallback buffers";
				IOLog("MiniIOMobileFramebuffer: fb_native=2: no separate low-memory fallback buffers; using the reserved copy buffers\n");
			}
		} else {
			fFlipDescriptor = fallback;
			fFlipBuffer[0] = (uint8_t *) fallback->getBytesNoCopy();
			fFlipBuffer[1] = fFlipBuffer[0] + slotSize;
			fFlipPhysical[0] = (uint32_t) fallbackPhysical;
			fFlipPhysical[1] = (uint32_t) (fallbackPhysical + slotSize);
		}
	}
	if (!native) {
		/* fb_filter=2 selects nearest-neighbour scaling while frames arrive rapidly, then redraws the settled frame with bilinear filtering. */
		scanout = ml_io_map_unmappable((vm_offset_t) slotPhysical, (vm_size_t) (slotSize * 2), VM_WIMG_DEFAULT);
		if (scanout == 0) {
			IOLog("MiniIOMobileFramebuffer: fb_flip: cannot map the scanout buffers at %#llx in cached memory; using the boot framebuffer\n",
			    (unsigned long long) slotPhysical);
			return;
		}
		fFlipPhysical[0] = (uint32_t) slotPhysical;
		fFlipPhysical[1] = (uint32_t) (slotPhysical + slotSize);
		fFlipBuffer[0] = (uint8_t *) scanout;
		fFlipBuffer[1] = (uint8_t *) scanout + slotSize;
	}
	/*
	 * The picture is drawn into a cached buffer and written to the scanout buffer once a frame: a frame that is not
	 * one opaque surface over the whole panel has to be drawn over what was under it.
	 */
	fShadowBuffer = IOBufferMemoryDescriptor::withCapacity((vm_size_t) bytes, kIODirectionInOut);
	fShadow = fShadowBuffer != NULL ? (uint8_t *) fShadowBuffer->getBytesNoCopy() : NULL;
	if (fShadow != NULL) {
		memcpy(fShadow, fBase, (size_t) bytes);         /* (the loader's picture, on the panel until the first frame) */
	} else if (fFlipBuffer[0] != fBase) {
		memcpy(fFlipBuffer[0], fBase, (size_t) bytes);
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	fFlipFront = 0;
	fFlipOn = true;
	fDirect = false;
	fShadowValid = fShadow != NULL;
	fBase = fShadow != NULL ? fShadow : fFlipBuffer[1];
	if (native) {
		/*
		 * What is left of the reserved scanout region, for the pixels of full-panel surfaces: the DPU reads them
		 * where they are, which needs them below 4 GiB, and this region is the memory we know to be there. A slot
		 * holds a state page and a 1080x2160 picture with the row the window server asks for (1088 pixels, 4352
		 * bytes).
		 */
		uint64_t slot = round_page((uint64_t) PAGE_SIZE + (uint64_t) 4352 * 2160);
		uint64_t poolBase = physical + slotSize;

		IOLog("MiniIOMobileFramebuffer: fb_native=2: three scanout slots at %#llx, %llu bytes each; the framebuffer at %#llx is the scanout buffer\n",
		    (unsigned long long) poolBase, (unsigned long long) slot, (unsigned long long) physical);
		gFlipWhy = "native: three slots of the reserved region below 4 GiB";
		MiniIOSurfaceSetScanoutPool(poolBase, slot * 3, slot);
	}
	gFlipPipe = pipe;
	gFlipCtl = ctl;
	gFlipBoot = (uint32_t) physical;
	IOLog("MiniIOMobileFramebuffer: fb_flip=1: SDM845 DPU 4.0; scanout buffers %#x and %#x, %ux%u stride %u (%llu bytes each)\n",
	    fFlipPhysical[0], fFlipPhysical[1], fPanelWidth, fPanelHeight, fRowBytes, (unsigned long long) bytes);
}

void
IOMobileFramebuffer::flipDisable(void)
{
	uint64_t bytes = (uint64_t) fRowBytes * fPanelHeight;
	bool restored;

	if (!fFlipOn) {
		return;
	}
	if (fShadow != NULL && fShadowValid) {
		memcpy(fFlipBuffer[0], fShadow, (size_t) bytes);
	} else if (fBase != fFlipBuffer[0] && fBase != NULL) {
		memcpy(fFlipBuffer[0], fBase, (size_t) bytes);
	}
	nativeInvalidate(fFlipBuffer[0], (size_t) bytes);
	gFlipPipe[POLARIS_DPU_SRC_ADDR / 4] = fFlipPhysical[0];
	__asm__ volatile ("dsb sy" ::: "memory");
	gFlipCtl[POLARIS_DPU_FLUSH / 4] = 1;
	__asm__ volatile ("dsb sy" ::: "memory");
	restored = dpuWaitFlushSleeping(gFlipCtl);
	fFlipOn = false;
	fFlipFront = 0;
	fDirect = false;
	fShadowValid = true;
	fBase = fFlipBuffer[0];
	if (restored) {
		fNativeReading = false;
		nativeReleaseAll();                 /* the replacement address was confirmed latched */
	}
	IOLog("MiniIOMobileFramebuffer: fb_flip: disabled after a DPU timeout; the last frame stays on the panel (buffer %#x, %s)\n",
	    fFlipPhysical[0], restored ? "latched" : "may not be");
}

void
IOMobileFramebuffer::flipPresent(void)
{
	unsigned next;

	if (!fFlipOn) {
		return;
	}
	if (!dpuWaitFlushSleeping(gFlipCtl)) {
		IOLog("MiniIOMobileFramebuffer: fb_flip: previous DPU flush did not complete\n");
		flipDisable();
		return;
	}
	next = 1 - fFlipFront;
	if (fShadow != NULL && !fDirect) {
		memcpy(fFlipBuffer[next], fShadow, (size_t) fRowBytes * fPanelHeight);
	}
	fDirect = false;
	/* the frame is in memory the processor caches: out of the cache, or the DPU reads what was there before */
	nativeInvalidate(fFlipBuffer[next], (size_t) fRowBytes * fPanelHeight);
	__asm__ volatile ("dsb sy" ::: "memory");
	gFlipPipe[POLARIS_DPU_SRC_ADDR / 4] = fFlipPhysical[next];
	__asm__ volatile ("dsb sy" ::: "memory");
	gFlipCtl[POLARIS_DPU_FLUSH / 4] = 1;
	__asm__ volatile ("dsb sy" ::: "memory");
	/*
	 * The flush is taken at the panel's next frame boundary, so waiting for its bit to clear here waits for that
	 * boundary -- half a refresh of the driver's time, every frame, with the next frame's drawing behind it (24
	 * November: 10 to 15 ms a frame either way, whether the frame is copied into the buffer or drawn there). The
	 * wait that matters is the one at the top, for the flush before this one: that buffer is about to be written.
	 */
	fFlipFront = next;
	fNativeReading = false;
	fBase = fShadow != NULL ? fShadow : fFlipBuffer[1 - fFlipFront];
	if (++fFlipCount <= 4 || fFlipCount % 300 == 0) {
		IOLog("MiniIOMobileFramebuffer: fb_flip: latched buffer %u at %#x (flip %u)\n", fFlipFront,
		    fFlipPhysical[fFlipFront], fFlipCount);
	}
}

/*
 * fb_native=2: a surface the DPU reads is held until the panel has moved off it. The panel switches at a frame
 * boundary. Never free the current surface merely to make room for another hold.
 */
bool
IOMobileFramebuffer::nativeHold(uint32_t sid)
{
	MiniIOSurface * s;
	uint32_t frame = fIntf != NULL ? fIntf[INTF_FRAME_COUNT / 4] : 0;

	if (fNativeHeldCount >= sizeof(fNativeHeld) / sizeof(fNativeHeld[0])) {
		return false;                      /* use the copy path until a confirmed latch releases a slot */
	}
	s = MiniIOSurfaceDisplayCopy(sid);
	if (s == NULL) {
		return false;
	}
	fNativeHeld[fNativeHeldCount] = s;
	fNativeHeldFrame[fNativeHeldCount] = frame;
	fNativeHeldCount++;
	return true;
}

/* Called only after the last submitted DPU flush completed. Keep its current native surface, even while idle. */
void
IOMobileFramebuffer::nativeRelease(void)
{
	uint32_t frame = fIntf != NULL ? fIntf[INTF_FRAME_COUNT / 4] : 0;
	unsigned kept = 0;

	for (unsigned i = 0; i < fNativeHeldCount; i++) {
		bool gone = (!fNativeReading || i + 1 < fNativeHeldCount) &&
		    (fIntf == NULL || (int32_t) (frame - fNativeHeldFrame[i]) >= 1);

		if (gone) {
			MiniIOSurfaceDisplayDrop(fNativeHeld[i]);
			continue;
		}
		fNativeHeld[kept] = fNativeHeld[i];
		fNativeHeldFrame[kept] = fNativeHeldFrame[i];
		kept++;
	}
	fNativeHeldCount = kept;
}

void
IOMobileFramebuffer::nativeReleaseAll(void)
{
	while (fNativeHeldCount != 0) {
		fNativeHeldCount--;
		MiniIOSurfaceDisplayDrop(fNativeHeld[fNativeHeldCount]);
		fNativeHeld[fNativeHeldCount] = NULL;
	}
}

bool
IOMobileFramebuffer::start(IOService * provider)
{
	thread_t thread;

	if (!IOService::start(provider)) {
		return false;
	}
	bzero(fLayerState, sizeof(fLayerState));
	bzero(fLayerHold, sizeof(fLayerHold));
	if (vinfo.v_baseaddr == 0 || vinfo.v_width == 0 || vinfo.v_height == 0 || vinfo.v_depth != 32) {
		IOLog("MiniIOMobileFramebuffer: no usable boot framebuffer (%ux%u, depth %u)\n", vinfo.v_width, vinfo.v_height,
		    vinfo.v_depth);
		return false;
	}
	if (gBeam != 0 && kernel_thread_start(beamProbeMain, this, &thread) == KERN_SUCCESS) {
		thread_set_thread_name(thread, "the panel's scan: looked at");
		thread_deallocate(thread);
	}
	if (gMeasure && kernel_thread_start(measurePanel, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
	fLock = IOLockAlloc();
	fSwapLock = IOLockAlloc();
	if (panel_thread_start(&IOMobileFramebuffer::presenterMain, this, &thread) != KERN_SUCCESS) {
		IOLog("MiniIOMobileFramebuffer: no thread to put frames on the panel with\n");
		return false;
	}
	thread_set_thread_name(thread, "frames to the panel");
	thread_deallocate(thread);
	fThreads = gThreads >= 1 && gThreads <= 8 ? gThreads : 1;
	fHelperLock = IOLockAlloc();
	for (unsigned i = 0; i + 1 < fThreads; i++) {
		if (panel_thread_start(&IOMobileFramebuffer::helperMain, this, &thread) != KERN_SUCCESS) {
			fThreads = i + 1;
			break;
		}
		thread_set_thread_name(thread, "frames to the panel: a helper");
		thread_deallocate(thread);
	}
	fBase = (uint8_t *) vinfo.v_baseaddr;
	fFlipOn = false;
	fFlipBuffer[0] = fFlipBuffer[1] = NULL;
	fFlipPhysical[0] = fFlipPhysical[1] = 0;
	fFlipDescriptor = NULL;
	fFlipMap = NULL;
	fFlipFront = fFlipCount = 0;
	fNativeHeldCount = 0;
	fNativeReading = false;
	fPanelWidth = vinfo.v_width;
	fPanelHeight = vinfo.v_height;
	fRowBytes = vinfo.v_rowbytes;
	fWidth = gFBWidth ? gFBWidth : fPanelWidth;
	fHeight = gFBHeight ? gFBHeight : fPanelHeight;
	if (gFBScale != 0 && gFBScale != kFBDefaultScale) {
		static const char * const places[][2] = { { "/chosen", "display-scale" }, { "/product", "artwork-scale-factor" } };
		uint32_t scale = gFBScale;

		if (gFBSubtype == 0) {
			fWidth = kFBPointsWide * scale;
			fHeight = kFBPointsHigh * scale;
		} else {
			IORegistryEntry * product = IORegistryEntry::fromPath("/product", gIODTPlane);
			uint32_t subtype = gFBSubtype;

			if (product != NULL) {
				product->setProperty("artwork-device-subtype", &subtype, sizeof(subtype));
				product->release();
			}
		}
		/* what the loader's device tree says about the scale is where MobileGestalt has it from */
		for (unsigned i = 0; i < sizeof(places) / sizeof(places[0]); i++) {
			IORegistryEntry * node = IORegistryEntry::fromPath(places[i][0], gIODTPlane);

			if (node != NULL) {
				node->setProperty(places[i][1], &scale, sizeof(scale));
				node->release();
			}
		}
	}
	fColumn = IONewZero(uint32_t, fPanelWidth);
	fColumnWeight = IONewZero(uint16_t, fPanelWidth);
	fDiff = gDiff != 0;
	fDiffLeft = fDiffTop = ~0u;
	IOLog("MiniIOMobileFramebuffer: display %ux%u on a panel of %ux%u (%u bytes per row)\n", fWidth, fHeight,
	    fPanelWidth, fPanelHeight, fRowBytes);
	flipSetup();

	if (gRecSeconds != 0) {
		/* one piece of physical memory: the loader will send it over USB as it lies */
		IOBufferMemoryDescriptor * memory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
		    kIODirectionInOut | kIOMemoryPhysicallyContiguous, (mach_vm_size_t) gRecMegabytes << 20, ~0ULL);

		if (memory != NULL) {
			struct rec_header * header = (struct rec_header *) memory->getBytesNoCopy();

			fRecBase = (uint8_t *) header;
			fRecSize = (uint64_t) gRecMegabytes << 20;
			fRecUsed = sizeof(*header);
			bzero(header, sizeof(*header));
			memcpy(header->magic, "RWREC003", 8);
			header->width = fWidth / REC_STEP;
			header->height = fHeight / REC_STEP;
			loader_recording[0] = memory->getPhysicalSegment(0, NULL);
			loader_recording[1] = fRecUsed;
			loader_recording[2] = (uint64_t) (uintptr_t) fRecBase;
			IOLog("MiniIOMobileFramebuffer: recording %u s of the screen at %ux%u from second %u, into %u MB at %#llx%s\n",
			    gRecSeconds, header->width, header->height, gRecStart, gRecMegabytes, loader_recording[0],
			    gRecRing ? ", the last of it kept (rec_ring)" : "");
		} else {
			IOLog("MiniIOMobileFramebuffer: no memory for a recording of %u MB\n", gRecMegabytes);
		}
	}

	setProperty(kIOUserClientClassKey, "IOMobileFramebufferUserClient");
	/* for who draws with the GPU (userland/src/eagl.c): a frame need not be waited for before it is handed over */
	setProperty("HakiosWaitsForGPU", kOSBooleanTrue);
	publishModes();
	setName("disp0");
	registerService();
	return true;
}

/*
 * Are the first `rows` rows of a surface, `columns` 32-bit pixels of each, inside the memory it
 * has? Its stride, element height and size come from whoever made it, so they are checked here,
 * before anything reads the rows: in 64 bits, so that nothing wraps.
 */
static bool
surfaceHolds(const MiniIOSurface * s, uint64_t rows, uint64_t columns)
{
	if (rows == 0 || columns == 0) {
		return true;
	}
	return (uint64_t) s->info.offset + (rows - 1) * s->info.bytesPerRow + columns * 4 <= s->info.allocSize;
}

/* Keep a small copy of the frame that is about to be shown (the surface is the whole screen). */
void
IOMobileFramebuffer::record(MiniIOSurface * s)
{
	struct rec_header * header = (struct rec_header *) fRecBase;
	uint64_t now = mach_absolute_time(), since_first, since_start = 0, frame_size;
	struct rec_frame * frame;
	uint8_t * to;

	if (fFirstFrame == 0) {
		fFirstFrame = now;
	}
	if (fRecBase == NULL || fRecDone || s->info.width < fWidth || s->info.height < fHeight) {
		return;
	}
	/* a surface whose rows do not fit in its memory is not read */
	if (!surfaceHolds(s, fHeight, fWidth)) {
		return;
	}
	absolutetime_to_nanoseconds(now - fFirstFrame, &since_first);
	if (since_first < (uint64_t) gRecStart * NSEC_PER_SEC) {
		return;
	}
	if (fRecFirst == 0) {
		uint64_t began;

		fRecFirst = now;
		absolutetime_to_nanoseconds(now, &began);
		header->began = began;
		IOLog("MiniIOMobileFramebuffer: the recording begins at %llu.%03llu s of the kernel's time (mach_absolute_time)\n",
		    began / NSEC_PER_SEC, began / NSEC_PER_MSEC % 1000);
	}
	absolutetime_to_nanoseconds(now - fRecFirst, &since_start);
	frame_size = sizeof(*frame) + (uint64_t) header->width * header->height * 3;
	if (since_start > (uint64_t) gRecSeconds * NSEC_PER_SEC || (fRecUsed + frame_size > fRecSize && !gRecRing)) {
		fRecDone = true;
		IOLog("MiniIOMobileFramebuffer: recording finished: %u frames, %llu MB\n", header->frames, fRecUsed >> 20);
		return;
	}
	if (fRecUsed + frame_size > fRecSize) {
		/* (rec_ring) round again: over the oldest, which is the next one */
		fRecUsed = sizeof(*header);
		fRecWrapped = true;
	}
	frame = (struct rec_frame *) (fRecBase + fRecUsed);
	frame->nanoseconds = since_start;
	to = (uint8_t *) (frame + 1);
	for (uint32_t y = 0; y < header->height; y++) {
		const uint32_t * from = (const uint32_t *) (s->pixels() + (size_t) (y * REC_STEP + 1) * s->info.bytesPerRow);

		for (uint32_t x = 0; x < header->width; x++) {
			uint32_t pixel = from[x * REC_STEP + 1];        /* B G R A in memory */

			*to++ = (uint8_t) (pixel >> 16);
			*to++ = (uint8_t) (pixel >> 8);
			*to++ = (uint8_t) pixel;
		}
	}
	fRecUsed += frame_size;
	/* what the copy cost: it runs in the display's thread, between one frame and the next */
	now = mach_absolute_time() - now;
	fRecCost += now;
	fRecCostMax = now > fRecCostMax ? now : fRecCostMax;
	if (++fRecCosted == 120) {
		IOLog("MiniIOMobileFramebuffer: recording a frame took %llu us on average, %llu at worst (the last 120)\n",
		    micros(fRecCost) / 120, micros(fRecCostMax));
		fRecCost = fRecCostMax = 0;
		fRecCosted = 0;
	}
	if (!fRecWrapped) {
		header->frames++;
		loader_recording[1] = fRecUsed;
	} else {
		/* the memory full of frames: all of them are handed over, from the one after this */
		header->oldest = (uint32_t) ((fRecUsed - sizeof(*header)) / frame_size);
		if (header->oldest >= header->frames) {
			header->oldest = 0;
		}
		loader_recording[1] = sizeof(*header) + (uint64_t) header->frames * frame_size;
	}
}

MiniIOSurface *
IOMobileFramebuffer::defaultSurface(void)
{
	IOLockLock(fLock);
	if (fDefaultSurface == NULL) {
		fDefaultSurface = MiniIOSurfaceCreateSimple(fWidth, fHeight, FOURCC('B', 'G', 'R', 'A'));
	}
	IOLockUnlock(fLock);
	return fDefaultSurface;
}

/*
 * Two pixels mixed: `w` of 256 of the second. Two of the four channels at a time, in one word.
 */
static inline uint32_t
blend(uint32_t a, uint32_t b, uint32_t w)
{
	uint32_t rb = ((a & 0xff00ff) * (256 - w) + (b & 0xff00ff) * w) >> 8 & 0xff00ff;
	uint32_t ga = ((a >> 8 & 0xff00ff) * (256 - w) + (b >> 8 & 0xff00ff) * w) & 0xff00ff00;

	return rb | ga;
}

/*
 * Where the middle of the `i`th of `out` pixels falls among `in` of them, in 256ths of a pixel,
 * kept within the first and the last.
 */
static inline int64_t
sample_at(int64_t i, int64_t in, int64_t out)
{
	int64_t at = ((2 * i + 1) * in - out) * 128 / out;

	return at < 0 ? 0 : at > (in - 1) * 256 ? (in - 1) * 256 : at;
}

/*
 * The rows of one layer, from `y0` to `y1` (panel rows), as drawLayer() has worked them out:
 * scaling a whole frame takes one processor some 9 ms, so with boot-arg fb_threads=N it is shared
 * out between N of them, each with rows of its own and a row of blending of its own.
 */
/* A layer's rectangle on the panel, in pixels, further out than this is not drawn (the panel is a few thousand wide). */
#define DST_LIMIT       (1 << 24)

struct RowJob {
	const uint8_t * pixels;
	uint32_t        stride;
	int32_t         sx, sy, sw, sh, px0, py0, px1, py1, cx0, cx1;
	int32_t         ry0, ry1;       /* the rows of the rectangle that are on the panel: all that is looked at, whatever its size */
	bool            filter, unscaled, alphaOver;
	uint64_t        scan;           /* fb_beam: when the scan that is to show the frame begins (0: write at once) */
};

void
IOMobileFramebuffer::drawRows(const RowJob * job, int32_t y0, int32_t y1, uint32_t * blendRow)
{
	const uint8_t * pixels = job->pixels;
	uint32_t stride = job->stride;
	int32_t sx = job->sx, sy = job->sy, sw = job->sw, sh = job->sh;
	int32_t px0 = job->px0, py0 = job->py0, px1 = job->px1, py1 = job->py1, cx0 = job->cx0, cx1 = job->cx1;
	bool filter = job->filter;

	for (int32_t y = y0; y < y1; y++) {
		const uint32_t * from;
		uint32_t * to;

		if (y < 0 || (uint32_t) y >= fPanelHeight) {
			continue;
		}
		to = (uint32_t *) (fBase + (size_t) y * fRowBytes);
		if (job->unscaled) {
			/* not scaled at all */
			const uint32_t *row = (const uint32_t *)(pixels + (size_t)(sy + y - py0) * stride) + sx;
			if (job->alphaOver) {
				for (int32_t x = 0; x < sw; x++) mv_store_over(&to[px0 + x], row[x]);
			} else {
				memcpy(to + px0, row, (size_t)sw * 4);
			}
			continue;
		}
		if (filter) {
			int64_t at = sample_at(y - py0, sh, py1 - py0);
			uint32_t row = (uint32_t) (at >> 8), weight = (uint32_t) (at & 255);
			const uint32_t * upper = (const uint32_t *) (pixels + (size_t) (sy + row) * stride) + sx;

			if (weight == 0 || row + 1 >= (uint32_t) sh) {
				from = upper;
			} else {
				const uint32_t * lower = (const uint32_t *) (pixels + (size_t) (sy + row + 1) * stride) + sx;
				uint32_t first = fColumn[cx0], last = fColumn[cx1 - 1] + 1 < (uint32_t) sw ? fColumn[cx1 - 1] + 1 : fColumn[cx1 - 1];

				uint32_t * __restrict mixed = blendRow;

				for (uint32_t c = first; c <= last; c++) {
					uint32_t a = upper[c], b = lower[c];

					mixed[c] = a == b ? a : blend(a, b, weight);           /* (most of a screen is the same as next to it) */
				}
				from = blendRow;
			}
		} else {
			from = (const uint32_t *) (pixels + (size_t) (sy + (int64_t) (y - py0) * sh / (py1 - py0)) * stride);
		}
		if (fDiff) {
			for (int32_t x = cx0; x < cx1; x++) {
				uint32_t value = filter ? blend(from[fColumn[x]], from[fColumn[x] + (fColumnWeight[x] != 0)], fColumnWeight[x]) :
				    from[fColumn[x]];

				if (job->alphaOver) value = mv_source_over(value, to[x]);
				if (to[x] != value) {
					fDiffPixels++;
					fDiffLeft = (uint32_t) x < fDiffLeft ? (uint32_t) x : fDiffLeft;
					fDiffRight = (uint32_t) x > fDiffRight ? (uint32_t) x : fDiffRight;
					fDiffTop = (uint32_t) y < fDiffTop ? (uint32_t) y : fDiffTop;
					fDiffBottom = (uint32_t) y > fDiffBottom ? (uint32_t) y : fDiffBottom;
				}
			}
		}
		if (filter) {
			const uint32_t * __restrict column = fColumn + cx0;
			const uint16_t * __restrict weights = fColumnWeight + cx0;
			uint32_t * __restrict out = to + cx0;

			for (uint32_t i = 0, n = (uint32_t) (cx1 - cx0); i < n; i++) {
				uint32_t c = column[i], w = weights[i], a = from[c];

				uint32_t value = w == 0 || a == from[c + 1] ? a : blend(a, from[c + 1], w);
				if (job->alphaOver) mv_store_over(&out[i], value); else out[i] = value;
			}
		} else {
			for (int32_t x = cx0; x < cx1; x++) {
				uint32_t value = from[fColumn[x]];
				if (job->alphaOver) mv_store_over(&to[x], value); else to[x] = value;
			}
		}
	}
}

/* A helper of the scaling (fb_threads): waits for rows to do, does them, says so. */
void
IOMobileFramebuffer::helperMain(void * self, wait_result_t result __unused)
{
	IOMobileFramebuffer * fb = (IOMobileFramebuffer *) self;
	unsigned index;
	uint64_t done = 0;

	IOLockLock(fb->fHelperLock);
	index = fb->fHelpersStarted++;
	IOLockUnlock(fb->fHelperLock);
	for (;;) {
		const RowJob * job;
		int32_t rows, y0, y1;
		uint32_t * blend;

		IOLockLock(fb->fHelperLock);
		while (fb->fHelperGeneration == done) {
			IOLockSleep(fb->fHelperLock, &fb->fHelperGeneration, THREAD_UNINT);
		}
		done = fb->fHelperGeneration;
		job = fb->fHelperJob;
		IOLockUnlock(fb->fHelperLock);
		/* share index + 1 of fThreads (the presenter takes share 0) */
		rows = job->ry1 - job->ry0;
		y0 = job->ry0 + (int32_t) ((int64_t) rows * (index + 1) / fb->fThreads);
		y1 = job->ry0 + (int32_t) ((int64_t) rows * (index + 2) / fb->fThreads);
		blend = fb->fHelperBlend[index];
		fb->beamWait(job, y1);
		{
			uint64_t began = mach_absolute_time();

			fb->drawRows(job, y0, y1, blend);
			fb->beamShareDone(job, index + 1, y0, y1, began);
		}
		IOLockLock(fb->fHelperLock);
		fb->fHelpersBusy--;
		if (fb->fHelpersBusy == 0) {
			IOLockWakeup(fb->fHelperLock, &fb->fHelpersBusy, true);
		}
		IOLockUnlock(fb->fHelperLock);
	}
}

/* fb_beam: whether the interface's counters count as they should, and how many lines and how long a scan is. */
void
IOMobileFramebuffer::beamProbeMain(void * self, wait_result_t result __unused)
{
	((IOMobileFramebuffer *) self)->beamProbe();
}

void
IOMobileFramebuffer::beamProbe(void)
{
	vm_offset_t intf;
	uint32_t first, frames, line, lines = 0, smallest = ~0u;
	uint64_t began, ended, until;

	IOSleep(60000);
	intf = panelInterface();
	if (intf == 0) {
		IOLog("MiniIOMobileFramebuffer: fb_beam: no display interface known for this SoC (fb_intf=): frames stay on their beat\n");
		return;
	}
	if (!(*(volatile uint32_t *)(intf + INTF_TIMING_ENGINE_EN) & 1)) {
		IOLog("MiniIOMobileFramebuffer: fb_beam: the interface's timing engine is off: frames stay on their beat\n");
		return;
	}
	/* a whole number of scans, from one frame's start to another's */
	first = *(volatile uint32_t *)(intf + INTF_FRAME_COUNT);
	nanoseconds_to_absolutetime(100 * NSEC_PER_MSEC, &until);
	until += mach_absolute_time();
	while (*(volatile uint32_t *)(intf + INTF_FRAME_COUNT) == first && mach_absolute_time() < until) {
	}
	began = mach_absolute_time();
	first = *(volatile uint32_t *)(intf + INTF_FRAME_COUNT);
	nanoseconds_to_absolutetime(50 * NSEC_PER_MSEC, &until);
	until += began;
	while (mach_absolute_time() < until) {
		line = *(volatile uint32_t *)(intf + INTF_LINE_COUNT);
		lines = line > lines ? line : lines;
		smallest = line < smallest ? line : smallest;
	}
	IOSleep(450);
	frames = *(volatile uint32_t *)(intf + INTF_FRAME_COUNT);
	nanoseconds_to_absolutetime(100 * NSEC_PER_MSEC, &until);
	until += mach_absolute_time();
	while (*(volatile uint32_t *)(intf + INTF_FRAME_COUNT) == frames && mach_absolute_time() < until) {
	}
	ended = mach_absolute_time();
	frames = *(volatile uint32_t *)(intf + INTF_FRAME_COUNT) - first;
	if (frames == 0 || lines < fPanelHeight || lines > fPanelHeight * 2 || smallest > fPanelHeight / 4) {
		IOLog("MiniIOMobileFramebuffer: fb_beam: the interface's counters do not count as they should (%u frames, lines %u to %u): "
		    "frames stay on their beat\n", frames, smallest, lines);
		return;
	}
	fBeamLines = lines + 1;
	fBeamPeriod = (ended - began) / frames;
	absolutetime_to_nanoseconds(fBeamPeriod, &began);
	IOLog("MiniIOMobileFramebuffer: fb_beam: the panel's scan is %u lines, %llu us: frames are written behind it from now on\n",
	    fBeamLines, began / NSEC_PER_USEC);
	__atomic_thread_fence(__ATOMIC_RELEASE);
	fBeamIntf = intf;
}

/* When the next scan the frame can be whole for begins: the first share has to be written before that scan reaches it. */
uint64_t
IOMobileFramebuffer::beamNextScan(uint64_t now)
{
	uint32_t line = *(volatile uint32_t *)(fBeamIntf + INTF_LINE_COUNT);
	uint64_t scan = now - fBeamPeriod * (line < fBeamLines ? line : fBeamLines - 1) / fBeamLines + fBeamPeriod;
	/*
	 * The first share is written from its top down about as fast as the scan reads it, so it may begin just before the
	 * scan does: by what it takes longer than the scan takes over the same rows, and a little. (Its whole time as a
	 * margin lost a frame in eight: each too late for one scan waits for the next, and all behind it with it.)
	 */
	uint64_t over = fThreads != 0 ? fBeamPeriod / fThreads : 0;
	uint64_t margin = (fBeamShare > over ? fBeamShare - over : 0) + fBeamPeriod / 16;
	bool missed = false;

	if (now + margin > scan) {
		scan += fBeamPeriod;
		missed = true;
	}
	/* (one frame a scan: the last frame's scan has its own) */
	while (fBeamScan != 0 && scan < fBeamScan + fBeamPeriod / 2) {
		scan += fBeamPeriod;
	}
	fStatScans++;
	fStatScansMissed += missed;
	return scan;
}

/* fb_beam: a share of the rows that ends at lastRow waits for the scan before the frame's to have passed it. */
void
IOMobileFramebuffer::beamWait(const struct RowJob * job, int32_t lastRow)
{
	if (job->scan != 0) {
		/* (the lines of the blanking are counted before the first row, as far as one can tell: taken as a margin either way) */
		uint64_t lines = (uint64_t) lastRow + (fBeamLines - fPanelHeight);
		uint64_t passed = job->scan - fBeamPeriod + fBeamPeriod * lines / fBeamLines;

		if (mach_absolute_time() < passed) {
			clock_delay_until(passed);
		}
	}
}

/* fb_beam: what a share of the rows did against the scan it is for (a frame torn at the share's edge is seen here, not in a screenshot). */
void
IOMobileFramebuffer::beamShareDone(const struct RowJob * job, unsigned share, int32_t firstRow, int32_t lastRow, uint64_t began)
{
	uint64_t now = mach_absolute_time();

	__atomic_fetch_add(&fStatShareTime[share], now - began, __ATOMIC_RELAXED);
	__atomic_fetch_add(&fStatShares[share], 1, __ATOMIC_RELAXED);
	if (job->scan != 0) {
		uint64_t blank = fBeamLines - fPanelHeight;
		uint64_t top = job->scan + fBeamPeriod * ((uint64_t) firstRow + blank) / fBeamLines;
		uint64_t bottom = job->scan + fBeamPeriod * ((uint64_t) lastRow + blank) / fBeamLines;

		if (began > top || now > bottom) {
			__atomic_fetch_add(&fStatShareTorn[share], 1, __ATOMIC_RELAXED);
		} else if (now > top) {
			__atomic_fetch_add(&fStatShareClose[share], 1, __ATOMIC_RELAXED);
		}
	}
}

/* Display-pool surfaces have WC mappings for their writers. Reading every
 * scaled pixel through WC serializes the CPU's reads. This private alias is
 * read-only by convention: wait-for-GPU is done by show(), invalidate the
 * alias before reading, and never clean it back over the GPU's newer bytes.
 * At most four reserved pool slots are mapped for this display's lifetime. */
static void
displayReadInvalidate(const uint8_t *start, size_t bytes)
{
	__asm__ volatile ("dsb sy" ::: "memory");
	uintptr_t at = (uintptr_t)start & ~(uintptr_t)63;
	uintptr_t end = (uintptr_t)start + bytes;
	for (; at < end; at += 64) __asm__ volatile ("dc ivac, %0" :: "r"(at) : "memory");
	__asm__ volatile ("dsb sy" ::: "memory");
}

static const uint8_t *
displayReadPixels(MiniIOSurface *s)
{
	static struct { uint64_t physical, size; vm_offset_t address; } aliases[4];
	uint64_t physical, need;
	uint32_t stride;
	if (s->poolSlot == 0 || s->poolSlot > 4 || s->client == NULL || s->info.offset != 0 ||
	    !MiniIOSurfacePhysical(s, &physical, &need, &stride)) return s->pixels();
	uint64_t size = s->client->getLength();
	if ((physical & PAGE_MASK) != 0 || size == 0 || size > POLARIS_DISPLAY_BYTES ||
	    need == 0 || need > size || need > s->info.allocSize || stride != s->info.bytesPerRow ||
	    physical < POLARIS_DISPLAY_BASE || physical > POLARIS_DISPLAY_BASE + POLARIS_DISPLAY_BYTES - size)
		return s->pixels();
	auto *entry = &aliases[s->poolSlot - 1];
	if (entry->address == 0) {
		entry->address = ml_io_map_unmappable((vm_offset_t)physical, (vm_size_t)size, VM_WIMG_DEFAULT);
		if (entry->address == 0) return s->pixels();
		entry->physical = physical; entry->size = size;
		IOLog("display-read: pool slot %u surface %u, %#llx + %llu: cached read alias; invalidated after GPU completion\n",
		    s->poolSlot, s->sid, physical, size);
	}
	if (entry->physical != physical || entry->size != size) return s->pixels();
	const uint8_t *pixels = (const uint8_t *)entry->address;
	displayReadInvalidate(pixels, (size_t)need);
	return pixels;
}

/*
 * Put a rectangle of a 32-bit surface on the screen. `dst` is in display coordinates; the
 * panel may be of another size, and the layer itself may be scaled: both are done in one
 * step, bilinear (or nearest neighbour: fb_filter=0).
 */
void
IOMobileFramebuffer::drawLayer(MiniIOSurface * s, const int32_t * src, const int32_t * dst)
{
	int32_t sx = src[0], sy = src[1], sw = src[2], sh = src[3];
	int32_t dx = dst[0], dy = dst[1], dw = dst[2], dh = dst[3];
	int32_t px0, py0, px1, py1, cx0, cx1;
	bool filter = gFilter == 1 || (gFilter == 2 && (fSettling || fFilterFrame));
	RowJob job;

	if (sw <= 0 || sh <= 0) {
		sx = sy = 0;
		sw = (int32_t) s->info.width;
		sh = (int32_t) s->info.height;
	}
	if (dw <= 0 || dh <= 0) {
		dx = dy = 0;
		dw = (int32_t) fWidth;
		dh = (int32_t) fHeight;
	}
	if (sx < 0 || sy < 0 || (uint32_t) (sx + sw) > s->info.width || (uint32_t) (sy + sh) > s->info.height) {
		return;
	}
	/* the rows and columns named must be in the surface's memory, whatever stride and size it was made with */
	if (!surfaceHolds(s, (uint32_t) (sy + sh), (uint32_t) (sx + sw))) {
		return;
	}
	/*
	 * the rectangle on the panel, worked out in 64 bits: the request's numbers are the caller's, and a
	 * rectangle of billions of rows is not drawn (nor looked at row by row)
	 */
	int64_t qx0 = (int64_t) dx * fPanelWidth / fWidth;
	int64_t qy0 = (int64_t) dy * fPanelHeight / fHeight;
	int64_t qx1 = ((int64_t) dx + dw) * fPanelWidth / fWidth;
	int64_t qy1 = ((int64_t) dy + dh) * fPanelHeight / fHeight;

	if (qx0 < -DST_LIMIT || qy0 < -DST_LIMIT || qx1 > DST_LIMIT || qy1 > DST_LIMIT) {
		return;
	}
	px0 = (int32_t) qx0;
	py0 = (int32_t) qy0;
	px1 = (int32_t) qx1;
	py1 = (int32_t) qy1;
	if (px1 <= px0 || py1 <= py0) {
		return;
	}
	/* nothing of it on the panel: nothing to draw (and the columns below are only worked out for ones that are) */
	if (px1 <= 0 || px0 >= (int32_t) fPanelWidth || py1 <= 0 || py0 >= (int32_t) fPanelHeight) {
		return;
	}
	/* (blending, a row of the picture mixed from two: room for it, for every one who draws rows) */
	if (filter && fBlendRowSize < (uint32_t) sw) {
		if (fBlendRow != NULL) {
			IODelete(fBlendRow, uint32_t, fBlendRowSize);
		}
		for (unsigned i = 0; i + 1 < fThreads; i++) {
			if (fHelperBlend[i] != NULL) {
				IODelete(fHelperBlend[i], uint32_t, fBlendRowSize);
			}
		}
		fBlendRowSize = (uint32_t) sw;
		fBlendRow = IONew(uint32_t, fBlendRowSize);
		bool allocated = fBlendRow != NULL;

		for (unsigned i = 0; i + 1 < fThreads; i++) {
			fHelperBlend[i] = IONew(uint32_t, fBlendRowSize);
			allocated = allocated && fHelperBlend[i] != NULL;
		}
		if (!allocated) {
			/* every array that did get made is given back at the size it was made with, so that no later growth frees one with the wrong size */
			if (fBlendRow != NULL) {
				IODelete(fBlendRow, uint32_t, fBlendRowSize);
				fBlendRow = NULL;
			}
			for (unsigned i = 0; i + 1 < fThreads; i++) {
				if (fHelperBlend[i] != NULL) {
					IODelete(fHelperBlend[i], uint32_t, fBlendRowSize);
					fHelperBlend[i] = NULL;
				}
			}
			fBlendRowSize = 0;
		}
	}
	filter = filter && fBlendRow != NULL;
	/* which pixel of a source row each pixel of a panel row takes: worked out once, not 2.6 million times */
	cx0 = px0 < 0 ? 0 : px0;
	cx1 = (uint32_t) px1 > fPanelWidth ? (int32_t) fPanelWidth : px1;
	for (int32_t x = cx0; x < cx1; x++) {
		if (filter) {
			int64_t at = sample_at(x - px0, sw, px1 - px0);

			fColumn[x] = (uint32_t) (at >> 8);              /* (in the blended row: from sx on) */
			fColumnWeight[x] = (uint16_t) (fColumn[x] + 1 < (uint32_t) sw ? at & 255 : 0);
		} else {
			fColumn[x] = (uint32_t) (sx + (int64_t) (x - px0) * sw / (px1 - px0));
		}
	}
	job.pixels = displayReadPixels(s);
	job.stride = s->info.bytesPerRow;
	job.sx = sx;
	job.sy = sy;
	job.sw = sw;
	job.sh = sh;
	job.px0 = px0;
	job.py0 = py0;
	job.px1 = px1;
	job.py1 = py1;
	job.cx0 = cx0;
	job.cx1 = cx1;
	job.ry0 = py0 < 0 ? 0 : py0;
	job.ry1 = py1 > (int32_t) fPanelHeight ? (int32_t) fPanelHeight : py1;
	job.filter = filter;
	job.alphaOver = fVideoAlpha;
	job.unscaled = px1 - px0 == sw && py1 - py0 == sh && px0 >= 0 && (uint32_t) px1 <= fPanelWidth;
	if (!job.unscaled) {
		fScaledFrame = true;            /* (drawn again, filtered, once it stands still: see settle()) */
	}
	job.scan = fSettling ? 0 : fBeamScan;
	if (fThreads <= 1 || fDiff || fHelpersStarted + 1 < fThreads) {
		drawRows(&job, job.ry0, job.ry1, fBlendRow);
		return;
	}
	/* shared out: the helpers take their rows, this thread the first share, then waits for them */
	IOLockLock(fHelperLock);
	fHelperJob = &job;
	fHelpersBusy = fThreads - 1;
	fHelperGeneration++;
	IOLockWakeup(fHelperLock, &fHelperGeneration, false);
	IOLockUnlock(fHelperLock);
	{
		int32_t last = job.ry0 + (int32_t) ((int64_t) (job.ry1 - job.ry0) / fThreads);
		uint64_t wrote;

		beamWait(&job, last);
		wrote = mach_absolute_time();
		drawRows(&job, job.ry0, last, fBlendRow);
		beamShareDone(&job, 0, job.ry0, last, wrote);
		wrote = mach_absolute_time() - wrote;
		/* (on the average, lately: one preempted now and then is no reason to give up a scan every time) */
		fBeamShare += (int64_t) (wrote - fBeamShare) / 8;
	}
	IOLockLock(fHelperLock);
	while (fHelpersBusy != 0) {
		IOLockSleep(fHelperLock, &fHelpersBusy, THREAD_UNINT);
	}
	IOLockUnlock(fHelperLock);
}

/*
 * How evenly the frames of the last seconds came: how many followed the one before within the
 * time of one refresh at 120, 60, 40 and 30 a second, and the times half and 95 in 100 of them
 * stayed under. With the lock held.
 */
void
IOMobileFramebuffer::reportFrameTimes(void)
{
	static const uint32_t limits[] = { 10, 18, 26, 35, FRAME_TIMES + 1 };
	uint32_t within[sizeof(limits) / sizeof(limits[0])] = { 0 }, total = 0, sum = 0, half = 0, most = 0;

	for (uint32_t ms = 0; ms <= FRAME_TIMES; ms++) {
		for (uint32_t i = 0; i < sizeof(limits) / sizeof(limits[0]); i++) {
			if (ms < limits[i]) {
				within[i] += fFrameTimes[ms];
				break;
			}
		}
		total += fFrameTimes[ms];
	}
	for (uint32_t ms = 0; ms <= FRAME_TIMES && total != 0; ms++) {
		sum += fFrameTimes[ms];
		if (half == 0 && 2 * sum >= total) {
			half = ms + 1;
		}
		if (most == 0 && 100 * sum >= 95 * total) {
			most = ms + 1;
		}
	}
	if (total != 0) {
		IOLog("MiniIOMobileFramebuffer: from one frame to the next: %u times under 10 ms, %u under 18, %u under 26, %u under 35, "
		    "%u longer (the longest %u ms); half under %u ms, 95 in 100 under %u ms; %u pauses\n", within[0], within[1],
		    within[2], within[3], within[4], fFrameLongest, half, most, fFramePauses);
	}
	bzero(fFrameTimes, sizeof(fFrameTimes));
	fFramePauses = fFrameLongest = 0;
}

/* SwapEnd: the swap is handed to the thread that puts frames on the panel, as soon as that has no other waiting. */
void
IOMobileFramebuffer::present(const uint8_t * swap)
{
	AbsoluteTime deadline;

	uint64_t now = mach_absolute_time(), period, pause;

	/* (a frame that is late on the panel was late here already, or it was not: for telling whose it is) */
	nanoseconds_to_absolutetime(NSEC_PER_SEC / refreshHz() * 5 / 4, &period);
	nanoseconds_to_absolutetime(FRAME_PAUSE * NSEC_PER_MSEC, &pause);
	clock_interval_to_deadline(SWAP_HELD_MS, kMillisecondScale, &deadline);
	if (gTouchLat) {
		hakios_tl("tl: s %u at %llu\n", swapWord(swap, SWAP_ID), micros(now));
	}
	IOLockLock(fSwapLock);
	fStatSwapsLate += fSwapTime != 0 && now - fSwapTime > period && now - fSwapTime < pause;
	fSwapTime = now;
	fStatHeld += fSwapsWaiting >= swapQueue();
	while (fSwapsWaiting >= swapQueue()) {
		if (IOLockSleepDeadline(fSwapLock, &fSwapsWaiting, deadline, THREAD_UNINT) == THREAD_TIMED_OUT &&
		    fSwapsWaiting >= swapQueue()) {
			fStatLost++;                    /* (the GPU has stopped answering: the frame before is waiting for it) */
			IOLockUnlock(fSwapLock);
			return;
		}
	}
	unsigned slot = (fSwapFirst + fSwapsWaiting) % SWAP_QUEUE;

	uint8_t resolved[SWAP_SIZE];
	uint32_t inherited;
	(void)mds_resolve(fLayerState, swap, resolved, &inherited);
	for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
		uint32_t sid = swapWord(resolved, SWAP_SURFACE(layer));
		MiniIOSurface *old = fLayerHold[layer];
		if ((old != NULL ? old->sid : 0) != sid) {
			/* Acquire the new state before releasing the old state. Queue readers
			 * below take a separate display hold, so replacement cannot free a
			 * surface still being read by an earlier queued frame. */
			fLayerHold[layer] = sid != 0 ? MiniIOSurfaceDisplayCopy(sid) : NULL;
			if (old != NULL) MiniIOSurfaceDisplayDrop(old);
			if (sid != 0 && fLayerHold[layer] == NULL) {
				mds_put(fLayerState, SWAP_SURFACE(layer), 0);
				mds_put(resolved, SWAP_SURFACE(layer), 0);
				sid = 0;
			}
		}
		fSwapSurfaces[slot][layer] = sid != 0 ? MiniIOSurfaceDisplayCopy(sid) : NULL;
	}
	memcpy(fSwap[slot], resolved, SWAP_SIZE);
	if (inherited != 0) {
		static unsigned count;
		unsigned n = ++count;
		if (n <= 8 || n % 120 == 0) IOLog("display-state: update %u set %#x clear %#x retained %#x: raw %u/%u -> resolved %u/%u\n",
		    n, swapWord(swap, SWAP_LAYERS_SET), swapWord(swap, SWAP_LAYERS_CLEARED), inherited,
		    swapWord(swap, SWAP_SURFACE(0)), swapWord(swap, SWAP_SURFACE(1)),
		    swapWord(resolved, SWAP_SURFACE(0)), swapWord(resolved, SWAP_SURFACE(1)));
	}
	fSwapsWaiting++;
	IOLockWakeup(fSwapLock, fSwap, true);
	IOLockUnlock(fSwapLock);
}

void
IOMobileFramebuffer::presenterMain(void * self, wait_result_t result __unused)
{
	((IOMobileFramebuffer *) self)->presenter();
}

void
IOMobileFramebuffer::presenter(void)
{
	static uint8_t swap[SWAP_SIZE];         /* (one thread) */
	MiniIOSurface * surfaces[SWAP_LAYERS] = { NULL };
	bool unsettled = false;                 /* the frame on the panel was drawn unfiltered, and its surfaces are held */
	uint64_t lastFrame = 0, settleTime;
	unsigned fastFrames = 0;
	uint32_t shownDrawn[SWAP_LAYERS] = { 0 };       /* what the GPU had last been asked to draw into the surfaces on the panel */

	nanoseconds_to_absolutetime(SETTLE_MS * NSEC_PER_MSEC, &settleTime);

	for (;;) {
		IOLockLock(fSwapLock);
		while (fSwapsWaiting == 0) {
			uint64_t deadline;

			if (!unsettled) {
				IOLockSleep(fSwapLock, fSwap, THREAD_UNINT);
				continue;
			}
			clock_interval_to_deadline(SETTLE_MS, NSEC_PER_MSEC, &deadline);
			if (IOLockSleepDeadline(fSwapLock, fSwap, deadline, THREAD_UNINT) == THREAD_TIMED_OUT && fSwapsWaiting == 0) {
				IOLockUnlock(fSwapLock);
				/* the frame's surfaces again, by their IDs: they were let go of as soon as the frame was on the panel */
				for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
					uint32_t sid = swapWord(swap, SWAP_SURFACE(layer));

					surfaces[layer] = sid != 0 ? MiniIOSurfaceDisplayCopy(sid) : NULL;
				}
				/*
				 * Not from a surface the GPU has been asked to draw into since: CoreAnimation has it back, and the
				 * next frame in it half drawn, tile by tile, is what the panel would get (bands of the picture with
				 * pieces missing, at the start of a gesture; the next frame comes in a moment anyway).
				 */
				{
					bool reused = false;

					for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
						reused = reused || (surfaces[layer] != NULL && surfaces[layer]->drawn != shownDrawn[layer]);
					}
					if (reused) {
						fStatSettleReused++;
					} else {
						settle(swap, surfaces);
					}
				}
				for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
					if (surfaces[layer] != NULL) {
						MiniIOSurfaceDisplayDrop(surfaces[layer]);
						surfaces[layer] = NULL;
					}
				}
				unsettled = false;
				IOLockLock(fSwapLock);
			}
		}
		IOLockUnlock(fSwapLock);
		/* the frame before is done with now, settled or not */
		for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
			if (surfaces[layer] != NULL) {
				MiniIOSurfaceDisplayDrop(surfaces[layer]);
				surfaces[layer] = NULL;
			}
		}
		IOLockLock(fSwapLock);
		memcpy(swap, fSwap[fSwapFirst], SWAP_SIZE);
		memcpy(surfaces, fSwapSurfaces[fSwapFirst], sizeof(surfaces));
		IOLockUnlock(fSwapLock);
		{
			uint64_t now = mach_absolute_time();

			fastFrames = lastFrame != 0 && now - lastFrame <= settleTime ? fastFrames + 1 : 0;
			fFilterFrame = fastFrames < FAST_FRAMES;
			for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
				shownDrawn[layer] = surfaces[layer] != NULL ? surfaces[layer]->drawn : 0;
			}
			show(swap, surfaces);
			lastFrame = mach_absolute_time();
		}
		unsettled = gFilter == 2 && !fFilterFrame;
		/* Release surfaces after copying. The filtered redraw reacquires them by ID. */
		for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
			if (surfaces[layer] != NULL) {
				MiniIOSurfaceDisplayDrop(surfaces[layer]);
				surfaces[layer] = NULL;
			}
		}
		MiniIOSurfaceClearKept();               /* (the next frame is some milliseconds away) */
	}
}

/*
 * The frame on the panel once more, filtered (fb_filter=2): the same layers from the same surfaces where show() put
 * them, nothing else (no turn to wait for, no swap to hand on, nothing counted). Its surfaces were held since.
 */
void
IOMobileFramebuffer::settle(const uint8_t * swap, MiniIOSurface ** surfaces)
{
	int32_t src[4], dst[4];

	if (!fGraphics) {
		return;
	}
	/*
	 * A frame drawn 1:1 would come out the same again: it is only waited for the filtering when the panel is given a
	 * picture of another size. And a frame that was drawn straight into the scanout buffer has nothing under its
	 * layers in the shadow to draw again over (see show()).
	 */
	if (!fScaledFrame || (fShadow != NULL && !fShadowValid)) {
		return;
	}
	/* Never replace a complete frame with a partial one if a layer was recycled. */
	for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
		if (swapWord(swap, SWAP_SURFACE(layer)) && !surfaces[layer]) return;
	}
	fSettling = true;
	if (fFlipOn) {
		unsigned draw = 1 - fFlipFront;

		if (fShadow != NULL) {
			fBase = fShadow;
			fDirect = false;
		} else {
			memcpy(fFlipBuffer[draw], fFlipBuffer[fFlipFront], (size_t) fRowBytes * fPanelHeight);
			fBase = fFlipBuffer[draw];
		}
	}
	/* Match show(): transparent controls must preserve the image below. */
	bool hasBase = false;
	for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
		MiniIOSurface * s = surfaces[layer];

		if (s == NULL || s->info.bytesPerElement != 4 || s->info.planeCount != 0) {
			continue;
		}
		memcpy(src, swap + SWAP_SOURCE(layer), sizeof(src));
		memcpy(dst, swap + SWAP_DEST(layer), sizeof(dst));
		fVideoAlpha = hasBase;
		drawLayer(s, src, dst);
		hasBase = true;
	}
	fVideoAlpha = false;
	fSettling = false;
	flipPresent();
	fStatSettled++;
}

/*
 * fb_skipcopy=0 turns the shortcut off. A frame of one surface that fills the panel and is drawn
 * over the whole of it leaves nothing of the buffer behind it on the screen, so the copy of the
 * front buffer into the back one can be left out: that copy reads 9 MB of write-combined memory,
 * which on Polaris costs about 200 ms a frame, the difference between 4 and 40 frames a second.
 */
static TUNABLE(uint32_t, gFBSkipCopy, "fb_skipcopy", 1);

static bool
swapFillsPanel(const uint8_t * swap, MiniIOSurface ** surfaces, uint32_t width, uint32_t height)
{
	int32_t src[4], dst[4];
	MiniIOSurface * s;

	if (!gFBSkipCopy || swapWord(swap, SWAP_SURFACE(0)) == 0 ||
	    swapWord(swap, SWAP_SURFACE(1)) != 0 || swapWord(swap, SWAP_SURFACE(2)) != 0 ||
	    swapWord(swap, SWAP_SURFACE(3)) != 0) {
		return false;
	}
	s = surfaces[0];
	if (s == NULL || s->info.bytesPerElement != 4 || s->info.planeCount != 0 ||
	    s->info.width != width || s->info.height != height) {
		return false;
	}
	memcpy(src, swap + SWAP_SOURCE(0), sizeof(src));
	memcpy(dst, swap + SWAP_DEST(0), sizeof(dst));
	return src[0] == 0 && src[1] == 0 && (uint32_t) src[2] == width && (uint32_t) src[3] == height &&
	    dst[0] == 0 && dst[1] == 0 && (uint32_t) dst[2] == width && (uint32_t) dst[3] == height;
}

/* A swap's surfaces onto the panel, once the GPU is done with them. */
void
IOMobileFramebuffer::show(const uint8_t * swap, MiniIOSurface ** surfaces)
{
	uint32_t set = swapWord(swap, SWAP_LAYERS_SET);
	uint64_t began = mach_absolute_time(), nanos, ready, shown, drawn;
	uint32_t layers = 0;
	MiniIOSurface * recorded = NULL;
	bool report;

	for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
		if (surfaces[layer] != NULL && !MiniIOSurfaceDrawn(surfaces[layer], SWAP_GPU_MS)) {
			IOLog("MiniIOMobileFramebuffer: swap %u: the GPU is not done with surface %u after %u ms; shown as it is\n",
			    swapWord(swap, SWAP_ID), swapWord(swap, SWAP_SURFACE(layer)), SWAP_GPU_MS);
		}
	}
	fStatWaiting += mach_absolute_time() - began;
	began = ready = mach_absolute_time();
	fBeamScan = fBeamIntf != 0 ? beamNextScan(began) : 0;
	if (fBeamIntf != 0) {
		/* (on the panel when that scan reads it: that is the beat now, kept by the panel) */
		fStatOnBeat++;
	} else if (gOnTheBeat) {
		uint64_t period, aim, next;

		nanoseconds_to_absolutetime(NSEC_PER_SEC / refreshHz(), &period);
		aim = period * 3 / 8;
		next = fReady;
		fReady = began;
		if (fBeat == 0 || began - next > period * 3 / 2) {
			fBeat = began;
		} else {
			for (next = fBeat + period; next < began; next += period) {
			}
			if (next - began > aim) {
				next -= (next - began - aim) / 8;
			} else {
				next += (aim - (next - began)) / 8;
			}
			clock_delay_until(next);
			fBeat = next;
			fStatOnBeat++;
			fStatBeatWait += mach_absolute_time() - began;
			began = mach_absolute_time();
		}
	}
	shown = began;
	/* its turn has come: the swap after it may be handed over */
	IOLockLock(fSwapLock);
	fSwapFirst = (fSwapFirst + 1) % SWAP_QUEUE;
	fSwapsWaiting--;
	IOLockWakeup(fSwapLock, &fSwapsWaiting, true);
	IOLockUnlock(fSwapLock);
	IOLockLock(fLock);
	bool presented = false;

	/* SSPP address and stride belong to the pending flush until the DPU takes it. */
	if (fFlipOn && !dpuWaitFlushSleeping(gFlipCtl)) {
		IOLog("MiniIOMobileFramebuffer: fb_flip: the DPU did not take the frame before within 40 ms\n");
		flipDisable();
	}

	/* Release old scanout surfaces after the pending flush has had a chance to latch. */
	if (fFlipOn) {
		nativeRelease();
	}

	if (fFlipOn && gFBNative == 2 && swapFillsPanel(swap, surfaces, fPanelWidth, fPanelHeight)) {
		uint64_t physical = 0, nativeBytes = 0;
		uint32_t nativeStride = 0;
		MiniIOSurface * s = surfaces[0];
		bool one = MiniIOSurfacePhysical(s, &physical, &nativeBytes, &nativeStride);
		bool fits = one && physical + nativeBytes <= 0xffffffffull &&
		    (uint64_t) nativeStride * fPanelHeight <= nativeBytes;

		/* (for the summary: how many full-panel frames, and what kept the rest off the direct path) */
		gNativeAsked++;
		if (!one) {
			gNativeNotOne++;
		} else if (physical + nativeBytes > 0xffffffffull) {
			gNativeHigh++;
		} else if ((uint64_t) nativeStride * fPanelHeight > nativeBytes) {
			gNativeStride++;
		}

		if (gFBNativeMisses < 3) {
			gFBNativeMisses++;
			IOLog("MiniIOMobileFramebuffer: fb_native=2: surface %u %ux%u, %u bytes a row: %s at %#llx + %llu; %s\n",
			    swapWord(swap, SWAP_SURFACE(0)), s->info.width, s->info.height, s->info.bytesPerRow,
			    one ? "one contiguous range" : "not one contiguous range",
			    (unsigned long long) physical, (unsigned long long) nativeBytes,
			    fits ? "scanning it where it is" : "copied");
		}
		if (fits && nativeHold(swapWord(swap, SWAP_SURFACE(0)))) {
			nativeInvalidate(s->kpixels, (size_t) nativeBytes);
			gFlipPipe[POLARIS_DPU_YSTRIDE / 4] = nativeStride;
			gFlipPipe[POLARIS_DPU_SRC_ADDR / 4] = (uint32_t) physical;
			__asm__ volatile ("dsb sy" ::: "memory");
			gFlipCtl[POLARIS_DPU_FLUSH / 4] = 1;
			__asm__ volatile ("dsb sy" ::: "memory");
			fNativeReading = true;
			/*
			 * The flush is taken at the panel's next frame boundary. Waited for here (fb_pace=1), the swap is
			 * handed back one panel frame after the one before it was: the window server cannot get ahead of
			 * the panel, and stops drawing the same frame again and again (see gFBPace).
			 */
			if (gFBPace != 0) {
				(void) dpuWaitFlushSleeping(gFlipCtl);
			}
			presented = true;
			gNativeHits++;
			recorded = s;
			layers = 1;
			fBase = fShadow != NULL ? fShadow : fFlipBuffer[0];
			fDirect = false;
			fShadowValid = false;                   /* (the panel has the surface's own pixels now, not a copy of them) */
			if (++gFBNativeFrames <= 3) {
				IOLog("MiniIOMobileFramebuffer: fb_native=2: the DPU reads surface %u at %#llx (stride %u, %llu bytes) where it is\n",
				    swapWord(swap, SWAP_SURFACE(0)), (unsigned long long) physical, nativeStride,
				    (unsigned long long) nativeBytes);
			}
		}
	}
	if (fFlipOn && !presented) {
		unsigned draw = 1 - fFlipFront;
		/* (a frame of the whole display, whatever the display is: it is drawn over the whole panel either way) */
		bool fills = swapFillsPanel(swap, surfaces, fWidth, fHeight);

		if (gFBNative == 2) {
			gFlipPipe[POLARIS_DPU_YSTRIDE / 4] = fRowBytes;      /* back to the copy path's own buffers */
		}
		if (fShadow != NULL) {
			if (fills && !fSettling) {
				/* nothing of the frame before is left showing: drawn where it is scanned, and not copied there */
				fBase = fFlipBuffer[draw];
				fDirect = true;
				fShadowValid = false;
			} else {
				if (!fShadowValid) {
					/* what is under these layers was drawn into a scanout buffer a frame ago, and is not read back from it */
					bzero(fShadow, (size_t) fRowBytes * fPanelHeight);
					fShadowValid = true;
					fStatShadowRebuilt++;
				}
				fBase = fShadow;
				fDirect = false;
			}
		} else {
			if (!fills) {
				memcpy(fFlipBuffer[draw], fFlipBuffer[fFlipFront], (size_t) fRowBytes * fPanelHeight);
			}
			fBase = fFlipBuffer[draw];
		}
	}
	if (fLastFrame != 0) {
		absolutetime_to_nanoseconds(began - fLastFrame, &nanos);
		nanos /= NSEC_PER_MSEC;
		if (nanos >= FRAME_PAUSE) {
			fFramePauses++;
		} else {
			fFrameTimes[nanos < FRAME_TIMES ? nanos : FRAME_TIMES]++;
			fFrameLongest = nanos > fFrameLongest ? (uint32_t) nanos : fFrameLongest;
		}
	}
	fLastFrame = began;
	report = fSwapsShown < 8;
	if (report) {
		IOLog("MiniIOMobileFramebuffer: swap %u (#%u): surfaces %u %u %u %u, layers set 0x%x cleared 0x%x\n",
		    swapWord(swap, SWAP_ID), fSwapsShown, swapWord(swap, SWAP_SURFACE(0)), swapWord(swap, SWAP_SURFACE(1)),
		    swapWord(swap, SWAP_SURFACE(2)), swapWord(swap, SWAP_SURFACE(3)), set, swapWord(swap, SWAP_LAYERS_CLEARED));
	}
	uint64_t drawBegan = mach_absolute_time(), drawEnded, flipEnded;
	bool videoBelow = false;
	fVideoAlpha = false;
	for (unsigned layer = 0; !presented && layer < SWAP_LAYERS; layer++) {
		uint32_t sid = swapWord(swap, SWAP_SURFACE(layer));
		int32_t src[4], dst[4];
		MiniIOSurface * s;

		if (layer == 0) {
			fScaledFrame = false;           /* (whether any layer of it is drawn larger or smaller than it is) */
		}
		layers |= sid != 0 ? 1u << layer : 0;
		/* the frames' surfaces: is it a few, in turn? */
		for (unsigned i = 0; layer == 0 && sid != 0 && i < 8; i++) {
			if (fStatSurfaces[i] == 0 || fStatSurfaces[i] == sid) {
				fStatSurfaces[i] = sid;
				break;
			}
		}
		if (sid == 0) {
			/* the bottom layer taken away: nothing is shown, the screen is black */
			if (layer == 0 && (set & 1) && fGraphics) {
				for (uint32_t y = 0; y < fPanelHeight; y++) {
					bzero(fBase + (size_t) y * fRowBytes, (size_t) fPanelWidth * 4);
				}
			}
			continue;
		}
		memcpy(src, swap + SWAP_SOURCE(layer), sizeof(src));
		memcpy(dst, swap + SWAP_DEST(layer), sizeof(dst));
		s = surfaces[layer];
		if (report) {
			IOLog("MiniIOMobileFramebuffer: swap %u layer %u: surface %u%s (%ux%u '%c%c%c%c') "
			    "from %d,%d %dx%d to %d,%d %dx%d, layers set 0x%x\n", swapWord(swap, SWAP_ID), layer, sid,
			    s ? "" : " MISSING", s ? s->info.width : 0, s ? s->info.height : 0,
			    s ? (int) (s->info.pixelFormat >> 24 & 0xff) : '?', s ? (int) (s->info.pixelFormat >> 16 & 0xff) : '?',
			    s ? (int) (s->info.pixelFormat >> 8 & 0xff) : '?', s ? (int) (s->info.pixelFormat & 0xff) : '?',
			    src[0], src[1], src[2], src[3], dst[0], dst[1], dst[2], dst[3], set);
		}
		if (s == NULL) {
			continue;
		}
		if (s->info.bytesPerElement == 4 && s->info.planeCount == 0) {
			if (!fGraphics) {
				/* the first picture: the kernel's text console must stop drawing over it */
				fGraphics = true;
				PE_initialize_console(NULL, kPEGraphicsMode);
			}
			fVideoAlpha = videoBelow;
			if (videoBelow && s->info.width && s->info.height && surfaceHolds(s, s->info.height, s->info.width)) {
				static unsigned samples;
				unsigned n = ++samples;
				if (n <= 8 || n % 120 == 0) {
					unsigned zero = 0, opaque = 0;
					for (unsigned y = 0; y < 5; y++) for (unsigned x = 0; x < 5; x++) {
						const uint32_t *row = (const uint32_t *)(s->pixels() + (size_t)((uint64_t)y * (s->info.height - 1) / 4) * s->info.bytesPerRow);
						unsigned a = row[(uint64_t)x * (s->info.width - 1) / 4] >> 24;
						zero += a == 0; opaque += a == 255;
					}
					IOLog("display-alpha: frame %u upper layer %u surface %u %ux%u format %#x: 25 alpha samples zero %u opaque %u; source-over enabled\n",
					    n, layer, sid, s->info.width, s->info.height, s->info.pixelFormat, zero, opaque);
				}
			}
			drawLayer(s, src, dst);
			fVideoAlpha = false;
			videoBelow = true;
			if (layer == 0) {
				recorded = s;   /* (recorded once the frame is in the panel's memory: see below) */
				gShownSurface = sid;
			}
		}
	}
	drawEnded = mach_absolute_time();
	if (!presented) {
		flipPresent();
	} else if (!fGraphics) {
		/* the first picture is on the panel: the kernel's text console must stop drawing over it */
		fGraphics = true;
		PE_initialize_console(NULL, kPEGraphicsMode);
	}
	flipEnded = mach_absolute_time();
	fStatDraw += drawEnded - drawBegan;
	fStatFlip += flipEnded - drawEnded;
	drawn = flipEnded;
	if (recorded != NULL) {
		record(recorded);
	}
	fSwapsShown++;
	if (gTouchLat) {
		hakios_tl("tl: v %u ready %llu shown %llu done %llu\n", swapWord(swap, SWAP_ID), micros(ready), micros(shown),
		    micros(drawn));
	}
	if (layers != fLayersShown) {
		IOLog("MiniIOMobileFramebuffer: swap #%u: surfaces in layers 0x%x now (0x%x before): %u %u %u %u\n", fSwapsShown, layers,
		    fLayersShown, swapWord(swap, SWAP_SURFACE(0)), swapWord(swap, SWAP_SURFACE(1)), swapWord(swap, SWAP_SURFACE(2)),
		    swapWord(swap, SWAP_SURFACE(3)));
		fLayersShown = layers;
	}

	/* every five seconds in which something was drawn: how many frames, and what each cost here */
	fStatFrames++;
	fStatDrawing += mach_absolute_time() - began;
	if (fStatSince == 0) {
		fStatSince = began;
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - fStatSince, &nanos);
	if (nanos >= 5 * NSEC_PER_SEC) {
		uint64_t drawing, waiting, beat;
		unsigned different;

		absolutetime_to_nanoseconds(fStatDrawing, &drawing);
		absolutetime_to_nanoseconds(fStatWaiting, &waiting);
		absolutetime_to_nanoseconds(fStatBeatWait, &beat);
		IOLog("MiniIOMobileFramebuffer: %u frames in %llu ms (%llu a second), %llu us each in the driver, after %llu us "
		    "waiting for the GPU and, %u of them, %llu us for the next refresh; %u swaps waited for the frame before, "
		    "%u gave up; %u swaps came a refresh late themselves; %u frames drawn again filtered; %u of %u too late for the next scan\n", fStatFrames, nanos / NSEC_PER_MSEC,
		    fStatFrames * NSEC_PER_SEC / nanos, drawing / fStatFrames / NSEC_PER_USEC,
		    waiting / fStatFrames / NSEC_PER_USEC, fStatOnBeat, fStatOnBeat ? beat / fStatOnBeat / NSEC_PER_USEC : 0,
		    fStatHeld, fStatLost, fStatSwapsLate, fStatSettled, fStatScansMissed, fStatScans);
		fStatScans = fStatScansMissed = 0;
		if (fBeamIntf != 0) {
			char shares[8 * 24] = "";
			size_t at = 0;

			for (unsigned share = 0; share < fThreads && share < 8; share++) {
				uint64_t took;

				absolutetime_to_nanoseconds(fStatShareTime[share], &took);
				at += (size_t) snprintf(shares + at, sizeof(shares) - at, " %llu/%u/%u", fStatShares[share] != 0 ? took / fStatShares[share] / NSEC_PER_USEC : 0,
				    fStatShareTorn[share], fStatShareClose[share]);
				fStatShareTime[share] = 0;
				fStatShares[share] = fStatShareTorn[share] = fStatShareClose[share] = 0;
			}
			IOLog("MiniIOMobileFramebuffer: shares of the rows, us each/torn/close:%s; %u not drawn again, their surface taken for the next frame\n", shares, fStatSettleReused);
			fStatSettleReused = 0;
		}
		fStatSwapsLate = 0;
		for (different = 0; different < 8 && fStatSurfaces[different] != 0; different++) {
		}
		if (different == 8 && fStatFrames > 8) {
			uint32_t made, freed, again;
			uint64_t making, freeing;

			/* (CoreAnimation has made itself a new surface for every frame: see "the frames' surfaces" above) */
			MiniIOSurfaceCost(&made, &making, &freed, &freeing, &again);
			IOLog("MiniIOMobileFramebuffer: the frames came in surfaces %u, %u, %u, %u, %u and on, none twice; in that time "
			    "%u surfaces of all kinds were made, in %llu us each (%u of them of memory kept from one before), and %u "
			    "freed, in %llu us each\n", fStatSurfaces[0], fStatSurfaces[1], fStatSurfaces[2], fStatSurfaces[3],
			    fStatSurfaces[4], made, making, again, freed, freeing);
		}
		bzero(fStatSurfaces, sizeof(fStatSurfaces));
		fStatHeld = fStatLost = fStatOnBeat = fStatSettled = 0;
		fStatWaiting = fStatBeatWait = 0;
		if (fStatShadowRebuilt != 0) {
			IOLog("MiniIOMobileFramebuffer: %u frames began on a cleared shadow: their layers do not cover the panel\n",
			    fStatShadowRebuilt);
			fStatShadowRebuilt = 0;
		}
		if (fStatFrames != 0) {
			uint64_t drawNs = 0, flipNs = 0;

			absolutetime_to_nanoseconds(fStatDraw, &drawNs);
			absolutetime_to_nanoseconds(fStatFlip, &flipNs);
			IOLog("MiniIOMobileFramebuffer: of those, %llu us a frame went into drawing the layers and %llu us into putting "
			    "the frame in the scanout buffer (the rest: waiting for the GPU, for the swap queue and to be scheduled)\n",
			    drawNs / fStatFrames / NSEC_PER_USEC, flipNs / fStatFrames / NSEC_PER_USEC);
		}
		reportFrameTimes();
		/*
		 * fb_native=2: where the full-panel frames went, and why. The setup's own line is written before the log
		 * is read and is long gone by then, so the decision is repeated here, once a summary.
		 */
		if (gFBNative == 2) {
			struct minisurf_pool pool;

			MiniIOSurfacePoolCost(&pool);
			IOLog("MiniIOMobileFramebuffer: scanout: %s\n", gFlipWhy);
			MiniIOSurface * current = fNativeHeldCount != 0 ? fNativeHeld[fNativeHeldCount - 1] : NULL;
			IOLog("MiniIOMobileFramebuffer: display ownership: %u held, native %u, latest surface %u, shared use counts %u/%u\n",
			    fNativeHeldCount, fNativeReading ? 1 : 0, current != NULL ? current->sid : 0,
			    current != NULL ? current->useCount[0] : 0, current != NULL ? current->useCount[1] : 0);
			IOLog("MiniIOMobileFramebuffer: fb_native=2: %u full-panel frames, %u scanned where they are; %u not one run of "
			    "pages, %u above 4 GiB, %u with a row longer than the pixels; pool at %#llx, %u slots of %llu bytes, %u in "
			    "use: of the surfaces made, %u were of a slot's size, %u got a slot, %u full-panel ones found none free, "
			    "%u had no room, %u are around the client's memory\n", gNativeAsked, gNativeHits, gNativeNotOne,
			    gNativeHigh, gNativeStride, (unsigned long long) pool.base, pool.slots, (unsigned long long) pool.slot,
			    pool.used, pool.candidates, pool.hits, pool.busy, pool.tooBig, pool.wrapped);
			gNativeAsked = gNativeHits = gNativeNotOne = gNativeHigh = gNativeStride = 0;
		}
		if (fDiff) {
			IOLog("MiniIOMobileFramebuffer: %llu pixels of the panel changed a frame, all within %u,%u to %u,%u\n",
			    fDiffPixels / fStatFrames, fDiffLeft, fDiffTop, fDiffRight, fDiffBottom);
			fDiffPixels = 0;
			fDiffLeft = fDiffTop = ~0u;
			fDiffRight = fDiffBottom = 0;
		}
		fStatFrames = 0;
		fStatDrawing = 0;
		fStatDraw = fStatFlip = 0;
		fStatSince = 0;
	}
	IOLockUnlock(fLock);
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

class IOMobileFramebufferUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(IOMobileFramebufferUserClient);

	task_t                  fTask;
	IOMobileFramebuffer *   fOwner;
	IOLock *                fLock;
	mach_port_t             fPorts[kFBNotifyTypes];
	mach_vm_address_t       fCallbacks[kFBNotifyTypes];
	io_user_reference_t     fRefcons[kFBNotifyTypes];
	thread_call_t           fVSyncCall;
	uint64_t                fVSyncCount;
	uint64_t                fVSyncTime;             /* when the refresh being waited for is due */
	bool                    fVSyncRunning;
	bool                    fClosed;

	static void vsyncFired(thread_call_param_t self, thread_call_param_t unused);
	void vsync(void);
	void armVSync(void);

public:
	virtual bool initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties) APPLE_KEXT_OVERRIDE;
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(IOMobileFramebufferUserClient, IOUserClient);

bool
IOMobileFramebufferUserClient::initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type, properties)) {
		return false;
	}
	fTask = owningTask;
	return true;
}

bool
IOMobileFramebufferUserClient::start(IOService * provider)
{
	fOwner = OSDynamicCast(IOMobileFramebuffer, provider);
	if (fOwner == NULL || !IOUserClient::start(provider)) {
		return false;
	}
	fLock = IOLockAlloc();
	fVSyncCall = thread_call_allocate(&IOMobileFramebufferUserClient::vsyncFired, this);
	return fLock != NULL && fVSyncCall != NULL;
}

IOReturn
IOMobileFramebufferUserClient::clientClose(void)
{
	if (fLock != NULL) {
		IOLockLock(fLock);
		fClosed = true;
		IOLockUnlock(fLock);
	}
	if (fVSyncCall != NULL) {
		thread_call_cancel_wait(fVSyncCall);
	}
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

void
IOMobileFramebufferUserClient::free(void)
{
	if (fVSyncCall != NULL) {
		thread_call_cancel_wait(fVSyncCall);
		thread_call_free(fVSyncCall);
		fVSyncCall = NULL;
	}
	for (unsigned i = 0; i < kFBNotifyTypes; i++) {
		if (fPorts[i] != NULL) {
			releaseNotificationPort(fPorts[i]);
			fPorts[i] = NULL;
		}
	}
	if (fLock != NULL) {
		IOLockFree(fLock);
		fLock = NULL;
	}
	IOUserClient::free();
}

IOReturn
IOMobileFramebufferUserClient::registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon)
{
	mach_port_t old;

	IOLog("MiniIOMobileFramebuffer: notification port for type %u\n", (unsigned) type);
	if (type >= kFBNotifyTypes) {
		return kIOReturnBadArgument;
	}
	IOLockLock(fLock);
	old = fPorts[type];
	fPorts[type] = port;
	IOLockUnlock(fLock);
	if (old != NULL) {
		releaseNotificationPort(old);
	}
	return kIOReturnSuccess;
}

void
IOMobileFramebufferUserClient::vsyncFired(thread_call_param_t self, thread_call_param_t unused)
{
	((IOMobileFramebufferUserClient *) self)->vsync();
}

/* With the lock held. */
void
IOMobileFramebufferUserClient::armVSync(void)
{
	uint64_t period, now = mach_absolute_time();

	/* one refresh after the last, not after whenever we got round to this: the rate does not drift */
	nanoseconds_to_absolutetime(NSEC_PER_SEC / refreshHz(), &period);
	fVSyncTime += period;
	if (fVSyncTime <= now || fVSyncTime > now + 2 * period) {
		fVSyncTime = now + period;
	}
	thread_call_enter_delayed(fVSyncCall, fVSyncTime);
}

/*
 * One refresh: tell the client, which gets three 64-bit numbers as six 32-bit halves --
 * the time of this refresh, the same again (the time it was presented), and a counter.
 */
void
IOMobileFramebufferUserClient::vsync(void)
{
	OSAsyncReference64 ref;
	io_user_reference_t args[6];
	uint64_t now;

	IOLockLock(fLock);
	now = fVSyncTime;
	if (fClosed || fCallbacks[kFBNotifyVSync] == 0 || fPorts[kFBNotifyVSync] == NULL) {
		fVSyncRunning = false;
	} else {
		fVSyncCount++;
		setAsyncReference64(ref, fPorts[kFBNotifyVSync], fCallbacks[kFBNotifyVSync], fRefcons[kFBNotifyVSync], fTask);
		args[0] = (uint32_t) now;
		args[1] = now >> 32;
		args[2] = (uint32_t) now;
		args[3] = now >> 32;
		args[4] = (uint32_t) fVSyncCount;
		args[5] = fVSyncCount >> 32;
		armVSync();
		/*
		 * sent with the lock held: registerNotificationPort() swaps the port under this lock and
		 * only then lets go of the old one, so the port in `ref` cannot be released while it is sent to
		 * (the send does not wait: a full queue drops the message)
		 */
		IOReturn sent = sendAsyncResult64WithOptions(ref, kIOReturnSuccess, args, 6, kIOUserNotifyOptionCanDrop);
		if (gTouchLat) {
			/* "tl: y COUNT due US at US SENT": the refresh told to the window server, when it was due, when it went, and
			 * whether it went (0) or was dropped on a full queue -- for the window server's idle gaps (tools/frames.py) */
			hakios_tl("tl: y %llu due %llu at %llu %#x\n", fVSyncCount, micros(now), micros(mach_absolute_time()), sent);
		}
	}
	IOLockUnlock(fLock);
}

IOReturn
IOMobileFramebufferUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference)
{
	const uint64_t * in = args->scalarInput;
	uint64_t * out = args->scalarOutput;
	MiniIOSurface * s;

	if (selector < 128 && gFBCalls[selector] < gFBTrace) {
		char procname[32] = "?";

		gFBCalls[selector]++;
		proc_selfname(procname, sizeof(procname));
		IOLog("MiniIOMobileFramebuffer: %s[%d] selector %u (scalars %u in [0x%llx 0x%llx 0x%llx 0x%llx], %u out; "
		    "structure %u in, %u out)\n", procname, proc_selfpid(), selector, args->scalarInputCount,
		    args->scalarInputCount > 0 ? in[0] : 0, args->scalarInputCount > 1 ? in[1] : 0,
		    args->scalarInputCount > 2 ? in[2] : 0, args->scalarInputCount > 3 ? in[3] : 0, args->scalarOutputCount,
		    args->structureInputSize, args->structureOutputSize);
	}

	switch (selector) {
	case kFBMethodGetDisplaySize:                   /* out: width, height */
		if (args->scalarOutputCount < 2) {
			return kIOReturnBadArgument;
		}
		out[0] = fOwner->fWidth;
		out[1] = fOwner->fHeight;
		args->scalarOutputCount = 2;
		return kIOReturnSuccess;

	case kFBMethodGetID:
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = 1;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	case kFBMethodGetDotPitch:                      /* out: pixels per inch */
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = kFBDotsPerInch * fOwner->fWidth / kFBDefaultWidth;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	case kFBMethodGetLayerDefaultSurface:           /* in: size wanted (or 0, 0); out: a send right for the surface */
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		s = fOwner->defaultSurface();
		if (s == NULL) {
			return kIOReturnNoMemory;
		}
		out[0] = MiniIOSurfaceMakeSendRight(fTask, s);
		args->scalarOutputCount = 1;
		return out[0] != 0 ? kIOReturnSuccess : kIOReturnNoMemory;

	case kFBMethodSwapBegin:                        /* out: the number of the new swap */
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = OSIncrementAtomic(&fOwner->fSwapID) + 1;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	case kFBMethodSwapEnd:
		if (args->structureInput == NULL || args->structureInputSize < SWAP_SIZE) {
			IOLog("MiniIOMobileFramebuffer: swap request of %u bytes, expected %u\n", args->structureInputSize, SWAP_SIZE);
			return kIOReturnBadArgument;
		}
		fOwner->present((const uint8_t *) args->structureInput);
		return kIOReturnSuccess;

	case kFBMethodSwapWait:                         /* a swap is on the screen as soon as it is made */
		if (gTouchLat) {
			hakios_tl("tl: w %llu %#llx %#llx at %llu\n", args->scalarInputCount > 0 ? in[0] : 0,
			    args->scalarInputCount > 1 ? in[1] : 0, args->scalarInputCount > 2 ? in[2] : 0, micros(mach_absolute_time()));
		}
		return kIOReturnSuccess;
	case kFBMethodSwapSignal:
	case kFBMethodSwapCancel:
	case kFBMethodSwapCancelAll:
	case kFBMethodChangeFrameInfo:
		return kIOReturnSuccess;

	case kFBMethodRequestPowerChange:
		if (!in || args->scalarInputCount < 1 || in[0] > 1) return kIOReturnBadArgument;
		if (hakios_polaris_backlight_set) hakios_polaris_backlight_set((unsigned)in[0]);
		return kIOReturnSuccess;

	case kFBMethodNotifications:                    /* in: callback (0 = off), its argument, type, 0 */
		if (args->scalarInputCount < 3 || in[2] >= kFBNotifyTypes) {
			return kIOReturnBadArgument;
		}
		IOLockLock(fLock);
		fCallbacks[in[2]] = in[0];
		fRefcons[in[2]] = in[1];
		if (in[2] == kFBNotifyVSync && in[0] != 0 && !fVSyncRunning && !fClosed) {
			fVSyncRunning = true;
			armVSync();
		}
		IOLockUnlock(fLock);
		return kIOReturnSuccess;

	case kFBMethodSupportedFrameInfo:               /* in: type; out: how many, and their tags: none */
		if (args->scalarOutputCount >= 1) {
			out[0] = 0;
			args->scalarOutputCount = 1;
		}
		if (args->structureOutput != NULL) {
			bzero(args->structureOutput, args->structureOutputSize);
		}
		return kIOReturnSuccess;

	case kFBMethodGetBlock:                         /* in: which block; out: its bytes */
		if (args->structureOutput == NULL) {
			return kIOReturnBadArgument;
		}
		bzero(args->structureOutput, args->structureOutputSize);
		if (args->scalarInputCount >= 1 && in[0] == 0x40 && args->structureOutputSize >= 12) {
			/* the current mode: its colour and timing identifiers */
			uint32_t ids[2] = { kFBColorID, kFBTimingID };

			memcpy((uint8_t *) args->structureOutput + 4, ids, sizeof(ids));
		}
		return kIOReturnSuccess;

	case kFBMethodGetCurrentAbsoluteTime:
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = mach_absolute_time();
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	default:
		break;
	}

	if (selector < 128 && !(gFBLogged[selector / 64] & (1ULL << (selector % 64)))) {
		gFBLogged[selector / 64] |= 1ULL << (selector % 64);
		IOLog("MiniIOMobileFramebuffer: selector %u not implemented (scalars %u in [0x%llx 0x%llx 0x%llx], %u out; "
		    "structure %u in, %u out)\n", selector, args->scalarInputCount, args->scalarInputCount > 0 ? in[0] : 0,
		    args->scalarInputCount > 1 ? in[1] : 0, args->scalarInputCount > 2 ? in[2] : 0, args->scalarOutputCount,
		    args->structureInputSize, args->structureOutputSize);
	}
	/* a request that only sets something is accepted; one that wants an answer gets zeros */
	if (args->scalarOutputCount != 0) {
		bzero(out, args->scalarOutputCount * sizeof(out[0]));
	}
	if (args->structureOutput != NULL && args->structureOutputSize != 0) {
		bzero(args->structureOutput, args->structureOutputSize);
	}
	return kIOReturnSuccess;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

/*
 * IOMobileFramebuffer.framework counts the displays it should wait for by looking for
 * children of /arm-io in the device tree whose device_type is "display-subsystem".
 */
static void
publishDisplayNode(void)
{
	IORegistryEntry * armio = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
	IORegistryEntry * node;
	OSDictionary * props;
	OSData * data;

	if (armio == NULL) {
		IOLog("MiniIOMobileFramebuffer: no /arm-io in the device tree\n");
		return;
	}
	node = OSTypeAlloc(IORegistryEntry);
	props = OSDictionary::withCapacity(4);
	if (node != NULL && props != NULL) {
		data = OSData::withBytes("display-subsystem", sizeof("display-subsystem"));
		props->setObject("device_type", data);
		OSSafeReleaseNULL(data);
		data = OSData::withBytes("redwood,framebuffer", sizeof("redwood,framebuffer"));
		props->setObject("compatible", data);
		OSSafeReleaseNULL(data);
		data = OSData::withBytes("disp0", sizeof("disp0"));
		props->setObject("name", data);
		OSSafeReleaseNULL(data);
		if (node->init(props)) {
			node->setName("disp0");
			node->attachToParent(armio, gIODTPlane);
		}
	}
	OSSafeReleaseNULL(props);
	OSSafeReleaseNULL(node);
	armio->release();
}

/*
 * The graphics accelerator. There is none, but CoreAnimation waits half a minute for a
 * service of this class to appear before it looks for a GPU at all (once per process). An
 * accelerator without the properties that name its Metal and OpenGL ES drivers is passed
 * over by both, which leaves CoreAnimation with its software renderer, as before.
 */
class IOAcceleratorES : public IOService
{
	OSDeclareDefaultStructors(IOAcceleratorES);
};

OSDefineMetaClassAndStructors(IOAcceleratorES, IOService);

static void
publishAccelerator(IOService * provider)
{
	IOAcceleratorES * accelerator = OSTypeAlloc(IOAcceleratorES);

	if (accelerator != NULL && accelerator->init() && accelerator->attach(provider)) {
		uint32_t metal = 0;

		accelerator->setName("sgx");
		/*
		 * Boot-arg metal=1: say where Metal's device is (docs/metal-plan.md, step 1). Metal reads these two
		 * properties, opens /System/Library/Extensions/<name>.bundle and takes the class (userland/src/HakiosMetal.m).
		 * Never by default: with them a program that asks for Metal gets a device, and CoreAnimation would choose
		 * Metal for the screen; until that device can draw, a screen drawn without it is the working one.
		 */
		if (PE_parse_boot_argn("metal", &metal, sizeof(metal)) && metal != 0) {
			bool named = accelerator->setProperty("MetalPluginName", "HakiosMetal");
			bool device = accelerator->setProperty("MetalPluginClassName", "HakiosMetalDevice");
			uint32_t gles = 0;
			/* gl=0 keeps the Mesa interposer off. The system GLES framework
			 * discovers its own Metal renderer on this same accelerator. */
			if (named && device && metal == 3 &&
			    PE_parse_boot_argn("gles_mtl", &gles, sizeof(gles)) && gles == 1) {
				const char *renderer = "AppleMetalGLRenderer";
				if (accelerator->setProperty("IOGLESMetalBundleName", renderer) &&
				    accelerator->setProperty("IOGLESBundleName", renderer) &&
				    accelerator->setProperty("IOGLESDefaultUseMetal", kOSBooleanTrue)) {
					IOLog("MiniIOMobileFramebuffer: AppleMetalGLRenderer via HakiosMetal\n");
				} else {
					/* Never publish a partially configured GLES provider. */
					accelerator->removeProperty("IOGLESDefaultUseMetal");
					accelerator->removeProperty("IOGLESBundleName");
					accelerator->removeProperty("IOGLESMetalBundleName");
					IOLog("MiniIOMobileFramebuffer: GLES registration failed\n");
				}
			}
		}
		accelerator->registerService();
	}
	OSSafeReleaseNULL(accelerator);
}

/*
 * A picture from inside the kernel (the GPU driver's first ones): rows of 32-bit pixels, put at
 * the top left corner of the panel as they are and cut to its size.
 */
extern "C" void
MiniIOMobileFramebufferShow(const uint8_t * pixels, uint32_t width, uint32_t height, uint32_t rowBytes)
{
	uint32_t columns = width < vinfo.v_width ? width : (uint32_t) vinfo.v_width;
	uint32_t rows = height < vinfo.v_height ? height : (uint32_t) vinfo.v_height;

	if (vinfo.v_baseaddr == 0 || vinfo.v_depth != 32) {
		return;
	}
	for (uint32_t y = 0; y < rows; y++) {
		memcpy((void *) (vinfo.v_baseaddr + (size_t) y * vinfo.v_rowbytes), pixels + (size_t) y * rowBytes,
		    (size_t) columns * 4);
	}
}

void
MiniIOMobileFramebufferStart(IOService * provider)
{
	IOMobileFramebuffer * fb = OSTypeAlloc(IOMobileFramebuffer);

	if (fb == NULL || !fb->init() || !fb->attach(provider)) {
		OSSafeReleaseNULL(fb);
		return;
	}
	if (fb->start(provider)) {
		publishDisplayNode();
		publishAccelerator(provider);
	} else {
		fb->detach(provider);
	}
	fb->release();
}
