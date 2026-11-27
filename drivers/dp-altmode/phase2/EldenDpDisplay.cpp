/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8750P (TB322FC / elden) External DisplayPort IOMobileFramebufferLegacy Subclass (Phase 2B)
 * for iPadOS 27.2.1 (24B156).
 *
 * Key architectural properties:
 *   1. Subclasses stock IOMobileFramebufferLegacy via the exact 24B156 PAC ABI header
 *      (OriginalLegacyFramebufferABI.h generated from legacy-display-24B156.json: 379/379 PAC slots).
 *   2. `isMainDisplay()` (slot 186) returns `false` — WindowServer / QuartzCore recognizes this
 *      as an EXTERNAL DisplayPort monitor alongside the internal panel (NativeLegacyDisplay).
 *   3. Publishes SDR 8-bit BGRA properties (`IOMFBSupportsICC = false`, `SupportsPQEOTF = false`,
 *      `IOMFBNumLayers = { MaxNumLayers = 1 }`, `Transport = DisplayPort`) so QuartzCore renders
 *      single-layer BGRA8888 directly scannable by DPU 12.0 VIG2(/VIG3) -> LM2(/LM3) -> INTF_0.
 *   4. Hardware VSYNC bit 25 callback calls `native_legacy_vsync_notify()` with exact frame interval.
 *   5. Late-registered object: `__DATA,__mod_init_func` stripped via llvm-objcopy; ctor invoked
 *      explicitly between OSMetaClass::preModLoad / postModLoad only when elden-dp >= 4.
 */
#include "OriginalLegacyFramebufferABI.h"
#include "EldenDpDisplay.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOWorkLoop.h>
#include <kern/clock.h>
#include <kern/debug.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <mach/kmod.h>
#include <stdint.h>
#include <string.h>

extern kmod_info_t g_kernel_kmod_info;

/* Stock 24B156 bindings provided by original-bindings.S / original-addresses.S (shared with
 * libNativeLegacyDisplay.late.a — ZERO duplicate symbols when linked together!). */
extern "C" {
void elden_dp_display_static_init(void) __asm__("__GLOBAL__sub_I_EldenDpDisplay.cpp");
IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *);
uint64_t native_legacy_surface_width(OSObject *);
uint64_t native_legacy_surface_height(OSObject *);
uint64_t native_legacy_surface_stride(OSObject *);
uint32_t native_legacy_surface_format(OSObject *);
uint32_t native_legacy_surface_planes(OSObject *);
void native_legacy_vsync_notify(void *display, uint64_t timestamp, uint64_t continuousTime, uint64_t interval);
bool native_legacy_set_refresh_properties(void *display);
}

namespace {

static constexpr uint32_t kFormatBGRA    = 0x42475241u; /* 'BGRA' */
static constexpr uint32_t kFormatCompBGA = 0x26424741u; /* '&BGA' */

static inline bool isScanoutBgra(uint32_t fmt, uint32_t planes)
{
    return (fmt == kFormatBGRA && planes == 0u) || (fmt == kFormatCompBGA && planes <= 1u);
}

static uint64_t intervalTicksForHz(uint32_t hz)
{
    if (hz == 0u) hz = 60u;
    uint64_t ticks = 0;
    const uint64_t ns = 1000000000ULL / (uint64_t)hz;
    nanoseconds_to_absolutetime(ns, &ticks);
    return ticks ? ticks : 1ULL;
}

static bool setDictBool(OSDictionary *dict, const char *key, bool val)
{
    return dict && dict->setObject(key, val ? kOSBooleanTrue : kOSBooleanFalse);
}

static bool setDictU32(OSDictionary *dict, const char *key, uint32_t val)
{
    if (!dict) return false;
    OSNumber *n = OSNumber::withNumber((unsigned long long)val, 32);
    const bool ok = n && dict->setObject(key, n);
    OSSafeReleaseNULL(n);
    return ok;
}

static bool setDictStr(OSDictionary *dict, const char *key, const char *val)
{
    if (!dict) return false;
    OSString *s = OSString::withCString(val);
    const bool ok = s && dict->setObject(key, s);
    OSSafeReleaseNULL(s);
    return ok;
}

} // namespace

class EldenDpDisplay : public IOMobileFramebufferLegacy {
    OSDeclareDefaultStructors(EldenDpDisplay)

    EldenDpDisplayConfig    cfg_ = {};
    EldenDpDisplayCallbacks cbs_ = {};
    bool                    hwStarted_ = false;
    bool                    vsyncEnabled_ = false;
    bool                    inFlight_ = false;
    uint32_t                flipsSubmitted_ = 0u;
    uint32_t                swapsValidated_ = 0u;
    uint32_t                swapsRejected_ = 0u;
    uint32_t                swapsCompleted_ = 0u;
    uint32_t                vsyncsDelivered_ = 0u;

    bool hasVsyncClients() const
    {
        uint32_t clients = 0u;
        memcpy(&clients, reinterpret_cast<const unsigned char *>(this) + kLegacyVsyncClients, sizeof(clients));
        return clients != 0u;
    }

    void syncVsyncIrqState()
    {
        const bool want = hwStarted_ && hasVsyncClients();
        if (want != vsyncEnabled_ && cbs_.set_vsync_irq) {
            if (cbs_.set_vsync_irq(cbs_.ctx, want) == 0) {
                vsyncEnabled_ = want;
            }
        }
    }

    void publishExternalProperties()
    {
        /* Force SDR 8-bit single-layer BGRA so QuartzCore never forces FP16 RGhA or multi-layer detach. */
        setProperty("IOMFBSupportsICC", kOSBooleanFalse);
        setProperty("SupportsPQEOTF", kOSBooleanFalse);
        setProperty("ExternalDisplay", kOSBooleanTrue);

        if (OSDictionary *layers = OSDictionary::withCapacity(2)) {
            (void)setDictU32(layers, "MaxNumLayers", 1u);
            (void)setDictU32(layers, "MaxNumHardwareLayers", 1u);
            setProperty("IOMFBNumLayers", layers);
            layers->release();
        }
        if (OSDictionary *transport = OSDictionary::withCapacity(2)) {
            (void)setDictStr(transport, "Upstream", "DisplayPort");
            (void)setDictStr(transport, "Downstream", "DisplayPort");
            setProperty("Transport", transport);
            transport->release();
        }
        if (OSDictionary *dpInfo = OSDictionary::withCapacity(3)) {
            (void)setDictU32(dpInfo, "Width", cfg_.width);
            (void)setDictU32(dpInfo, "Height", cfg_.height);
            (void)setDictU32(dpInfo, "RefreshHz", cfg_.refresh_hz);
            (void)setDictBool(dpInfo, "MainDisplay", false);
            setProperty("EldenDpMode", dpInfo);
            dpInfo->release();
        }
    }

public:
    void configure(const EldenDpDisplayConfig &cfg, const EldenDpDisplayCallbacks &cbs)
    {
        cfg_ = cfg;
        cbs_ = cbs;
        if (cfg_.refresh_hz == 0u) cfg_.refresh_hz = 60u;
        if (cfg_.dot_pitch_dpi == 0u) cfg_.dot_pitch_dpi = 110u;
    }

    void updateMode(uint32_t width, uint32_t height, uint32_t refresh_hz)
    {
        if (width == 0u || height == 0u) return;
        cfg_.width      = width;
        cfg_.height     = height;
        cfg_.refresh_hz = refresh_hz ? refresh_hz : 60u;
        installBootDimensions(cfg_.width, cfg_.height);
        publishExternalProperties();
        if (hwStarted_) {
            (void)native_legacy_set_refresh_properties(this);
        }
    }

    void deliverVsync(uint64_t timestamp, uint64_t continuous_time)
    {
        if (!hwStarted_) return;
        syncVsyncIrqState();
        if (!hasVsyncClients()) return;
        const uint64_t interval = intervalTicksForHz(cfg_.refresh_hz);
        native_legacy_vsync_notify(this, timestamp, continuous_time, interval);
        ++vsyncsDelivered_;
    }

    void copyStats(EldenDpDisplayStats *out) const
    {
        if (!out) return;
        out->flips_submitted = flipsSubmitted_;
        out->swaps_validated = swapsValidated_;
        out->swaps_rejected  = swapsRejected_;
        out->swaps_completed = swapsCompleted_;
        out->vsyncs_delivered = vsyncsDelivered_;
        out->width           = cfg_.width;
        out->height          = cfg_.height;
        out->refresh_hz      = cfg_.refresh_hz;
        out->published       = hwStarted_;
        out->connected       = hwStarted_;
    }

    /* ---------------- IOMobileFramebufferLegacy 24B156 Virtual Overrides ---------------- */

    /* Slot 186: External DisplayPort monitor is NEVER the main internal display! */
    bool isMainDisplay() override { return false; }

    /* Slot 190 */
    IOReturn getDotPitch(uint32_t *pitch) override
    {
        if (!pitch) return kIOReturnBadArgument;
        *pitch = cfg_.dot_pitch_dpi;
        return kIOReturnSuccess;
    }

    /* Slot 216 (pure virtual in base class) */
    IOReturn supportedFrameInfo(uint32_t index, uint32_t *count, char *key, uint32_t *mask) override
    {
        if (count) *count = 0u;
        if (key)   *key = '\0';
        if (mask)  *mask = 0u;
        (void)index;
        return kIOReturnUnsupported;
    }

    /* Slot 261 */
    void getDisplayDimensions(uint32_t *w, uint32_t *h) override
    {
        if (w) *w = cfg_.width;
        if (h) *h = cfg_.height;
    }

    /* Slot 305 */
    bool startHardware() override
    {
        if (cfg_.width == 0u || cfg_.height == 0u) return false;
        installBootDimensions(cfg_.width, cfg_.height);
        publishExternalProperties();
        hwStarted_ = true;
        (void)native_legacy_set_refresh_properties(this);
        syncVsyncIrqState();
        return true;
    }

    /* Slot 316 */
    void create_default_fb_surface() override
    {
        (void)installDefaultSurface(cfg_.width, cfg_.height);
    }

    /* Slot 319 */
    bool getRefreshAttributes(uint64_t *words, bool fixed) override
    {
        if (!IOMobileFramebufferLegacy::getRefreshAttributes(words, fixed) || !words) {
            return false;
        }
        const uint64_t interval = intervalTicksForHz(cfg_.refresh_hz);
        words[0] = interval; /* minimum refresh interval */
        words[1] = interval; /* maximum refresh interval */
        words[2] = interval; /* nominal refresh interval */
        return true;
    }

    /* Slot 313 */
    bool validateSwap(const OriginalLegacySwapRequest *request) override
    {
        if (!request || !hwStarted_) {
            ++swapsRejected_;
            return false;
        }
        const auto *bytes = reinterpret_cast<const unsigned char *>(request);
        uint32_t layerMask = 0u;
        memcpy(&layerMask, bytes + kRequestMasks, sizeof(layerMask));
        if ((layerMask & ~1u) != 0u) {
            ++swapsRejected_;
            return false;
        }
        if ((layerMask & 1u) != 0u) {
            OSObject *surface = nullptr;
            memcpy(&surface, bytes + kRequestSurfaces, sizeof(surface));
            if (!surface) {
                ++swapsRejected_;
                return false;
            }
            const uint64_t sw = native_legacy_surface_width(surface);
            const uint64_t sh = native_legacy_surface_height(surface);
            const uint32_t fmt = native_legacy_surface_format(surface);
            const uint32_t planes = native_legacy_surface_planes(surface);
            if (sw != cfg_.width || sh != cfg_.height || !isScanoutBgra(fmt, planes)) {
                ++swapsRejected_;
                return false;
            }
        }
        ++swapsValidated_;
        return true;
    }

    /* Slot 307 */
    void kickSwapQueue() override
    {
        syncVsyncIrqState();
        if (!hwStarted_ || inFlight_) return;

        const OriginalLegacySwapRequest *req = pendingSwapRequest();
        if (!req) return;
        if (!activateOnlyPendingSwap(req)) return;

        inFlight_ = true;
        uint32_t targetIova   = cfg_.fallback_iova;
        uint32_t targetStride = cfg_.fallback_stride;

        const auto *bytes = reinterpret_cast<const unsigned char *>(req);
        uint32_t layerMask = 0u;
        memcpy(&layerMask, bytes + kRequestMasks, sizeof(layerMask));
        if ((layerMask & 1u) != 0u && cbs_.map_surface) {
            OSObject *surface = nullptr;
            memcpy(&surface, bytes + kRequestSurfaces, sizeof(surface));
            if (surface) {
                IOMemoryDescriptor *md = native_legacy_surface_descriptor(surface);
                const uint32_t stride  = (uint32_t)native_legacy_surface_stride(surface);
                if (md && stride >= cfg_.width * 4u) {
                    const uint32_t mapped = cbs_.map_surface(cbs_.ctx, md, cfg_.width, cfg_.height, stride);
                    if (mapped != 0u) {
                        targetIova   = mapped;
                        targetStride = stride;
                    }
                }
            }
        }

        if (cbs_.flip_iova && targetIova != 0u) {
            if (cbs_.flip_iova(cbs_.ctx, targetIova, targetStride) == 0) {
                ++flipsSubmitted_;
            }
        }
        completeCurrentSwap();
    }

    /* Slot 312 */
    void completeCurrentSwap() override
    {
        inFlight_ = false;
        ++swapsCompleted_;
        IOMobileFramebufferLegacy::completeCurrentSwap();
    }

    /* Slot 358 (pure virtual in base class) */
    IOReturn collectCompletionReports(uint32_t swapID, void *, uint32_t *count, uint32_t) override
    {
        (void)swapID;
        if (count) *count = 0u;
        return kIOReturnSuccess;
    }

    /* Slot 366 */
    bool cancelSwapsAfterTimeout() override
    {
        inFlight_ = false;
        return true;
    }

    /* Slot 375 */
    int applyStateRequest(OriginalLegacyStateRequest *request, bool gated) override
    {
        return IOMobileFramebufferLegacy::applyStateRequest(request, gated);
    }

    /* Guard all remaining pure-virtual leaves cleanly so every abstract slot is owned. */
#define ELDEN_DP_LEAF(SLOT) \
    __attribute__((noreturn)) void opaque##SLOT() override { \
        panic("EldenDpDisplay: unexpected pure leaf slot %u", (unsigned)(SLOT)); \
    }
    NATIVE_LEGACY_LEAVES(ELDEN_DP_LEAF)
#undef ELDEN_DP_LEAF
};

OSDefineMetaClassAndStructors(EldenDpDisplay, IOMobileFramebufferLegacy)

/* ---------------- C Handle Bridge ---------------- */

struct EldenDpDisplayHandle {
    IOService      *nub;
    EldenDpDisplay *display;
    bool            nubAttached;
    bool            nubStarted;
    bool            dispAttached;
    bool            dispStarted;
};

static volatile uint32_t gDpDisplayMetaRegistered;

static int ensureMetaRegistered()
{
    if (__atomic_load_n(&gDpDisplayMetaRegistered, __ATOMIC_ACQUIRE) != 0u) {
        return 0;
    }
    void *h = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!h) return -5;
    elden_dp_display_static_init();
    const IOReturn mr = OSMetaClass::postModLoad(h);
    if (mr != kIOReturnSuccess) return -5;
    __atomic_store_n(&gDpDisplayMetaRegistered, 1u, __ATOMIC_RELEASE);
    return 0;
}

extern "C" int elden_dp_display_publish(const EldenDpDisplayConfig *cfg,
                                        const EldenDpDisplayCallbacks *cbs,
                                        EldenDpDisplayHandle **out_handle)
{
    if (!cfg || !cbs || !out_handle || cfg->width == 0u || cfg->height == 0u) {
        return -22;
    }
    *out_handle = nullptr;

    if (ensureMetaRegistered() != 0) return -5;

    auto *h = static_cast<EldenDpDisplayHandle *>(IOMallocZeroData(sizeof(EldenDpDisplayHandle)));
    if (!h) return -12;

    IOService *parent = IOService::getResourceService();
    h->nub     = new IOService;
    h->display = new EldenDpDisplay;
    if (!parent || !h->nub || !h->display || !h->nub->init() || !h->display->init()) {
        elden_dp_display_teardown(h);
        return -5;
    }

    h->nub->setName("EldenDpDisplayNub");
    h->nub->setProperty("ExternalDisplay", kOSBooleanTrue);
    h->display->configure(*cfg, *cbs);

    h->nubAttached = h->nub->attach(parent);
    if (h->nubAttached) h->nubStarted = h->nub->start(parent);
    if (!h->nubStarted) {
        elden_dp_display_teardown(h);
        return -5;
    }

    h->dispAttached = h->display->attach(h->nub);
    if (h->dispAttached) h->dispStarted = h->display->start(h->nub);
    if (!h->dispStarted) {
        elden_dp_display_teardown(h);
        return -5;
    }

    h->display->registerService();
    *out_handle = h;
    return 0;
}

extern "C" int elden_dp_display_update_mode(EldenDpDisplayHandle *handle,
                                            uint32_t width, uint32_t height, uint32_t refresh_hz)
{
    if (!handle || !handle->display || width == 0u || height == 0u) return -22;
    handle->display->updateMode(width, height, refresh_hz);
    return 0;
}

extern "C" void elden_dp_display_on_vsync(EldenDpDisplayHandle *handle,
                                          uint64_t timestamp, uint64_t continuous_time)
{
    if (!handle || !handle->display) return;
    handle->display->deliverVsync(timestamp, continuous_time);
}

extern "C" void elden_dp_display_get_stats(const EldenDpDisplayHandle *handle, EldenDpDisplayStats *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!handle || !handle->display) return;
    handle->display->copyStats(out);
}

extern "C" void elden_dp_display_teardown(EldenDpDisplayHandle *handle)
{
    if (!handle) return;
    if (handle->dispStarted && handle->display && handle->nub) {
        handle->display->stop(handle->nub);
    }
    if (handle->dispAttached && handle->display && handle->nub) {
        handle->display->detach(handle->nub);
    }
    OSSafeReleaseNULL(handle->display);

    IOService *parent = IOService::getResourceService();
    if (handle->nubStarted && handle->nub && parent) {
        handle->nub->stop(parent);
    }
    if (handle->nubAttached && handle->nub && parent) {
        handle->nub->detach(parent);
    }
    OSSafeReleaseNULL(handle->nub);
    IOFreeData(handle, sizeof(*handle));
}
