// SPDX-License-Identifier: MIT
// Unit tests for Track B2 & Track 2A userspace Metal policies:
// 1. NATIVE_METAL_LARGE_MSAA_CAP parsing and giant memoryless 4x MSAA pass qualification
// 2. KMD SubmitSurface waitUntilScheduled pipelining vs synchronous fallback gating
// 3. Unrotated large RenderTarget IOSurface TILED+UBWC shadow eligibility, compute/render
//    zero-copy read redirect, standingState invalidation, and idle/pressure reclamation
#include "SurfaceSyncPolicy.h"
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace {

constexpr uint64_t kLargeMsaaMinPixels = 1500000ull;

uint32_t parseLargeMsaaCap(bool singleSample, bool renderServer, const char *value) {
    if (singleSample || renderServer) return 0u;
    if (!value || !*value) return 1u;
    char *end = nullptr;
    const unsigned long parsed = strtoul(value, &end, 10);
    if (end == value || *end != '\0') return 1u;
    if (parsed == 0 || parsed >= 4) return 0u;
    if (parsed == 1 || parsed == 2) return static_cast<uint32_t>(parsed);
    return 1u;
}

struct TexDesc {
    uint64_t type;    // 4 = 2DMultisample, 5 = 2DMultisampleArray, 2 = 2D
    uint64_t width;
    uint64_t height;
    uint64_t samples;
    uint64_t usage;   // bit 0 = ShaderRead, bit 1 = ShaderWrite, bit 2 = RenderTarget
    bool memoryless;
};

bool isGiantMemoryless4x(const TexDesc &d, uint32_t cap) {
    if (!cap || d.samples != 4) return false;
    if (d.type != 4 && d.type != 5) return false;
    if (!d.memoryless) return false;
    if ((d.usage & 0x3u) != 0) return false;
    if (d.height == 0 || d.width > (UINT64_MAX / d.height)) return false;
    return d.width * d.height >= kLargeMsaaMinPixels;
}

enum class Load { DontCare, Load, Clear };
enum class Store { DontCare, Store, MultisampleResolve, StoreAndResolve, Unknown };

struct AttDesc {
    bool present;
    bool msaaCapped;
    bool hasResolve;
    Load load;
    Store store;
};

bool passQualifiesForLargeMsaaCap(uint32_t cap,
                                  const std::vector<AttDesc> &colors,
                                  const AttDesc &depth,
                                  const AttDesc &stencil) {
    if (!cap) return false;
    bool hasResolvedColor = false;
    for (const auto &c : colors) {
        if (!c.present) continue;
        if (!c.msaaCapped) return false;
        if (c.load == Load::Load) return false;
        if (c.store == Store::MultisampleResolve) {
            if (!c.hasResolve) return false;
            hasResolvedColor = true;
        } else if (c.store != Store::DontCare) {
            return false;
        }
    }
    if (!hasResolvedColor) return false;
    for (const AttDesc *ds : {&depth, &stencil}) {
        if (!ds->present) continue;
        if (!ds->msaaCapped) return false;
        if (ds->load == Load::Load) return false;
        if (ds->store != Store::DontCare || ds->hasResolve) return false;
    }
    return true;
}

struct SurfRef {
    uint32_t iosurfaceId;
    uint64_t bufferPtr;
    bool associated;
    uint32_t pixelFormat = 'BGRA';
    uint32_t planeCount = 0;
    uint64_t usage = 0x4u; // RenderTarget
};

bool isNonDisplaySurface(const SurfRef &s) {
    const uint32_t f = s.pixelFormat;
    if (f == '420v' || f == '420f' || f == 'x420' || f == 'x422' || f == 'xf20' ||
        f == '&8v0' || f == '&8f0' || f == '&xv0' || f == '&xf0' || f == 'sv2f' ||
        f == 'y420' || f == '2vuy' || f == 'yuvs' || f == '444f' || f == '444v' ||
        f == '422f' || f == '422v' || f == 'v210')
        return true;
    if (s.planeCount >= 2u && f != 0x62336138u)
        return true;
    // ShaderWrite (bit 1) without RenderTarget (bit 2)
    if ((s.usage & 0x2u) && !(s.usage & 0x4u))
        return true;
    return false;
}

bool canPipelineWaitUntilScheduled(bool renderServer,
                                   bool kernelGate,
                                   bool hasRateMap,
                                   bool hasMsaaCappedPass,
                                   bool heavyProducer,
                                   bool surfaceSyncEnabled,
                                   const std::vector<SurfRef> &written,
                                   const std::vector<SurfRef> &all) {
    if (renderServer || written.empty() || !kernelGate || hasRateMap ||
        hasMsaaCappedPass || heavyProducer || !surfaceSyncEnabled)
        return false;
    for (const auto &s : written) {
        if (s.iosurfaceId == 0 || s.bufferPtr == 0 || !s.associated) return false;
        if (isNonDisplaySurface(s)) return false;
    }
    if (all.size() > 16) {
        std::vector<uint64_t> distinct;
        for (const auto &s : all) {
            if (!s.bufferPtr || !s.associated) continue;
            bool seen = false;
            for (uint64_t b : distinct) if (b == s.bufferPtr) { seen = true; break; }
            if (!seen) {
                if (distinct.size() >= 16) return false;
                distinct.push_back(s.bufferPtr);
            }
        }
    }
    return true;
}

// Track 2A: TILED+UBWC Private shadow eligibility for unrotated large RenderTarget IOSurfaces
// (mirrors isTiledShadowEligible in NativeBridgeMetalFrontend.mm).
constexpr uint64_t kUsageShaderRead = 0x1ull;
constexpr uint64_t kUsageShaderWrite = 0x2ull;
constexpr uint64_t kUsageRenderTarget = 0x4ull;
constexpr uint64_t kUsagePixelFormatView = 0x10ull;
constexpr uint64_t kFmtRGBA8Unorm = 70ull;
constexpr uint64_t kFmtRGBA8Unorm_sRGB = 71ull;
constexpr uint64_t kFmtBGRA8Unorm = 80ull;
constexpr uint64_t kFmtBGRA8Unorm_sRGB = 81ull;
constexpr uint64_t kFmtBGR10A2Unorm = 94ull;
constexpr uint64_t kFmtRGBA16Float = 115ull;
constexpr uint64_t kFmtYCbCr420 = 500ull;
constexpr uint64_t kFmtBGRA10_XR = 552ull;
constexpr uint64_t kFmtBGRA10_XR_sRGB = 553ull;
constexpr uint64_t kFmtBGR10_XR = 554ull;
constexpr uint64_t kFmtBGR10_XR_sRGB = 555ull;

uint64_t tiledShadowEstimateBytes(uint64_t width, uint64_t height, uint64_t format) {
    const uint64_t bpp = (format == kFmtRGBA16Float ||
                          format == kFmtBGRA10_XR ||
                          format == kFmtBGRA10_XR_sRGB) ? 8ull : 4ull;
    return width * height * bpp;
}

struct ShadowSurfaceDesc {
    uint64_t type;
    uint64_t format;
    uint64_t width;
    uint64_t height;
    uint64_t levels;
    uint64_t samples;
    uint64_t arrayLength;
    uint64_t usage;
    uint64_t rotation;
    uint64_t framebufferOnly;
    uint64_t plane;
};

bool isYCbCrDestWrapper(const ShadowSurfaceDesc &d) {
    return d.format == kFmtYCbCr420 && d.plane == 0 && d.framebufferOnly != 0 &&
           (d.usage & kUsageRenderTarget) != 0;
}

bool isTiledShadowEligible(const ShadowSurfaceDesc &d, bool noTiledScanout) {
    if (noTiledScanout) return false;
    if (d.rotation != 0 || d.plane != 0) return false;
    if (d.type != 2 || d.samples != 1 || d.levels != 1 || d.arrayLength != 1) return false;
    if (d.height == 0 || d.width > (UINT64_MAX / d.height) || d.width * d.height < 65536ull) return false;
    if ((d.usage & kUsageRenderTarget) == 0) return false;
    if ((d.usage & kUsageShaderWrite) != 0) return false;
    if (d.format != kFmtBGRA8Unorm && d.format != kFmtBGRA8Unorm_sRGB &&
        d.format != kFmtRGBA8Unorm && d.format != kFmtRGBA8Unorm_sRGB &&
        d.format != kFmtBGR10A2Unorm && d.format != kFmtRGBA16Float &&
        d.format != kFmtBGR10_XR && d.format != kFmtBGR10_XR_sRGB &&
        d.format != kFmtBGRA10_XR && d.format != kFmtBGRA10_XR_sRGB) return false;
    return !isYCbCrDestWrapper(d);
}

enum class ReclaimDecision { ActivePinned, KeepNotExpired, Reclaim };

ReclaimDecision evalShadowReclaim(uint32_t gpuHolds, uint64_t lastUseNs, uint64_t nowNs, uint64_t maxIdleNs) {
    if (gpuHolds != 0) return ReclaimDecision::ActivePinned;
    if (maxIdleNs == 0) return ReclaimDecision::Reclaim;
    if (nowNs >= lastUseNs && (nowNs - lastUseNs) >= maxIdleNs) return ReclaimDecision::Reclaim;
    return ReclaimDecision::KeepNotExpired;
}

struct IdleTrimConfig {
    uint64_t quietUs;
    uint64_t shadowIdleNs;
};

constexpr IdleTrimConfig idleTrimConfig(bool renderServer) {
    return renderServer ? IdleTrimConfig{20000000ull, 15000000000ull}
                        : IdleTrimConfig{3000000ull, 5000000000ull};
}

// Lightweight state machine mirroring CB tiled shadow redirect, resolve, blit invalidation, and reclaim.
struct SimShadowTex {
    bool eligible = false;
    bool hasShadow = false;
    uint32_t gpuHolds = 0;
    uint32_t seed = 0;
    uint64_t standingState = 0;
    uint64_t lastUseNs = 0;
};

struct SimCbShadowState {
    bool dirty = false;
    uint32_t flushes = 0;
    uint32_t preCopies = 0;
    uint32_t shadowReads = 0;

    void renderDirect(SimShadowTex &t, Load load, Store store, uint64_t nowNs) {
        if (!t.eligible || (store == Store::DontCare && !dirty)) return;
        t.hasShadow = true;
        t.lastUseNs = nowNs;
        if (!dirty) {
            const uint64_t want = (1ull << 32) | t.seed;
            if (t.standingState != want && load == Load::Load) preCopies++;
            t.standingState = want;
        }
        if (store != Store::DontCare) dirty = true;
    }

    void renderResolve(SimShadowTex &resolve, bool directSingleResolve, bool directTargetOk,
                       bool resolves, uint64_t nowNs) {
        if (!resolves || !resolve.eligible) return;
        if (directSingleResolve && directTargetOk) {
            resolve.hasShadow = true;
            resolve.lastUseNs = nowNs;
            if (!dirty) resolve.standingState = (1ull << 32) | resolve.seed;
            dirty = true;
            return;
        }
        if (dirty) {
            flushes++;
            dirty = false;
        }
        resolve.standingState = 0;
    }

    bool bindForShaderOrComputeRead(SimShadowTex &t, uint64_t nowNs) {
        if (t.eligible && dirty && t.hasShadow) {
            t.lastUseNs = nowNs;
            shadowReads++;
            return true; // bound shadow zero-copy without flushing
        }
        return false;
    }

    void beginBlitEncoder(SimShadowTex &t, uint64_t nowNs) {
        if (dirty) {
            t.lastUseNs = nowNs;
            flushes++;
            dirty = false;
        }
    }

    void blitCopyFromBufferToTexture(SimShadowTex &dst) {
        if (dst.eligible) dst.standingState = 0;
    }
};

} // namespace

int main() {
    // 1. NATIVE_METAL_LARGE_MSAA_CAP env parsing
    assert(parseLargeMsaaCap(false, false, nullptr) == 1u);
    assert(parseLargeMsaaCap(false, false, "") == 1u);
    assert(parseLargeMsaaCap(false, false, "2") == 2u);
    assert(parseLargeMsaaCap(false, false, "1") == 1u);
    assert(parseLargeMsaaCap(false, false, "0") == 0u);
    assert(parseLargeMsaaCap(false, false, "4") == 0u);
    assert(parseLargeMsaaCap(false, false, "8") == 0u);
    assert(parseLargeMsaaCap(false, false, "bogus") == 1u);
    assert(parseLargeMsaaCap(true, false, "2") == 0u);   // singleSample overrides
    assert(parseLargeMsaaCap(false, true, "2") == 0u);   // compositor untouched

    // 2. Giant memoryless 4x MSAA texture eligibility
    const TexDesc mercury = {4, 1904, 3040, 4, 0x4u, true}; // 5.79 Mpx
    assert(isGiantMemoryless4x(mercury, 2u));
    assert(isGiantMemoryless4x(mercury, 1u));
    assert(!isGiantMemoryless4x(mercury, 0u));
    assert(!isGiantMemoryless4x({4, 1904, 3040, 4, 0x4u, false}, 2u)); // Private, not Memoryless
    assert(!isGiantMemoryless4x({4, 1024, 1024, 4, 0x4u, true}, 2u));  // < 1.5 Mpx (1.05 Mpx)
    assert(isGiantMemoryless4x({4, 1300, 2100, 4, 0x4u, true}, 1u));   // Switcher wallpaper card (2.73 Mpx >= 1.5 Mpx)
    assert(!isGiantMemoryless4x({4, 1904, 3040, 2, 0x4u, true}, 2u));  // already 2x
    assert(!isGiantMemoryless4x({4, 1904, 3040, 4, 0x5u, true}, 2u));  // ShaderRead
    assert(!isGiantMemoryless4x({2, 1904, 3040, 4, 0x4u, true}, 2u));  // not 2DMultisample
    assert(!isGiantMemoryless4x({4, UINT64_MAX, 2, 4, 0x4u, true}, 2u)); // overflow safe

    // 3. Render pass qualification & sample-count consistency gating
    const AttDesc colorResolve = {true, true, true, Load::Clear, Store::MultisampleResolve};
    const AttDesc depthDontCare = {true, true, false, Load::Clear, Store::DontCare};
    const AttDesc absent = {false, false, false, Load::DontCare, Store::DontCare};
    assert(passQualifiesForLargeMsaaCap(2u, {colorResolve}, absent, absent));
    assert(passQualifiesForLargeMsaaCap(2u, {colorResolve}, depthDontCare, absent));
    assert(!passQualifiesForLargeMsaaCap(2u, {colorResolve}, {true, false, false, Load::Clear, Store::DontCare}, absent)); // Private 4x depth -> uncapped fallback
    assert(!passQualifiesForLargeMsaaCap(2u, {colorResolve}, {true, true, false, Load::Clear, Store::Store}, absent));     // depth store -> uncapped fallback
    assert(!passQualifiesForLargeMsaaCap(2u, {{true, true, true, Load::Clear, Store::StoreAndResolve}}, absent, absent));
    assert(!passQualifiesForLargeMsaaCap(2u, {{true, true, true, Load::Clear, Store::Unknown}}, absent, absent));
    assert(!passQualifiesForLargeMsaaCap(2u, {{true, true, true, Load::Load, Store::MultisampleResolve}}, absent, absent));

    // 4. KMD SubmitSurface pipelining vs synchronous _surfaceReady fallback
    const SurfRef validSurf = {42u, 0x1000ull, true};
    const SurfRef idZeroSurf = {0u, 0x2000ull, false};
    const SurfRef unassocSurf = {43u, 0x3000ull, false};
    assert(canPipelineWaitUntilScheduled(false, true, false, false, false, true, {validSurf}, {validSurf}));
    assert(!canPipelineWaitUntilScheduled(true, true, false, false, false, true, {validSurf}, {validSurf}));       // compositor
    assert(!canPipelineWaitUntilScheduled(false, true, false, false, false, false, {validSurf}, {validSurf}));     // KMD sync off
    assert(!canPipelineWaitUntilScheduled(false, false, false, false, false, true, {validSurf}, {validSurf}));     // no kernelGate
    assert(!canPipelineWaitUntilScheduled(false, true, true, false, false, true, {validSurf}, {validSurf}));       // rate map split
    assert(!canPipelineWaitUntilScheduled(false, true, false, true, false, true, {validSurf}, {validSurf}));       // msaaCapped pass
    assert(!canPipelineWaitUntilScheduled(false, true, false, false, true, true, {validSurf}, {validSurf}));       // heavy surface producer
    assert(!canPipelineWaitUntilScheduled(false, true, false, false, false, true, {validSurf, idZeroSurf}, {validSurf, idZeroSurf})); // id==0 fallback
    assert(!canPipelineWaitUntilScheduled(false, true, false, false, false, true, {unassocSurf}, {unassocSurf}));  // BoAssociateSurface failed
    // >16 texture views aliasing 2 distinct surface buffers still fits within MAX_ACCESSES=16
    std::vector<SurfRef> aliased(20, validSurf);
    assert(canPipelineWaitUntilScheduled(false, true, false, false, false, true, {validSurf}, aliased));
    // 17 distinct associated buffers overflows MAX_ACCESSES=16 -> safe synchronous fallback
    std::vector<SurfRef> seventeen;
    for (uint32_t i = 1; i <= 17; ++i) seventeen.push_back({i, 0x1000ull * i, true});
    assert(!canPipelineWaitUntilScheduled(false, true, false, false, false, true, {validSurf}, seventeen));

    // 5. heavySurfaceProducer (<=20 ms pipelined so normal 8.5-16.6 ms app frames never stall,
    //    >=2 of 4 >20 ms synchronous, 500 ms idle expiry or 2 consecutive fast frames re-enables)
    {
        SurfaceSyncPolicy::ProducerWindow win{};
        // Fresh process: pipelined.
        assert(!win.isHeavy(100000));
        // Normal 8.5-16.6 ms app frames AND exact 20000 us boundary stay pipelined!
        win.record(100000, 8600);
        win.record(116000, 12500);
        win.record(132000, 16600);
        win.record(148000, 20000);
        assert(!win.isHeavy(150000));
        assert(canPipelineWaitUntilScheduled(false, true, false, false, win.isHeavy(150000), true, {validSurf}, {validSurf}));
        // Single > 20 ms spike stays pipelined (1 of 4).
        win.record(164000, 25000);
        assert(!win.isHeavy(166000));
        // Second > 20 ms sample within 500 ms (2 of 4) switches to synchronous _surfaceReady!
        win.record(180000, 20001);
        assert(win.isHeavy(182000));
        assert(!canPipelineWaitUntilScheduled(false, true, false, false, win.isHeavy(182000), true, {validSurf}, {validSurf}));
        // Fill all 4 slots with heavy frames (26 ms).
        win.record(196000, 26000);
        win.record(212000, 26000);
        assert(win.isHeavy(220000));
        // 1 fast frame does not prematurely re-enable pipelining.
        win.record(228000, 12000);
        assert(win.isHeavy(230000));
        // 2 consecutive fast frames (<= 20 ms) re-enable pipelining immediately!
        win.record(244000, 20000);
        assert(!win.isHeavy(246000));
        assert(canPipelineWaitUntilScheduled(false, true, false, false, win.isHeavy(246000), true, {validSurf}, {validSurf}));
        // Even while !heavyProducer, an msaaCapped pass disables pipelining.
        assert(!canPipelineWaitUntilScheduled(false, true, false, true, win.isHeavy(246000), true, {validSurf}, {validSurf}));
        // Back to heavy (2 recent heavy samples).
        win.record(300000, 26000);
        win.record(320000, 26000);
        assert(win.isHeavy(300000 + 499999));
        // 500 ms expiry of older sample and 500 ms idle expiry re-enable pipelining!
        assert(!win.isHeavy(300000 + 500000));
        assert(!win.isHeavy(320000 + 500000));
        assert(canPipelineWaitUntilScheduled(false, true, false, false, win.isHeavy(820000), true, {validSurf}, {validSurf}));
        // On resume after 500 ms idle, 1 heavy sample stays pipelined; 2nd triggers sync again.
        win.record(830000, 26000);
        assert(!win.isHeavy(831000));
        win.record(850000, 26000);
        assert(win.isHeavy(851000));
        // Per-sample 500 ms expiry while active: old heavy sample (>500 ms) does not combine with 1 fresh heavy sample.
        SurfaceSyncPolicy::ProducerWindow win2{};
        win2.record(100000, 26000);
        win2.record(350000, 10000);
        win2.record(550000, 10000);
        win2.record(650000, 26000); // t=100000 is 550 ms old -> expired!
        assert(!win2.isHeavy(651000));
    }

    // 6. Track 2A + R39 Wave 1: Widened TILED+UBWC shadow eligibility (>=256x256, PixelFormatView, RGBA16Float)
    {
        // backboardd unrotated 1904x3040 BGRA8 scanout (u=5, fb=1)
        const ShadowSurfaceDesc bbScanout = {2, kFmtBGRA8Unorm, 1904, 3040, 1, 1, 1,
                                             kUsageRenderTarget | kUsageShaderRead, 0, 1, 0};
        assert(isTiledShadowEligible(bbScanout, false));
        assert(!isTiledShadowEligible(bbScanout, true)); // NATIVE_METAL_NO_TILED_SCANOUT disables

        // MercuryPosterExtens / apps: unrotated BGRA8, BGRA8_sRGB, RGBA8, RGBA8_sRGB, BGR10A2, RGBA16Float, PixelFormatView, >= 64 Kpx
        ShadowSurfaceDesc mercuryFb0 = bbScanout;
        mercuryFb0.framebufferOnly = 0;
        assert(isTiledShadowEligible(mercuryFb0, false));
        mercuryFb0.format = kFmtBGRA8Unorm_sRGB;
        assert(isTiledShadowEligible(mercuryFb0, false));
        mercuryFb0.usage = kUsageRenderTarget;
        assert(isTiledShadowEligible(mercuryFb0, false));
        mercuryFb0.format = kFmtRGBA8Unorm;
        assert(isTiledShadowEligible(mercuryFb0, false));
        mercuryFb0.format = kFmtRGBA8Unorm_sRGB;
        assert(isTiledShadowEligible(mercuryFb0, false));
        mercuryFb0.format = kFmtBGR10A2Unorm;
        assert(isTiledShadowEligible(mercuryFb0, false));
        mercuryFb0.format = kFmtRGBA16Float;
        assert(isTiledShadowEligible(mercuryFb0, false)); // FP16 UBWC enabled on A830
        mercuryFb0.usage = kUsageRenderTarget | kUsageShaderRead | kUsagePixelFormatView;
        assert(isTiledShadowEligible(mercuryFb0, false)); // PixelFormatView enabled (mutable UBWC)
        mercuryFb0.width = 256; mercuryFb0.height = 256;
        assert(isTiledShadowEligible(mercuryFb0, false)); // Exact 65536 px (256x256) threshold

        // CRITICAL: rotation != 0 MUST stay strictly on metal2vulkan's _externalStanding (prevents Landscape clock clip)
        for (uint64_t rot : {1ull, 2ull, 3ull, 4ull}) {
            ShadowSurfaceDesc rotated = bbScanout;
            rotated.rotation = rot;
            assert(!isTiledShadowEligible(rotated, false));
        }

        // Disallowed usages, formats, sizes, geometry, overflow
        ShadowSurfaceDesc bad = bbScanout;
        bad.usage = kUsageRenderTarget | kUsageShaderRead | kUsageShaderWrite;
        assert(!isTiledShadowEligible(bad, false)); // ShaderWrite forbidden (compute read-only invariant)
        bad.usage = kUsageShaderRead;
        assert(!isTiledShadowEligible(bad, false)); // Must have RenderTarget
        bad = bbScanout; bad.format = kFmtYCbCr420;
        assert(!isTiledShadowEligible(bad, false)); // YCbCr capture target excluded
        bad = bbScanout; bad.width = 255; bad.height = 256;
        assert(!isTiledShadowEligible(bad, false)); // < 64 Kpx (65280 px) excluded
        bad = bbScanout; bad.width = UINT64_MAX; bad.height = 2;
        assert(!isTiledShadowEligible(bad, false)); // overflow safe
        bad = bbScanout; bad.plane = 1;
        assert(!isTiledShadowEligible(bad, false));
        bad = bbScanout; bad.samples = 4;
        assert(!isTiledShadowEligible(bad, false));
        bad = bbScanout; bad.levels = 2;
        assert(!isTiledShadowEligible(bad, false));
        bad = bbScanout; bad.arrayLength = 2;
        assert(!isTiledShadowEligible(bad, false));
        bad = bbScanout; bad.type = 3; // 2DArray
        assert(!isTiledShadowEligible(bad, false));
    }

    // 7. Track 2A: Zero-copy compute/render shadow read redirect, resolve & blit invalidation
    {
        SimShadowTex tex{true, false, 1, 7u, 0, 0};
        SimCbShadowState cb{};
        // Direct render pass (LoadAction::Clear) -> no pre-copy, marks dirty & standingState
        cb.renderDirect(tex, Load::Clear, Store::Store, 1000);
        assert(tex.hasShadow && cb.dirty && cb.preCopies == 0 && cb.flushes == 0);
        assert(tex.standingState == ((1ull << 32) | 7u));
        // Compute encoder reads dirty shadow in same CB -> zero-copy redirect, ZERO flush!
        assert(cb.bindForShaderOrComputeRead(tex, 1100));
        assert(cb.shadowReads == 1 && cb.flushes == 0 && cb.dirty);
        // Blit encoder forces flush before copy, and copyFromBuffer:toTexture: invalidates standingState
        cb.beginBlitEncoder(tex, 1200);
        assert(cb.flushes == 1 && !cb.dirty);
        cb.blitCopyFromBufferToTexture(tex);
        assert(tex.standingState == 0);
        // Next LoadAction::Load render pass must pre-copy from linear IOSurface into shadow
        cb.renderDirect(tex, Load::Load, Store::Store, 1300);
        assert(cb.preCopies == 1 && cb.dirty);
        // Non-direct MSAA resolve into dirty shadow pre-flushes and clears standingState
        cb.renderResolve(tex, false, false, true, 1400);
        assert(cb.flushes == 2 && !cb.dirty && tex.standingState == 0);
        // MercuryPosterExtens directSingleResolve && directTargetOk draws directly into TILED+UBWC shadow
        cb.renderResolve(tex, true, true, true, 1500);
        assert(cb.dirty && tex.standingState == ((1ull << 32) | 7u) && cb.preCopies == 1);
    }

    // 8. Track 2A: Idle & pressure shadow reclamation + gentle backboardd idle trim config
    {
        constexpr auto rsCfg = idleTrimConfig(true);
        constexpr auto appCfg = idleTrimConfig(false);
        static_assert(rsCfg.quietUs == 20000000ull && rsCfg.shadowIdleNs == 15000000000ull);
        static_assert(appCfg.quietUs == 3000000ull && appCfg.shadowIdleNs == 5000000000ull);

        // Active GPU hold (in-flight CB or dirty shadow) -> NEVER reclaim, even at pressure maxIdleNs=0
        assert(evalShadowReclaim(1u, 1000ull, 999999999999ull, 0ull) == ReclaimDecision::ActivePinned);
        assert(evalShadowReclaim(2u, 1000ull, 999999999999ull, appCfg.shadowIdleNs) == ReclaimDecision::ActivePinned);
        // Pressure (maxIdleNs == 0) with 0 holds -> reclaim immediately
        assert(evalShadowReclaim(0u, 1000ull, 1000ull, 0ull) == ReclaimDecision::Reclaim);
        assert(evalShadowReclaim(0u, 5000ull, 1000ull, 0ull) == ReclaimDecision::Reclaim);
        // Non-render-server 5s idle threshold (clock skew / underflow safe)
        assert(evalShadowReclaim(0u, 5000ull, 4000ull, appCfg.shadowIdleNs) == ReclaimDecision::KeepNotExpired);
        assert(evalShadowReclaim(0u, 1000000000ull, 5999999999ull, appCfg.shadowIdleNs) == ReclaimDecision::KeepNotExpired);
        assert(evalShadowReclaim(0u, 1000000000ull, 6000000000ull, appCfg.shadowIdleNs) == ReclaimDecision::Reclaim);
        // Render server 15s idle threshold
        assert(evalShadowReclaim(0u, 1000000000ull, 15999999999ull, rsCfg.shadowIdleNs) == ReclaimDecision::KeepNotExpired);
        assert(evalShadowReclaim(0u, 1000000000ull, 16000000000ull, rsCfg.shadowIdleNs) == ReclaimDecision::Reclaim);
    }

    // 9. R39 Wave 1: presentDrawable scheduling vs completion fallback (guaranteed run-once)
    {
        auto runPresentModel = [](bool kernelGate, bool kmdSurfaceSync, bool gateDeclined, bool envForceComplete) {
            bool pending = true;
            int atSchedule = 0, atFinish = 0;
            if (kernelGate && kmdSurfaceSync && !gateDeclined && !envForceComplete) {
                if (pending) { pending = false; ++atSchedule; }
            }
            if (pending) { pending = false; ++atFinish; }
            assert(atSchedule + atFinish == 1);
            return atSchedule == 1;
        };
        assert(runPresentModel(true, true, false, false));   // normal KMD SubmitSurface -> fires on didSchedule
        assert(!runPresentModel(true, true, false, true));   // ELDEN_PRESENT_ON_COMPLETE=1 -> fires on finish
        assert(!runPresentModel(true, true, true, false));   // kernelGate declined -> fires on finish
        assert(!runPresentModel(true, false, false, false)); // no KMD surface sync -> fires on finish
        assert(!runPresentModel(false, true, false, false)); // no kernelGate -> fires on finish
    }

    // 10. R39 Wave 1: EncodeBatch inline byte bump arena (16-byte alignment, rollover, reset)
    {
        struct BumpArena {
            struct Chunk { std::vector<uint8_t> bytes; size_t used = 0; };
            enum : size_t { kAlign = 16, kChunk = 64 };
            static constexpr size_t rounded(size_t n) { return (n + kAlign - 1) & ~(kAlign - 1); }
            std::vector<Chunk> chunks;
            size_t at = 0;
            const void *copyBytes(const void *src, size_t len) {
                if (!src || !len) return nullptr;
                const size_t need = rounded(len);
                while (at < chunks.size() && chunks[at].used + need > chunks[at].bytes.size()) ++at;
                if (at == chunks.size()) chunks.push_back({std::vector<uint8_t>(std::max<size_t>(kChunk, need)), 0});
                uint8_t *dst = chunks[at].bytes.data() + chunks[at].used;
                chunks[at].used += need;
                std::memcpy(dst, src, len);
                return dst;
            }
            void reset() { for (auto &c : chunks) c.used = 0; at = 0; }
        };
        BumpArena arena;
        assert(arena.copyBytes(nullptr, 16) == nullptr);
        const uint8_t a[5] = {1, 2, 3, 4, 5};
        const uint8_t b[48] = {42};
        const uint8_t c[80] = {99}; // oversized chunk rollover
        const void *pa = arena.copyBytes(a, sizeof a);
        const void *pb = arena.copyBytes(b, sizeof b);
        const void *pc = arena.copyBytes(c, sizeof c);
        assert(pa && pb && pc);
        assert(std::memcmp(pa, a, sizeof a) == 0);
        assert(std::memcmp(pb, b, sizeof b) == 0);
        assert(std::memcmp(pc, c, sizeof c) == 0);
        assert(arena.chunks.size() == 2); // 16 + 48 fits in first 64B chunk; 80B spills to second
        arena.reset();
        const void *pa2 = arena.copyBytes(a, sizeof a);
        assert(pa2 == arena.chunks[0].bytes.data()); // reuses existing chunk with zero realloc
    }

    // 11. R39 camera/video GPU->CPU safety: planar YCbCr and compute-only surfaces must stay synchronous
    {
        SurfRef bgraRt{101u, 0x1000ull, true, 'BGRA', 0u, 0x4u};
        SurfRef b3a8Rt{102u, 0x2000ull, true, 0x62336138u, 2u, 0x4u};
        SurfRef yuv420fRt{103u, 0x3000ull, true, '420f', 2u, 0x4u};
        SurfRef yuv420vRt{104u, 0x4000ull, true, '420v', 2u, 0x4u};
        SurfRef packedYuv{105u, 0x5000ull, true, '2vuy', 0u, 0x4u};
        SurfRef multiPlaneOther{106u, 0x6000ull, true, 'p420', 3u, 0x4u};
        SurfRef computeOnlyBgra{107u, 0x7000ull, true, 'BGRA', 0u, 0x2u};
        assert(canPipelineWaitUntilScheduled(false, true, false, false, false, true, {bgraRt}, {bgraRt}));
        assert(canPipelineWaitUntilScheduled(false, true, false, false, false, true, {b3a8Rt}, {b3a8Rt}));
        assert(!canPipelineWaitUntilScheduled(false, true, false, false, false, true, {yuv420fRt}, {yuv420fRt}));
        assert(!canPipelineWaitUntilScheduled(false, true, false, false, false, true, {yuv420vRt}, {yuv420vRt}));
        assert(!canPipelineWaitUntilScheduled(false, true, false, false, false, true, {packedYuv}, {packedYuv}));
        assert(!canPipelineWaitUntilScheduled(false, true, false, false, false, true, {multiPlaneOther}, {multiPlaneOther}));
        assert(!canPipelineWaitUntilScheduled(false, true, false, false, false, true, {computeOnlyBgra}, {computeOnlyBgra}));
    }

    // 12. R39 GLES-on-Metal missing-channel swizzle canonicalization (AppleMetalGLRenderer RG16Float/R*/RG*/RGB1)
    {
        auto isNoOpMissingChannelSwizzle = [](uint64_t fmt, uint32_t key) -> bool {
            switch (fmt) {
                case 1: return key == 0x05000000u; // A8Unorm -> 000A
                case 10: case 11: case 12: case 13: case 14:
                case 20: case 22: case 23: case 24: case 25:
                case 53: case 54: case 55:
                    return key == 0x01000002u; // R* -> R001
                case 30: case 31: case 32: case 33: case 34:
                case 60: case 62: case 63: case 64: case 65:
                case 103: case 104: case 105:
                    return key == 0x01000302u; // RG* -> RG01
                case 40: case 92: case 93:
                    return key == 0x01040302u; // 3-channel RGB* -> RGB1
                default:
                    return false;
            }
        };
        assert(isNoOpMissingChannelSwizzle(65, 0x01000302u));   // RG16Float RG01 (PowerBlur samplerRecip)
        assert(isNoOpMissingChannelSwizzle(30, 0x01000302u));   // RG8Unorm RG01
        assert(isNoOpMissingChannelSwizzle(10, 0x01000002u));   // R8Unorm R001
        assert(isNoOpMissingChannelSwizzle(25, 0x01000002u));   // R16Float R001
        assert(isNoOpMissingChannelSwizzle(92, 0x01040302u));   // RG11B10Float RGB1
        assert(isNoOpMissingChannelSwizzle(1, 0x05000000u));    // A8Unorm 000A
        assert(!isNoOpMissingChannelSwizzle(70, 0x01040302u));  // RGBA8Unorm RGB1 is NOT a no-op (A exists!)
        assert(!isNoOpMissingChannelSwizzle(252, 0x01020202u)); // Depth32Float RRR1 is NOT a no-op
        assert(!isNoOpMissingChannelSwizzle(65, 0x01000203u));  // RG16Float GR01 swaps channels -> NOT a no-op
        assert(!isNoOpMissingChannelSwizzle(10, 0x01020202u));  // R8Unorm RRR1 (GL_LUMINANCE) -> NOT a no-op
    }

    // 13. R40 Wave 3: BGR10_XR / BGRA10_XR TILED+UBWC eligibility, byte estimates & targeted blit shadow flush
    {
        const ShadowSurfaceDesc xrBase = {2, kFmtBGR10_XR, 1904, 3040, 1, 1, 1,
                                          kUsageRenderTarget | kUsageShaderRead | kUsagePixelFormatView, 0, 0, 0};
        for (uint64_t fmt : {kFmtBGR10_XR, kFmtBGR10_XR_sRGB, kFmtBGRA10_XR, kFmtBGRA10_XR_sRGB}) {
            ShadowSurfaceDesc d = xrBase;
            d.format = fmt;
            assert(isTiledShadowEligible(d, false));
            assert(!isTiledShadowEligible(d, true));
            d.rotation = 1;
            assert(!isTiledShadowEligible(d, false)); // rotated stays on _externalStanding
            d.rotation = 0;
            d.usage |= kUsageShaderWrite;
            assert(!isTiledShadowEligible(d, false)); // ShaderWrite forbidden
        }
        assert(tiledShadowEstimateBytes(1904, 3040, kFmtBGR10_XR) == 1904ull * 3040ull * 4ull);
        assert(tiledShadowEstimateBytes(1904, 3040, kFmtBGR10_XR_sRGB) == 1904ull * 3040ull * 4ull);
        assert(tiledShadowEstimateBytes(1904, 3040, kFmtBGRA10_XR) == 1904ull * 3040ull * 8ull);
        assert(tiledShadowEstimateBytes(1904, 3040, kFmtBGRA10_XR_sRGB) == 1904ull * 3040ull * 8ull);
        assert(tiledShadowEstimateBytes(1904, 3040, kFmtBGRA8Unorm) == 1904ull * 3040ull * 4ull);
        assert(tiledShadowEstimateBytes(1904, 3040, kFmtRGBA16Float) == 1904ull * 3040ull * 8ull);

        // Targeted blit dirty-shadow flush model (mirrors NBBlitEncoder::flushTiledShadowIfDirty / prepareBlitWriteForTexture)
        struct TexNode {
            bool eligible = false;
            bool dirty = false;
            uint64_t width = 1904, height = 3040;
            uint64_t standingState = 0x100000001ull;
            TexNode *parent = nullptr;
        };
        auto rootOf = [](TexNode *t) -> TexNode * {
            TexNode *cur = t;
            while (cur && !cur->eligible && cur->parent) cur = cur->parent;
            return (cur && cur->eligible) ? cur : nullptr;
        };
        uint32_t flushes = 0;
        auto flushIfDirty = [&](TexNode *t) {
            TexNode *r = rootOf(t);
            if (!r || !r->dirty) return;
            r->dirty = false;
            ++flushes;
        };
        auto prepWrite = [&](TexNode *dst, TexNode *srcRoot, uint64_t ox, uint64_t oy, uint64_t w, uint64_t h) {
            TexNode *dr = rootOf(dst);
            if (!dr) return;
            if (dr->dirty) {
                const bool full = (dst == dr && ox == 0 && oy == 0 && w == dr->width && h == dr->height);
                if (dr != srcRoot && full) dr->dirty = false;
                else flushIfDirty(dr);
            }
            dr->standingState = 0;
        };

        TexNode scanout{true, true, 1904, 3040, 0x100000005ull, nullptr};
        TexNode card{true, true, 1024, 1024, 0x100000009ull, nullptr};
        TexNode cardSrgbView{false, false, 1024, 1024, 0, &card};
        TexNode glyphAtlas{false, false, 512, 512, 0, nullptr};

        // 1. Unrelated blit encoder (buffer copy / glyph atlas upload) -> ZERO shadow flushes!
        prepWrite(&glyphAtlas, nullptr, 0, 0, 512, 512);
        assert(flushes == 0 && scanout.dirty && card.dirty);

        // 2. Blit reading cardSrgbView flushes ONLY card (through parent chain), leaving scanout dirty!
        flushIfDirty(&cardSrgbView);
        assert(flushes == 1 && !card.dirty && scanout.dirty);
        // Repeated read of card in same blit encoder does NOT double-flush!
        flushIfDirty(&card);
        assert(flushes == 1);

        // 3. Partial copy into dirty scanout flushes scanout first and clears standingState!
        prepWrite(&scanout, nullptr, 100, 100, 200, 200);
        assert(flushes == 2 && !scanout.dirty && scanout.standingState == 0);

        // 4. Full-surface overwrite of dirty card discards dirty WITHOUT wasting a shadow->linear flush!
        card.dirty = true; card.standingState = 0x100000009ull;
        prepWrite(&card, rootOf(&glyphAtlas), 0, 0, 1024, 1024);
        assert(flushes == 2 && !card.dirty && card.standingState == 0);

        // 5. Self-copy on dirty scanout flushes before copying and clears standingState!
        scanout.dirty = true; scanout.standingState = 0x100000006ull;
        TexNode *sRoot = rootOf(&scanout);
        flushIfDirty(&scanout);
        prepWrite(&scanout, sRoot, 0, 0, 1904, 3040);
        assert(flushes == 3 && !scanout.dirty && scanout.standingState == 0);

        // 6. Commit flushes any remaining dirty shadows once!
        scanout.dirty = true; card.dirty = true;
        for (TexNode *t : {&scanout, &card}) flushIfDirty(t);
        assert(flushes == 5 && !scanout.dirty && !card.dirty);
    }

    std::puts("PASS: Track B2 + Track 2A + R39 Wave 1 + R40 Wave 3 Metal frontend policies");
    return 0;
}
