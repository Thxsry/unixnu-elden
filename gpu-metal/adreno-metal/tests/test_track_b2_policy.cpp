// SPDX-License-Identifier: MIT
// Unit tests for Track B2 userspace Metal policies:
// 1. NATIVE_METAL_LARGE_MSAA_CAP parsing and giant memoryless 4x MSAA pass qualification
// 2. KMD SubmitSurface waitUntilScheduled pipelining vs synchronous fallback gating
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

    std::puts("PASS: Track B2 large MSAA cap, heavySurfaceProducer, and KMD SubmitSurface waitUntilScheduled policies");
    return 0;
}
