/*
 * Built-in IOMobileFramebuffer for SWEET: the ABL's continuous-splash
 * framebuffer (1080x2400 a8r8g8b8 in RAM, the panel scans it out by
 * itself) as the main display, driven by CoreAnimation's CPU renderer.
 *
 * IOMobileFramebuffer.framework (iOS 16.7) counts /arm-io children with
 * device_type "display-subsystem", waits for that many services matching
 * IOServiceMatching("IOMobileFramebuffer"), opens each with type 0 and
 * reads canvas-width/canvas-height from the service's provider. The class
 * here (AppleCLCD, an IOMobileFramebuffer) matches the /arm-io/disp0 nub.
 *
 * User client selectors used by CoreAnimation:
 *   3  GetLayerDefaultSurface [layer, ?] -> [IOSurface port name]
 *   4  SwapBegin -> [swap id]
 *   5  SwapEnd, struct 0x46c: +0x50 swap id, +0x54 IOSurface id per layer
 *      (4 layers), +0x64 rect a / +0xc4 rect b per layer (int x,y,w,h),
 *      +0x104 enabled layer mask
 *   6  SwapWait, 7 GetID, 8 GetDisplaySize -> [w, h],
 *   12 RequestPowerChange [state]: 0 = display off (backboardd, power
 *      button / auto-lock), else on. Off fades the panel out over a few
 *      vsyncs (halving each pixel) and keeps it black until on again;
 *      the panel itself stays powered (AMOLED black pixels are off).
 *   18 IsMainDisplay,
 *   28 GetDotPitch, 72 Enable/DisableNotifications [func, refcon, type, 0]
 * Everything else is accepted and logged once.
 *
 * SwapEnd copies the enabled layers' surfaces into the panel memory (no
 * scaling, CPU copy). Vsync (notification type 5) is a 60 Hz timer that
 * sends (count, mach_absolute_time, 0) as 32-bit halves to clients that
 * enabled it, through the port they registered (IOConnectSetNotificationPort).
 *
 * The panel memory itself is published as an IOSurface and returned as the
 * default framebuffer surface. The kernel text console keeps drawing over
 * the GUI by default: boot-arg sweetfb_noconsole=1 stops drawing it from
 * the first swap on (it still reaches the persistent log; panics draw).
 */
#include "SweetSurface.h"

extern "C" int sweet_console_muted;     /* osfmk/console/serial_console.c */
#if defined(DREAMQLTE)
extern volatile int sweet_console_probe_active; /* osfmk/arm64/sweet_early.c */
#endif

#if defined(ARM64_BOARD_CONFIG_SWEET) || defined(ARM64_BOARD_CONFIG_A5XELTE) || defined(ARM64_BOARD_CONFIG_DREAMQLTE)
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/system.h>
#include <pexpert/pexpert.h>
#include <pexpert/arm64/board_config.h>
#include <kern/clock.h>
#include <sys/proc.h>

#if defined(DREAMQLTE)
extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern "C" void CleanPoC_DcacheRegion(vm_offset_t va, size_t length);
#define SWEET_DQ_MDP_BASE_PA    0x0c901000ULL
#define SWEET_DQ_MDP_VIG0_PA    0x0c905000ULL
#define SWEET_DQ_MDP_VIG1_PA    0x0c907000ULL
#define SWEET_DQ_MDP_LM0_PA     0x0c945000ULL
#define SWEET_DQ_MDP_CTL0_PA    0x0c902000ULL
#define SWEET_DQ_INTF0_PA       0x0c96b000ULL
#define SWEET_DQ_INTF1_PA       0x0c96b800ULL
#define SWEET_DQ_INTF_BLOCK     0x800
#define SWEET_DQ_FB_BACK_DELTA  0x01100000ULL   /* second 17.8MB slot in cont_splash_mem */
#define SWEET_DQ_VIG0_SRC0      0x14
#define SWEET_DQ_VIG0_CUR_SRC0  0xa4
#define SWEET_DQ_SRC_STRIDE     4608u   /* 1125*4 rounded to 512B for MDP/QSEED2 */
#define SWEET_DQ_BG_OFFSET      0x00c00000u /* 740-row rainbow strip after slot0 pool chunk */
#define SWEET_DQ_BG_STRIDE      5760u
#define SWEET_DQ_BG_ROWS        740u
#define SWEET_DQ_TOP_CROP       32u  /* drop top source rows (white status-strip artifact) */
#define SWEET_DQ_CTL_FLUSH      0x18
#define SWEET_DQ_MDP_INTR_EN    0x10
#define SWEET_DQ_MDP_INTR_STATUS 0x14
#define SWEET_DQ_MDP_INTR_CLEAR 0x18
#define SWEET_DQ_MDP_INTF1_VSYNC (1u << 27)
#define SWEET_DQ_MDP_VSYNC_MASK  0xaa000000u   /* INTF0..3 VSYNC: bits 25,27,29,31 */
#define SWEET_DQ_INTF_PROG_LINE  (1u << 8)
#define SWEET_DQ_INTF_LINECOUNT_EN 0xa8
#define SWEET_DQ_INTF_FRAMECOUNT   0xac
#endif

enum {
	kSweetFBGetLayerDefaultSurface  = 3,
	kSweetFBSwapBegin               = 4,
	kSweetFBSwapEnd                 = 5,
	kSweetFBSwapWait                = 6,
	kSweetFBGetID                   = 7,
	kSweetFBGetDisplaySize          = 8,
	kSweetFBRequestPowerChange      = 12,
	kSweetFBIsMainDisplay           = 18,
	kSweetFBGetDotPitch             = 28,
	kSweetFBNotifications           = 72,
};

#define SWEET_FB_SWAP_REC_SIZE          0x46c
#define SWEET_FB_LAYERS                 4
#define SWEET_FB_NOTIFY_TYPES           8
#define SWEET_FB_NOTIFY_VSYNC           5
#define SWEET_FB_VSYNC_US               16667
#if defined(ARM64_BOARD_CONFIG_A5XELTE)
#define SWEET_FB_DOT_PITCH              424     /* 1080 pixels across 5.2 inches */
#else
#define SWEET_FB_DOT_PITCH              458     /* ppi, as the iPhone X panel */
#endif
/*
 * The iOS userland only has status bar / layout data for real iPhone
 * screens (UIKit: "No status bar visual provider for screen", the red
 * rdar://45025538 bar for 360x800 points). The display is therefore
 * presented as the iPhone X panel, 1125x2436 (375x812 points @3x), and the
 * centered 1080x2400 part of it is shown on the 1080x2400 panel.
 * Boot-arg sweetfb_native=1 presents the real panel size instead.
 */
#define SWEET_FB_LOGICAL_W              1125
#define SWEET_FB_LOGICAL_H              2436
#define SWEET_FB_FORMAT_BGRA            0x42475241

class IOMobileFramebuffer : public IOService {
	OSDeclareDefaultStructors(IOMobileFramebuffer);
};

OSDefineMetaClassAndStructors(IOMobileFramebuffer, IOService);

class IOMobileFramebufferUserClient;

class AppleCLCD : public IOMobileFramebuffer {
	OSDeclareDefaultStructors(AppleCLCD);

	IOWorkLoop         *fWorkLoop;
	IOTimerEventSource *fVsync;
	uint64_t            fVsyncCount;

	static void vsyncFired(OSObject *owner, IOTimerEventSource *sender);

public:
	uint64_t      fPhys;
	uint32_t      fWidth, fHeight, fRowBytes;
	uint32_t      fLogicalW, fLogicalH;     /* size reported to userland */
	int32_t       fOffX, fOffY;             /* logical origin of the panel */
	uintptr_t     fPixels;          /* kernel mapping of the panel memory */
	IOMemoryMap  *fMap;
	SweetSurface *fSurface;         /* the panel memory as an IOSurface */
	IOLock       *fLock;            /* swaps and client list */
	OSArray      *fClients;
	uint32_t      fSwapID;
	bool          fConsolePaused;
	uint8_t       fPending[SWEET_FB_SWAP_REC_SIZE];     /* latest swap, not yet shown */
	bool          fDirty;
	uint32_t      fFlushTicks;    /* vsync ticks between panel copies */
	bool          fPowerOff;      /* RequestPowerChange(0) */
	uint32_t      fFadeStep;      /* fade-out steps done while off */
	IOLock       *fPresentLock;   /* one panel copy at a time */
	uint64_t      fLastPresent;   /* mach_absolute_time of the last copy */
	uint64_t      fMinGap;        /* 1/hz in timebase ticks */
#if defined(DREAMQLTE)
	uintptr_t     fBackPixels;    /* offscreen render target in flip mode */
	uint64_t      fBackPhys;
	uintptr_t     fThirdPixels;   /* third scanout buffer for vsync-less triple buffering */
	uint64_t      fThirdPhys;
	uintptr_t     fBufPix[3];     /* dynamic triple-buffer slots (avoid current scan buffer) */
	uint64_t      fBufPhys[3];
	int           fNextBuf;
	uint64_t      fPendingPhys;
	bool          fFlipOk;
	bool          fFlipPending;
	bool          fFrameCountOk;
	bool          fSyncPresent;
	bool          fVsyncOk;
	bool          fLineCountOk;
	bool          fCachedPixels;
	bool          fHwScale;       /* VIG0/QSEED2 upscales 1125x2436 -> 1440x2960 */
	bool          fScalerReady;
	uint32_t      fMdpSrcStride;  /* stride of the logical-size source buffers */
	IOMemoryMap  *fCachedMap;
	IOMemoryDescriptor *fBackDesc;
	IOMemoryMap  *fBackMap;
	IOMemoryDescriptor *fThirdDesc;
	IOMemoryMap  *fThirdMap;
	uintptr_t     fBgPixels;
	uint64_t      fBgPhys;
	IOMemoryDescriptor *fBgDesc;
	IOMemoryMap  *fBgMap;
	volatile uint32_t *fMdpBase;
	volatile uint32_t *fMdpVig0;
	volatile uint32_t *fMdpVig1;
	volatile uint32_t *fMdpCtl0;
	volatile uint32_t *fMdpLm0;
	bool          fMdpLayers;
	volatile uint32_t *fIntf1;
	volatile uint32_t *fIntfBase;
	uint32_t      fVsyncMask;
	bool          fProgLineOk;
	int           fVsyncIntf;
	uint32_t      fPresentCount;
	void waitFrameBoundary(void);
	void waitNextVsync(void);
#endif

	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void addClient(IOMobileFramebufferUserClient *client);
	void removeClient(IOMobileFramebufferUserClient *client);
	void swap(const uint8_t *rec);
	void present(const uint8_t *rec);
};

OSDefineMetaClassAndStructors(AppleCLCD, IOMobileFramebuffer);

class IOMobileFramebufferUserClient : public IOUserClient {
	OSDeclareDefaultStructors(IOMobileFramebufferUserClient);

public:
	AppleCLCD          *fFB;
	task_t              fTask;
	mach_port_t         fPort;
	io_user_reference_t fFunc[SWEET_FB_NOTIFY_TYPES];
	io_user_reference_t fRefcon[SWEET_FB_NOTIFY_TYPES];

	bool initWithTask(task_t owningTask, void *securityID, UInt32 type) APPLE_KEXT_OVERRIDE;
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	IOReturn registerNotificationPort(mach_port_t port, UInt32 type,
	    io_user_reference_t refCon) APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target,
	    void *reference) APPLE_KEXT_OVERRIDE;
	void notify(uint32_t type, const uint64_t *values, uint32_t count);
};

OSDefineMetaClassAndStructors(IOMobileFramebufferUserClient, IOUserClient);

#if defined(DREAMQLTE)
/* cp91: staged GPU power probe, full GDSC wait fields + GX retention first. */
static uint32_t
sweet_gpu_rd(volatile uint32_t *base, uint32_t off)
{
	return base[off / 4];
}
static void
sweet_gpu_wr(volatile uint32_t *base, uint32_t off, uint32_t v)
{
	base[off / 4] = v;
	__asm__ volatile("dsb sy" ::: "memory");
}
static bool
sweet_gpu_poll(volatile uint32_t *base, uint32_t off, uint32_t mask, uint32_t want,
    unsigned loops)
{
	for (unsigned i = 0; i < loops; ++i) {
		if ((sweet_gpu_rd(base, off) & mask) == want) {
			return true;
		}
		IODelay(1);
	}
	return false;
}
static void
sweet_gpu_probe(void)
{
	volatile uint32_t *gcc = (volatile uint32_t *)ml_io_map(0x00171000ull, 0x1000);
	volatile uint32_t *gpll = (volatile uint32_t *)ml_io_map(0x00152000ull, 0x1000);
	volatile uint32_t *gpucc = (volatile uint32_t *)ml_io_map(0x05065000ull, 0x2000);
	if (gcc == NULL || gpucc == NULL) {
		IOLog("SWEET GPU: map failed\n");
		return;
	}
	IOLog("SWEET GPU: start ahb=%x gpll=%x cx=%x/%x gx=%x clk=%x clamp=%x\n",
	    gcc[0x4/4], gpll ? gpll[0xc/4] : 0,
	    gpucc[0x1004/4], gpucc[0x1008/4], gpucc[0x1094/4],
	    gpucc[0x1098/4], gpucc[0x130/4]);
	if (gpll != NULL) {
		sweet_gpu_wr(gpll, 0xc, sweet_gpu_rd(gpll, 0xc) | 0x18u);
	}
	sweet_gpu_wr(gpucc, 0x1020, sweet_gpu_rd(gpucc, 0x1020) | 1u);
	IODelay(5);

	/* GPU_CX: program wait fields (bits 12..23), keep SW_OVERRIDE/HW_CTRL
	 * clear, clear SW_COLLAPSE. */
	uint32_t cx = sweet_gpu_rd(gpucc, 0x1004);
	uint32_t cx_new = (cx & ~0x00fff007u) | 0x00282000u;
	sweet_gpu_wr(gpucc, 0x1004, cx_new);
	IODelay(2);
	bool cx_on = sweet_gpu_poll(gpucc, 0x1008, 0x80000000u, 0x80000000u, 2000);
	IOLog("SWEET GPU: cx=%s gdscr=%x hw=%x\n", cx_on ? "ON" : "TIMEOUT",
	    sweet_gpu_rd(gpucc, 0x1004), sweet_gpu_rd(gpucc, 0x1008));
	if (!cx_on) {
		return;
	}
	IODelay(200);
	IOLog("SWEET GPU: gx prep\n");
	sweet_gpu_wr(gpucc, 0x1090, 1u);
	IODelay(2);
	sweet_gpu_wr(gpucc, 0x1090, 0u);
	IODelay(2);
	sweet_gpu_wr(gpucc, 0x130, sweet_gpu_rd(gpucc, 0x130) | 0x10u);
	IODelay(2);
	sweet_gpu_wr(gpucc, 0x130, sweet_gpu_rd(gpucc, 0x130) & ~0x10u);
	IODelay(2);
	sweet_gpu_wr(gpucc, 0x130, sweet_gpu_rd(gpucc, 0x130) & ~1u);
	IODelay(2);
	sweet_gpu_wr(gpucc, 0x1098, sweet_gpu_rd(gpucc, 0x1098) | 0x6000u);
	IODelay(2);
	IOLog("SWEET GPU: gx cfg clamp=%x clk=%x gdscr=%x\n",
	    sweet_gpu_rd(gpucc, 0x130), sweet_gpu_rd(gpucc, 0x1098),
	    sweet_gpu_rd(gpucc, 0x1094));
	uint32_t gx = sweet_gpu_rd(gpucc, 0x1094);
	uint32_t gx_new = ((gx & ~0x00fff007u) | 0x00282000u) & ~1u;
	sweet_gpu_wr(gpucc, 0x1094, gx_new);
	IODelay(2);
	bool gx_on = sweet_gpu_poll(gpucc, 0x1094, 0x80000000u, 0x80000000u, 5000);
	IOLog("SWEET GPU: gx=%s gdscr=%x clk=%x clamp=%x\n", gx_on ? "ON" : "TIMEOUT",
	    sweet_gpu_rd(gpucc, 0x1094), sweet_gpu_rd(gpucc, 0x1098),
	    sweet_gpu_rd(gpucc, 0x130));
	if (gx_on) {
		volatile uint32_t *kgsl = (volatile uint32_t *)ml_io_map(0x05000000ull, 0x1000);
		IOLog("SWEET GPU: kgsl %x %x %x %x %x\n", kgsl[0x0/4], kgsl[0x4/4],
		    kgsl[0x8/4], kgsl[0x10/4], kgsl[0x210/4]);
	}
}
#endif

bool


AppleCLCD::start(IOService *provider)
{
	PE_Video video;

	if (!IOService::start(provider)) {
		return false;
	}
	PE_current_console(&video);
#if defined(ARM64_BOARD_CONFIG_A5XELTE)
	/* The loader's DECON handoff scans out this physical XRGB8888 buffer.
	 * It does not fill boot_args.Video, so PE_current_console is empty.
	 * Keep the physical address out of the donor path. */
	fPhys = A5_FB_PHYS;
	fWidth = A5_FB_WIDTH;
	fHeight = A5_FB_HEIGHT;
	fRowBytes = A5_FB_STRIDE;
#else
	fPhys = video.v_baseAddr;
	fWidth = (uint32_t)video.v_width;
	fHeight = (uint32_t)video.v_height;
	fRowBytes = (uint32_t)video.v_rowBytes;
#endif
	if (fPhys == 0 || fWidth == 0 || fHeight == 0 || fRowBytes < fWidth * 4) {
		IOLog("SWEET FB: no boot framebuffer\n");
		return false;
	}
#if defined(DREAMQLTE)
	sweet_surface_pool_add(fPhys, 0x00c00000u);
	sweet_surface_pool_add(fPhys + 2ull * SWEET_DQ_FB_BACK_DELTA, 0x00c00000u);
#endif
	int native = 0;
	PE_parse_boot_argn("sweetfb_native", &native, sizeof(native));
	fLogicalW = fWidth;
	fLogicalH = fHeight;
#if defined(DREAMQLTE)
	if (!native) {
		fLogicalW = SWEET_FB_LOGICAL_W;
		fLogicalH = SWEET_FB_LOGICAL_H;
	}
#elif !defined(ARM64_BOARD_CONFIG_A5XELTE)
	if (!native && fWidth <= SWEET_FB_LOGICAL_W && fHeight <= SWEET_FB_LOGICAL_H) {
		fLogicalW = SWEET_FB_LOGICAL_W;
		fLogicalH = SWEET_FB_LOGICAL_H;
	}
#endif
	fOffX = (int32_t)(fLogicalW - fWidth) / 2;
	fOffY = (int32_t)(fLogicalH - fHeight) / 2;
	fLock = IOLockAlloc();
	fClients = OSArray::withCapacity(4);
	fSurface = sweet_surface_create_physical(fPhys, fWidth, fHeight, fRowBytes, SWEET_FB_FORMAT_BGRA);
	fPixels = fSurface != NULL ? fSurface->kernelAddress() : 0;
	fWorkLoop = IOWorkLoop::workLoop();
	if (fLock == NULL || fClients == NULL || fPixels == 0 || fWorkLoop == NULL) {
		IOLog("SWEET FB: setup failed\n");
		OSSafeReleaseNULL(fSurface);    /* stays published: also held by the table */
		OSSafeReleaseNULL(fWorkLoop);
		return false;
	}
	fVsync = IOTimerEventSource::timerEventSource(this, &AppleCLCD::vsyncFired);
#if defined(DREAMQLTE)
	fFlipOk = false;
	fFlipPending = false;
	fFrameCountOk = false;
	fLineCountOk = false;
	fVsyncOk = false;
	fSyncPresent = true;
	fCachedPixels = false;
	fHwScale = false;
	fScalerReady = false;
	fMdpSrcStride = fRowBytes;
	fPresentCount = 0;
	fBackPixels = 0;
	fBackPhys = 0;
	fThirdPixels = 0;
	fThirdPhys = 0;
	fBgPixels = 0;
	fBgPhys = 0;
	fBgDesc = NULL;
	fBgMap = NULL;
	for (int bi = 0; bi < 3; bi++) { fBufPix[bi] = 0; fBufPhys[bi] = 0; }
	fNextBuf = 0;
	fPendingPhys = 0;
	fMdpBase = fMdpVig0 = fMdpVig1 = fMdpCtl0 = fMdpLm0 = NULL;
	fMdpLayers = false;
	fCachedMap = NULL;
	fBackDesc = NULL;
	fBackMap = NULL;
	fThirdDesc = NULL;
	fThirdMap = NULL;
	fBgDesc = NULL;
	fBgMap = NULL;
	/* Cached alias of the panel memory: WB stores + explicit clean beat slow WC stores. */
	if (fSurface != NULL && fSurface->memory != NULL) {
		fCachedMap = fSurface->memory->map(kIOMapCopybackCache);
		if (fCachedMap != NULL && fCachedMap->getVirtualAddress() != 0) {
			fPixels = fCachedMap->getVirtualAddress();
			fCachedPixels = true;
		}
	}
	/* Map MDP top + VIG0 + CTL0, and all four video INTF blocks. */
	fMdpBase = (volatile uint32_t *)ml_io_map(SWEET_DQ_MDP_BASE_PA, 0x1000);
	fMdpVig0 = (volatile uint32_t *)ml_io_map(SWEET_DQ_MDP_VIG0_PA, 0x1000);
	fMdpVig1 = (volatile uint32_t *)ml_io_map(SWEET_DQ_MDP_VIG1_PA, 0x1000);
	fMdpCtl0 = (volatile uint32_t *)ml_io_map(SWEET_DQ_MDP_CTL0_PA, 0x1000);
	fMdpLm0 = (volatile uint32_t *)ml_io_map(SWEET_DQ_MDP_LM0_PA, 0x1000);
	fIntfBase = (volatile uint32_t *)ml_io_map(SWEET_DQ_INTF0_PA, 0x2000);
	fVsyncMask = 0;
	fProgLineOk = false;
	fVsyncIntf = 1;
	int activeIntf = -1;
	if (fIntfBase != NULL) {
		for (int i = 0; i < 4; i++) {
			volatile uint32_t *ib = fIntfBase + i * (SWEET_DQ_INTF_BLOCK / 4);
			uint32_t ien = ib[0x000 / 4], icfg = ib[0x004 / 4];
			uint32_t hsc = ib[0x008 / 4], vsp = ib[0x00c / 4];
			uint32_t vpw = ib[0x014 / 4], vst = ib[0x01c / 4];
			uint32_t vend = ib[0x024 / 4], lc = ib[0x0b0 / 4];
			IOLog("SWEET FB: intf%d en=%x cfg=%x hsc=%x vsp=%x vpw=%x vst=%x vend=%x lc=%x\n",
			    i, ien, icfg, hsc, vsp, vpw, vst, vend, lc);
			if ((hsc >> 16) != 0 && vsp != 0) {
				activeIntf = i;
			}
		}
	}
	/* Probe MDP top-level INTF0..3 VSYNC bits (25,27,29,31). */
	uint32_t st0 = 0, st1 = 0, seen = 0, en1 = 0, en2 = 0, intfSel = 0;
	if (fMdpBase != NULL) {
		uint32_t en0 = fMdpBase[SWEET_DQ_MDP_INTR_EN / 4];
		fMdpBase[SWEET_DQ_MDP_INTR_CLEAR / 4] = SWEET_DQ_MDP_VSYNC_MASK;
		fMdpBase[SWEET_DQ_MDP_INTR_EN / 4] = en0 | SWEET_DQ_MDP_VSYNC_MASK;
		__asm__ volatile("dsb sy" ::: "memory");
		en1 = fMdpBase[SWEET_DQ_MDP_INTR_EN / 4];
		st0 = fMdpBase[SWEET_DQ_MDP_INTR_STATUS / 4];
		for (int i = 0; i < 800; i++) {
			IODelay(50);
			st1 = fMdpBase[SWEET_DQ_MDP_INTR_STATUS / 4];
			seen |= st1 & SWEET_DQ_MDP_VSYNC_MASK;
		}
		en2 = fMdpBase[SWEET_DQ_MDP_INTR_EN / 4];
		intfSel = fMdpBase[0x4 / 4];
		fMdpBase[SWEET_DQ_MDP_INTR_CLEAR / 4] = SWEET_DQ_MDP_VSYNC_MASK;
		uint32_t s = seen & SWEET_DQ_MDP_VSYNC_MASK;
		if (s != 0) {
			uint32_t pref = 1u << (25 + 2 * (activeIntf >= 0 ? activeIntf : 1));
			if (s & pref) {
				fVsyncMask = pref;
			} else {
				fVsyncMask = s & (~s + 1u);
			}
			fVsyncOk = true;
			fVsyncIntf = activeIntf >= 0 ? activeIntf : 1;
		}
	}
	uint32_t st_after = fMdpBase != NULL ? fMdpBase[SWEET_DQ_MDP_INTR_STATUS / 4] : 0;
	/* Fallback: per-INTF programmable-line interrupt at display_v_start. */
	uint32_t pl_en = 0, pl_st0 = 0, pl_st1 = 0;
	if (!fVsyncOk && fIntfBase != NULL) {
		int pi = (activeIntf >= 0) ? activeIntf : 1;
		volatile uint32_t *ib = fIntfBase + pi * (SWEET_DQ_INTF_BLOCK / 4);
		uint32_t hsc = ib[0x008 / 4], vsp = ib[0x00c / 4], vst = ib[0x01c / 4];
		uint32_t hsp = hsc >> 16;
		if (hsp != 0 && vsp != 0 && vst != 0) {
			ib[0x250 / 4] = vst;   /* first active line = frame boundary tick */
			pl_en = ib[0x1c0 / 4] | SWEET_DQ_INTF_PROG_LINE;
			ib[0x1c0 / 4] = pl_en;
			ib[0x1c8 / 4] = SWEET_DQ_INTF_PROG_LINE;
			if (fMdpCtl0 != NULL) {
				/* INTF timegen flush: BIT31 >> (intf_num - INTF0) = BIT31 >> pi. */
				fMdpCtl0[SWEET_DQ_CTL_FLUSH / 4] = (1u << (31 - pi));
			}
			__asm__ volatile("dsb sy" ::: "memory");
			pl_st0 = ib[0x1c4 / 4];
			for (int i = 0; i < 800; i++) {
				IODelay(50);
				pl_st1 = ib[0x1c4 / 4];
				if (pl_st1 & SWEET_DQ_INTF_PROG_LINE) {
					fProgLineOk = true;
					break;
				}
			}
			ib[0x1c8 / 4] = SWEET_DQ_INTF_PROG_LINE;
			fVsyncIntf = pi;
			IOLog("SWEET FB: pline intf=%d hsp=%u vsp=%x vst=%x conf=%x en=%x st=%x/%x ok=%d\n",
			    pi, hsp, vsp, vst, ib[0x250 / 4], ib[0x1c0 / 4], pl_st0, pl_st1, fProgLineOk);
		}
	}
	/* Second/third 17.8MB slots in cont_splash_mem: cached maps via
	 * IOMemoryDescriptor (ml_io_map's 8MB io_submap is too small for 17MB).
	 * Triple buffering lets us flip every present without a VSYNC IRQ:
	 * a buffer is reused only two presents later (> 2 frame periods). */
	if (fCachedPixels) {
		fBackPhys = fPhys + SWEET_DQ_FB_BACK_DELTA;
		fBackDesc = IOMemoryDescriptor::withPhysicalAddress(fBackPhys, fSurface->allocSize, kIODirectionInOut);
		if (fBackDesc != NULL) {
			fBackMap = fBackDesc->map(kIOMapCopybackCache);
			if (fBackMap != NULL && fBackMap->getVirtualAddress() != 0) {
				fBackPixels = (uintptr_t)fBackMap->getVirtualAddress();
				memset((void *)fBackPixels, 0, (size_t)fHeight * fRowBytes);
				CleanPoC_DcacheRegion(fBackPixels, (size_t)fHeight * fRowBytes);
			}
		}
		fBgPhys = fPhys + SWEET_DQ_BG_OFFSET;
		fBgDesc = IOMemoryDescriptor::withPhysicalAddress(fBgPhys, 0x500000, kIODirectionInOut);
		if (fBgDesc != NULL) {
			fBgMap = fBgDesc->map(kIOMapCopybackCache);
			if (fBgMap != NULL && fBgMap->getVirtualAddress() != 0) {
				fBgPixels = (uintptr_t)fBgMap->getVirtualAddress();
				memset((void *)fBgPixels, 0, 0x500000);
				CleanPoC_DcacheRegion(fBgPixels, 0x500000);
			}
		}
		fThirdPhys = fPhys + 2 * SWEET_DQ_FB_BACK_DELTA;
		fThirdDesc = IOMemoryDescriptor::withPhysicalAddress(fThirdPhys, fSurface->allocSize, kIODirectionInOut);
		if (fThirdDesc != NULL) {
			fThirdMap = fThirdDesc->map(kIOMapCopybackCache);
			if (fThirdMap != NULL && fThirdMap->getVirtualAddress() != 0) {
				fThirdPixels = (uintptr_t)fThirdMap->getVirtualAddress();
				memset((void *)fThirdPixels, 0, (size_t)fHeight * fRowBytes);
				CleanPoC_DcacheRegion(fThirdPixels, (size_t)fHeight * fRowBytes);
			}
		}
		if (fBackPixels != 0 && fThirdPixels != 0 && fBgPixels != 0 && fMdpVig0 != NULL && fMdpCtl0 != NULL) {
			fFlipOk = true;
		}
		if (fFlipOk && fWidth == 1440 && fHeight == 2960 &&
		    fLogicalW == SWEET_FB_LOGICAL_W && fLogicalH == SWEET_FB_LOGICAL_H) {
			fHwScale = true;
			fMdpSrcStride = SWEET_DQ_SRC_STRIDE;
		}
	}
	fBufPix[0] = fPixels; fBufPhys[0] = fPhys;
	fBufPix[1] = fBackPixels; fBufPhys[1] = fBackPhys;
	fBufPix[2] = fThirdPixels; fBufPhys[2] = fThirdPhys;
	IOLog("SWEET FB: dq70 sync=%d cached=%d flip=%d vsync=%d mask=%x pline=%d act=%d st=%x/%x/%x en=%x/%x/%x seen=%x sel=%x b1=0x%llx(%p) b2=0x%llx(%p) hw=%d stride=%u\n",
	    fSyncPresent, fCachedPixels, fFlipOk, fVsyncOk, fVsyncMask, fProgLineOk, activeIntf,
	    st0, st1, st_after, en1, en2, intfSel, seen, fBackPhys, (void *)fBackPixels,
	    fThirdPhys, (void *)fThirdPixels, fHwScale, fMdpSrcStride);
#endif
	if (fVsync == NULL || fWorkLoop->addEventSource(fVsync) != kIOReturnSuccess) {
		IOLog("SWEET FB: no vsync timer\n");
		return false;
	}
	uint32_t hz = 10;
#if defined(DREAMQLTE)
	if (fSyncPresent) {
		hz = 60;
	}
#endif
	PE_parse_boot_argn("sweetfb_hz", &hz, sizeof(hz));
	fFlushTicks = (hz == 0 || hz >= 60) ? 1 : 60 / hz;
	#if defined(DREAMQLTE)
	fMinGap = 19200000ULL / (hz == 0 ? 60 : hz);     /* 19.2 MHz timebase */
#else
	fMinGap = 26000000ULL / (hz == 0 ? 60 : hz);     /* 26 MHz timebase */
#endif
	fPresentLock = IOLockAlloc();
	if (fPresentLock == NULL) {
		return false;
	}
	fVsync->setTimeoutUS(SWEET_FB_VSYNC_US);

	setProperty(kIOUserClientClassKey, "IOMobileFramebufferUserClient");
	setProperty("external", false);
	setProperty("DisplayPipePlaneBaseAlignment", 64ULL, 32);
	/* When the GUI console is disabled, take the panel over now: mute the
	 * console and stop the boot probe blocks before clearing the whole
	 * panel, so no early orange/probe residue survives in the centered
	 * logical canvas. */
	int clean_quiet = 0;
#if defined(ARM64_BOARD_CONFIG_A5XELTE)
	if (PE_parse_boot_argn("a5fb_noconsole", &clean_quiet, sizeof(clean_quiet)) && clean_quiet != 0) {
#else
	if (PE_parse_boot_argn("sweetfb_noconsole", &clean_quiet, sizeof(clean_quiet)) && clean_quiet != 0) {
#endif
#if defined(DREAMQLTE)
		/* Keep the verbose boot console visible while XNU/launchd start.
		 * present() mutes it and the scaled full-panel frame overwrites it. */
		sweet_console_probe_active = 0;
#else
		sweet_console_muted = 1;
		for (uint32_t y = 0; y < fHeight; y++) {
			volatile uint32_t *row = (volatile uint32_t *)(fPixels + (uint64_t)y * fRowBytes);
			for (uint32_t x = 0; x < fWidth; x++) row[x] = 0;
		}
		__asm__ volatile("dsb sy" ::: "memory");
#endif
	}
	registerService();
#if defined(DREAMQLTE)
	sweet_gpu_probe();
#endif
	IOLog("SWEET FB: AppleCLCD %ux%u stride %u at 0x%llx, default surface %u, presented as %ux%u\n",
	    fWidth, fHeight, fRowBytes, fPhys, fSurface->id, fLogicalW, fLogicalH);
	return true;
}

void
AppleCLCD::vsyncFired(OSObject *owner, IOTimerEventSource *sender)
{
	AppleCLCD *fb = (AppleCLCD *)owner;
	uint64_t now = mach_absolute_time();
	uint64_t count = ++fb->fVsyncCount;
	uint64_t values[6] = {
		(uint32_t)count, (uint32_t)(count >> 32),
		(uint32_t)now, (uint32_t)(now >> 32),
		0, 0,
	};

	IOLockLock(fb->fLock);
	for (unsigned int i = 0; i < fb->fClients->getCount(); i++) {
		IOMobileFramebufferUserClient *client =
		    (IOMobileFramebufferUserClient *)fb->fClients->getObject(i);
		client->notify(SWEET_FB_NOTIFY_VSYNC, values, 6);
	}
	if (fb->fPowerOff) {
		/* Fade out: halve every channel each vsync, then black, then idle. */
		uint32_t step = fb->fFadeStep;
		if (step <= 6) {
			fb->fFadeStep = step + 1;
		}
		IOLockUnlock(fb->fLock);
		if (step <= 6) {
			for (uint32_t y = 0; y < fb->fHeight; y++) {
				volatile uint32_t *row = (volatile uint32_t *)(fb->fPixels + (uint64_t)y * fb->fRowBytes);
				for (uint32_t x = 0; x < fb->fWidth; x++) {
					row[x] = step < 6 ? (row[x] >> 1) & 0x7f7f7f7f : 0;
				}
			}
		}
		sender->setTimeoutUS(SWEET_FB_VSYNC_US);
		return;
	}
	bool flush = fb->fDirty && (count % fb->fFlushTicks) == 0;
	uint8_t *rec = NULL;
	if (flush) {
		rec = (uint8_t *)IOMallocData(SWEET_FB_SWAP_REC_SIZE);
		if (rec != NULL) {
			memcpy(rec, fb->fPending, SWEET_FB_SWAP_REC_SIZE);
			fb->fDirty = false;
		}
	}
	IOLockUnlock(fb->fLock);
	if (rec != NULL) {
		fb->present(rec);
		IOFreeData(rec, SWEET_FB_SWAP_REC_SIZE);
	}
	sender->setTimeoutUS(SWEET_FB_VSYNC_US);
}

void
AppleCLCD::addClient(IOMobileFramebufferUserClient *client)
{
	IOLockLock(fLock);
	fClients->setObject(client);
	IOLockUnlock(fLock);
}

void
AppleCLCD::removeClient(IOMobileFramebufferUserClient *client)
{
	IOLockLock(fLock);
	unsigned int i = fClients->getNextIndexOfObject(client, 0);
	if (i != (unsigned int)-1) {
		fClients->removeObject(i);
	}
	IOLockUnlock(fLock);
}

static uint32_t
get32(const uint8_t *p, uint32_t off)
{
	uint32_t v;
	memcpy(&v, p + off, 4);
	return v;
}

#if defined(DREAMLTE)
/*
 * Boot 31 video: torn frames (top half of one screen, bottom of the
 * next). DECON_F fetches the panel memory at 60 Hz (boot 30 probe: 30
 * frame-done events per 0.5 s) while we copy into it. Start each copy
 * right after a frame-done (INTERRUPT_PENDING 0x4c bit 13, source
 * enabled in INTERRUPT_ENABLE 0x40; the SPI is not routed), so the copy
 * runs ahead of the next fetch.
 */
extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
static vm_offset_t sweet_fb_decon;

static void
sweet_fb_wait_frame_done(void)
{
	if (sweet_fb_decon == 0) {
		sweet_fb_decon = ml_io_map(0x12860000, 0x1000);
		if (sweet_fb_decon == 0) {
			return;
		}
		*(volatile uint32_t *)(sweet_fb_decon + 0x40) |= (1u << 13) | 1u;
	}
	volatile uint32_t *pend = (volatile uint32_t *)(sweet_fb_decon + 0x4c);
	*pend = 1u << 13;
	for (int i = 0; i < 200 && !(*pend & (1u << 13)); i++) {
		IODelay(100);
	}
}
#endif

#if defined(DREAMQLTE)
/* 1125 -> 1440 exact 25:32 horizontal stretch: 32 outputs from 25 pixels.
 * The test wallpaper is static; full-frame layers skip pure-black (and, in
 * the top status/App-Library zone, near-black) source pixels so the test
 * wallpaper behind them shows. A fully black 25-pixel source block is
 * discarded with one OR check (the common wallpaper case) to keep the
 * per-frame software scale well under the 16.7 ms display budget. */
#define SWEET_BG_TOP_ROWS       360
#define SWEET_BG_TOP_MAX        96
#define SWEET_WHITE_ROW_MAX     256
#define SWEET_WHITE_MIN         232

static inline bool
sweet_is_bg_pure(uint32_t v)
{
	return (v & 0x00ffffffu) == 0u;
}

static inline bool
sweet_is_bg_top(uint32_t v)
{
	uint32_t r = v & 0xffu, g = (v >> 8) & 0xffu, b = (v >> 16) & 0xffu;
	uint32_t mx = r > g ? r : g;
	if (b > mx) mx = b;
	return mx <= SWEET_BG_TOP_MAX;
}

static inline bool
sweet_is_glyph_white(uint32_t v)
{
	uint32_t r = v & 0xffu, g = (v >> 8) & 0xffu, b = (v >> 16) & 0xffu;
	return r >= SWEET_WHITE_MIN && g >= SWEET_WHITE_MIN && b >= SWEET_WHITE_MIN;
}

template <int MODE>
static inline __attribute__((always_inline)) void
sweet_emit(uint32_t *dp, int idx, uint32_t v)
{
	if (MODE == 0) {
		dp[idx] = v;
	} else if (MODE == 1) {
		if (!sweet_is_bg_pure(v)) dp[idx] = v;
	} else {
		if (!sweet_is_bg_top(v)) dp[idx] = v;
	}
}

template <int MODE>
static inline __attribute__((always_inline)) void
sweet_scale32_t(const uint32_t *sp, uint32_t *dp)
{
	uint32_t v;
	(void)v;
#define SW_P(N, V) sweet_emit<MODE>(dp, N, (V))
	SW_P( 0, sp[ 0]);
	v = sp[ 1];
	SW_P( 1, v);
	SW_P( 2, v);
	SW_P( 3, sp[ 2]);
	SW_P( 4, sp[ 3]);
	SW_P( 5, sp[ 4]);
	v = sp[ 5];
	SW_P( 6, v);
	SW_P( 7, v);
	SW_P( 8, sp[ 6]);
	SW_P( 9, sp[ 7]);
	v = sp[ 8];
	SW_P(10, v);
	SW_P(11, v);
	SW_P(12, sp[ 9]);
	SW_P(13, sp[10]);
	SW_P(14, sp[11]);
	v = sp[12];
	SW_P(15, v);
	SW_P(16, v);
	SW_P(17, sp[13]);
	SW_P(18, sp[14]);
	SW_P(19, sp[15]);
	v = sp[16];
	SW_P(20, v);
	SW_P(21, v);
	SW_P(22, sp[17]);
	SW_P(23, sp[18]);
	v = sp[19];
	SW_P(24, v);
	SW_P(25, v);
	SW_P(26, sp[20]);
	SW_P(27, sp[21]);
	SW_P(28, sp[22]);
	v = sp[23];
	SW_P(29, v);
	SW_P(30, v);
	SW_P(31, sp[24]);
#undef SW_P
}

static inline __attribute__((always_inline)) void
sweet_scale32_skip_black(const uint32_t *sp, uint32_t *dp)
{
	uint32_t acc = sp[0] | sp[1] | sp[2] | sp[3] | sp[4] | sp[5] | sp[6] | sp[7] |
	    sp[8] | sp[9] | sp[10] | sp[11] | sp[12] | sp[13] | sp[14] | sp[15] |
	    sp[16] | sp[17] | sp[18] | sp[19] | sp[20] | sp[21] | sp[22] | sp[23] | sp[24];
	if ((acc & 0x00ffffffu) == 0u) {
		return;
	}
	sweet_scale32_t<1>(sp, dp);
}

/* Static test wallpaper: vivid horizontal rainbow bands.  No per-frame phase
 * shift: frame-to-frame colour changes looked like flicker/stutter. */
static void
sweet_fill_testbg(uintptr_t dst, uint32_t width, uint32_t height, uint32_t stride,
    uint32_t frame)
{
	static const uint32_t pal[8] = {
		0xffe53935u, 0xfffb8c00u, 0xfffdd835u, 0xff43a047u,
		0xff00acc1u, 0xff3949abu, 0xff8e24aau, 0xffd81b60u
	};
	(void)frame;
	for (uint32_t y = 0; y < height; y++) {
		uint32_t c = pal[(y >> 6) & 7u];
		uint64_t pair = ((uint64_t)c << 32) | c;
		uint64_t *row = (uint64_t *)(dst + (uint64_t)y * stride);
		uint32_t n = width >> 1;
		uint32_t i = 0;
		for (; i + 3 < n; i += 4) {
			row[i] = pair;
			row[i + 1] = pair;
			row[i + 2] = pair;
			row[i + 3] = pair;
		}
		for (; i < n; i++) {
			row[i] = pair;
		}
		if (width & 1) {
			((uint32_t *)row)[width - 1] = c;
		}
	}
}
#endif

#if defined(DREAMQLTE)
void
AppleCLCD::waitFrameBoundary(void)
{
	if (fMdpBase != NULL && fVsyncMask != 0) {
		if (fMdpBase[SWEET_DQ_MDP_INTR_STATUS / 4] & fVsyncMask) {
			fMdpBase[SWEET_DQ_MDP_INTR_CLEAR / 4] = fVsyncMask;
			return;
		}
		for (int i = 0; i < 500; i++) {
			IODelay(50);
			if (fMdpBase[SWEET_DQ_MDP_INTR_STATUS / 4] & fVsyncMask) {
				break;
			}
		}
		fMdpBase[SWEET_DQ_MDP_INTR_CLEAR / 4] = fVsyncMask;
		return;
	}
	if (fProgLineOk && fIntfBase != NULL) {
		volatile uint32_t *ib = fIntfBase + fVsyncIntf * (SWEET_DQ_INTF_BLOCK / 4);
		if (ib[0x1c4 / 4] & SWEET_DQ_INTF_PROG_LINE) {
			ib[0x1c8 / 4] = SWEET_DQ_INTF_PROG_LINE;
			return;
		}
		for (int i = 0; i < 500; i++) {
			IODelay(50);
			if (ib[0x1c4 / 4] & SWEET_DQ_INTF_PROG_LINE) {
				break;
			}
		}
		ib[0x1c8 / 4] = SWEET_DQ_INTF_PROG_LINE;
	}
}

void
AppleCLCD::waitNextVsync(void)
{
	if (fMdpBase != NULL && fVsyncMask != 0) {
		fMdpBase[SWEET_DQ_MDP_INTR_CLEAR / 4] = fVsyncMask;
		for (int i = 0; i < 500; i++) {
			IODelay(50);
			if (fMdpBase[SWEET_DQ_MDP_INTR_STATUS / 4] & fVsyncMask) {
				break;
			}
		}
		fMdpBase[SWEET_DQ_MDP_INTR_CLEAR / 4] = fVsyncMask;
		return;
	}
	if (fProgLineOk && fIntfBase != NULL) {
		volatile uint32_t *ib = fIntfBase + fVsyncIntf * (SWEET_DQ_INTF_BLOCK / 4);
		ib[0x1c8 / 4] = SWEET_DQ_INTF_PROG_LINE;
		for (int i = 0; i < 500; i++) {
			IODelay(50);
			if (ib[0x1c4 / 4] & SWEET_DQ_INTF_PROG_LINE) {
				break;
			}
		}
		ib[0x1c8 / 4] = SWEET_DQ_INTF_PROG_LINE;
	}
}
/*
 * Program VIG0/QSEED3 (scaler block at VIG+0xa00, msm8998) to upscale the
 * logical 1125x2436 source buffer to the panel's 1440x2960 output.  Mirrors
 * Linux mdss_mdp_calc_phase_step() + mdss_mdp_pipe_calc_qseed3_cfg() +
 * mdss_mdp_qseed3_setup() for a non-YUV 4-bpp linear source (bilinear, no LUT).
 */
static inline uint32_t
sweet_blend_px(uint32_t s, uint32_t d)
{
	uint32_t a = s >> 24;
	if (a == 0) return d;
	if (a == 255) return s | 0xff000000u;
	uint32_t ia = 256u - a;
	uint32_t rb = (s & 0xffu) + (((d & 0xffu) * ia) >> 8);
	uint32_t gb = ((s >> 8) & 0xffu) + ((((d >> 8) & 0xffu) * ia) >> 8);
	uint32_t bb = ((s >> 16) & 0xffu) + ((((d >> 16) & 0xffu) * ia) >> 8);
	if (rb > 255u) rb = 255u;
	if (gb > 255u) gb = 255u;
	if (bb > 255u) bb = 255u;
	return 0xff000000u | (bb << 16) | (gb << 8) | rb;
}

static void
sweet_mdp_program_scaler(volatile uint32_t *v, uint32_t sw, uint32_t sh,
    uint32_t dw, uint32_t dh, uint32_t stride)
{
	const uint32_t unit = 1u << 21;
	const uint32_t sb = 0xa00u / 4u; /* QSEED3 scaler block in VIG0 */
	uint32_t psx = (uint32_t)(((uint64_t)unit * sw) / dw);
	uint32_t psy = (uint32_t)(((uint64_t)unit * sh) / dh);
	/* SCALER_OP_MODE: Y bilinear | 8-bit | alpha bilinear pass-through | scaler en.
	 * No SCALER_BLEND_CFG (bit31): keep raw premultiplied RGB for the LM mixer. */
	uint32_t op_mode = (3u << 16) | (1u << 14) | (1u << 10) | (1u << 30) | 1u;
	uint32_t req = (sh << 16) | sw;
	uint32_t fmt = v[0x030 / 4], op = v[0x038 / 4], vigop = v[0x200 / 4];

	IOLog("SWEET FB: mdp before srcsz=%x imgsz=%x out=%x stride=%x fmt=%x op=%x vigop=%x hwver=%x sop=%x\n",
	    v[0x000 / 4], v[0x004 / 4], v[0x00c / 4], v[0x024 / 4], fmt, op, vigop,
	    v[sb + 0x00 / 4], v[sb + 0x04 / 4]);
	v[0x000 / 4] = req;               /* SRC_SIZE */
	v[0x004 / 4] = req;               /* SRC_IMG_SIZE */
	v[0x008 / 4] = 0;                 /* SRC_XY */
	v[0x00c / 4] = (dh << 16) | dw;   /* OUT_SIZE */
	v[0x010 / 4] = 0;                 /* OUT_XY */
	v[0x024 / 4] = stride;            /* SRC_YSTRIDE0 */
	v[0x038 / 4] = op | (1u << 31);   /* SSPP_SRC_OP_MODE: scaler enable */
	v[0x0b4 / 4] = 0;                 /* DECIMATION_CONFIG */
	v[0x200 / 4] = 0;                 /* VIG_OP_MODE: RGB, no CSC/PA */
	/* QSEED3 pixel extension: req_pixels = src size, LR/TB repeat/fetch 0. */
	for (uint32_t off = 0x100; off <= 0x120; off += 16) {
		v[(off + 0) / 4] = 0;         /* SW_PIX_EXT_Cn_LR */
		v[(off + 4) / 4] = 0;         /* SW_PIX_EXT_Cn_TB */
		v[(off + 8) / 4] = req;       /* SW_PIX_EXT_Cn_REQ_PIXELS */
	}
	/* QSEED3 scaler registers at VIG0+0xa00. */
	v[sb + 0x04 / 4] = op_mode;       /* SCALER_OP_MODE */
	v[sb + 0x0c / 4] = 0;             /* PHASE_INIT */
	v[sb + 0x10 / 4] = psx;           /* PHASE_STEP_Y_H */
	v[sb + 0x14 / 4] = psy;           /* PHASE_STEP_Y_V */
	v[sb + 0x18 / 4] = psx;           /* PHASE_STEP_UV_H */
	v[sb + 0x1c / 4] = psy;           /* PHASE_STEP_UV_V */
	v[sb + 0x20 / 4] = 0x03040304u;   /* PRELOAD: x=4 y=3 for both planes */
	v[sb + 0x40 / 4] = req;           /* SRC_SIZE_Y_RGB_A */
	v[sb + 0x44 / 4] = req;           /* SRC_SIZE_UV */
	v[sb + 0x48 / 4] = (dh << 16) | dw; /* DST_SIZE */
	v[sb + 0x4c / 4] = 0;             /* COEF_LUT_CTRL */
	__asm__ volatile("dsb sy" ::: "memory");
	IOLog("SWEET FB: mdp qseed3 %ux%u->%ux%u stride=%u psx=%x psy=%x op=%x sop=%x src=%x dst=%x preload=%x\n",
	    sw, sh, dw, dh, stride, psx, psy, v[sb + 0x04 / 4], v[0x038 / 4],
	    v[sb + 0x40 / 4], v[sb + 0x48 / 4], v[sb + 0x20 / 4]);
}

/* Two-layer MDP compositor: VIG1 stage BASE = static rainbow strip (1440x8
 * QSEED3-upscaled to 1440x2960), VIG0 stage 0 = UI source (QSEED3-upscaled
 * 1125x2436 -> 1440x2960) alpha-blended premultiplied over the background. */
static void
sweet_mdp_setup_layers(volatile uint32_t *mdp, volatile uint32_t *v0,
    volatile uint32_t *v1, volatile uint32_t *ctl, volatile uint32_t *lm,
    uint64_t bgPhys, uint32_t bgStride, uint32_t bgW, uint32_t bgH)
{
	uint32_t fmt0 = v0[0x030 / 4], pat0 = v0[0x034 / 4], op0 = v0[0x038 / 4];
	uint32_t clk0 = mdp[0x2ac / 4], clk1 = mdp[0x2b4 / 4];
	IOLog("SWEET FB: layers pre clk=%x/%x ctl=%x lm=%x/%x/%x/%x/%x v0fmt=%x v0op=%x v1fmt=%x v1op=%x\n",
	    clk0, clk1, ctl[0x000 / 4], lm[0x000 / 4], lm[0x004 / 4], lm[0x020 / 4],
	    lm[0x024 / 4], lm[0x028 / 4], fmt0, op0, v1[0x030 / 4], v1[0x038 / 4]);
	/* Force VIG1 client clock on (VIG1 force-on bit is bit0 of +0x2b4). */
	mdp[0x2b4 / 4] = clk1 | 1u;
	__asm__ volatile("dsb sy" ::: "memory");

	/* VIG1: static rainbow strip, QSEED3-upscaled to the panel size. */
	uint32_t sreq = (bgH << 16) | bgW;
	uint32_t dreq = (2960u << 16) | 1440u;
	v1[0x000 / 4] = sreq;
	v1[0x004 / 4] = sreq;
	v1[0x008 / 4] = 0;
	v1[0x00c / 4] = dreq;
	v1[0x010 / 4] = 0;
	v1[0x014 / 4] = (uint32_t)bgPhys;
	v1[0x024 / 4] = bgStride;
	v1[0x030 / 4] = fmt0;
	v1[0x034 / 4] = pat0;
	v1[0x038 / 4] = op0;
	v1[0x0b4 / 4] = 0;
	v1[0x200 / 4] = 0;
	__asm__ volatile("dsb sy" ::: "memory");
	sweet_mdp_program_scaler(v1, bgW, bgH, 1440u, 2960u, bgStride);
	/* Force VIG1 scaler to pure RGB bilinear (no alpha/blend). */
	v1[0xa04 / 4] = (3u << 16) | (1u << 14) | 1u;

	/* LM0: 1440x2960, stage0 enabled, blend premultiplied:
	 * OUT = SRC + BG * (1 - SRC_A). */
	lm[0x004 / 4] = dreq;
	lm[0x000 / 4] = (lm[0x000 / 4] & 1u) | 2u;
	lm[0x020 / 4] = 0x00000600u;
	lm[0x024 / 4] = 0x000000ffu;
	lm[0x028 / 4] = 0;
	/* CTL_LAYER0: VIG0 = STAGE_0 (2) in bits0..2, VIG1 = BASE (1) in bits3..5. */
	ctl[0x000 / 4] = 0x0000000au;
	ctl[0x040 / 4] = 0;
	ctl[0x070 / 4] = 0;
	__asm__ volatile("dsb sy" ::: "memory");
	ctl[SWEET_DQ_CTL_FLUSH / 4] = (1u << 0) | (1u << 1) | (1u << 6) | (1u << 17);
	__asm__ volatile("dsb sy" ::: "memory");
	IOLog("SWEET FB: layers done clk=%x/%x lm=%x/%x/%x/%x/%x cfg=%x/%x/%x cur0=%x cur1=%x lmcur=%x v1sop=%x v1ps=%x/%x\n",
	    mdp[0x2ac / 4], mdp[0x2b4 / 4], lm[0x000 / 4], lm[0x004 / 4], lm[0x020 / 4],
	    lm[0x024 / 4], lm[0x028 / 4], ctl[0x000 / 4], ctl[0x040 / 4], ctl[0x070 / 4],
	    v0[0x0a4 / 4], v1[0x0a4 / 4], lm[0x004 / 4], v1[0xa04 / 4],
	    v1[0xa10 / 4], v1[0xa14 / 4]);
}

/* One-shot diagnostic: find light rows in the layer-0 top band. */
static void
sweet_diag_top_light(const uint8_t *sb, uint32_t sw, uint32_t sh, uint32_t bpr)
{
	uint32_t lim = sh < 420 ? sh : 420;
	uint32_t logged = 0;
	int32_t best_y = -1, best_cnt = -1;
	uint32_t best_v = 0;
	for (uint32_t y = 0; y < lim; y++) {
		const uint32_t *r = (const uint32_t *)(sb + (uint64_t)y * bpr);
		int32_t tot = 0, light = 0;
		for (uint32_t x = 0; x < sw; x += 8) {
			uint32_t v = r[x];
			uint32_t rr = v & 0xff, gg = (v >> 8) & 0xff, bb = (v >> 16) & 0xff;
			uint32_t mn = rr < gg ? rr : gg;
			if (bb < mn) mn = bb;
			tot++;
			if (mn >= 160) light++;
		}
		if (light > best_cnt) { best_cnt = light; best_y = (int32_t)y; best_v = r[sw / 2]; }
		if (light * 2 >= tot && logged < 12) {
			logged++;
			uint32_t v = r[sw / 2];
			IOLog("SWEET FB: diag light row y=%u cnt=%d/%d mid=0x%x left=0x%x right=0x%x\n",
			    y, light, tot, v, r[8], r[sw - 8]);
		}
	}
	IOLog("SWEET FB: diag top best y=%d cnt=%d mid=0x%x\n", best_y, best_cnt, best_v);
}
#endif

static uint32_t sweet_fb_swaps_logged;
static uint32_t sweet_fb_flip_logged;
static uint64_t sweet_fb_swap_count;

/* Copy each enabled layer's surface into the panel memory (no scaling). */
/*
 * A swap only records the frame: copying 10 MB into the panel on every
 * swap (backboardd presents at 60 Hz) took the whole CPU. The vsync timer
 * shows the latest frame every fFlushTicks ticks (boot-arg sweetfb_hz,
 * default 10 Hz).
 */
void
AppleCLCD::swap(const uint8_t *rec)
{
	IOLockLock(fLock);
	memcpy(fPending, rec, SWEET_FB_SWAP_REC_SIZE);
	fDirty = true;
	uint64_t now = mach_absolute_time();
	bool copyNow;
#if defined(DREAMQLTE)
	if (fSyncPresent) {
		/* Sync path: read the surface now, before CoreAnimation can reuse it. */
		fDirty = false;
		copyNow = !fPowerOff;
		if (copyNow) {
			fLastPresent = now;
		}
	} else
#endif
	{
		copyNow = !fPowerOff && now - fLastPresent >= fMinGap;
		if (copyNow) {
			fDirty = false;
			fLastPresent = now;
		}
	}
	IOLockUnlock(fLock);
	if (copyNow) {
		present(rec);
	}
	if ((++sweet_fb_swap_count % 1000) == 0) {
		IOLog("SWEET FB: %llu swaps\n", sweet_fb_swap_count);
	}
}

void
AppleCLCD::present(const uint8_t *rec)
{
	uint32_t mask = get32(rec, 0x104);
	IOLockLock(fPresentLock);
#if defined(DREAMLTE)
	sweet_fb_wait_frame_done();
#endif
#if defined(DREAMQLTE)
	uint64_t present_t0 = mach_absolute_time();
	uint64_t prof_fill = 0, prof_scale = 0, prof_clean = 0, prof_flip = 0, tp0;
	uint64_t directPhys = 0;
	uint32_t directStride = 0;
	uint32_t pick_cur = 0;
	if (fFlipOk && fFlipPending && (fVsyncOk || fProgLineOk)) {
		/* Previous flip latches at a frame boundary; the old front is then free. */
		waitFrameBoundary();
		fFlipPending = false;
	} else if (!fFlipOk) {
		/* Single buffer fallback: start the copy right at a frame boundary. */
		waitNextVsync();
	}
	uint64_t present_t1 = mach_absolute_time();
#endif
	uintptr_t dstPixels = fPixels;
#if defined(DREAMQLTE)
	int pickSlot = 0;
	if (fFlipOk) {
		uint32_t cur = fMdpVig0[SWEET_DQ_VIG0_CUR_SRC0 / 4];
		uint32_t pend = (uint32_t)fPendingPhys;
		pick_cur = cur;
		if (fHwScale) {
			/* slot1 is the single fallback copy scratch; slots 0/2 are
			 * zero-copy surface pool chunks. */
			dstPixels = fBackPixels;
		} else {
			pickSlot = -1;
			for (int k = 0; k < 3; k++) {
				int i = (fNextBuf + k) % 3;
				if (fBufPix[i] == 0) continue;
				uint32_t ph = (uint32_t)fBufPhys[i];
				if (ph == cur) continue;
				if (pend != 0 && pend != cur && ph == pend) continue;
				pickSlot = i;
				break;
			}
			if (pickSlot < 0) pickSlot = fNextBuf;
			dstPixels = fBufPix[pickSlot];
		}
	}
#endif


	if (!fConsolePaused) {
		int quiet = 0;
		fConsolePaused = true;
#if defined(ARM64_BOARD_CONFIG_A5XELTE)
		if (PE_parse_boot_argn("a5fb_noconsole", &quiet, sizeof(quiet)) && quiet != 0) {
#else
		if (PE_parse_boot_argn("sweetfb_noconsole", &quiet, sizeof(quiet)) && quiet != 0) {
#endif
			/* Not PE_initialize_console(kPEDisableScreen): its console switch
			 * writes the read-only-late cons_ops_index and panics. */
			sweet_console_muted = 1;
			/* Wipe boot console/probe residue in panel margins outside the
			 * centered logical canvas; CoreAnimation owns the inner rect. */
			int32_t mx = ((int32_t)fWidth - (int32_t)fLogicalW) / 2;
			int32_t my = ((int32_t)fHeight - (int32_t)fLogicalH) / 2;
			if (mx < 0) mx = 0;
			if (my < 0) my = 0;
			if (!fHwScale && (mx > 0 || my > 0)) {
				for (uint32_t y = 0; y < fHeight; y++) {
					volatile uint32_t *row = (volatile uint32_t *)(dstPixels + (uint64_t)y * fRowBytes);
					if (y < (uint32_t)my || y >= (uint32_t)(my + (int32_t)fLogicalH)) {
						for (uint32_t x = 0; x < fWidth; x++) row[x] = 0;
					} else if (mx > 0) {
						for (int32_t x = 0; x < mx; x++) row[x] = 0;
						for (int32_t x = mx + (int32_t)fLogicalW; x < (int32_t)fWidth; x++) row[x] = 0;
					}
				}
				__asm__ volatile("dsb sy" ::: "memory");
			}
		}
	}

	for (uint32_t layer = 0; layer < SWEET_FB_LAYERS; layer++) {
		uint32_t id = get32(rec, 0x54 + 4 * layer);
		const uint8_t *a = rec + 0x64 + 16 * layer;
		const uint8_t *b = rec + 0xc4 + 16 * layer;
		int32_t sx = (int32_t)get32(a, 0), sy = (int32_t)get32(a, 4);
		int32_t dx = (int32_t)get32(b, 0), dy = (int32_t)get32(b, 4);
		int32_t w = (int32_t)get32(b, 8), h = (int32_t)get32(b, 12);

		if (!(mask & (1u << layer)) || id == 0) {
			continue;
		}
		SweetSurface *s = sweet_surface_copy(id);
		if (sweet_fb_swaps_logged < 16) {
			sweet_fb_swaps_logged++;
			IOLog("SWEET FB: swap %u layer %u surface %u %ux%u fmt 0x%x bpr %u a %d,%d %ux%u b %d,%d %dx%d\n",
			    get32(rec, 0x50), layer, id, s ? s->width : 0, s ? s->height : 0,
			    s ? s->pixelFormat : 0, s ? s->bytesPerRow : 0, sx, sy, get32(a, 8),
			    get32(a, 12), dx, dy, w, h);
		}
		if (s == NULL || s == fSurface) {
			OSSafeReleaseNULL(s);
			continue;
		}
		uintptr_t src = s->kernelAddress();
		uint32_t bpe = s->bytesPerElement ? s->bytesPerElement : 4;
		if (w <= 0 || h <= 0) {
			w = (int32_t)s->width;
			h = (int32_t)s->height;
		}
#if defined(DREAMQLTE)
		bool full_frame = (sx == 0 && sy == 0 && dx == 0 && dy == 0 &&
		    w == (int32_t)fLogicalW && h == (int32_t)fLogicalH);
		bool skip_black = false;
		bool white_rows[SWEET_WHITE_ROW_MAX];
		memset(white_rows, 0, sizeof(white_rows));
		if (full_frame && layer == 0 && src != 0 && bpe == 4 && s->bytesPerRow > 0) {
			skip_black = true;
			tp0 = mach_absolute_time();
			if (fHwScale) {
				(void)0; /* merged compose loop writes every logical pixel */
			} else {
				sweet_fill_testbg(dstPixels, fWidth, fHeight, fRowBytes, fPresentCount);
			}
			prof_fill += mach_absolute_time() - tp0;
			const uint8_t *sb = (const uint8_t *)(src + s->offset);
			if ((fPresentCount % 60) == 0) {
				sweet_diag_top_light(sb, s->width, s->height, s->bytesPerRow);
			}
			/* Near-white row scan only fed the old software-scale path. */
			if (!fHwScale) {
				int32_t wh = (int32_t)s->height;
				if (wh > SWEET_WHITE_ROW_MAX) wh = SWEET_WHITE_ROW_MAX;
				for (int32_t yy = 0; yy < wh; yy++) {
					const uint32_t *sr = (const uint32_t *)(sb + (uint64_t)yy * s->bytesPerRow);
					uint32_t tot = 0, nw = 0;
					for (int32_t xx = 0; xx < (int32_t)s->width; xx += 16) {
						tot++;
						if (sweet_is_glyph_white(sr[xx])) nw++;
					}
					if (tot > 0 && nw * 10 >= tot * 9) {
						white_rows[yy] = true;
					}
				}
			}
		}
		bool scale_to_panel = (fHwScale || fLogicalW != fWidth || fLogicalH != fHeight);
		if (scale_to_panel) {
			if (sx < 0) {
				dx -= sx;
				w += sx;
				sx = 0;
			}
			if (sy < 0) {
				dy -= sy;
				h += sy;
				sy = 0;
			}
			if (w > (int32_t)s->width - sx) {
				w = (int32_t)s->width - sx;
			}
			if (h > (int32_t)s->height - sy) {
				h = (int32_t)s->height - sy;
			}
			if (dx < 0) {
				sx -= dx;
				w += dx;
				dx = 0;
			}
			if (dy < 0) {
				sy -= dy;
				h += dy;
				dy = 0;
			}
			if (w > (int32_t)fLogicalW - dx) {
				w = (int32_t)fLogicalW - dx;
			}
			if (h > (int32_t)fLogicalH - dy) {
				h = (int32_t)fLogicalH - dy;
			}
		} else
#endif
		{
			if (sx < 0 || sy < 0) {
				sx = sy = 0;
			}
			if (dx < 0 || dy < 0) {
				dx = dy = 0;
			}
			/* Logical (presented) display coordinates -> panel coordinates. */
			dx -= fOffX;
			dy -= fOffY;
			if (dx < 0) {
				sx -= dx;
				w += dx;
				dx = 0;
			}
			if (dy < 0) {
				sy -= dy;
				h += dy;
				dy = 0;
			}
			if (w > (int32_t)s->width - sx) {
				w = (int32_t)s->width - sx;
			}
			if (h > (int32_t)s->height - sy) {
				h = (int32_t)s->height - sy;
			}
			if (w > (int32_t)fWidth - dx) {
				w = (int32_t)fWidth - dx;
			}
			if (h > (int32_t)fHeight - dy) {
				h = (int32_t)fHeight - dy;
			}
		}
		if (w > 0 && h > 0) {
			uint64_t last = (uint64_t)s->offset + (uint64_t)(sy + h - 1) * s->bytesPerRow +
			    (uint64_t)(sx + w) * 4;
			if (s->elementWidth != 1 || s->elementHeight != 1 ||
			    s->memory == NULL || last > s->memory->getLength()) {
				src = 0;
			}
		} else {
			src = 0;
		}
		tp0 = 0;
		if (src != 0 && bpe == 4) {
			tp0 = mach_absolute_time();
#if defined(DREAMQLTE)
			if (fHwScale) {
				/* Hardware compositor: VIG0/QSEED3 scales UI and LM0 alpha-blends
				 * it over VIG1's rainbow background.  If the surface is physically
				 * contiguous, scan it directly (zero copy); otherwise copy the raw
				 * premultiplied surface into a panel buffer and let LM0 blend. */
				const uint8_t *sbase = (const uint8_t *)(src + s->offset);
				uint64_t spa = s->physicalAddress();
				if (skip_black && layer == 0 && spa != 0 &&
				    sx == 0 && sy == 0 && dx == 0 && dy == 0 &&
				    w == (int32_t)fLogicalW && h == (int32_t)fLogicalH &&
				    s->bytesPerRow >= (uint32_t)fLogicalW * 4u) {
					uint32_t crop = s->height > SWEET_DQ_TOP_CROP ?
					    SWEET_DQ_TOP_CROP : 0;
					directPhys = spa + s->offset +
					    (uint64_t)crop * s->bytesPerRow;
					directStride = s->bytesPerRow;
					tp0 = mach_absolute_time();
					CleanPoC_DcacheRegion((uintptr_t)(sbase +
					    (uint64_t)crop * s->bytesPerRow),
					    (size_t)s->bytesPerRow * (s->height - crop));
					prof_clean += mach_absolute_time() - tp0;
				} else {
					int32_t scrop = (skip_black && layer == 0 &&
					    h > (int32_t)SWEET_DQ_TOP_CROP) ? (int32_t)SWEET_DQ_TOP_CROP : 0;
					for (int32_t y = 0; y < h - scrop; y++) {
						memcpy((void *)(dstPixels + (uint64_t)(dy + y) * fMdpSrcStride +
						    (uint64_t)dx * 4),
						    (const void *)(sbase + (uint64_t)(sy + y + scrop) * s->bytesPerRow +
						    (uint64_t)sx * 4), (size_t)w * 4);
					}
					__asm__ volatile("dsb sy" ::: "memory");
				}
			} else if (scale_to_panel) {
				int32_t x0 = (int32_t)((int64_t)dx * fWidth / fLogicalW);
				int32_t y0 = (int32_t)((int64_t)dy * fHeight / fLogicalH);
				int32_t x1 = (int32_t)((int64_t)(dx + w) * fWidth / fLogicalW);
				int32_t y1 = (int32_t)((int64_t)(dy + h) * fHeight / fLogicalH);
				if (x0 < 0) x0 = 0;
				if (y0 < 0) y0 = 0;
				if (x1 > (int32_t)fWidth) x1 = (int32_t)fWidth;
				if (y1 > (int32_t)fHeight) y1 = (int32_t)fHeight;
				int32_t dw = x1 - x0, dh = y1 - y0;
				if (dw > 0 && dh > 0) {
					uint32_t xstep = (uint32_t)(((uint64_t)w << 16) / (uint32_t)dw);
					uint32_t ystep = (uint32_t)(((uint64_t)h << 16) / (uint32_t)dh);
					uint32_t ypos = ystep / 2;
					if (sx == 0 && x0 == 0 && (dw % 32) == 0 &&
					    (uint64_t)w * 32 == (uint64_t)dw * 25) {
						int32_t blocks = dw / 32;
						const uint8_t *sbase = (const uint8_t *)(src + s->offset);
						for (int32_t yy = 0; yy < dh; yy++) {
							int32_t syi = (int32_t)(ypos >> 16);
							if (syi >= h) syi = h - 1;
							ypos += ystep;
							if (skip_black && syi < SWEET_WHITE_ROW_MAX && white_rows[syi]) {
								continue;
							}
							const uint32_t *srow = (const uint32_t *)(sbase +
							    (uint64_t)(sy + syi) * s->bytesPerRow);
							uint32_t *drow = (uint32_t *)(dstPixels +
							    (uint64_t)(y0 + yy) * fRowBytes);
							if (skip_black) {
								if (sy + syi < SWEET_BG_TOP_ROWS) {
									for (int32_t bx = 0; bx < blocks; bx++) {
										sweet_scale32_t<2>(srow + bx * 25, drow + bx * 32);
									}
								} else {
									for (int32_t bx = 0; bx < blocks; bx++) {
										sweet_scale32_skip_black(srow + bx * 25, drow + bx * 32);
									}
								}
							} else {
								for (int32_t bx = 0; bx < blocks; bx++) {
									sweet_scale32_t<0>(srow + bx * 25, drow + bx * 32);
								}
							}
						}
					} else {
						for (int32_t yy = 0; yy < dh; yy++) {
							int32_t syi = (int32_t)(ypos >> 16);
							if (syi >= h) syi = h - 1;
							ypos += ystep;
							if (skip_black && syi < SWEET_WHITE_ROW_MAX && white_rows[syi]) {
								continue;
							}
							bool top = skip_black && (sy + syi < SWEET_BG_TOP_ROWS);
							const uint32_t *srow = (const uint32_t *)(src + s->offset +
							    (uint64_t)(sy + syi) * s->bytesPerRow + (uint64_t)sx * 4);
							uint32_t *drow = (uint32_t *)(dstPixels +
							    (uint64_t)(y0 + yy) * fRowBytes + (uint64_t)x0 * 4);
							uint32_t xpos = xstep / 2;
							for (int32_t xx = 0; xx < dw; xx++) {
								int32_t sxi = (int32_t)(xpos >> 16);
								if (sxi >= w) sxi = w - 1;
								uint32_t v = srow[sxi];
								if (!skip_black || !(top ? sweet_is_bg_top(v) : sweet_is_bg_pure(v))) {
									drow[xx] = v;
								}
								xpos += xstep;
							}
						}
					}
					__asm__ volatile("dsb sy" ::: "memory");
				}
			} else
#endif
			{
				for (int32_t y = 0; y < h; y++) {
					memcpy((void *)(dstPixels + (uint64_t)(dy + y) * fRowBytes + (uint64_t)dx * 4),
					    (const void *)(src + s->offset + (uint64_t)(sy + y) * s->bytesPerRow + (uint64_t)sx * 4),
					    (size_t)w * 4);
				}
				__asm__ volatile("dsb sy" ::: "memory");
			}
		}
		if (tp0 != 0) prof_scale += mach_absolute_time() - tp0;
		s->release();
	}
#if defined(DREAMQLTE)
	if (fCachedPixels && directPhys == 0) {
		/* Cached stores -> PoC so MDP scanout sees the finished frame. */
		tp0 = mach_absolute_time();
		size_t cleanLen = fHwScale ? (size_t)fMdpSrcStride * fLogicalH
		    : (size_t)fHeight * fRowBytes;
		CleanPoC_DcacheRegion(dstPixels, cleanLen);
		prof_clean += mach_absolute_time() - tp0;
	}
	if (fFlipOk) {
		/* Stores are drained; hand the new buffer to VIG0. Linux commits a
		 * pipe address change with VIG0(bit0) | LM0(bit6) | CTL(bit17). */
		tp0 = mach_absolute_time();
		if (fHwScale && !fMdpLayers && fMdpVig1 != NULL && fMdpLm0 != NULL && fBgPixels != 0) {
			static const uint32_t bpal[8] = {
				0xffe53935u, 0xfffb8c00u, 0xfffdd835u, 0xff43a047u,
				0xff00acc1u, 0xff3949abu, 0xff8e24aau, 0xffd81b60u
			};
			for (uint32_t gy = 0; gy < SWEET_DQ_BG_ROWS; gy++) {
				uint32_t *gr = (uint32_t *)(fBgPixels + (uint64_t)gy * SWEET_DQ_BG_STRIDE);
				uint32_t c = bpal[(gy * 8u / SWEET_DQ_BG_ROWS) & 7u];
				for (uint32_t gx = 0; gx < 1440u; gx++) gr[gx] = c;
			}
			CleanPoC_DcacheRegion(fBgPixels, (size_t)SWEET_DQ_BG_ROWS * SWEET_DQ_BG_STRIDE);
			sweet_mdp_setup_layers(fMdpBase, fMdpVig0, fMdpVig1, fMdpCtl0,
			    fMdpLm0, fBgPhys, SWEET_DQ_BG_STRIDE, 1440u, SWEET_DQ_BG_ROWS);
			fMdpLayers = true;
		}
		if (fHwScale && !fScalerReady) {
			sweet_mdp_program_scaler(fMdpVig0, fLogicalW, fLogicalH - SWEET_DQ_TOP_CROP,
			    fWidth, fHeight, fMdpSrcStride);
			fMdpVig0[0xa04 / 4] = (3u << 16) | (1u << 14) | (1u << 10) | (1u << 30) | 1u;
			fScalerReady = true;
		}
		uint32_t newPhys = directPhys != 0 ? (uint32_t)directPhys :
		    (uint32_t)(fHwScale ? fBackPhys : fBufPhys[pickSlot]);
		if (fHwScale) {
			uint32_t st = directPhys != 0 ? directStride : fMdpSrcStride;
			if (fMdpVig0[0x024 / 4] != st) fMdpVig0[0x024 / 4] = st;
		}
		fMdpVig0[SWEET_DQ_VIG0_SRC0 / 4] = newPhys;
		__asm__ volatile("dsb sy" ::: "memory");
		fMdpCtl0[SWEET_DQ_CTL_FLUSH / 4] = (1u << 0) | (1u << 6) | (1u << 17);
		__asm__ volatile("dsb sy" ::: "memory");
		uint32_t curAfter = fMdpVig0[SWEET_DQ_VIG0_CUR_SRC0 / 4];
		prof_flip += mach_absolute_time() - tp0;
		if (sweet_fb_flip_logged < 10) {
			sweet_fb_flip_logged++;
			uint32_t srb = fMdpVig0[SWEET_DQ_VIG0_SRC0 / 4];
			uint32_t frb = fMdpCtl0[SWEET_DQ_CTL_FLUSH / 4];
			uint32_t st = fMdpBase != NULL ? fMdpBase[SWEET_DQ_MDP_INTR_STATUS / 4] : 0;
			IOLog("SWEET FB: flip %u -> 0x%x pick=%d cur=%x/%x src0rb=0x%x flushrb=0x%x st=0x%x hw=%d stride=%u q=%x cd=%x\n",
			    sweet_fb_flip_logged, newPhys, pickSlot, pick_cur, curAfter, srb, frb, st,
			    fHwScale, fMdpSrcStride, fMdpVig0[0xa00 / 4], fMdpVig0[0xa04 / 4]);
		}
		/* Arm VSYNC detection for the latch of this flip (if hardware tick exists). */
		if (fMdpBase != NULL && fVsyncMask != 0) {
			fMdpBase[SWEET_DQ_MDP_INTR_CLEAR / 4] = fVsyncMask;
		} else if (fProgLineOk && fIntfBase != NULL) {
			volatile uint32_t *ib = fIntfBase + fVsyncIntf * (SWEET_DQ_INTF_BLOCK / 4);
			ib[0x1c8 / 4] = SWEET_DQ_INTF_PROG_LINE;
		}
		/* Never overwrite the buffer currently scanned out (CURRENT_SRC0_ADDR)
		 * nor the last unconfirmed flip target; pick next slot dynamically. */
		fPendingPhys = fBufPhys[pickSlot];
		fNextBuf = (pickSlot + 1) % 3;
		fFlipPending = true;
	}
	uint64_t present_end = mach_absolute_time();
	fPresentCount++;
	if (fPresentCount <= 5 || (fPresentCount % 30) == 0) {
		uint64_t wait_ns = 0, copy_ns = 0, fill_ns = 0, scale_ns = 0, clean_ns = 0, flip_ns = 0;
		absolutetime_to_nanoseconds(present_t1 - present_t0, &wait_ns);
		absolutetime_to_nanoseconds(present_end - present_t1, &copy_ns);
		absolutetime_to_nanoseconds(prof_fill, &fill_ns);
		absolutetime_to_nanoseconds(prof_scale, &scale_ns);
		absolutetime_to_nanoseconds(prof_clean, &clean_ns);
		absolutetime_to_nanoseconds(prof_flip, &flip_ns);
		IOLog("SWEET FB: present %u flip=%d vsync=%d mask=%x pline=%d wait=%llu us copy=%llu us fill=%llu scale=%llu clean=%llu flipx=%llu us cur1=%x cfg=%x lm=%x\n",
		    fPresentCount, fFlipOk, fVsyncOk, fVsyncMask, fProgLineOk, wait_ns / 1000, copy_ns / 1000,
		    fill_ns / 1000, scale_ns / 1000, clean_ns / 1000, flip_ns / 1000,
		    fMdpVig1 ? fMdpVig1[0xa4 / 4] : 0, fMdpCtl0 ? fMdpCtl0[0] : 0,
		    fMdpLm0 ? fMdpLm0[0] : 0);
	}
#endif
	IOLockUnlock(fPresentLock);
}

bool
IOMobileFramebufferUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type)) {
		return false;
	}
	fTask = owningTask;
	return true;
}

bool
IOMobileFramebufferUserClient::start(IOService *provider)
{
	fFB = OSDynamicCast(AppleCLCD, provider);
	if (fFB == NULL || !IOUserClient::start(provider)) {
		return false;
	}
	fFB->addClient(this);
	return true;
}

IOReturn
IOMobileFramebufferUserClient::clientClose(void)
{
	if (fFB != NULL) {
		fFB->removeClient(this);
		IOLockLock(fFB->fLock);
		mach_port_t old = fPort;
		fPort = MACH_PORT_NULL;
		IOLockUnlock(fFB->fLock);
		if (old != MACH_PORT_NULL) {
			releaseNotificationPort(old);
		}
	}
	terminate();
	return kIOReturnSuccess;
}

IOReturn
IOMobileFramebufferUserClient::registerNotificationPort(mach_port_t port, __unused UInt32 type,
    __unused io_user_reference_t refCon)
{
	mach_port_t old;
	IOLockLock(fFB->fLock);
	old = fPort;
	fPort = port;
	IOLockUnlock(fFB->fLock);
	if (old != MACH_PORT_NULL) {
		releaseNotificationPort(old);
	}
	return kIOReturnSuccess;
}

/* Called with the framebuffer lock held. */
void
IOMobileFramebufferUserClient::notify(uint32_t type, const uint64_t *values, uint32_t count)
{
	OSAsyncReference64 ref;

	if (type >= SWEET_FB_NOTIFY_TYPES || fFunc[type] == 0 || fPort == MACH_PORT_NULL) {
		return;
	}
	bzero(ref, sizeof(ref));
	setAsyncReference64(ref, fPort, (mach_vm_address_t)fFunc[type], fRefcon[type], fTask);
	sendAsyncResult64WithOptions(ref, kIOReturnSuccess, (io_user_reference_t *)values, count,
	    kIOUserNotifyOptionCanDrop);
}

static uint64_t sweet_fb_logged;        /* selectors already logged (< 64) */

IOReturn
IOMobileFramebufferUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    __unused IOExternalMethodDispatch *dispatch, __unused OSObject *target,
    __unused void *reference)
{
	IOReturn ret = kIOReturnSuccess;
	uint64_t out[2] = { 0, 0 };
	uint32_t outCount = 0;

	switch (selector) {
	case kSweetFBGetLayerDefaultSurface:
		out[0] = sweet_surface_port_in_task(fFB->fSurface, fTask);
		outCount = 1;
		break;
	case kSweetFBSwapBegin:
		IOLockLock(fFB->fLock);
		out[0] = ++fFB->fSwapID;
		IOLockUnlock(fFB->fLock);
		outCount = 1;
		break;
	case kSweetFBSwapEnd: {
		uint8_t rec[SWEET_FB_SWAP_REC_SIZE];
		if (args->structureInputDescriptor != NULL ||
		    args->structureInputSize < SWEET_FB_SWAP_REC_SIZE) {
			ret = kIOReturnBadArgument;
			break;
		}
		memcpy(rec, args->structureInput, sizeof(rec));
		fFB->swap(rec);
		break;
	}
	case kSweetFBGetID:
		out[0] = 0;
		outCount = 1;
		break;
	case kSweetFBGetDisplaySize:
		out[0] = fFB->fLogicalW;
		out[1] = fFB->fLogicalH;
		outCount = 2;
		break;
	case kSweetFBIsMainDisplay:
		out[0] = 1;
		outCount = 1;
		break;
	case kSweetFBGetDotPitch:
		out[0] = SWEET_FB_DOT_PITCH;
		outCount = 1;
		break;
	case kSweetFBNotifications:
		if (args->scalarInputCount >= 3 && args->scalarInput[2] < SWEET_FB_NOTIFY_TYPES) {
			uint32_t type = (uint32_t)args->scalarInput[2];
			IOLockLock(fFB->fLock);
			fFunc[type] = args->scalarInput[0];
			fRefcon[type] = args->scalarInput[1];
			IOLockUnlock(fFB->fLock);
			char name[32];
			proc_selfname(name, sizeof(name));
			IOLog("SWEET FB: %s notifications type %u %s\n", name, type,
			    args->scalarInput[0] ? "on" : "off");
		}
		break;
	case kSweetFBRequestPowerChange:
		if (args->scalarInputCount >= 1) {
			bool off = args->scalarInput[0] == 0;
#if defined(ARM64_BOARD_CONFIG_A5XELTE)
			int keep_on = 0;
			if (off && PE_parse_boot_argn("a5fb_keep_on", &keep_on, sizeof(keep_on)) && keep_on) {
				IOLog("A5XELTE FB: display-off request ignored (a5fb_keep_on)\n");
				break;
			}
#endif
			IOLockLock(fFB->fLock);
			if (off != fFB->fPowerOff) {
				fFB->fPowerOff = off;
				fFB->fFadeStep = 0;
				fFB->fDirty = true;     /* on: redraw the latest frame */
			}
			IOLockUnlock(fFB->fLock);
			IOLog("SWEET FB: display %s\n", off ? "off" : "on");
		}
		break;
	case kSweetFBSwapWait:
	default:
		break;
	}

	for (uint32_t i = 0; i < args->scalarOutputCount; i++) {
		args->scalarOutput[i] = i < outCount ? out[i] : 0;
	}
	if (args->structureOutputDescriptor == NULL && args->structureOutput != NULL) {
		bzero(args->structureOutput, args->structureOutputSize);
	}
	if (selector >= 64 || !(sweet_fb_logged & (1ULL << selector))) {
		if (selector < 64) {
			sweet_fb_logged |= 1ULL << selector;
		}
		char name[32];
		proc_selfname(name, sizeof(name));
		IOLog("SWEET FB: %s sel %u in %u/%u out %u/%u -> 0x%x\n", name, selector,
		    args->scalarInputCount, args->structureInputSize,
		    args->scalarOutputCount, args->structureOutputSize, ret);
	}
	return ret;
}
#endif /* SWEET || A5XELTE */
