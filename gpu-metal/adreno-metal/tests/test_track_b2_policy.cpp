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
};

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
    if (d.height == 0 || d.width > (UINT64_MAX / d.height) || d.width * d.height < 2000000ull) return false;
    if ((d.usage & kUsageRenderTarget) == 0) return false;
    if ((d.usage & (kUsageShaderWrite | kUsagePixelFormatView)) != 0) return false;
    if (d.format != kFmtBGRA8Unorm && d.format != kFmtBGRA8Unorm_sRGB &&
        d.format != kFmtRGBA8Unorm && d.format != kFmtRGBA8Unorm_sRGB &&
        d.format != kFmtBGR10A2Unorm) return false;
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

    // 5. heavySurfaceProducer (<=8.5 ms pipelined, >=2 of 4 >8.5 ms synchronous,
    //    500 ms idle expiry or 2 consecutive fast frames re-enables pipelining, msaaCapped disables)
    {
        SurfaceSyncPolicy::ProducerWindow win{};
        // Fresh process: pipelined.
        assert(!win.isHeavy(100000));
        // Light/normal <= 8.5 ms frames stay pipelined (including exact 8500 us boundary).
        win.record(100000, 4000);
        win.record(116000, 7500);
        win.record(132000, 8500);
        win.record(148000, 8500);
        assert(!win.isHeavy(150000));
        assert(canPipelineWaitUntilScheduled(false, true, false, false, win.isHeavy(150000), true, {validSurf}, {validSurf}));
        // Single > 8.5 ms spike stays pipelined (1 of 4).
        win.record(164000, 11500);
        assert(!win.isHeavy(166000));
        // Second > 8.5 ms sample within 500 ms (2 of 4) switches to synchronous _surfaceReady!
        win.record(180000, 8501);
        assert(win.isHeavy(182000));
        assert(!canPipelineWaitUntilScheduled(false, true, false, false, win.isHeavy(182000), true, {validSurf}, {validSurf}));
        // Fill all 4 slots with heavy frames (13.7 ms).
        win.record(196000, 13700);
        win.record(212000, 13700);
        assert(win.isHeavy(220000));
        // 1 fast frame does not prematurely re-enable pipelining.
        win.record(228000, 4000);
        assert(win.isHeavy(230000));
        // 2 consecutive fast frames (<= 8.5 ms) re-enable pipelining immediately!
        win.record(244000, 8500);
        assert(!win.isHeavy(246000));
        assert(canPipelineWaitUntilScheduled(false, true, false, false, win.isHeavy(246000), true, {validSurf}, {validSurf}));
        // Even while !heavyProducer, an msaaCapped pass disables pipelining.
        assert(!canPipelineWaitUntilScheduled(false, true, false, true, win.isHeavy(246000), true, {validSurf}, {validSurf}));
        // Back to heavy (2 recent heavy samples).
        win.record(300000, 13700);
        win.record(320000, 13700);
        assert(win.isHeavy(300000 + 499999));
        // 500 ms expiry of older sample and 500 ms idle expiry re-enable pipelining!
        assert(!win.isHeavy(300000 + 500000));
        assert(!win.isHeavy(320000 + 500000));
        assert(canPipelineWaitUntilScheduled(false, true, false, false, win.isHeavy(820000), true, {validSurf}, {validSurf}));
        // On resume after 500 ms idle, 1 heavy sample stays pipelined; 2nd triggers sync again.
        win.record(830000, 13700);
        assert(!win.isHeavy(831000));
        win.record(850000, 13700);
        assert(win.isHeavy(851000));
        // Per-sample 500 ms expiry while active: old heavy sample (>500 ms) does not combine with 1 fresh heavy sample.
        SurfaceSyncPolicy::ProducerWindow win2{};
        win2.record(100000, 13700);
        win2.record(350000, 4000);
        win2.record(550000, 4000);
        win2.record(650000, 13700); // t=100000 is 550 ms old -> expired!
        assert(!win2.isHeavy(651000));
    }

    // 6. Track 2A: TILED+UBWC shadow eligibility (backboardd + MercuryPosterExtens + rotation safety)
    {
        // backboardd unrotated 1904x3040 BGRA8 scanout (u=5, fb=1)
        const ShadowSurfaceDesc bbScanout = {2, kFmtBGRA8Unorm, 1904, 3040, 1, 1, 1,
                                             kUsageRenderTarget | kUsageShaderRead, 0, 1, 0};
        assert(isTiledShadowEligible(bbScanout, false));
        assert(!isTiledShadowEligible(bbScanout, true)); // NATIVE_METAL_NO_TILED_SCANOUT disables

        // MercuryPosterExtens unrotated 1904x3040 BGRA8 / BGRA8_sRGB (both fb=0 and fb=1, u=4 and u=5)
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
        bad.usage = kUsageRenderTarget | kUsageShaderRead | kUsagePixelFormatView;
        assert(!isTiledShadowEligible(bad, false)); // PixelFormatView forbidden
        bad.usage = kUsageShaderRead;
        assert(!isTiledShadowEligible(bad, false)); // Must have RenderTarget
        bad = bbScanout; bad.format = kFmtYCbCr420;
        assert(!isTiledShadowEligible(bad, false)); // YCbCr capture target excluded
        bad = bbScanout; bad.format = kFmtRGBA16Float;
        assert(!isTiledShadowEligible(bad, false)); // Unsupported format excluded
        bad = bbScanout; bad.width = 238; bad.height = 380;
        assert(!isTiledShadowEligible(bad, false)); // < 2 Mpx thumbnail excluded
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

    std::puts("PASS: Track B2 + Track 2A large MSAA cap, heavySurfaceProducer, KMD SubmitSurface, and TILED+UBWC shadow policies");
    return 0;
}
