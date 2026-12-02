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

#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOWorkLoop.h>
#include <kern/clock.h>
#include <kern/debug.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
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
/* Optional IOAVFamily / hotPlug_notify bindings (present when bound in original-bindings.S). */
OSObject *native_legacy_ioav_timing(const void *data, uint32_t standardType, uint32_t timingStandard) __attribute__((weak_import));
OSObject *native_legacy_ioav_color(uint32_t standardType, uint32_t depth, uint32_t encoding, uint32_t range,
                                   uint32_t eotf, uint32_t colorimetry, bool, const OSDictionary *,
                                   const OSDictionary *, const OSDictionary *, const OSSet *) __attribute__((weak_import));
void native_legacy_ioav_timing_colors(OSObject *timing, OSArray *colors) __attribute__((weak_import));
void native_legacy_hotplug_notify(void *display, uint64_t state) __attribute__((weak_import));
}

namespace {

static constexpr uint32_t kFormatBGRA       = 0x42475241u; /* 'BGRA' */
static constexpr uint32_t kFormatCompBGA    = 0x26424741u; /* '&BGA' */
static constexpr unsigned kIOAVElementID    = 16u;
static constexpr unsigned kIOAVElementScore = 24u;
static constexpr uint64_t kDpColorID        = 200ULL;
static constexpr uint64_t kDpTimingID       = 2000ULL;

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

static bool setDictU64(OSDictionary *dict, const char *key, uint64_t val)
{
    if (!dict) return false;
    OSNumber *n = OSNumber::withNumber((unsigned long long)val, 64);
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

static bool setDictPoint(OSDictionary *dict, const char *key, uint32_t x, uint32_t y)
{
    if (!dict) return false;
    OSDictionary *pt = OSDictionary::withCapacity(2);
    const bool ok = pt && setDictU64(pt, "X", x) && setDictU64(pt, "Y", y) && dict->setObject(key, pt);
    OSSafeReleaseNULL(pt);
    return ok;
}

/* Distinct RFC-4122 v5 UUID seeded with /chosen/unique-chip-id + "elden-external-dp0-display"
 * (strictly distinct from internal panel's "builtin-display-container" so WindowServer never
 * rebinds the internal touch digitizer onto the external DisplayPort monitor!). */
static void formatExternalDpUuid(char out[37])
{
    uint64_t seed = 0;
    if (IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane)) {
        OSData *id = OSDynamicCast(OSData, chosen->getProperty("unique-chip-id"));
        if (id && id->getLength() >= sizeof(seed)) {
            memcpy(&seed, id->getBytesNoCopy(), sizeof(seed));
        }
        chosen->release();
    }
    static const char kLabel[] = "elden-external-dp0-display";
    uint8_t u[16] = {};
    uint64_t h = 0xcbf29ce484222325ULL;
    for (unsigned i = 0; i < 8u; ++i) {
        h = (h ^ ((seed >> (8u * i)) & 0xffu)) * 0x100000001b3ULL;
    }
    for (unsigned half = 0; half < 2u; ++half) {
        for (const char *c = kLabel; *c; ++c) {
            h = (h ^ (uint8_t)*c) * 0x100000001b3ULL;
        }
        h = (h ^ half) * 0x100000001b3ULL;
        for (unsigned i = 0; i < 8u; ++i) {
            u[half * 8u + i] = (uint8_t)(h >> (8u * i));
        }
    }
    u[6] = (uint8_t)((u[6] & 0x0fu) | 0x50u);
    u[8] = (uint8_t)((u[8] & 0x3fu) | 0x80u);
    snprintf(out, 37u, "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
             u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7],
             u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
}

} // namespace

class EldenDpDisplay : public IOMobileFramebufferLegacy {
    OSDeclareDefaultStructors(EldenDpDisplay)

    EldenDpDisplayConfig    cfg_ = {};
    EldenDpDisplayCallbacks cbs_ = {};
    bool                    hwStarted_ = false;
    bool                    connected_ = false;
    bool                    vsyncEnabled_ = false;
    bool                    inFlight_ = false;
    bool                    swapPendingLatch_ = false;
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
        const bool want = hwStarted_ && connected_ && (hasVsyncClients() || swapPendingLatch_);
        if (want != vsyncEnabled_ && cbs_.set_vsync_irq) {
            if (cbs_.set_vsync_irq(cbs_.ctx, want) == 0) {
                vsyncEnabled_ = want;
            }
        }
    }

    void publishExternalProperties()
    {
        const uint32_t w  = cfg_.width;
        const uint32_t h  = cfg_.height;
        const uint32_t hz = cfg_.refresh_hz ? cfg_.refresh_hz : 60u;

        /* Derive timing parameters from EDID DTD if populated, else CVT reduced-blanking. */
        const uint32_t hTotal = cfg_.h_total       ? cfg_.h_total       : (w + 160u);
        const uint32_t hSync  = cfg_.h_sync_width  ? cfg_.h_sync_width  : 32u;
        const uint32_t hBack  = cfg_.h_back_porch  ? cfg_.h_back_porch  : 80u;
        const uint32_t hFront = cfg_.h_front_porch ? cfg_.h_front_porch : 48u;
        const uint32_t vTotal = cfg_.v_total       ? cfg_.v_total       : (h + 23u);
        const uint32_t vSync  = cfg_.v_sync_width  ? cfg_.v_sync_width  : 6u;
        const uint32_t vBack  = cfg_.v_back_porch  ? cfg_.v_back_porch  : 14u;
        const uint32_t vFront = cfg_.v_front_porch ? cfg_.v_front_porch : 3u;
        const uint32_t pclkHz = cfg_.pixel_clock_khz
                                    ? (cfg_.pixel_clock_khz * 1000u)
                                    : (uint32_t)((uint64_t)hTotal * (uint64_t)vTotal * (uint64_t)hz);

        /* Distinct external display UUID (never matches internal touch digitizer container). */
        char uuidStr[37];
        formatExternalDpUuid(uuidStr);
        setProperty("IOMFBUUID", uuidStr);

        /* Force SDR 8-bit single-layer BGRA so QuartzCore renders directly to VIG2(/VIG3). */
        setProperty("IOMFBSupportsICC", kOSBooleanFalse);
        setProperty("SupportsPQEOTF", kOSBooleanFalse);
        setProperty("External", kOSBooleanTrue);
        setProperty("ExternalDisplay", kOSBooleanTrue);
        setProperty("Connected", connected_ ? kOSBooleanTrue : kOSBooleanFalse);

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
        if (OSDictionary *source = OSDictionary::withCapacity(5)) {
            (void)setDictU64(source, "MaxSrcBufferWidth", 16384ULL);
            (void)setDictU64(source, "MaxSrcBufferHeight", 16384ULL);
            (void)setDictU64(source, "MaxSrcRectWidth", 8192ULL);
            (void)setDictU64(source, "MaxSrcRectTotal", 0ULL);
            (void)setDictU64(source, "IOMFBMaxCompressedSizeInBytes", 0ULL);
            setProperty("IOMFBMaxSrcPixels", source);
            source->release();
        }
        if (OSDictionary *scaling = OSDictionary::withCapacity(2)) {
            (void)setDictU64(scaling, "RGBLayer_MinScaleFraction", 4ULL);
            (void)setDictU64(scaling, "RGBLayer_MaxScale", 4ULL);
            setProperty("IOMFBScalingLimits", scaling);
            scaling->release();
        }

        /* Full DisplayAttributes matching AppleParavirtDisplay / NativeLegacyDisplay layout. */
        OSDictionary *attributes   = OSDictionary::withCapacity(14);
        OSDictionary *product      = OSDictionary::withCapacity(4);
        OSDictionary *chromaticity = OSDictionary::withCapacity(3);
        OSDictionary *white        = OSDictionary::withCapacity(3);
        if (attributes && product && chromaticity && white) {
            const char *mfg  = cfg_.mfg_id[0]       ? cfg_.mfg_id       : "EDP";
            const char *name = cfg_.product_name[0] ? cfg_.product_name : "External DisplayPort";
            (void)setDictStr(product, "ManufacturerID", mfg);
            (void)setDictU64(product, "ProductID", cfg_.product_id);
            (void)setDictU64(product, "SerialNumber", cfg_.serial_number);
            (void)setDictStr(product, "ProductName", name);

            (void)setDictPoint(chromaticity, "Red",   41943u, 21627u);
            (void)setDictPoint(chromaticity, "Green", 19661u, 39322u);
            (void)setDictPoint(chromaticity, "Blue",   9830u,  3932u);
            (void)setDictU64(white, "X", 20493ULL);
            (void)setDictU64(white, "Y", 21561ULL);
            (void)setDictU64(white, "Gamma", 144179ULL);

            (void)setDictBool(attributes, "SupportsPQEOTF", false);
            (void)attributes->setObject("ProductAttributes", product);
            (void)attributes->setObject("Chromaticity", chromaticity);
            (void)setDictBool(attributes, "DefaultColorSpaceIsSRGB", true);
            (void)attributes->setObject("DefaultWhitePoint", white);
            (void)setDictBool(attributes, "SupportsStandby", true);
            (void)setDictU64(attributes, "ContinuousFrequencySupport", 3ULL);
            (void)setDictU64(attributes, "NativeFormatHorizontalPixels", w);
            (void)setDictU64(attributes, "NativeFormatVerticalPixels", h);
            if (h > 0u) {
                (void)setDictU64(attributes, "PreciseAspectRatio", ((uint64_t)w << 16) / h);
            }
            const uint32_t pitch = cfg_.dot_pitch_dpi ? cfg_.dot_pitch_dpi : 110u;
            const uint64_t hCm = cfg_.width_mm  ? ((uint64_t)cfg_.width_mm + 5ULL) / 10ULL
                                                : ((uint64_t)w * 254ULL / pitch + 50ULL) / 100ULL;
            const uint64_t vCm = cfg_.height_mm ? ((uint64_t)cfg_.height_mm + 5ULL) / 10ULL
                                                : ((uint64_t)h * 254ULL / pitch + 50ULL) / 100ULL;
            if (hCm > 0u && vCm > 0u) {
                (void)setDictU64(attributes, "MaxHorizontalImageSize", hCm);
                (void)setDictU64(attributes, "MaxVerticalImageSize", vCm);
            }
            setProperty("DisplayAttributes", attributes);
        }
        OSSafeReleaseNULL(attributes);
        OSSafeReleaseNULL(product);
        OSSafeReleaseNULL(chromaticity);
        OSSafeReleaseNULL(white);

        /* Publish EDID-derived TimingElements & ColorElements (native IOAV objects when bound,
         * structured dictionary descriptors otherwise so IORegistry always advertises active mode). */
        OSArray *colors       = OSArray::withCapacity(1);
        OSArray *timings      = OSArray::withCapacity(1);
        OSArray *timingColors = OSArray::withCapacity(1);
        if (colors && timings && timingColors) {
            bool builtIoav = false;
            if (&native_legacy_ioav_timing != nullptr &&
                &native_legacy_ioav_color != nullptr &&
                &native_legacy_ioav_timing_colors != nullptr) {
                uint8_t timingData[80] = {};
                auto wrWord = [&](unsigned off, uint32_t val) { memcpy(timingData + off, &val, 4); };
                wrWord(4u, hTotal); wrWord(8u, w);  wrWord(12u, hSync); wrWord(16u, hBack); wrWord(20u, hFront); wrWord(28u, 1u);
                wrWord(36u, vTotal); wrWord(40u, h); wrWord(44u, vSync); wrWord(48u, vBack); wrWord(52u, vFront); wrWord(56u, hz << 16);
                wrWord(68u, pclkHz);

                OSObject *timing = native_legacy_ioav_timing(timingData, 2u, 4u);
                OSObject *color  = native_legacy_ioav_color(2u, 8u, 0u, 0u, 0u, 16u, false,
                                                            nullptr, nullptr, nullptr, nullptr);
                if (timing && color) {
                    auto stampId = [](OSObject *el, uint64_t id) {
                        auto *base = reinterpret_cast<uint8_t *>(el);
                        const uint32_t score = (uint32_t)id;
                        memcpy(base + kIOAVElementID, &id, 8);
                        memcpy(base + kIOAVElementScore, &score, 4);
                    };
                    stampId(color, kDpColorID);
                    stampId(timing, kDpTimingID);
                    if (colors->setObject(color) && timingColors->setObject(color) && timings->setObject(timing)) {
                        native_legacy_ioav_timing_colors(timing, timingColors);
                        builtIoav = true;
                    }
                }
                OSSafeReleaseNULL(timing);
                OSSafeReleaseNULL(color);
            }
            if (!builtIoav) {
                if (OSDictionary *cDict = OSDictionary::withCapacity(5)) {
                    (void)setDictU64(cDict, "ID", kDpColorID);
                    (void)setDictU32(cDict, "BitDepth", 8u);
                    (void)setDictStr(cDict, "PixelEncoding", "RGB444");
                    (void)setDictStr(cDict, "Colorimetry", "sRGB");
                    (void)setDictStr(cDict, "EOTF", "SDR");
                    (void)colors->setObject(cDict);
                    cDict->release();
                }
                if (OSDictionary *tDict = OSDictionary::withCapacity(8)) {
                    (void)setDictU64(tDict, "ID", kDpTimingID);
                    (void)setDictU32(tDict, "HorizontalActive", w);
                    (void)setDictU32(tDict, "VerticalActive", h);
                    (void)setDictU32(tDict, "HorizontalTotal", hTotal);
                    (void)setDictU32(tDict, "VerticalTotal", vTotal);
                    (void)setDictU32(tDict, "RefreshRate", hz << 16);
                    (void)setDictU32(tDict, "PixelClock", pclkHz);
                    (void)timings->setObject(tDict);
                    tDict->release();
                }
            }
            setProperty("ColorElements", colors);
            setProperty("TimingElements", timings);
        }
        OSSafeReleaseNULL(colors);
        OSSafeReleaseNULL(timings);
        OSSafeReleaseNULL(timingColors);

        if (OSDictionary *dpInfo = OSDictionary::withCapacity(4)) {
            (void)setDictU32(dpInfo, "Width", w);
            (void)setDictU32(dpInfo, "Height", h);
            (void)setDictU32(dpInfo, "RefreshHz", hz);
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

    void setHotplug(bool connected)
    {
        connected_ = connected;
        setProperty("Connected", connected_ ? kOSBooleanTrue : kOSBooleanFalse);
        if (!connected_ && swapPendingLatch_) {
            swapPendingLatch_ = false;
            completeCurrentSwap();
        }
        syncVsyncIrqState();
        if (hwStarted_ && &native_legacy_hotplug_notify != nullptr) {
            native_legacy_hotplug_notify(this, connected ? 1ULL : 0ULL);
        }
    }

    void deliverVsync(uint64_t timestamp, uint64_t continuous_time)
    {
        if (!hwStarted_) return;
        if (swapPendingLatch_) {
            swapPendingLatch_ = false;
            completeCurrentSwap();
        }
        syncVsyncIrqState();
        if (!hasVsyncClients()) return;
        const uint64_t interval = intervalTicksForHz(cfg_.refresh_hz);
        native_legacy_vsync_notify(this, timestamp, continuous_time, interval);
        ++vsyncsDelivered_;
    }

    void copyStats(EldenDpDisplayStats *out) const
    {
        if (!out) return;
        out->flips_submitted  = flipsSubmitted_;
        out->swaps_validated  = swapsValidated_;
        out->swaps_rejected   = swapsRejected_;
        out->swaps_completed  = swapsCompleted_;
        out->vsyncs_delivered = vsyncsDelivered_;
        out->width            = cfg_.width;
        out->height           = cfg_.height;
        out->refresh_hz       = cfg_.refresh_hz;
        out->published        = hwStarted_;
        out->connected        = connected_;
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
        connected_ = true;
        installBootDimensions(cfg_.width, cfg_.height);
        publishExternalProperties();
        hwStarted_ = true;
        (void)native_legacy_set_refresh_properties(this);
        syncVsyncIrqState();
        if (&native_legacy_hotplug_notify != nullptr) {
            native_legacy_hotplug_notify(this, 1ULL);
        }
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
        if (!request || !hwStarted_ || !connected_) {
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
        if (!hwStarted_ || !connected_ || inFlight_) return;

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

        bool flipped = false;
        if (cbs_.flip_iova && targetIova != 0u) {
            if (cbs_.flip_iova(cbs_.ctx, targetIova, targetStride) == 0) {
                ++flipsSubmitted_;
                flipped = true;
            }
        }
        /* Defer swap completion until INTF_0 VSYNC latch when hardware flip was submitted
         * (zero tearing; cancelSwapsAfterTimeout() guarantees bounded recovery on disconnect). */
        if (flipped) {
            swapPendingLatch_ = true;
            syncVsyncIrqState();
        } else {
            completeCurrentSwap();
        }
    }

    /* Slot 312 */
    void completeCurrentSwap() override
    {
        inFlight_         = false;
        swapPendingLatch_ = false;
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
        inFlight_         = false;
        swapPendingLatch_ = false;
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

extern "C" void elden_dp_display_hotplug(EldenDpDisplayHandle *handle, bool connected)
{
    if (!handle || !handle->display) return;
    handle->display->setHotplug(connected);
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
