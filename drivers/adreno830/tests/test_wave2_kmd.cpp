/* SPDX-License-Identifier: MIT */
/* Comprehensive ASan+UBSan host unit tests for Wave 2 A830 KMD optimizations:
 * 1. NativeAdrenoSyncObj::isOrderedForRing (same-ring FIFO, cross-ring hazard, mixed rings, 31-bit wraparound, 64-pt coalesce)
 * 2. A830Preempt::boostRing1ForFence (immediate RB1 priority inheritance, retire release, 16 ms cap, future-seq clamp)
 * 3. A830Fence shared read-only status page (R2-1 lock-free dual-ring fences, fault/suspend/lost counters)
 * 4. NativeAdrenoMemory async 48 KiB clean-page bitmap & prezeroPoolStep (security zero-before-handoff, split/merge)
 * 5. NativeAdrenoTablePages O(log N) contains(), recycled 4 KiB page-table slab pool, and fast ArmSmmu4KLive batch map/unmap
 * host-test: NativeAdrenoMemory.cpp NativeAdrenoSmmuMemory.cpp NativeAdrenoRing.cpp NativeAdrenoSync.cpp A830Preempt.cpp A830Fence.cpp Adreno830Status.cpp
 */
#include "XnuMemoryFixture.h"
#include "A830Cp.h"
#include "A830Fence.h"
#include "A830Irq.h"
#include "A830Preempt.h"
#include "A830Recovery.h"
#include "A830Regs.h"
#include "NativeAdrenoABI.h"
#include "NativeAdrenoMemory.h"
#include "NativeAdrenoSmmuMemory.h"
#include "NativeAdrenoSync.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

static unsigned gChecks = 0;
#define CHECK(x) do { ++gChecks; if (!(x)) { std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); std::exit(1); } } while (0)

/* ---- Minimal host doubles for NativeAdrenoMemory, A830Preempt, A830Fence, and OSObject/NativeAdrenoSyncObj ---- */

IOReturn NativeAdrenoQueryCpu4K(NativeAdrenoCpuState *out)
{
    CHECK(out);
    *out = {};
    return kIOReturnSuccess;
}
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

IOReturn A830Cp::waitIdle(uint32_t) { return kIOReturnSuccess; }
extern "C" void adreno830_recovery_report(uint8_t, uint64_t) {}

/* A830Sched host doubles for A830Fence.cpp */
static uint64_t gFakeAbs = 1000000000ull;
uint64_t a830Now(void) { return gFakeAbs; }
uint64_t a830NsToAbs(uint64_t ns) { return ns; }
uint64_t a830AbsToNs(uint64_t abs) { return abs; }
uint64_t a830AbsToUs(uint64_t abs) { return abs / 1000ull; }
int a830AssertWait(void *, uint64_t) { return A830WaitWaiting; }
void a830ClearWait(void) {}
int a830Block(void) { return A830WaitTimedOut; }
void a830Wakeup(void *) {}
struct A830Call { int dummy; };
static A830Call gDummyCall{};
A830Call *a830CallAllocate(void (*)(void *, void *), void *) { return &gDummyCall; }
void a830CallFree(A830Call *) {}
bool a830CallEnter(A830Call *, uint64_t) { return true; }
bool a830CallEnterDelayed(A830Call *, uint64_t) { return true; }
bool a830CallCancel(A830Call *) { return true; }
bool A830Irq::probe(uint32_t *, uint64_t *, uint32_t *) { return false; }
void A830Irq::escalate(A830FaultKind, uint16_t, uint64_t) {}
void A830Irq::kickRetire() {}

/* Test the REAL production NativeAdrenoSyncObj directly under ASan + UBSan! */
static uint64_t makePair(uint32_t c0, uint32_t c1)
{
    return (uint64_t(c1 & 0x7FFFFFFFu) << 32) | uint64_t(c0 & 0x7FFFFFFFu);
}

static void testRingOrderedSync()
{
    NativeAdrenoSyncObj *s = NativeAdrenoSyncObj::withInitialValue(1);
    CHECK(s != nullptr);
    uint64_t cur = 0;
    uint32_t same = 0, cross = 0;

    /* 1. Already met initial value. */
    CHECK(s->isOrderedForRing(0, 0, makePair(0, 0), &cur, &same, &cross));
    CHECK(cur == 1 && same == 0 && cross == 0);
    CHECK(s->isOrderedForRing(1, 1, makePair(0, 0), &cur, &same, &cross));
    CHECK(cur == 1 && same == 0 && cross == 0);

    /* 2. Wait-before-signal: unpromised value must block. */
    CHECK(!s->isOrderedForRing(2, 0, makePair(0, 0), &cur, &same, &cross));
    CHECK(cur == 1 && same == 0 && cross == 0);

    /* 3. Same-ring RB0 pending point: immediately ordered on RB0, cross-ring hazard on RB1. */
    const uint32_t f_rb0_10 = NativeAdrenoMakeFence(0, 10);
    CHECK(s->attachPoint(5, f_rb0_10, makePair(9, 0)) == kIOReturnSuccess);
    CHECK(s->isOrderedForRing(5, 0, makePair(9, 0), &cur, &same, &cross));
    CHECK(cur == 1 && same == f_rb0_10 && cross == 0);
    CHECK(!s->isOrderedForRing(5, 1, makePair(9, 0), &cur, &same, &cross));
    CHECK(cur == 1 && same == 0 && cross == f_rb0_10);

    /* 4. Cross-ring RB1 point attached at value=7: RB0 waiting on 7 must report cross_fence=RB1#20. */
    const uint32_t f_rb1_20 = NativeAdrenoMakeFence(1, 20);
    CHECK(s->attachPoint(7, f_rb1_20, makePair(9, 19)) == kIOReturnSuccess);
    CHECK(!s->isOrderedForRing(7, 0, makePair(9, 19), &cur, &same, &cross));
    CHECK(cross == f_rb1_20 && same == 0);

    /* 5. Mixed-ring safety: RB0 attaches value=8 while RB1#20 (value=7) is STILL in flight.
     *    RB0 waiting on 8 MUST still wait for earlier RB1#20 until RB1 retires 20. */
    const uint32_t f_rb0_11 = NativeAdrenoMakeFence(0, 11);
    CHECK(s->attachPoint(8, f_rb0_11, makePair(9, 19)) == kIOReturnSuccess);
    CHECK(!s->isOrderedForRing(8, 0, makePair(9, 19), &cur, &same, &cross));
    CHECK(cross == f_rb1_20);
    /* Once RB1 retires 20, RB0 waiting on 8 immediately succeeds with same=f_rb0_11 (zero CPU wait on RB0#11!). */
    CHECK(s->isOrderedForRing(8, 0, makePair(9, 20), &cur, &same, &cross));
    CHECK(cur == 7 && same == f_rb0_11 && cross == 0);
    /* Once RB0 retires 11, completed! */
    CHECK(s->isOrderedForRing(8, 0, makePair(11, 20), &cur, &same, &cross));
    CHECK(cur == 8 && same == 0 && cross == 0);
    s->release();

    /* 6. 31-bit wraparound safety across 0x7FFFFFFF -> 1 on both rings! */
    NativeAdrenoSyncObj *w = NativeAdrenoSyncObj::withInitialValue(0);
    CHECK(w != nullptr);
    const uint32_t near_max = 0x7FFFFFFEu;
    const uint32_t max31 = 0x7FFFFFFFu;
    const uint32_t wrapped1 = 1u;
    const uint32_t wrapped2 = 2u;
    CHECK(w->attachPoint(10, NativeAdrenoMakeFence(1, near_max), makePair(0, near_max - 1u)) == kIOReturnSuccess);
    CHECK(w->attachPoint(11, NativeAdrenoMakeFence(1, max31), makePair(0, near_max - 1u)) == kIOReturnSuccess);
    CHECK(w->attachPoint(12, NativeAdrenoMakeFence(1, wrapped1), makePair(0, near_max - 1u)) == kIOReturnSuccess);
    CHECK(w->attachPoint(13, NativeAdrenoMakeFence(1, wrapped2), makePair(0, near_max - 1u)) == kIOReturnSuccess);
    /* RB1 waiting on 13 gets newest wrapped2 immediately; RB0 waiting on 13 gets cross=RB1#wrapped2. */
    CHECK(w->isOrderedForRing(13, 1, makePair(0, near_max - 1u), &cur, &same, &cross));
    CHECK(same == NativeAdrenoMakeFence(1, wrapped2) && cross == 0);
    CHECK(!w->isOrderedForRing(13, 0, makePair(0, max31), &cur, &same, &cross));
    CHECK(cur == 11 && cross == NativeAdrenoMakeFence(1, wrapped2));
    CHECK(w->isOrderedForRing(13, 0, makePair(0, wrapped2), &cur, &same, &cross));
    CHECK(cur == 13 && same == 0 && cross == 0);
    w->release();

    /* 7. Full 64-point coalescing across mixed rings + host signal override. */
    NativeAdrenoSyncObj *c = NativeAdrenoSyncObj::withInitialValue(0);
    CHECK(c != nullptr);
    for (uint32_t i = 1; i <= 70; ++i) {
        CHECK(c->attachPoint(i, NativeAdrenoMakeFence(0, i), makePair(0, 0)) == kIOReturnSuccess);
    }
    CHECK(c->isOrderedForRing(70, 0, makePair(0, 0), &cur, &same, &cross));
    CHECK(same == NativeAdrenoMakeFence(0, 70) && cross == 0);
    CHECK(c->attachPoint(71, NativeAdrenoMakeFence(1, 5), makePair(0, 0)) == kIOReturnSuccess);
    CHECK(!c->isOrderedForRing(71, 0, makePair(0, 0), &cur, &same, &cross));
    CHECK(cross == NativeAdrenoMakeFence(1, 5));
    CHECK(c->signalHost(80, makePair(0, 0)) == kIOReturnSuccess);
    CHECK(c->isOrderedForRing(80, 0, makePair(0, 0), &cur, &same, &cross));
    CHECK(cur == 80 && same == 0 && cross == 0);
    c->release();
}

namespace {
struct PreemptHw {
    std::vector<uint32_t> regs;
    uint64_t now_ns = 1000000000ull;
    PreemptHw() : regs(0x30000, 0) {}
    void reset()
    {
        std::fill(regs.begin(), regs.end(), 0u);
        now_ns = 1000000000ull;
        regs[A8XX_GMUAO_AHB_FENCE_CTRL] = A830_AHB_FENCE_CTRL_ALLOW;
        regs[A8XX_GMUCX_RPMH_POWER_STATE] = A830_GMU_RPMH_POWER_STATE_ACTIVE;
    }
} gHw;

alignas(64) uint32_t gR0[8192], gR1[8192], gM0[1024], gM1[1024], gPost[64];
alignas(64) uint8_t gRec0[4096], gRec1[4096], gSmmu0[4096], gSmmu1[4096];

int pw32(void *, uint32_t r, uint32_t v) { gHw.regs[r] = v; return 0; }
int pr32(void *, uint32_t r, uint32_t *v) { *v = gHw.regs[r]; return 0; }
int pbar(void *) { return 0; }
int pfs(void *, int, uint32_t *s) { *s = 0; return 0; }
void pdel(void *, uint32_t us) { gHw.now_ns += uint64_t(us) * 1000ull; }
uint64_t pnow(void *) { return gHw.now_ns; }

void finishSwitch(A830Preempt &p)
{
    CHECK(p.state() == A830PreemptTriggered);
    gHw.regs[A8XX_CP_CONTEXT_SWITCH_CNTL] &= ~A8XX_CP_CONTEXT_SWITCH_CNTL_STOP;
    p.onSwIrq();
}
} // namespace

static void testPreemptPriorityInheritance()
{
    gHw.reset();
    std::memset(gR0, 0, sizeof(gR0));
    std::memset(gR1, 0, sizeof(gR1));
    std::memset(gM0, 0, sizeof(gM0));
    std::memset(gM1, 0, sizeof(gM1));
    std::memset(gRec0, 0, sizeof(gRec0));
    std::memset(gRec1, 0, sizeof(gRec1));
    std::memset(gSmmu0, 0, sizeof(gSmmu0));
    std::memset(gSmmu1, 0, sizeof(gSmmu1));

    NativeAdrenoRing r0, r1;
    NativeAdrenoRingIo rio{&gHw, pw32, pr32, pbar, &gHw, pfs, pdel};
    NativeAdrenoRingCache cache{&gHw, nullptr, nullptr};
    CHECK(r0.attach(&rio, &cache, gR0, sizeof(gR0), 0x30000, gM0, sizeof(gM0), 0x10000) == kIOReturnSuccess);
    CHECK(r1.attach(&rio, &cache, gR1, sizeof(gR1), 0x40000, gM1, sizeof(gM1), 0x20000) == kIOReturnSuccess);
    r0.setRingId(0);
    r1.setRingId(1);

    NativeAdrenoGpuBuffer bufs[GpuBufferCount]{};
    bufs[GpuBufferRing] = {0, sizeof(gR0), 0x30000, gR0};
    bufs[GpuBufferRing1] = {0, sizeof(gR1), 0x40000, gR1};
    bufs[GpuBufferMemptrs] = {0, sizeof(gM0), 0x10000, gM0};
    bufs[GpuBufferMemptrs1] = {0, sizeof(gM1), 0x20000, gM1};
    bufs[GpuBufferPreempt0] = {0, sizeof(gRec0), 0x50000, gRec0};
    bufs[GpuBufferPreempt1] = {0, sizeof(gRec1), 0x60000, gRec1};
    bufs[GpuBufferSmmuInfo0] = {0, sizeof(gSmmu0), 0x70000, gSmmu0};
    bufs[GpuBufferSmmuInfo1] = {0, sizeof(gSmmu1), 0x80000, gSmmu1};
    bufs[GpuBufferPostamble] = {0, sizeof(gPost), 0x90000, gPost};

    A830Preempt preempt;
    A830Cp cp;
    A830PreemptIo pio{&gHw, pw32, pr32, pbar, &gHw, pfs, pdel, pnow};
    CHECK(preempt.init(pio, &r0, &r1, bufs, A830PreemptLevel0) == kIOReturnSuccess);
    preempt.hwInit(0x0001000012340000ull);
    CHECK(preempt.start(&cp, 1000) == kIOReturnSuccess);
    CHECK(preempt.curRing() == 0u);

    /* Both RB0 and RB1 have work in flight at t=1.000s (RB1 seq 1 & 2, RB0 seq 1). */
    CHECK(preempt.flushRing(0, 10, 1) == kIOReturnSuccess);
    CHECK(preempt.flushRing(1, 20, 2) == kIOReturnSuccess);
    CHECK(preempt.state() == A830PreemptNone && preempt.curRing() == 0u);

    /* Only 1 ms elapsed (< 8 ms fairness threshold): normal trigger stays on RB0. */
    gHw.now_ns += 1000000ull;
    preempt.trigger();
    CHECK(preempt.state() == A830PreemptNone && preempt.curRing() == 0u);

    /* Compositor (RB0) hits surface hazard on RB1 seq 2 -> immediate priority inheritance boost! */
    a830_preempt_boost_ring1(2u);
    CHECK(preempt.state() == A830PreemptTriggered);
    finishSwitch(preempt);
    CHECK(preempt.curRing() == 1u);

    /* RB1 finishes seq 1 (not yet target seq 2): RB1 retains the GPU! */
    gM1[A830_MEMPTRS_FENCE / 4] = 1u;
    preempt.onRetire();
    CHECK(preempt.state() == A830PreemptNone && preempt.curRing() == 1u);

    /* RB1 finishes target seq 2: immediately hands GPU back to pending RB0! */
    gM1[A830_MEMPTRS_FENCE / 4] = 2u;
    preempt.onRetire();
    CHECK(preempt.state() == A830PreemptTriggered);
    finishSwitch(preempt);
    CHECK(preempt.curRing() == 0u);

    /* Verify safety cap: if RB1 stalls for >= 16 ms during a PI boost, RB0 reclaims the GPU! */
    CHECK(preempt.flushRing(1, 30, 3) == kIOReturnSuccess);
    a830_preempt_boost_ring1(999u); /* bogus future seq clamped to submitted_seq_[1]==3 */
    CHECK(preempt.state() == A830PreemptTriggered);
    finishSwitch(preempt);
    CHECK(preempt.curRing() == 1u);
    gHw.now_ns += 17000000ull;
    preempt.trigger();
    CHECK(preempt.state() == A830PreemptTriggered);
    finishSwitch(preempt);
    CHECK(preempt.curRing() == 0u);

    preempt.disable();
}

static void testSharedStatusPage()
{
    alignas(64) volatile uint32_t m0[16]{};
    alignas(64) volatile uint32_t m1[16]{};
    alignas(64) NativeAdrenoAbiStatusPage page{};
    page.magic = NativeAdrenoStatusPageMagic;
    page.version = NativeAdrenoStatusPageVersion;

    A830Fence fence;
    A830FenceConfig cfg{m0, nullptr, 500, 2000, 16};
    CHECK(fence.start(cfg) == kIOReturnSuccess);
    fence.setSecondaryMemptrs(m1);
    A830Fence::setStatusPage(&page);

    m0[1] = 42u;
    m1[1] = 7u;
    fence.signal();
    CHECK(page.rb0_completed == 42u && page.rb1_completed == 7u);
    CHECK(page.fault_seq == 0u && page.suspend_seq == 0u && page.device_lost == 0u);

    /* 31-bit wraparound publication */
    m0[1] = 0x7FFFFFFFu;
    m1[1] = 0x80000003u; /* bit 31 stripped to 31-bit seqno 3 */
    fence.signal();
    CHECK(page.rb0_completed == 0x7FFFFFFFu && page.rb1_completed == 3u);

    A830Fence::noteStatusFault();
    CHECK(page.fault_seq == 1u);
    A830Fence::noteStatusSuspend();
    CHECK(page.suspend_seq == 1u);
    fence.markLost();
    CHECK(page.device_lost == 1u && page.fault_seq == 2u);
    fence.clearLost();
    CHECK(page.device_lost == 0u);
    fence.forceComplete(100u);
    CHECK(page.rb0_completed == 100u);

    A830Fence::setStatusPage(nullptr);
}

static void noopLock(void *) {}

static void testAsyncPoolPrezero()
{
    fixture = MemoryFixture{};
    CHECK(NativeAdrenoMemory::reservePool(36, 4u << 20) == kIOReturnSuccess);
    uint64_t before[4]{}, after[4]{};
    NativeAdrenoMemory::prezeroStats(before);

    /* 1. Allocate before pre-zeroing: sync zero fallback (miss). */
    NativeAdrenoMemory a;
    CHECK(a.allocatePooled(256u << 10, 36) == kIOReturnSuccess);
    /* Still unzeroed until finishPooled: holdForDevice MUST refuse! */
    CHECK(a.holdForDevice() == kIOReturnNotReady);
    std::memset(a.mapping(), 0xA5, a.bytes());
    CHECK(a.finishPooled(true) == kIOReturnSuccess);
    CHECK(a.holdForDevice() == kIOReturnSuccess);
    const auto *pa = static_cast<const uint8_t *>(a.mapping());
    for (size_t i = 0; i < a.bytes(); ++i) CHECK(pa[i] == 0u);
    CHECK(a.retireAfterQuiescence() == kIOReturnSuccess);
    /* Poison before release to prove release marks pages dirty. */
    std::memset(a.mapping(), 0x5A, a.bytes());
    CHECK(a.release() == kIOReturnSuccess);

    NativeAdrenoMemory::prezeroStats(after);
    CHECK(after[1] == before[1] + 1u);

    /* 2. Run background prezeroPoolStep in 256 KiB chunks until entire 4 MiB pool is clean. */
    unsigned steps = 0;
    while (NativeAdrenoMemory::prezeroPoolStep(256u << 10, true, noopLock, noopLock, nullptr)) {
        ++steps;
        CHECK(steps <= 32u);
    }
    CHECK(steps == 16u); /* 4 MiB / 256 KiB = 16 chunks */

    /* 3. Allocate now: MUST get pre-zeroed hit with zeroed bytes and immediate holdForDevice! */
    NativeAdrenoMemory::prezeroStats(before);
    NativeAdrenoMemory b, c;
    CHECK(b.allocatePooled(512u << 10, 36) == kIOReturnSuccess);
    CHECK(c.allocatePooled(512u << 10, 36) == kIOReturnSuccess);
    /* Already zeroed: holdForDevice succeeds immediately, finishPooled is O(1) no-op! */
    CHECK(b.holdForDevice() == kIOReturnSuccess);
    CHECK(b.finishPooled(true) == kIOReturnSuccess);
    const auto *pb = static_cast<const uint8_t *>(b.mapping());
    for (size_t i = 0; i < b.bytes(); ++i) CHECK(pb[i] == 0u);
    NativeAdrenoMemory::prezeroStats(after);
    CHECK(after[0] == before[0] + 2u && after[1] == before[1]);

    /* 4. Poison b, release b (creates dirty 512 KiB hole at [0, 512K), while c holds [512K, 1M) and [1M, 4M) is clean). */
    CHECK(b.retireAfterQuiescence() == kIOReturnSuccess);
    std::memset(b.mapping(), 0xEE, b.bytes());
    CHECK(b.release() == kIOReturnSuccess);
    /* 4a. Allocate 512 KiB while both dirty [0,512K) and clean [1M,4M) exist -> clean-fit preference picks clean! */
    NativeAdrenoMemory clean_pick;
    CHECK(clean_pick.allocatePooled(512u << 10, 36) == kIOReturnSuccess);
    CHECK(clean_pick.holdForDevice() == kIOReturnSuccess);
    /* 4b. Allocate remaining 2560 KiB clean, then 512 KiB MUST come from dirty [0, 512K) -> MUST sync-zero! */
    NativeAdrenoMemory rest_clean;
    CHECK(rest_clean.allocatePooled(2560u << 10, 36) == kIOReturnSuccess);
    CHECK(rest_clean.holdForDevice() == kIOReturnSuccess);
    NativeAdrenoMemory dirty_reclaim;
    CHECK(dirty_reclaim.allocatePooled(512u << 10, 36) == kIOReturnSuccess);
    CHECK(dirty_reclaim.holdForDevice() == kIOReturnNotReady);
    CHECK(dirty_reclaim.finishPooled(true) == kIOReturnSuccess);
    CHECK(dirty_reclaim.holdForDevice() == kIOReturnSuccess);
    const auto *pdirty = static_cast<const uint8_t *>(dirty_reclaim.mapping());
    for (size_t i = 0; i < dirty_reclaim.bytes(); ++i) CHECK(pdirty[i] == 0u);
    CHECK(dirty_reclaim.retireAfterQuiescence() == kIOReturnSuccess);
    CHECK(dirty_reclaim.release() == kIOReturnSuccess);
    CHECK(rest_clean.retireAfterQuiescence() == kIOReturnSuccess);
    CHECK(rest_clean.release() == kIOReturnSuccess);
    CHECK(clean_pick.retireAfterQuiescence() == kIOReturnSuccess);
    CHECK(clean_pick.release() == kIOReturnSuccess);
    CHECK(c.release() == kIOReturnSuccess);
    /* 4c. Now allocate full 4 MiB spanning dirty + clean -> MUST sync-zero because some pages are dirty! */
    NativeAdrenoMemory full_span;
    CHECK(full_span.allocatePooled(4096u << 10, 36) == kIOReturnSuccess);
    CHECK(full_span.holdForDevice() == kIOReturnNotReady);
    CHECK(full_span.finishPooled(true) == kIOReturnSuccess);
    CHECK(full_span.release() == kIOReturnSuccess);
}

static int smmuR32(void *, size_t, uint32_t *v) { *v = 0; return 0; }
static int smmuR64(void *, size_t, uint64_t *v) { *v = 0; return 0; }
static int smmuW32(void *c, size_t, uint32_t) { if (c) ++(*static_cast<unsigned *>(c)); return 0; }
static int smmuW64(void *, size_t, uint64_t) { return 0; }
static int smmuBar(void *) { return 0; }

static void testSmmuTablePoolAndFastBatch()
{
    fixture = MemoryFixture{};
    unsigned tlb_writes = 0;
    ArmSmmu4KIo smmu_io{&tlb_writes, 0x40000, smmuR32, smmuR64, smmuW32, smmuW64, smmuBar};
    NativeAdrenoTablePages::enableTablePool(true);
    {
        NativeAdrenoTablePages t1;
        ArmSmmu4KLiveArena arena{};
        ArmSmmu4KLiveState state{};
        ArmSmmu4KLiveVisibility vis{};
        const uint64_t base = 0x20000000ull;
        constexpr size_t pages = 4096; /* 16 MiB */
        CHECK(NativeAdrenoPrepareSmmuMemory(&t1, 36, 40, base, pages * 4096, 0, pages, &arena, &state, &vis) == kIOReturnSuccess);
        ArmSmmu4KLiveRegion view{&arena, &state, nullptr, 0};
        ArmSmmu4KContextConfig ctx{};
        ctx.lower = &arena.config;
        ctx.lower_tables = &state.tables;
        state.generation = 1;
        state.context_offset = 0x20000;

        /* Map one contiguous 16 MiB span + verify O(log N) contains() and exact PTEs. */
        ArmSmmu4KRange range{base, 0x100000000ull, pages * 4096, 3, 1, 3};
        ArmSmmu4KLiveResult res{};
        CHECK(ArmSmmu4KLiveMapContextBatchExclusive(&smmu_io, 0, &ctx, &view, nullptr, 0, &vis, &range, 1, 4, &res) == ArmSmmu4KSuccess);
        CHECK(res.complete && state.tables.leaf_pages == pages);
        for (size_t i = 0; i < t1.pageCount(); ++i) CHECK(t1.contains(t1.pageMapping(i)));
        alignas(4096) uint64_t foreign[512]{};
        CHECK(!t1.contains(foreign));
        ArmSmmu4KLiveResult audit{};
        CHECK(ArmSmmu4KLiveAudit(&arena, &state, &range, 1, &audit) == ArmSmmu4KSuccess && audit.complete);

        /* Unmap using before==changes fast path (exact NativeAdrenoVm::unmap path). */
        ArmSmmu4KLiveRegion unmapView{&arena, &state, &range, 1};
        ArmSmmu4KLiveResult ures{};
        CHECK(ArmSmmu4KLiveUpdateContextBatch(&smmu_io, 0, &ctx, &unmapView, nullptr, 0, &vis, &range, 1, 0, 4, &ures) == ArmSmmu4KSuccess);
        CHECK(ures.complete && state.tables.leaf_pages == 0 && tlb_writes > 0);
        CHECK(ArmSmmu4KLiveAudit(&arena, &state, nullptr, 0, &audit) == ArmSmmu4KSuccess && audit.complete);
        CHECK(t1.release() == kIOReturnSuccess);
    }

    uint64_t stats[3]{};
    NativeAdrenoTablePages::tablePoolStats(stats);
    CHECK(stats[2] >= 10u); /* root + L2 + 8 L3 pages cached in recycled pool */

    /* Second VM must hit recycled pool with 0 new XNU descriptor wires! */
    const unsigned prepared_before = fixture.prepared;
    {
        NativeAdrenoTablePages t2;
        ArmSmmu4KLiveArena arena{};
        ArmSmmu4KLiveState state{};
        ArmSmmu4KLiveVisibility vis{};
        const uint64_t base = 0x20000000ull;
        constexpr size_t pages = 4096;
        CHECK(NativeAdrenoPrepareSmmuMemory(&t2, 36, 40, base, pages * 4096, 0, pages, &arena, &state, &vis) == kIOReturnSuccess);
        ArmSmmu4KLiveRegion view{&arena, &state, nullptr, 0};
        ArmSmmu4KContextConfig ctx{};
        ctx.lower = &arena.config;
        ctx.lower_tables = &state.tables;
        state.generation = 1;
        state.context_offset = 0x20000;
        ArmSmmu4KRange range{base, 0x100000000ull, pages * 4096, 3, 1, 3};
        ArmSmmu4KLiveResult res{};
        CHECK(ArmSmmu4KLiveMapContextBatchExclusive(nullptr, 0, &ctx, &view, nullptr, 0, &vis, &range, 1, 4, &res) == ArmSmmu4KSuccess);
        CHECK(res.complete && fixture.prepared == prepared_before);
        CHECK(t2.release() == kIOReturnSuccess);
    }
    NativeAdrenoTablePages::tablePoolStats(stats);
    CHECK(stats[0] >= 10u);
    NativeAdrenoTablePages::enableTablePool(false);
    NativeAdrenoTablePages::drainTablePool();
    CHECK(fixture.live.empty() && fixture.metadata.empty());
}

int main()
{
    testRingOrderedSync();
    testPreemptPriorityInheritance();
    testSharedStatusPage();
    testAsyncPoolPrezero();
    testSmmuTablePoolAndFastBatch();
    std::printf("PASS: Wave 2 KMD suite: ring-ordered sync + 31-bit wraparound, RB1 priority inheritance, R2-1 status page, async pool pre-zero, SMMU table pool & fast batch (%u checks)\n",
                gChecks);
    return 0;
}
