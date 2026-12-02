/* SPDX-License-Identifier: MIT */
/* Host unit tests for A830Preempt: Level-0 (mode=1) stability and Ring-1 aging / anti-starvation fairness.
 * host-test: A830Preempt.cpp NativeAdrenoRing.cpp */
#include "XnuMemoryFixture.h"
#include "A830Cp.h"
#include "A830Preempt.h"
#include "A830Recovery.h"
#include "A830Regs.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

static unsigned gChecks = 0;
#define CHECK(x) do { ++gChecks; if (!(x)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #x); std::exit(1); } } while (0)

/* Host doubles for A830Cp::waitIdle and adreno830_recovery_report referenced by A830Preempt.cpp. */
static unsigned gWaitIdleCalls = 0;
static unsigned gRecoveryReports = 0;
IOReturn A830Cp::waitIdle(uint32_t)
{
    ++gWaitIdleCalls;
    return kIOReturnSuccess;
}
extern "C" void adreno830_recovery_report(uint8_t, uint64_t)
{
    ++gRecoveryReports;
}

namespace {
struct HwPeer {
    std::vector<uint32_t> regs;
    std::vector<std::pair<uint32_t, uint32_t>> writes;
    uint64_t now_ns = 1000000000ull; /* 1 s baseline (nonzero) */
    unsigned barriers = 0;
    uint32_t last_cntl = 0;
    HwPeer() : regs(0x30000, 0) {}
    void reset()
    {
        std::fill(regs.begin(), regs.end(), 0u);
        writes.clear();
        now_ns = 1000000000ull;
        barriers = 0;
        last_cntl = 0;
        /* GMU active & AHB fence ALLOW by default. */
        regs[A8XX_GMUAO_AHB_FENCE_CTRL] = A830_AHB_FENCE_CTRL_ALLOW;
        regs[A8XX_GMUCX_RPMH_POWER_STATE] = A830_GMU_RPMH_POWER_STATE_ACTIVE;
    }
};

HwPeer gHw;
alignas(64) uint32_t gRing0Mem[8192];
alignas(64) uint32_t gRing1Mem[8192];
alignas(64) uint32_t gMemptrs0[1024];
alignas(64) uint32_t gMemptrs1[1024];
alignas(64) uint8_t gRecord0[4096];
alignas(64) uint8_t gRecord1[4096];
alignas(64) uint8_t gSmmuInfo0[4096];
alignas(64) uint8_t gSmmuInfo1[4096];
alignas(64) uint32_t gPostamble[64];

int hwWrite32(void *cookie, uint32_t reg, uint32_t val)
{
    auto *hw = static_cast<HwPeer *>(cookie);
    CHECK(hw == &gHw && reg < hw->regs.size());
    hw->regs[reg] = val;
    hw->writes.emplace_back(reg, val);
    if (reg == A8XX_CP_CONTEXT_SWITCH_CNTL) hw->last_cntl = val;
    return 0;
}

int hwRead32(void *cookie, uint32_t reg, uint32_t *val)
{
    auto *hw = static_cast<HwPeer *>(cookie);
    CHECK(hw == &gHw && val && reg < hw->regs.size());
    *val = hw->regs[reg];
    return 0;
}

int hwBarrier(void *cookie)
{
    auto *hw = static_cast<HwPeer *>(cookie);
    CHECK(hw == &gHw);
    ++hw->barriers;
    return 0;
}

int hwFenceStatus(void *, int, uint32_t *st)
{
    *st = 0;
    return 0;
}

void hwDelayUs(void *cookie, uint32_t us)
{
    static_cast<HwPeer *>(cookie)->now_ns += uint64_t(us) * 1000ull;
}

uint64_t hwNowNs(void *cookie)
{
    return static_cast<HwPeer *>(cookie)->now_ns;
}

void completeSwitchInHw(A830Preempt &p)
{
    CHECK(p.state() == A830PreemptTriggered);
    /* Hardware clears STOP bit upon completing context switch, then fires CP_SW IRQ. */
    gHw.regs[A8XX_CP_CONTEXT_SWITCH_CNTL] &= ~A8XX_CP_CONTEXT_SWITCH_CNTL_STOP;
    p.onSwIrq();
}

struct Fixture {
    NativeAdrenoRing r0, r1;
    A830Preempt preempt;
    A830Cp cp;
    NativeAdrenoGpuBuffer bufs[GpuBufferCount]{};

    void setup(uint32_t mode = A830PreemptLevel0)
    {
        gHw.reset();
        gWaitIdleCalls = 0;
        gRecoveryReports = 0;
        std::memset(gRing0Mem, 0, sizeof(gRing0Mem));
        std::memset(gRing1Mem, 0, sizeof(gRing1Mem));
        std::memset(gMemptrs0, 0, sizeof(gMemptrs0));
        std::memset(gMemptrs1, 0, sizeof(gMemptrs1));
        std::memset(gRecord0, 0, sizeof(gRecord0));
        std::memset(gRecord1, 0, sizeof(gRecord1));
        std::memset(gSmmuInfo0, 0, sizeof(gSmmuInfo0));
        std::memset(gSmmuInfo1, 0, sizeof(gSmmuInfo1));
        std::memset(gPostamble, 0, sizeof(gPostamble));

        NativeAdrenoRingIo rio{&gHw, hwWrite32, hwRead32, hwBarrier, &gHw, hwFenceStatus, hwDelayUs};
        NativeAdrenoRingCache wc{&gHw, nullptr, nullptr};
        CHECK(r0.attach(&rio, &wc, gRing0Mem, sizeof(gRing0Mem), GpuRingIova,
                        gMemptrs0, sizeof(gMemptrs0), GpuMemptrsIova) == kIOReturnSuccess);
        CHECK(r1.attach(&rio, &wc, gRing1Mem, sizeof(gRing1Mem), GpuRing1Iova,
                        gMemptrs1, sizeof(gMemptrs1), GpuMemptrs1Iova) == kIOReturnSuccess);
        r0.setRingId(0);
        r1.setRingId(1);

        bufs[GpuBufferMemptrs] = {0, sizeof(gMemptrs0), GpuMemptrsIova, gMemptrs0};
        bufs[GpuBufferMemptrs1] = {0, sizeof(gMemptrs1), GpuMemptrs1Iova, gMemptrs1};
        bufs[GpuBufferPreempt0] = {0, sizeof(gRecord0), GpuPreempt0Iova, gRecord0};
        bufs[GpuBufferPreempt1] = {0, sizeof(gRecord1), GpuPreempt1Iova, gRecord1};
        bufs[GpuBufferSmmuInfo0] = {0, sizeof(gSmmuInfo0), GpuSmmuInfo0Iova, gSmmuInfo0};
        bufs[GpuBufferSmmuInfo1] = {0, sizeof(gSmmuInfo1), GpuSmmuInfo1Iova, gSmmuInfo1};
        bufs[GpuBufferPostamble] = {0, sizeof(gPostamble), GpuPostambleIova, gPostamble};

        A830PreemptIo pio{&gHw, hwWrite32, hwRead32, hwBarrier, &gHw, hwFenceStatus, hwDelayUs, hwNowNs};
        CHECK(preempt.init(pio, &r0, &r1, bufs, mode) == kIOReturnSuccess);
        preempt.hwInit(0x0001000012340000ull);
        CHECK(preempt.start(&cp, 100000u) == kIOReturnSuccess);
        CHECK(preempt.active());
        CHECK(preempt.mode() == mode);
        CHECK(preempt.curRing() == 0u);
        CHECK(gWaitIdleCalls == 1u);
    }
};

void testMode1BasicsAndPriority()
{
    Fixture f;
    f.setup(A830PreemptLevel0);
    CHECK(f.preempt.level() == 0u);
    auto *rec0 = reinterpret_cast<const A830PreemptRecord *>(gRecord0);
    auto *rec1 = reinterpret_cast<const A830PreemptRecord *>(gRecord1);
    CHECK(rec0->magic == A830Preempt::kRecordMagic && rec1->magic == A830Preempt::kRecordMagic);

    /* RB1 submits while RB0 is idle -> switches RB0 -> RB1 with mode=1 CNTL (STOP | LEVEL(0)). */
    CHECK(f.preempt.flushRing(1, 32, 1) == kIOReturnSuccess);
    CHECK(f.preempt.state() == A830PreemptTriggered);
    CHECK(gHw.last_cntl == (A8XX_CP_CONTEXT_SWITCH_CNTL_STOP | A8XX_CP_CONTEXT_SWITCH_CNTL_LEVEL(0u)));
    CHECK(f.preempt.stats().rb0_to_rb1 == 1u);
    completeSwitchInHw(f.preempt);
    CHECK(f.preempt.curRing() == 1u && f.preempt.state() == A830PreemptNone);

    /* RB0 submits while RB1 is active (normal, non-fairness run) -> immediately preempts RB1 -> RB0. */
    gHw.now_ns += 1000000ull; /* +1 ms */
    CHECK(f.preempt.flushRing(0, 64, 1) == kIOReturnSuccess);
    CHECK(f.preempt.state() == A830PreemptTriggered);
    CHECK(f.preempt.stats().rb1_to_rb0 == 1u);
    completeSwitchInHw(f.preempt);
    CHECK(f.preempt.curRing() == 0u && f.preempt.state() == A830PreemptNone);

    /* While RB1 has waited < 8 ms (4 ms), RB0 keeps strict priority. */
    gHw.now_ns += 4000000ull;
    CHECK(f.preempt.flushRing(0, 96, 2) == kIOReturnSuccess);
    CHECK(f.preempt.curRing() == 0u && f.preempt.state() == A830PreemptNone);
    CHECK(gRecoveryReports == 0u);
}

void testRb1AntiStarvationFairness()
{
    Fixture f;
    f.setup(A830PreemptLevel0);

    /* RB0 starts running seq 1. */
    CHECK(f.preempt.flushRing(0, 40, 1) == kIOReturnSuccess);
    CHECK(f.preempt.curRing() == 0u && f.preempt.state() == A830PreemptNone);

    /* At t0, RB1 submits seq 1 (and seq 2 later) while RB0 stays continuously busy. */
    const uint64_t t0 = gHw.now_ns;
    CHECK(f.preempt.flushRing(1, 20, 1) == kIOReturnSuccess);
    CHECK(f.preempt.curRing() == 0u && f.preempt.state() == A830PreemptNone);

    /* Continuous RB0 traffic up to t0 + 7.9 ms must NOT prematurely yield to RB1. */
    gHw.now_ns = t0 + 7900000ull;
    CHECK(f.preempt.flushRing(0, 80, 2) == kIOReturnSuccess);
    f.preempt.onRetire();
    CHECK(f.preempt.curRing() == 0u && f.preempt.state() == A830PreemptNone);
    CHECK(f.preempt.stats().rb0_to_rb1 == 0u);

    /* Queue a 2nd RB1 submit too so we verify RB1 gets exactly 1 retired submit before yielding back. */
    CHECK(f.preempt.flushRing(1, 40, 2) == kIOReturnSuccess);
    CHECK(f.preempt.curRing() == 0u && f.preempt.state() == A830PreemptNone);

    /* At t0 + 8.0 ms (1 VSync @ 120 Hz), back-to-back RB0 flush triggers anti-starvation RB0 -> RB1! */
    gHw.now_ns = t0 + 8000000ull;
    CHECK(f.preempt.flushRing(0, 120, 3) == kIOReturnSuccess);
    CHECK(f.preempt.state() == A830PreemptTriggered);
    CHECK(gHw.last_cntl == (A8XX_CP_CONTEXT_SWITCH_CNTL_STOP | A8XX_CP_CONTEXT_SWITCH_CNTL_LEVEL(0u)));
    CHECK(f.preempt.stats().rb0_to_rb1 == 1u);

    /* Anti-thrash check: onSwIrq() invokes trigger() immediately while RB0 is STILL pending;
     * fairness hold MUST keep RB1 active instead of ping-ponging back to RB0! */
    gHw.now_ns += 50000ull;
    completeSwitchInHw(f.preempt);
    CHECK(f.preempt.curRing() == 1u && f.preempt.state() == A830PreemptNone);
    CHECK(f.preempt.stats().rb1_to_rb0 == 0u);

    /* Another RB0 submit arriving while RB1 is executing its granted submit also respects the hold. */
    gHw.now_ns += 2000000ull;
    CHECK(f.preempt.flushRing(0, 160, 4) == kIOReturnSuccess);
    CHECK(f.preempt.curRing() == 1u && f.preempt.state() == A830PreemptNone);

    /* Once RB1 retires 1 submit (fence 1), onRetire() releases the fairness hold and immediately reclaims RB0! */
    gMemptrs1[A830_MEMPTRS_FENCE / 4] = 1u;
    gHw.now_ns += 1000000ull;
    f.preempt.onRetire();
    CHECK(f.preempt.state() == A830PreemptTriggered);
    CHECK(f.preempt.stats().rb1_to_rb0 == 1u);
    /* Deferred RB0 WPTR (160) is staged into records_[0]->wptr for HW restore; a submit arriving
     * mid-switch (180) sets restore_wptr_[0] and is written to CP_RB_WPTR inside onSwIrq(). */
    CHECK(reinterpret_cast<const A830PreemptRecord *>(gRecord0)->wptr == 160u);
    CHECK(f.preempt.flushRing(0, 180, 5) == kIOReturnSuccess);
    completeSwitchInHw(f.preempt);
    CHECK(f.preempt.curRing() == 0u && f.preempt.state() == A830PreemptNone);
    CHECK(gHw.regs[A8XX_CP_RB_WPTR] == 180u);

    /* RB1 still has seq 2 pending: fresh 8 ms timer started on return to RB0.
     * At +4 ms: stays on RB0. At +8 ms: earns a 2nd fairness grant via onRetire(). */
    const uint64_t t1 = gHw.now_ns;
    gHw.now_ns = t1 + 4000000ull;
    f.preempt.onRetire();
    CHECK(f.preempt.curRing() == 0u && f.preempt.state() == A830PreemptNone);
    gHw.now_ns = t1 + 8000000ull;
    f.preempt.onRetire();
    CHECK(f.preempt.state() == A830PreemptTriggered && f.preempt.stats().rb0_to_rb1 == 2u);
    completeSwitchInHw(f.preempt);
    CHECK(f.preempt.curRing() == 1u);
    /* Complete seq 2 -> drains RB1 -> switches back to RB0. */
    gMemptrs1[A830_MEMPTRS_FENCE / 4] = 2u;
    f.preempt.onRetire();
    CHECK(f.preempt.state() == A830PreemptTriggered && f.preempt.stats().rb1_to_rb0 == 2u);
    completeSwitchInHw(f.preempt);
    CHECK(f.preempt.curRing() == 0u && f.preempt.state() == A830PreemptNone);
    CHECK(gRecoveryReports == 0u);
}

void testRb1FairnessSafetyCap()
{
    Fixture f;
    f.setup(A830PreemptLevel0);

    CHECK(f.preempt.flushRing(0, 40, 1) == kIOReturnSuccess);
    CHECK(f.preempt.flushRing(1, 20, 1) == kIOReturnSuccess);
    /* Wait 8 ms -> grant RB1 fairness turn. */
    gHw.now_ns += 8000000ull;
    f.preempt.onRetire();
    CHECK(f.preempt.state() == A830PreemptTriggered);
    completeSwitchInHw(f.preempt);
    CHECK(f.preempt.curRing() == 1u);

    /* Suppose RB1 stalls without retiring seq 1: at +15 ms hold is still active. */
    gHw.now_ns += 15000000ull;
    f.preempt.trigger();
    CHECK(f.preempt.curRing() == 1u && f.preempt.state() == A830PreemptNone);

    /* At +16 ms (kRb1FairMaxHoldNs), safety cap expires and immediately yields back to RB0! */
    gHw.now_ns += 1000000ull;
    f.preempt.trigger();
    CHECK(f.preempt.state() == A830PreemptTriggered && f.preempt.stats().rb1_to_rb0 == 1u);
    completeSwitchInHw(f.preempt);
    CHECK(f.preempt.curRing() == 0u && f.preempt.state() == A830PreemptNone);
    CHECK(gRecoveryReports == 0u);
}

void testDisableAndHwInitReset()
{
    Fixture f;
    f.setup(A830PreemptLevel0);

    CHECK(f.preempt.flushRing(0, 40, 1) == kIOReturnSuccess);
    CHECK(f.preempt.flushRing(1, 20, 1) == kIOReturnSuccess);
    gHw.now_ns += 8000000ull;
    f.preempt.disable();
    CHECK(!f.preempt.active());
    /* Disabled preemption never triggers switches. */
    f.preempt.trigger();
    CHECK(f.preempt.state() == A830PreemptNone);

    /* Re-init and start cleanly resets fairness timers and preserves mode=1 stability. */
    f.preempt.hwInit(0x0001000012340000ull);
    CHECK(f.preempt.start(&f.cp, 100000u) == kIOReturnSuccess);
    CHECK(f.preempt.active() && f.preempt.curRing() == 0u && f.preempt.level() == 0u);
    /* Immediate submit on RB0 + RB1 starts a fresh timer (does not inherit pre-disable 8 ms age). */
    gMemptrs0[A830_MEMPTRS_FENCE / 4] = 0u;
    gMemptrs1[A830_MEMPTRS_FENCE / 4] = 0u;
    CHECK(f.preempt.flushRing(0, 80, 1) == kIOReturnSuccess);
    CHECK(f.preempt.flushRing(1, 40, 1) == kIOReturnSuccess);
    CHECK(f.preempt.curRing() == 0u && f.preempt.state() == A830PreemptNone);
    CHECK(gRecoveryReports == 0u);
}
} // namespace

int main()
{
    testMode1BasicsAndPriority();
    testRb1AntiStarvationFairness();
    testRb1FairnessSafetyCap();
    testDisableAndHwInitReset();
    std::printf("PASS: A830Preempt mode=1 stability & Ring-1 8 ms anti-starvation fairness, anti-thrash 1-submit hold, "
                "immediate RB0 reclaim, 16 ms safety cap, clean reset (%u checks)\n", gChecks);
    return 0;
}
