/* SPDX-License-Identifier: MIT */
/* ASan+UBSan host unit tests for R40 Wave 3 A830 KMD smoothness optimizations:
 * 1. NativeAdrenoSubmit RB0 proven-light hysteresis (prevents 1-spike RB1 eviction bounce for ~2.5-3.5 ms clients)
 * 2. Immediate RB1 eviction on >= 12 ms heavyweight frame, >= 2 of 4 > 6 ms spikes, EMA > 4.5 ms, or > 500 ms idle expiry
 * host-test: NativeAdrenoMemory.cpp NativeAdrenoSmmuMemory.cpp NativeAdrenoVm.cpp NativeAdrenoRing.cpp NativeAdrenoSubmit.cpp
 */
#include "XnuMemoryFixture.h"
#include "NativeAdrenoSubmit.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

static unsigned gChecks = 0;
#define CHECK(x) do { ++gChecks; if (!(x)) { std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); std::exit(1); } } while (0)

#define SMMU_BYTES 0x40000
#define CB 0x22000

IOReturn NativeAdrenoQueryCpu4K(NativeAdrenoCpuState *out) { CHECK(out); *out = {}; return kIOReturnSuccess; }
IOReturn NativeAdrenoMaintainOwnedPages(void *mapping, size_t bytes, NativeAdrenoCacheOperation)
{
    CHECK(mapping && bytes && !(((uintptr_t)mapping | bytes) & 4095));
    ++fixture.cache_calls;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSetPagesCacheMode(const NativeAdrenoPhysicalSpan *spans, size_t count, bool)
{
    return spans && count ? kIOReturnSuccess : kIOReturnBadArgument;
}
IOReturn NativeAdrenoReassertWriteCombined(const NativeAdrenoPhysicalSpan *spans, size_t count, uint32_t *reset)
{
    if (reset) *reset = 0;
    return spans && count ? kIOReturnSuccess : kIOReturnBadArgument;
}
IOReturn NativeAdrenoMaintainPhysicalPages(uint64_t, size_t, NativeAdrenoCacheOperation)
{
    return kIOReturnSuccess;
}

extern "C" bool host_preempt_active;
extern "C" uint32_t host_preempt_level;

namespace {
uint32_t mmio[SMMU_BYTES / 4];
int mread32(void *, size_t at, uint32_t *v) { *v = mmio[at / 4]; return 0; }
int mread64(void *, size_t at, uint64_t *v) { std::memcpy(v, mmio + at / 4, 8); return 0; }
int mwrite32(void *, size_t at, uint32_t v) { mmio[at / 4] = v; return 0; }
int mwrite64(void *, size_t at, uint64_t v) { std::memcpy(mmio + at / 4, &v, 8); return 0; }
int mbarrier(void *) { return 0; }

struct CpPeer {
    std::vector<uint32_t> regs;
    CpPeer() : regs(0x10000, 0) {}
} cp;
int cwrite(void *, uint32_t reg, uint32_t v) { cp.regs[reg] = v; return 0; }
int cread(void *, uint32_t reg, uint32_t *v) { *v = cp.regs[reg]; return 0; }
int cbarrier(void *) { return 0; }
int cpublish(void *, const volatile uint32_t *, size_t) { return 0; }
int cacquire(void *, volatile uint32_t *, size_t) { return 0; }

alignas(64) uint32_t ringmem0[8192], fencemem0[1024];
alignas(64) uint32_t ringmem1[8192], fencemem1[1024];
NativeAdrenoRingIo ringio{&cp, cwrite, cread, cbarrier, nullptr, nullptr, nullptr};
NativeAdrenoRingCache ringcache{&cp, cpublish, cacquire};
} // namespace

int main()
{
    std::memset(mmio, 0, sizeof(mmio));
    std::memset(ringmem0, 0, sizeof(ringmem0));
    std::memset(fencemem0, 0, sizeof(fencemem0));
    std::memset(ringmem1, 0, sizeof(ringmem1));
    std::memset(fencemem1, 0, sizeof(fencemem1));
    cp = CpPeer{};

    ArmSmmu4KIo smmuio{nullptr, SMMU_BYTES, mread32, mread64, mwrite32, mwrite64, mbarrier};
    mmio[0x20 / 4] = (1u << 30) | (1u << 27) | (4u << 9) | 8;
    mmio[0x24 / 4] = 0x40000010;
    mmio[0x28 / 4] = 0x1433;
    mmio[0] = 0x436;
    for (unsigned i = 0; i < 8; ++i) mmio[(0xc00 + 4 * i) / 4] = 0x20000;
    mmio[0x800 / 4] = (1u << 31) | 9;
    mmio[0xc00 / 4] = 3;

    NativeAdrenoTablePages tables;
    NativeAdrenoMemory object;
    ArmSmmu4KLiveArena arena;
    ArmSmmu4KLiveState state{};
    ArmSmmu4KLiveVisibility visibility;
    ArmSmmu4KStreamState streams{};
    ArmSmmu4KStream routes[2] = {{2, 0}, {4, 1}};
    ArmSmmu4KStreamResult route_result{};
    CHECK(NativeAdrenoPrepareSmmuMemory(&tables, 32, 40, 0x800000, 65536, 0, 16, &arena, &state, &visibility) == 0);
    ArmSmmu4KContextConfig context{};
    context.lower = &arena.config;
    context.lower_tables = &state.tables;
    context.id0 = mmio[0x20 / 4];
    context.id2 = mmio[0x28 / 4];
    context.asid = 1;
    context.coherent_walk = 1;
    context.continue_after_fault = 1;
    ArmSmmu4KContextImage image{};
    ArmSmmu4KContextConfig actual = context;
    CHECK(ArmSmmu4KEncodeContext(&actual, &image) == ArmSmmu4KSuccess);
    mmio[0x1008 / 4] = image.cbar;
    mmio[0x1808 / 4] = image.cba2r;
    mmio[CB / 4] = image.sctlr;
    mmio[(CB + 0x10) / 4] = image.tcr2;
    mmio[(CB + 0x30) / 4] = image.tcr;
    std::memcpy(mmio + (CB + 0x20) / 4, &image.ttbr0, 8);
    std::memcpy(mmio + (CB + 0x28) / 4, &image.ttbr1, 8);
    mmio[(CB + 0x38) / 4] = image.mair0;
    CHECK(ArmSmmu4KAttachStreams(&smmuio, &streams, routes, 2, 2, &context, &route_result) == 0);

    NativeAdrenoVm vm;
    NativeAdrenoVmRegion lower{&tables, &arena, &state};
    CHECK(vm.attach(&smmuio, &context, &streams, &lower, nullptr, 32, 1000) == kIOReturnSuccess);
    vm.setFenceSource(&fencemem0[1]);
    vm.setSecondaryFenceSource(&fencemem1[1]);
    CHECK(object.allocate(8192, 40, false, 8192) == kIOReturnSuccess);
    CHECK(object.makeWriteCombined() == kIOReturnSuccess);
    uint64_t handle = 0;
    CHECK(vm.map(&object, 0, 0x800000, 3, 0, 2, &handle) == kIOReturnSuccess);

    NativeAdrenoRing ring0, ring1;
    ring0.setRingId(0u);
    ring1.setRingId(1u);
    CHECK(ring0.attach(&ringio, &ringcache, ringmem0, sizeof(ringmem0), 0x100000, fencemem0, sizeof(fencemem0), 0x108000) == kIOReturnSuccess);
    CHECK(ring1.attach(&ringio, &ringcache, ringmem1, sizeof(ringmem1), 0x200000, fencemem1, sizeof(fencemem1), 0x208000) == kIOReturnSuccess);

    NativeAdrenoSubmit submit;
    CHECK(submit.attach(&vm, &ring0) == kIOReturnSuccess);
    submit.attachSecondaryRing(&ring1);
    host_preempt_active = true;
    host_preempt_level = 0;

    NativeAdrenoSubmitBuffer buf{handle, 0x800000, 256};
    const uint32_t lightQ = 40u; /* range 5 */
    const uint32_t lightRange = lightQ / NativeAdrenoSubmitRangeQueues;
    uint64_t tUs = 100000u;

    auto runJob = [&](uint32_t durUs, uint32_t expectRing) {
        uint32_t f = 0, r = 0;
        CHECK(submit.submit(&buf, 1, lightQ, &f, &r, 7, NativeAdrenoRingSourceExternal, false, tUs, true, nullptr, true, 0, nullptr, 0) == kIOReturnSuccess);
        CHECK(NativeAdrenoFenceRing(f) == expectRing);
        tUs += durUs;
        if (expectRing == 0u) {
            fencemem0[1] = NativeAdrenoFenceSeq(f);
            fencemem0[0] = ring0.writeIndex();
        } else {
            fencemem1[1] = NativeAdrenoFenceSeq(f);
            fencemem1[0] = ring1.writeIndex();
        }
        CHECK(submit.retireCompleted(tUs) == kIOReturnSuccess);
        tUs += 500u;
    };

    /* 1. Unproven client starts on RB1. */
    CHECK(submit.targetRingForClient(lightRange, false, NativeAdrenoRingSourceExternal, tUs) == 1u);

    /* 2. 4 light completions (2.5-2.9 ms) promote client onto RB0. */
    runJob(2500u, 1u);
    runJob(2800u, 1u);
    runJob(2900u, 1u);
    runJob(2700u, 1u);
    CHECK(submit.targetRingForClient(lightRange, false, NativeAdrenoRingSourceExternal, tUs) == 0u);

    /* 3. Single isolated 7.5 ms spike: EMA ~3.94 ms <= 4.5 ms, only 1/4 > 6 ms, < 12 ms -> STAYS ON RB0! */
    runJob(7500u, 0u);
    CHECK(submit.targetRingForClient(lightRange, false, NativeAdrenoRingSourceExternal, tUs) == 0u);

    /* 4. Next light 2.8 ms frame stays on RB0 without bounce. */
    runJob(2800u, 0u);
    CHECK(submit.targetRingForClient(lightRange, false, NativeAdrenoRingSourceExternal, tUs) == 0u);

    /* 5. Second >6 ms spike within 4-sample window (2/4 > 6 ms) -> EVICTS cleanly to RB1! */
    runJob(7200u, 0u);
    CHECK(submit.targetRingForClient(lightRange, false, NativeAdrenoRingSourceExternal, tUs) == 1u);

    /* 6. Re-prove with 4 light frames -> back on RB0. */
    runJob(2500u, 1u);
    runJob(2600u, 1u);
    runJob(2700u, 1u);
    runJob(2500u, 1u);
    CHECK(submit.targetRingForClient(lightRange, false, NativeAdrenoRingSourceExternal, tUs) == 0u);

    /* 7. Single heavyweight >= 12 ms frame -> IMMEDIATELY EVICTS to RB1! */
    runJob(12500u, 0u);
    CHECK(submit.targetRingForClient(lightRange, false, NativeAdrenoRingSourceExternal, tUs) == 1u);

    /* 8. Sustained creeping EMA > 4.5 ms without hitting >6 ms -> EVICTS to RB1! */
    runJob(2400u, 1u);
    runJob(2500u, 1u);
    runJob(2600u, 1u);
    runJob(2500u, 1u);
    CHECK(submit.targetRingForClient(lightRange, false, NativeAdrenoRingSourceExternal, tUs) == 0u);
    runJob(5200u, 0u); /* EMA ~3180 */
    runJob(5400u, 0u); /* EMA ~3735 */
    runJob(5600u, 0u); /* EMA ~4201 */
    CHECK(submit.targetRingForClient(lightRange, false, NativeAdrenoRingSourceExternal, tUs) == 0u);
    runJob(5800u, 0u); /* EMA ~4601 > 4500 -> evicted! */
    CHECK(submit.targetRingForClient(lightRange, false, NativeAdrenoRingSourceExternal, tUs) == 1u);

    /* 9. Re-promotes cleanly once EMA drops back <= 3.5 ms (all 4 samples already <= 6 ms),
     *    then >500 ms idle expires sticky latch -> returns to RB1 until re-proven. */
    runJob(2400u, 1u); /* EMA ~3529 > 3500 -> stays RB1 */
    runJob(2500u, 1u); /* EMA ~3015 <= 3500 & 4/4 <= 6000 -> promoted back to RB0! */
    CHECK(submit.targetRingForClient(lightRange, false, NativeAdrenoRingSourceExternal, tUs) == 0u);
    CHECK(submit.targetRingForClient(lightRange, false, NativeAdrenoRingSourceExternal, tUs + 600000u) == 1u);

    NativeAdrenoRingClock rclock{&cp, [](void *) -> uint64_t { return 0; }, [](void *) -> int { return 0; }};
    uint32_t obs0 = 0, obs1 = 0;
    CHECK(ring0.wait(ring0.lastSubmitted(), &rclock, 0, &obs0) == NativeAdrenoRingFenceComplete);
    CHECK(ring1.wait(ring1.lastSubmitted(), &rclock, 0, &obs1) == NativeAdrenoRingFenceComplete);
    CHECK(submit.detach() == kIOReturnSuccess);
    CHECK(ring1.detach() == kIOReturnSuccess);
    CHECK(ring0.detach() == kIOReturnSuccess);
    host_preempt_active = false;
    host_preempt_level = 0;

    std::printf("PASS: Wave 3 KMD RB0 proven-light hysteresis (1-spike retention, 2-spike/12ms/4.5ms-EMA/idle eviction) (%u checks)\n", gChecks);
    return 0;
}
