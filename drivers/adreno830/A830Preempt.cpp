/* SPDX-License-Identifier: MIT */
#include "A830Preempt.h"
#include "A830Cp.h"
#include "A830Recovery.h"
#include "A830Regs.h"
#include "AdrenoPM4.h"
#include <IOKit/IOLib.h>
#ifndef ADRENO830_HOST_TEST
#include <machine/machine_routines.h>
#endif

namespace {
A830Preempt *gPreempt;

/* Ring-1 aging / anti-starvation fairness (kept in file-static state so A830Preempt ABI is unchanged):
 * Ring 0 retains normal priority, but a pending Ring-1 submit that waits >= 8 ms (1 VSync @ 120 Hz)
 * while Ring 0 runs is granted a fairness turn for 1 retired Ring-1 submit (bounded by a 16 ms safety cap
 * so a stalled Ring-1 job can never lock out Ring 0). Level-0 (mode=1) yield-between-submits stability
 * is completely preserved. */
constexpr uint64_t kRb1StarveNs = 8000000ull;
constexpr uint64_t kRb1FairMaxHoldNs = 16000000ull;
struct FairnessState {
    uint64_t rb1_wait_since_ns;
    uint64_t rb1_fair_start_ns;
    uint32_t rb1_fair_target_seq;
    bool rb1_fair_active;
    uint64_t rb1_fair_grants;
    uint64_t rb1_pi_boosts;
};
FairnessState gFair{};

struct IrqSpinGuard {
    uint32_t *lock_;
    uintptr_t irq_;
    explicit IrqSpinGuard(uint32_t *lock) : lock_(lock), irq_(0)
    {
#ifndef ADRENO830_HOST_TEST
        irq_ = uintptr_t(ml_set_interrupts_enabled(FALSE));
#endif
        while (__atomic_exchange_n(lock_, 1u, __ATOMIC_ACQUIRE)) {
#if defined(__aarch64__)
            __asm__ volatile("yield" ::: "memory");
#endif
        }
    }
    ~IrqSpinGuard()
    {
        __atomic_store_n(lock_, 0u, __ATOMIC_RELEASE);
#ifndef ADRENO830_HOST_TEST
        ml_set_interrupts_enabled(boolean_t(irq_));
#endif
    }
    IrqSpinGuard(const IrqSpinGuard &) = delete;
    IrqSpinGuard &operator=(const IrqSpinGuard &) = delete;
};

size_t emitPkt7(uint32_t *words, size_t at, uint32_t opcode, const uint32_t *payload, uint32_t count)
{
    if (AdrenoPM4Type7(opcode, count, &words[at]) != AdrenoPM4Success) return 0;
    for (uint32_t i = 0; i < count; ++i) words[at + 1 + i] = payload[i];
    return at + 1 + count;
}
}

A830Preempt *A830Preempt::instance() { return __atomic_load_n(&gPreempt, __ATOMIC_ACQUIRE); }

extern "C" bool a830_preempt_active(void)
{
    A830Preempt *p = A830Preempt::instance();
    return p && p->active();
}

extern "C" uint32_t a830_preempt_level(void)
{
    A830Preempt *p = A830Preempt::instance();
    return p ? p->level() : 0u;
}

extern "C" void a830_preempt_boost_ring1(uint32_t seq31)
{
    if (A830Preempt *p = A830Preempt::instance()) p->boostRing1ForFence(seq31);
}

extern "C" void elden_a830_preempt_report(void)
{
    if (A830Preempt *p = A830Preempt::instance()) p->report();
}

IOReturn A830Preempt::init(const A830PreemptIo &io, NativeAdrenoRing *ring0, NativeAdrenoRing *ring1,
                           const NativeAdrenoGpuBuffer buffers[GpuBufferCount], uint32_t mode)
{
    if (!io.write32 || !io.read32 || !io.barrier || !ring0 || !ring1 || !buffers) return kIOReturnBadArgument;
    if (!buffers[GpuBufferPreempt0].cpu || !buffers[GpuBufferPreempt1].cpu ||
        !buffers[GpuBufferSmmuInfo0].cpu || !buffers[GpuBufferSmmuInfo1].cpu ||
        !buffers[GpuBufferPostamble].cpu || !buffers[GpuBufferMemptrs].cpu || !buffers[GpuBufferMemptrs1].cpu)
        return kIOReturnBadArgument;

    io_ = io;
    rings_[0] = ring0;
    rings_[1] = ring1;
    records_[0] = static_cast<volatile A830PreemptRecord *>(const_cast<void *>(buffers[GpuBufferPreempt0].cpu));
    records_[1] = static_cast<volatile A830PreemptRecord *>(const_cast<void *>(buffers[GpuBufferPreempt1].cpu));
    smmu_info_[0] = static_cast<volatile A830PreemptSmmuInfo *>(const_cast<void *>(buffers[GpuBufferSmmuInfo0].cpu));
    smmu_info_[1] = static_cast<volatile A830PreemptSmmuInfo *>(const_cast<void *>(buffers[GpuBufferSmmuInfo1].cpu));
    memptrs_[0] = static_cast<volatile uint32_t *>(const_cast<void *>(buffers[GpuBufferMemptrs].cpu));
    memptrs_[1] = static_cast<volatile uint32_t *>(const_cast<void *>(buffers[GpuBufferMemptrs1].cpu));
    postamble_ = static_cast<volatile uint32_t *>(const_cast<void *>(buffers[GpuBufferPostamble].cpu));
    record_iova_[0] = buffers[GpuBufferPreempt0].iova;
    record_iova_[1] = buffers[GpuBufferPreempt1].iova;
    record_bytes_[0] = buffers[GpuBufferPreempt0].bytes;
    record_bytes_[1] = buffers[GpuBufferPreempt1].bytes;
    smmu_info_iova_[0] = buffers[GpuBufferSmmuInfo0].iova;
    smmu_info_iova_[1] = buffers[GpuBufferSmmuInfo1].iova;
    postamble_iova_ = buffers[GpuBufferPostamble].iova;

    mode_ = (mode <= A830PreemptLevel1Gmem) ? mode : uint32_t(A830PreemptLevel1SkipSR);
    spin_lock_ = 0;
    __atomic_store_n(&state_, uint32_t(A830PreemptNone), __ATOMIC_RELEASE);
    __atomic_store_n(&cur_ring_, 0u, __ATOMIC_RELEASE);
    next_ring_ = 0xFFu;
    wptr_[0] = wptr_[1] = 0;
    submitted_seq_[0] = submitted_seq_[1] = 0;
    restore_wptr_[0] = restore_wptr_[1] = false;
    __atomic_store_n(&enabled_, false, __ATOMIC_RELEASE);
    trigger_ns_ = 0;
    stats_ = {};
    gFair = {};
    initialized_ = true;

    const bool ib1_markers = (mode_ >= A830PreemptLevel1SkipSR);
    const bool yield_on = (mode_ != A830PreemptOff);
    ring0->setPreemptConfig(record_iova_[0], postamble_iova_, kPostambleDwords, false, yield_on, this, ringFlushCallback);
    ring1->setPreemptConfig(record_iova_[1], postamble_iova_, kPostambleDwords, ib1_markers, yield_on, this, ringFlushCallback);
    ring0->setPreemptEnabled(false);
    ring1->setPreemptEnabled(false);

    __atomic_store_n(&gPreempt, this, __ATOMIC_RELEASE);
    return kIOReturnSuccess;
}

void A830Preempt::setMode(uint32_t mode)
{
    mode_ = (mode <= A830PreemptLevel1Gmem) ? mode : uint32_t(A830PreemptLevel1SkipSR);
    if (!initialized_) return;
    const bool ib1_markers = (mode_ >= A830PreemptLevel1SkipSR);
    const bool yield_on = (mode_ != A830PreemptOff);
    rings_[0]->setPreemptConfig(record_iova_[0], postamble_iova_, kPostambleDwords, false, yield_on, this, ringFlushCallback);
    rings_[1]->setPreemptConfig(record_iova_[1], postamble_iova_, kPostambleDwords, ib1_markers, yield_on, this, ringFlushCallback);
    if (mode_ == A830PreemptOff) disable();
}

void A830Preempt::hwInit(uint64_t kernel_ttbr0)
{
    if (!initialized_) return;
    {
        IrqSpinGuard guard(&spin_lock_);
        __atomic_store_n(&enabled_, false, __ATOMIC_RELEASE);
        __atomic_store_n(&state_, uint32_t(A830PreemptNone), __ATOMIC_RELEASE);
        __atomic_store_n(&cur_ring_, 0u, __ATOMIC_RELEASE);
        next_ring_ = 0xFFu;
        wptr_[0] = wptr_[1] = 0;
        submitted_seq_[0] = rings_[0]->lastSubmitted();
        submitted_seq_[1] = rings_[1]->lastSubmitted();
        restore_wptr_[0] = restore_wptr_[1] = false;
        trigger_ns_ = 0;
        gFair = {};
    }
    rings_[0]->setPreemptEnabled(false);
    rings_[1]->setPreemptEnabled(false);

    /* Build 11-dword KMD postamble matching KGSL gen8_preemption_prepare_postamble:
     * TYPE4(RBBM_PERFCTR_SRAM_INIT_CMD=1) + TYPE4(RBBM_SLICE_PERFCTR_SRAM_INIT_CMD=1) + WAIT_REG_MEM(STATUS). */
    uint32_t post[kPostambleDwords]{};
    size_t n = 0;
    if (AdrenoPM4Type4(A8XX_RBBM_PERFCTR_SRAM_INIT_CMD, 1, &post[0]) == AdrenoPM4Success &&
        AdrenoPM4Type4(A8XX_RBBM_SLICE_PERFCTR_SRAM_INIT_CMD, 1, &post[2]) == AdrenoPM4Success) {
        post[1] = 1u;
        post[3] = 1u;
        const uint32_t wait[6] = {3u, A8XX_RBBM_PERFCTR_SRAM_INIT_STATUS, 0u, 1u, 1u, 0u};
        n = emitPkt7(post, 4, A8XX_PM4_CP_WAIT_REG_MEM, wait, 6);
    }
    if (n == kPostambleDwords) {
        for (uint32_t i = 0; i < kPostambleDwords; ++i) postamble_[i] = post[i];
    }

    /* Populate per-ring preempt record headers, smmu_info pages, and memptrs+0x10..0x18 TTBR0 shadows.
     * Zero the ENTIRE 13536 KiB record on every hwInit (Linux commit 034b2e1048 / KGSL reset_rb_preempt_record)
     * using 64-bit volatile stores (never memset/dc-zva on write-combined memory). */
    for (uint32_t r = 0; r < kRings; ++r) {
        volatile uint64_t *raw_rec = reinterpret_cast<volatile uint64_t *>(records_[r]);
        const uint64_t qwords = record_bytes_[r] / 8u;
        for (uint64_t i = 0; i < qwords; ++i) raw_rec[i] = 0;
        records_[r]->magic = kRecordMagic;
        records_[r]->info = 0;
        records_[r]->errno_ = 0;
        records_[r]->data = 0;
        records_[r]->cntl = A830_CP_RB_CNTL_VALUE;
        records_[r]->rptr = 0;
        records_[r]->wptr = 0;
        records_[r]->pad1c = 0;
        records_[r]->rptr_addr = rings_[r]->memptrsIova() + A830_MEMPTRS_RPTR;
        records_[r]->rbase = rings_[r]->ringIova();
        records_[r]->counter = 0;
        records_[r]->bv_rptr_addr = rings_[r]->memptrsIova() + A830_MEMPTRS_BV_RPTR;

        volatile uint32_t *raw_smmu = reinterpret_cast<volatile uint32_t *>(smmu_info_[r]);
        for (uint32_t i = 0; i < 32u / 4u; ++i) raw_smmu[i] = 0;
        smmu_info_[r]->magic = kSmmuInfoMagic;
        smmu_info_[r]->pad04 = 0;
        smmu_info_[r]->ttbr0 = kernel_ttbr0;
        smmu_info_[r]->asid = kSmmuInfoAsid;
        smmu_info_[r]->context_idr = 0;
        smmu_info_[r]->context_bank = 0;
        smmu_info_[r]->pad1c = 0;

        memptrs_[r][A830_MEMPTRS_TTBR0_LO / 4] = uint32_t(kernel_ttbr0);
        memptrs_[r][A830_MEMPTRS_TTBR0_HI / 4] = uint32_t(kernel_ttbr0 >> 32);
        memptrs_[r][A830_MEMPTRS_CONTEXT_IDR / 4] = 0;
    }
    io_.barrier(io_.cookie);
    /* Clear CP_CONTEXT_SWITCH_SMMU_INFO, NON_PRIV_RESTORE_ADDR & preemption keepalive before CP runs. */
    (void)io_.write32(io_.cookie, A8XX_CP_CONTEXT_SWITCH_SMMU_INFO, 0u);
    (void)io_.write32(io_.cookie, A8XX_CP_CONTEXT_SWITCH_SMMU_INFO_HI, 0u);
    (void)io_.write32(io_.cookie, A8XX_CP_CONTEXT_SWITCH_NON_PRIV_RESTORE_ADDR, 0u);
    (void)io_.write32(io_.cookie, A8XX_CP_CONTEXT_SWITCH_NON_PRIV_RESTORE_ADDR_HI, 0u);
    (void)io_.write32(io_.cookie, A8XX_GMUCX_PWR_COL_PREEMPTION_KEEPALIVE, 0u);
    io_.barrier(io_.cookie);
}

IOReturn A830Preempt::start(A830Cp *cp, uint32_t timeout_us)
{
    if (!initialized_ || !cp) return kIOReturnNotReady;
    if (mode_ == A830PreemptOff) {
        disable();
        return kIOReturnSuccess;
    }
    /* Emit initial thread-control + CP_SET_PROTECTED_MODE(0) + pseudo-regs + KMD postamble + CP_CONTEXT_SWITCH_YIELD
     * on RB0 while OOB_GPU is held (matches Linux a8xx_preempt_start commit a693602ef5). */
    uint32_t words[28]{};
    const uint32_t br = A8XX_CP_THREAD_SYNC | A8XX_CP_THREAD_BR;
    const uint32_t prot_off = 0u;
    const uint32_t both = A8XX_CP_THREAD_BOTH;
    const uint32_t pseudo[12] = {
        0u, 0u, 0u,                                                        /* SMMU_INFO = 0 */
        1u, uint32_t(record_iova_[0]), uint32_t(record_iova_[0] >> 32),    /* NON_SECURE_SAVE_ADDR = RB0 record */
        3u, 0u, 0u,                                                        /* NON_PRIV_SAVE_ADDR = 0 */
        4u, 0u, 0u,                                                        /* COUNTER = 0 */
    };
    const uint32_t amble[3] = {
        uint32_t(postamble_iova_), uint32_t(postamble_iova_ >> 32),
        (kPostambleDwords & 0xFFFFFu) | A830_CP_AMBLE_KMD_TYPE,
    };
    const uint32_t yield_pkt[4] = {0u, 0u, 1u, 0u};
    size_t n = emitPkt7(words, 0, A8XX_PM4_CP_THREAD_CONTROL, &br, 1);
    if (n) n = emitPkt7(words, n, A8XX_PM4_CP_SET_PROTECTED_MODE, &prot_off, 1);
    if (n) n = emitPkt7(words, n, A8XX_PM4_CP_SET_PSEUDO_REG, pseudo, 12);
    if (n) n = emitPkt7(words, n, A8XX_PM4_CP_SET_AMBLE, amble, 3);
    if (n) n = emitPkt7(words, n, A8XX_PM4_CP_THREAD_CONTROL, &both, 1);
    if (n) n = emitPkt7(words, n, A8XX_PM4_CP_CONTEXT_SWITCH_YIELD, yield_pkt, 4);
    if (n != 28) return kIOReturnIOError;

    uint32_t wptr = 0;
    IOReturn r = rings_[0]->submitRaw(words, 28, &wptr);
    if (r != kIOReturnSuccess) return r;
    r = cp->waitIdle(timeout_us);
    if (r != kIOReturnSuccess) return r;

    {
        IrqSpinGuard guard(&spin_lock_);
        wptr_[0] = rings_[0]->writeIndex();
        wptr_[1] = rings_[1]->writeIndex();
        submitted_seq_[0] = rings_[0]->lastSubmitted();
        submitted_seq_[1] = rings_[1]->lastSubmitted();
        records_[0]->rptr = wptr_[0];
        records_[0]->wptr = wptr_[0];
        records_[1]->rptr = 0;
        records_[1]->wptr = 0;
        restore_wptr_[0] = restore_wptr_[1] = false;
        __atomic_store_n(&cur_ring_, 0u, __ATOMIC_RELEASE);
        next_ring_ = 0xFFu;
        __atomic_store_n(&state_, uint32_t(A830PreemptNone), __ATOMIC_RELEASE);
        gFair.rb1_wait_since_ns = 0;
        gFair.rb1_fair_start_ns = 0;
        gFair.rb1_fair_target_seq = 0;
        gFair.rb1_fair_active = false;
        io_.barrier(io_.cookie);
        __atomic_store_n(&enabled_, true, __ATOMIC_RELEASE);
    }
    rings_[0]->setPreemptEnabled(true);
    rings_[1]->setPreemptEnabled(true);
    return kIOReturnSuccess;
}

void A830Preempt::disable()
{
    if (!initialized_) return;
    {
        IrqSpinGuard guard(&spin_lock_);
        __atomic_store_n(&enabled_, false, __ATOMIC_RELEASE);
        __atomic_store_n(&state_, uint32_t(A830PreemptNone), __ATOMIC_RELEASE);
        next_ring_ = 0xFFu;
        restore_wptr_[0] = restore_wptr_[1] = false;
        trigger_ns_ = 0;
        gFair.rb1_wait_since_ns = 0;
        gFair.rb1_fair_start_ns = 0;
        gFair.rb1_fair_target_seq = 0;
        gFair.rb1_fair_active = false;
    }
    rings_[0]->setPreemptEnabled(false);
    rings_[1]->setPreemptEnabled(false);
    (void)io_.write32(io_.cookie, A8XX_GMUCX_PWR_COL_PREEMPTION_KEEPALIVE, 0u);
}

IOReturn A830Preempt::fencedWrite(uint32_t reg, uint32_t value, uint32_t drop_mask)
{
    if (io_.write32(io_.cookie, reg, value)) return kIOReturnIOError;
    if (!io_.fence_status) return kIOReturnSuccess;
    for (uint32_t tries = 0;; ++tries) {
        uint32_t st = 0;
        if (io_.barrier(io_.cookie) || io_.fence_status(io_.fence_cookie, 0, &st)) return kIOReturnIOError;
        if (!(st & drop_mask)) return kIOReturnSuccess;
        if (tries + 1 >= NativeAdrenoRingWptrRetries) return kIOReturnTimeout;
        if (io_.delay_us) io_.delay_us(io_.cookie, NativeAdrenoRingWptrDelayUs);
        if (st & A830_AHB_FENCE_STATUS_WRITEDROPPED0) __atomic_fetch_add(&stats_.drop0_retries, 1u, __ATOMIC_RELAXED);
        if (st & A830_AHB_FENCE_STATUS_WRITEDROPPED1) __atomic_fetch_add(&stats_.drop1_retries, 1u, __ATOMIC_RELAXED);
        if (io_.write32(io_.cookie, reg, value)) return kIOReturnIOError;
    }
}

bool A830Preempt::waitGmuActive(uint32_t *waited_out)
{
    if (waited_out) *waited_out = 0;
    /* KGSL adreno_gen8_preempt.c: after the first fenced write wakes GMU from IFPC,
     * wait until both AHB_FENCE_CTRL == ALLOW (0) and GMUCX_RPMH_POWER_STATE == ACTIVE (0)
     * so CP cannot interrupt GMU mid-IFPC-wakeup when CP_CONTEXT_SWITCH_CNTL is written. */
    for (uint32_t i = 0; i < 500u; ++i) {
        uint32_t fence_ctrl = 0, pwr_state = 0;
        if (io_.read32(io_.cookie, A8XX_GMUAO_AHB_FENCE_CTRL, &fence_ctrl) ||
            io_.read32(io_.cookie, A8XX_GMUCX_RPMH_POWER_STATE, &pwr_state))
            return false;
        if (fence_ctrl == A830_AHB_FENCE_CTRL_ALLOW && pwr_state == A830_GMU_RPMH_POWER_STATE_ACTIVE) {
            if (waited_out) *waited_out = i;
            return true;
        }
        if (io_.delay_us) io_.delay_us(io_.cookie, 10u);
    }
    if (waited_out) *waited_out = 500u;
    return false;
}

bool A830Preempt::ringHasPendingWorkLocked(uint32_t ring_id) const
{
    if (ring_id >= kRings || !rings_[ring_id] || !memptrs_[ring_id]) return false;
    const uint32_t issued = submitted_seq_[ring_id];
    const uint32_t done = __atomic_load_n(&memptrs_[ring_id][A830_MEMPTRS_FENCE / 4], __ATOMIC_ACQUIRE);
    return !NativeAdrenoSeqAtOrAfter(done, issued);
}

uint32_t A830Preempt::cntlValue() const
{
    uint32_t v = A8XX_CP_CONTEXT_SWITCH_CNTL_STOP;
    /* Linux drm/msm and Qualcomm KGSL both run Gen8 with SKIP_SAVE_RESTORE=1 (Turnip emits bin_preamble_entry
     * and bin_preamble_bv_entry unconditionally on A8xx for L1 restore). Mode 2 uses LEVEL(1) | SKIP_SAVE_RESTORE
     * with USES_GMEM=0 (0x241) so Turnip preempts cleanly between tiles/IB1s without 12 MiB GMEM save/restore. */
    if (mode_ == A830PreemptLevel1SkipSR) {
        v |= A8XX_CP_CONTEXT_SWITCH_CNTL_LEVEL(1u) | A8XX_CP_CONTEXT_SWITCH_CNTL_SKIP_SAVE_RESTORE;
    } else if (mode_ == A830PreemptLevel1FullSR) {
        v |= A8XX_CP_CONTEXT_SWITCH_CNTL_LEVEL(1u);
    } else if (mode_ == A830PreemptLevel1Gmem) {
        v |= A8XX_CP_CONTEXT_SWITCH_CNTL_LEVEL(1u) | A8XX_CP_CONTEXT_SWITCH_CNTL_USES_GMEM |
             A8XX_CP_CONTEXT_SWITCH_CNTL_SKIP_SAVE_RESTORE;
    } else {
        v |= A8XX_CP_CONTEXT_SWITCH_CNTL_LEVEL(0u);
    }
    return v;
}

IOReturn A830Preempt::ringFlushCallback(void *cookie, uint32_t ring_id, uint32_t wptr, uint32_t seqno)
{
    return cookie ? static_cast<A830Preempt *>(cookie)->flushRing(ring_id, wptr, seqno) : kIOReturnNotReady;
}

IOReturn A830Preempt::flushRing(uint32_t ring_id, uint32_t wptr, uint32_t seqno)
{
    if (!initialized_ || ring_id >= kRings) return kIOReturnBadArgument;
    IOReturn result = kIOReturnSuccess;
    bool need_trigger = false;
    {
        IrqSpinGuard guard(&spin_lock_);
        wptr_[ring_id] = wptr;
        submitted_seq_[ring_id] = seqno;
        if (!__atomic_load_n(&enabled_, __ATOMIC_ACQUIRE)) {
            if (ring_id == 0) result = fencedWrite(A8XX_CP_RB_WPTR, wptr, A830_AHB_FENCE_STATUS_WRITEDROPPED0);
            return result;
        }
        const uint32_t st = __atomic_load_n(&state_, __ATOMIC_ACQUIRE);
        const uint32_t cur = __atomic_load_n(&cur_ring_, __ATOMIC_ACQUIRE);
        const uint64_t now = io_.now_ns ? io_.now_ns(io_.cookie) : 0ull;
        if (ring_id == 1 && cur == 0 && now != 0 && gFair.rb1_wait_since_ns == 0) {
            gFair.rb1_wait_since_ns = now;
        }
        if (st == A830PreemptNone && cur == ring_id) {
            restore_wptr_[ring_id] = false;
            result = fencedWrite(A8XX_CP_RB_WPTR, wptr, A830_AHB_FENCE_STATUS_WRITEDROPPED0);
            /* If Ring 0 keeps submitting back-to-back while Ring 1 has aged past kRb1StarveNs,
             * re-evaluate preemption immediately so Ring 1 cannot starve past one VSync. */
            if (ring_id == 0 && result == kIOReturnSuccess && ringHasPendingWorkLocked(1) &&
                now != 0 && gFair.rb1_wait_since_ns != 0 && now >= gFair.rb1_wait_since_ns &&
                (now - gFair.rb1_wait_since_ns) >= kRb1StarveNs) {
                need_trigger = true;
            }
        } else {
            restore_wptr_[ring_id] = true;
            if (st == A830PreemptNone) need_trigger = true;
        }
    }
    if (result == kIOReturnSuccess && need_trigger) trigger();
    return result;
}

void A830Preempt::trigger()
{
    if (!initialized_ || !__atomic_load_n(&enabled_, __ATOMIC_ACQUIRE)) return;

    uint32_t target = 0xFFu;
    uint32_t cur = 0;
    uint32_t target_wptr = 0;
    {
        IrqSpinGuard guard(&spin_lock_);
        if (!__atomic_load_n(&enabled_, __ATOMIC_ACQUIRE)) return;
        if (__atomic_load_n(&state_, __ATOMIC_ACQUIRE) != A830PreemptNone) return;
        cur = __atomic_load_n(&cur_ring_, __ATOMIC_ACQUIRE);
        const uint64_t now = io_.now_ns ? io_.now_ns(io_.cookie) : 0ull;
        const bool r0_pending = ringHasPendingWorkLocked(0);
        const bool r1_pending = ringHasPendingWorkLocked(1);

        /* Release an active Ring-1 fairness grant once Ring 1 retires its granted submit,
         * drains all pending work, or hits the bounded 16 ms safety cap. */
        if (gFair.rb1_fair_active) {
            if (!r1_pending) {
                gFair.rb1_fair_active = false;
                gFair.rb1_fair_start_ns = 0;
            } else if (cur == 1) {
                const uint32_t done1 = __atomic_load_n(&memptrs_[1][A830_MEMPTRS_FENCE / 4], __ATOMIC_ACQUIRE);
                const bool retired = NativeAdrenoSeqAtOrAfter(done1, gFair.rb1_fair_target_seq);
                const bool expired = (now != 0 && gFair.rb1_fair_start_ns != 0 &&
                                      now >= gFair.rb1_fair_start_ns &&
                                      (now - gFair.rb1_fair_start_ns) >= kRb1FairMaxHoldNs);
                if (retired || expired) {
                    gFair.rb1_fair_active = false;
                    gFair.rb1_fair_start_ns = 0;
                }
            }
        }

        /* Track how long Ring 1 has been waiting behind Ring 0. */
        if (!r1_pending || cur == 1) {
            gFair.rb1_wait_since_ns = 0;
        } else if (cur == 0 && gFair.rb1_wait_since_ns == 0 && now != 0) {
            gFair.rb1_wait_since_ns = now;
        }

        if (cur == 1 && gFair.rb1_fair_active && r1_pending) {
            /* Keep Ring 1 running until it retires its granted submit (prevents onSwIrq ping-pong). */
            target = 1u;
        } else if (cur == 0 && gFair.rb1_fair_active && r1_pending) {
            /* Priority inheritance boost requested while Ring 0 is active: switch to Ring 1 now. */
            target = 1u;
            gFair.rb1_wait_since_ns = 0;
        } else if (cur == 0 && r0_pending && r1_pending && now != 0 &&
                   gFair.rb1_wait_since_ns != 0 && now >= gFair.rb1_wait_since_ns &&
                   (now - gFair.rb1_wait_since_ns) >= kRb1StarveNs) {
            /* Anti-starvation grant: Ring 1 waited >= 8 ms (1 VSync) behind Ring 0. */
            const uint32_t done1 = __atomic_load_n(&memptrs_[1][A830_MEMPTRS_FENCE / 4], __ATOMIC_ACQUIRE);
            target = 1u;
            gFair.rb1_wait_since_ns = 0;
            gFair.rb1_fair_active = true;
            gFair.rb1_fair_start_ns = now;
            gFair.rb1_fair_target_seq = NativeAdrenoNextSeq31(done1);
            __atomic_fetch_add(&gFair.rb1_fair_grants, 1u, __ATOMIC_RELAXED);
        } else if (r0_pending) {
            target = 0u;
        } else if (r1_pending) {
            target = 1u;
        }

        if (target == 0xFFu || target == cur) {
            if (cur < kRings && restore_wptr_[cur]) {
                restore_wptr_[cur] = false;
                (void)fencedWrite(A8XX_CP_RB_WPTR, wptr_[cur], A830_AHB_FENCE_STATUS_WRITEDROPPED0);
            }
            return;
        }
        __atomic_store_n(&state_, uint32_t(A830PreemptStart), __ATOMIC_RELEASE);
        next_ring_ = target;
        target_wptr = wptr_[target];
        restore_wptr_[target] = false;
    }

    /* Exclusive owner of the preemption transition (state_ == Start): prepare target record + smmu_info. */
    io_.barrier(io_.cookie);
    const uint32_t lo = memptrs_[target][A830_MEMPTRS_TTBR0_LO / 4];
    const uint32_t hi = memptrs_[target][A830_MEMPTRS_TTBR0_HI / 4];
    const uint32_t cid = memptrs_[target][A830_MEMPTRS_CONTEXT_IDR / 4];
    smmu_info_[target]->ttbr0 = uint64_t(hi) << 32 | lo;
    smmu_info_[target]->context_idr = cid;
    records_[target]->wptr = target_wptr;
    io_.barrier(io_.cookie);

    /* Keep GX powered across the context switch (cleared in onSwIrq). */
    (void)io_.write32(io_.cookie, A8XX_GMUCX_PWR_COL_PREEMPTION_KEEPALIVE, 1u);
    io_.barrier(io_.cookie);

    const uint32_t kDrop1 = A830_AHB_FENCE_STATUS_WRITEDROPPED1;
    /* Linux a8xx_preempt.c order (SMMU_INFO -> PNSR -> NPR=0 -> CNTL) + KGSL active transition wait after first fenced write. */
    IOReturn r = fencedWrite(A8XX_CP_CONTEXT_SWITCH_SMMU_INFO,
                             uint32_t(smmu_info_iova_[target]), kDrop1);
    uint32_t gmu_waited = 0;
    if (!r && !waitGmuActive(&gmu_waited)) r = kIOReturnTimeout;
    if (!r && gmu_waited) {
        r = fencedWrite(A8XX_CP_CONTEXT_SWITCH_SMMU_INFO,
                        uint32_t(smmu_info_iova_[target]), kDrop1);
    }
    if (!r) r = fencedWrite(A8XX_CP_CONTEXT_SWITCH_SMMU_INFO_HI,
                            uint32_t(smmu_info_iova_[target] >> 32), kDrop1);
    if (!r) r = fencedWrite(A8XX_CP_CONTEXT_SWITCH_PRIV_NON_SECURE_RESTORE_ADDR,
                            uint32_t(record_iova_[target]), kDrop1);
    if (!r) r = fencedWrite(A8XX_CP_CONTEXT_SWITCH_PRIV_NON_SECURE_RESTORE_ADDR_HI,
                            uint32_t(record_iova_[target] >> 32), kDrop1);
    if (!r) r = fencedWrite(A8XX_CP_CONTEXT_SWITCH_NON_PRIV_RESTORE_ADDR, 0u, kDrop1);
    if (!r) r = fencedWrite(A8XX_CP_CONTEXT_SWITCH_NON_PRIV_RESTORE_ADDR_HI, 0u, kDrop1);
    if (r) {
        __atomic_fetch_add(&stats_.faults, 1u, __ATOMIC_RELAXED);
        __atomic_store_n(&state_, uint32_t(A830PreemptFaulted), __ATOMIC_RELEASE);
        (void)io_.write32(io_.cookie, A8XX_GMUCX_PWR_COL_PREEMPTION_KEEPALIVE, 0u);
        adreno830_recovery_report(A830FaultWptrFence, uint64_t(target) << 32 | uint32_t(r));
        return;
    }

    __atomic_fetch_add(&stats_.triggers, 1u, __ATOMIC_RELAXED);
    if (cur == 1 && target == 0) __atomic_fetch_add(&stats_.rb1_to_rb0, 1u, __ATOMIC_RELAXED);
    else if (cur == 0 && target == 1) __atomic_fetch_add(&stats_.rb0_to_rb1, 1u, __ATOMIC_RELAXED);
    if (io_.now_ns) __atomic_store_n(&trigger_ns_, io_.now_ns(io_.cookie), __ATOMIC_RELEASE);

    /* Publish Triggered BEFORE writing STOP so CP_SW IRQ sees Triggered immediately. */
    __atomic_store_n(&state_, uint32_t(A830PreemptTriggered), __ATOMIC_RELEASE);
    r = fencedWrite(A8XX_CP_CONTEXT_SWITCH_CNTL, cntlValue(), kDrop1);
    if (r) {
        __atomic_fetch_add(&stats_.faults, 1u, __ATOMIC_RELAXED);
        __atomic_store_n(&state_, uint32_t(A830PreemptFaulted), __ATOMIC_RELEASE);
        (void)io_.write32(io_.cookie, A8XX_GMUCX_PWR_COL_PREEMPTION_KEEPALIVE, 0u);
        adreno830_recovery_report(A830FaultWptrFence, uint64_t(target) << 32 | uint32_t(r));
    }
}

void A830Preempt::onSwIrq()
{
    if (!initialized_) return;
    uint32_t expected = A830PreemptTriggered;
    if (!__atomic_compare_exchange_n(&state_, &expected, uint32_t(A830PreemptPending), false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        __atomic_fetch_add(&stats_.spurious_sw, 1u, __ATOMIC_RELAXED);
        return;
    }
    __atomic_fetch_add(&stats_.sw_irqs, 1u, __ATOMIC_RELAXED);

    uint32_t cntl = 0, lvl = 0;
    if (io_.read32(io_.cookie, A8XX_CP_CONTEXT_SWITCH_CNTL, &cntl) || (cntl & A8XX_CP_CONTEXT_SWITCH_CNTL_STOP)) {
        __atomic_fetch_add(&stats_.faults, 1u, __ATOMIC_RELAXED);
        __atomic_store_n(&state_, uint32_t(A830PreemptFaulted), __ATOMIC_RELEASE);
        (void)io_.write32(io_.cookie, A8XX_GMUCX_PWR_COL_PREEMPTION_KEEPALIVE, 0u);
        adreno830_recovery_report(A830FaultCpHwError, cntl);
        return;
    }
    if (!io_.read32(io_.cookie, A8XX_CP_CONTEXT_SWITCH_LEVEL_STATUS, &lvl) && (lvl & 0x3u)) {
        __atomic_fetch_add(&stats_.l1_switches, 1u, __ATOMIC_RELAXED);
    }

    {
        IrqSpinGuard guard(&spin_lock_);
        const uint32_t switched = next_ring_;
        if (switched < kRings) __atomic_store_n(&cur_ring_, switched, __ATOMIC_RELEASE);
        if (switched == 1u) {
            gFair.rb1_wait_since_ns = 0;
            if (gFair.rb1_fair_active && io_.now_ns) gFair.rb1_fair_start_ns = io_.now_ns(io_.cookie);
        }
        next_ring_ = 0xFFu;
        __atomic_store_n(&trigger_ns_, 0ull, __ATOMIC_RELEASE);
        __atomic_store_n(&state_, uint32_t(A830PreemptFinish), __ATOMIC_RELEASE);
        if (switched < kRings && restore_wptr_[switched]) {
            restore_wptr_[switched] = false;
            (void)fencedWrite(A8XX_CP_RB_WPTR, wptr_[switched], A830_AHB_FENCE_STATUS_WRITEDROPPED0);
        }
        // Release this switch's GX vote before another CPU can start a new one.
        (void)io_.write32(io_.cookie, A8XX_GMUCX_PWR_COL_PREEMPTION_KEEPALIVE, 0u);
        io_.barrier(io_.cookie);
        __atomic_store_n(&state_, uint32_t(A830PreemptNone), __ATOMIC_RELEASE);
    }

    /* Re-evaluate immediately in case a higher-priority submission arrived during the switch. */
    trigger();
}

void A830Preempt::onRetire()
{
    if (!initialized_ || !__atomic_load_n(&enabled_, __ATOMIC_ACQUIRE)) return;
    trigger();
}

void A830Preempt::boostRing1ForFence(uint32_t seq31)
{
    if (!initialized_ || !seq31) return;
    const uint32_t target_seq = seq31 & NativeAdrenoFenceSeqMask;
    if (!target_seq) return;
    bool need_trigger = false;
    {
        IrqSpinGuard guard(&spin_lock_);
        if (!__atomic_load_n(&enabled_, __ATOMIC_ACQUIRE)) return;
        if (!memptrs_[1] || !ringHasPendingWorkLocked(1)) return;
        const uint32_t done1 = __atomic_load_n(&memptrs_[1][A830_MEMPTRS_FENCE / 4], __ATOMIC_ACQUIRE);
        if (NativeAdrenoSeqAtOrAfter(done1, target_seq)) return;
        /* Clamp target_seq to Ring 1's latest submitted seqno so a bogus/future seq can never pin RB1. */
        const uint32_t issued1 = submitted_seq_[1];
        const uint32_t clamped = NativeAdrenoSeqAtOrAfter(issued1, target_seq) ? target_seq : issued1;
        const uint64_t now = io_.now_ns ? io_.now_ns(io_.cookie) : 0ull;
        if (!gFair.rb1_fair_active) {
            gFair.rb1_fair_active = true;
            gFair.rb1_fair_start_ns = now;
            gFair.rb1_fair_target_seq = clamped;
            gFair.rb1_wait_since_ns = 0;
            __atomic_fetch_add(&gFair.rb1_pi_boosts, 1u, __ATOMIC_RELAXED);
        } else if (!NativeAdrenoSeqAtOrAfter(gFair.rb1_fair_target_seq, clamped)) {
            gFair.rb1_fair_target_seq = clamped;
            __atomic_fetch_add(&gFair.rb1_pi_boosts, 1u, __ATOMIC_RELAXED);
        }
        if (__atomic_load_n(&state_, __ATOMIC_ACQUIRE) == A830PreemptNone &&
            __atomic_load_n(&cur_ring_, __ATOMIC_ACQUIRE) == 0u) {
            need_trigger = true;
        }
    }
    if (need_trigger) trigger();
}

void A830Preempt::resetRingTable(uint32_t ring_id, uint64_t kernel_ttbr0)
{
    if (!initialized_ || ring_id >= kRings || !memptrs_[ring_id]) return;
    IrqSpinGuard guard(&spin_lock_);
    memptrs_[ring_id][A830_MEMPTRS_TTBR0_LO / 4] = uint32_t(kernel_ttbr0);
    memptrs_[ring_id][A830_MEMPTRS_TTBR0_HI / 4] = uint32_t(kernel_ttbr0 >> 32);
    memptrs_[ring_id][A830_MEMPTRS_CONTEXT_IDR / 4] = 0;
    smmu_info_[ring_id]->ttbr0 = kernel_ttbr0;
    smmu_info_[ring_id]->context_idr = 0;
    io_.barrier(io_.cookie);
}

uint64_t A830Preempt::ringMemptrsTtbr0(uint32_t ring_id) const
{
    if (!initialized_ || ring_id >= kRings || !memptrs_[ring_id]) return 0;
    const uint32_t lo = __atomic_load_n(&memptrs_[ring_id][A830_MEMPTRS_TTBR0_LO / 4], __ATOMIC_ACQUIRE);
    const uint32_t hi = __atomic_load_n(&memptrs_[ring_id][A830_MEMPTRS_TTBR0_HI / 4], __ATOMIC_ACQUIRE);
    return uint64_t(hi) << 32 | lo;
}

bool A830Preempt::checkTimeout(uint64_t now_ns)
{
    if (!initialized_ || !__atomic_load_n(&enabled_, __ATOMIC_ACQUIRE)) return false;
    if (__atomic_load_n(&state_, __ATOMIC_ACQUIRE) != A830PreemptTriggered) return false;
    const uint64_t began = __atomic_load_n(&trigger_ns_, __ATOMIC_ACQUIRE);
    if (!began || now_ns <= began || (now_ns - began) < kTimeoutNs) return false;
    const uint32_t tos = __atomic_fetch_add(&stats_.timeouts, 1u, __ATOMIC_RELAXED) + 1u;
    (void)tos;
    uint32_t rpmh = 0, ahb_ctrl = 0, ahb_st = 0, cntl = 0, lvl = 0, rbbm = 0, rptr = 0, wptr = 0, bv_rptr = 0, int_st = 0, unm = 0;
    uint32_t gfx_br = 0, gfx_bv = 0, cp_glob = 0, rl_err = 0;
    uint32_t br_pc = 0, bv_pc = 0, br_sqe = 0, bv_sqe = 0, br_pipe = 0, bv_pipe = 0;
    uint32_t br_ib1_lo = 0, br_ib1_hi = 0, br_ib1_rem = 0, br_ib2_rem = 0;
    uint32_t bv_ib1_lo = 0, bv_ib1_hi = 0, bv_ib1_rem = 0, bv_ib2_rem = 0;
    (void)io_.read32(io_.cookie, A8XX_GMUCX_RPMH_POWER_STATE, &rpmh);
    (void)io_.read32(io_.cookie, A8XX_GMUAO_AHB_FENCE_CTRL, &ahb_ctrl);
    (void)io_.read32(io_.cookie, A8XX_GMUAO_AHB_FENCE_STATUS, &ahb_st);
    (void)io_.read32(io_.cookie, A8XX_GMUAO_RBBM_INT_UNMASKED_STATUS_SHADOW, &unm);
    if (ahb_ctrl == A830_AHB_FENCE_CTRL_ALLOW) {
        (void)io_.read32(io_.cookie, A8XX_CP_CONTEXT_SWITCH_CNTL, &cntl);
        (void)io_.read32(io_.cookie, A8XX_CP_CONTEXT_SWITCH_LEVEL_STATUS, &lvl);
        (void)io_.read32(io_.cookie, A8XX_RBBM_STATUS, &rbbm);
        (void)io_.read32(io_.cookie, A8XX_RBBM_GFX_BR_STATUS, &gfx_br);
        (void)io_.read32(io_.cookie, A8XX_RBBM_GFX_BV_STATUS, &gfx_bv);
        (void)io_.read32(io_.cookie, A8XX_CP_RB_RPTR, &rptr);
        (void)io_.read32(io_.cookie, A8XX_CP_RB_WPTR, &wptr);
        (void)io_.read32(io_.cookie, A8XX_CP_RB_RPTR_BV, &bv_rptr);
        (void)io_.read32(io_.cookie, A8XX_RBBM_INT_0_STATUS, &int_st);
        (void)io_.read32(io_.cookie, A8XX_CP_INTERRUPT_STATUS_GLOBAL, &cp_glob);
        (void)io_.read32(io_.cookie, A8XX_CP_RL_ERROR_DETAILS_0, &rl_err);
        /* Read BR/BV SQE PC and IB1/IB2 pointers (GPU is already stalled and entering recovery). */
        (void)io_.write32(io_.cookie, A8XX_CP_APERTURE_CNTL_HOST, A8XX_CP_APERTURE_CNTL_HOST_PIPE(A8XX_PIPE_BR));
        io_.barrier(io_.cookie);
        (void)io_.write32(io_.cookie, A8XX_CP_SQE_STAT_ADDR_PIPE, 0u);
        (void)io_.read32(io_.cookie, A8XX_CP_SQE_STAT_DATA_PIPE, &br_pc);
        (void)io_.read32(io_.cookie, A8XX_CP_SQE_STATUS_PIPE, &br_sqe);
        (void)io_.read32(io_.cookie, A8XX_CP_PIPE_STATUS_PIPE, &br_pipe);
        (void)io_.read32(io_.cookie, A8XX_CP_IB1_BASE, &br_ib1_lo);
        (void)io_.read32(io_.cookie, A8XX_CP_IB1_BASE_HI, &br_ib1_hi);
        (void)io_.read32(io_.cookie, A8XX_CP_IB1_REM_SIZE, &br_ib1_rem);
        (void)io_.read32(io_.cookie, A8XX_CP_IB2_REM_SIZE, &br_ib2_rem);
        (void)io_.write32(io_.cookie, A8XX_CP_APERTURE_CNTL_HOST, A8XX_CP_APERTURE_CNTL_HOST_PIPE(A8XX_PIPE_BV));
        io_.barrier(io_.cookie);
        (void)io_.write32(io_.cookie, A8XX_CP_SQE_STAT_ADDR_PIPE, 0u);
        (void)io_.read32(io_.cookie, A8XX_CP_SQE_STAT_DATA_PIPE, &bv_pc);
        (void)io_.read32(io_.cookie, A8XX_CP_SQE_STATUS_PIPE, &bv_sqe);
        (void)io_.read32(io_.cookie, A8XX_CP_PIPE_STATUS_PIPE, &bv_pipe);
        (void)io_.read32(io_.cookie, A8XX_CP_IB1_BASE, &bv_ib1_lo);
        (void)io_.read32(io_.cookie, A8XX_CP_IB1_BASE_HI, &bv_ib1_hi);
        (void)io_.read32(io_.cookie, A8XX_CP_IB1_REM_SIZE, &bv_ib1_rem);
        (void)io_.read32(io_.cookie, A8XX_CP_IB2_REM_SIZE, &bv_ib2_rem);
        (void)io_.write32(io_.cookie, A8XX_CP_APERTURE_CNTL_HOST, 0u);
    }
    io_.barrier(io_.cookie);
#if defined(KERNEL)
    printf("ELDEN-A830-PREEMPT-TO: #%u mode=%u cur=%u next=%u cntl=0x%x lvl=0x%x rbbm=0x%x rw=0x%x/0x%x bv=0x%x int=0x%x/0x%x rpmh=0x%x ahb=%x/%x r0=%u/%u r1=%u/%u rec0=(%x/%x e=%x i=%x) rec1=(%x/%x e=%x i=%x d=%x)\n",
           tos, mode_, curRing(), next_ring_, cntl, lvl, rbbm, rptr, wptr, bv_rptr, int_st, unm, rpmh, ahb_ctrl, ahb_st,
           memptrs_[0][A830_MEMPTRS_FENCE / 4], submitted_seq_[0],
           memptrs_[1][A830_MEMPTRS_FENCE / 4], submitted_seq_[1],
           records_[0]->rptr, records_[0]->wptr, records_[0]->errno_, records_[0]->info,
           records_[1]->rptr, records_[1]->wptr, records_[1]->errno_, records_[1]->info, records_[1]->data);
    printf("ELDEN-A830-PREEMPT-TO2: #%u gfx=0x%x/0x%x cpg=0x%x rle=0x%x br(pc=0x%x sqe=0x%x pipe=0x%x ib1=0x%llx:%x ib2r=%x) bv(pc=0x%x sqe=0x%x pipe=0x%x ib1=0x%llx:%x ib2r=%x) ttbr1=0x%llx/0x%llx\n",
           tos, gfx_br, gfx_bv, cp_glob, rl_err,
           br_pc, br_sqe, br_pipe, (unsigned long long)(uint64_t(br_ib1_hi) << 32 | br_ib1_lo), br_ib1_rem, br_ib2_rem,
           bv_pc, bv_sqe, bv_pipe, (unsigned long long)(uint64_t(bv_ib1_hi) << 32 | bv_ib1_lo), bv_ib1_rem, bv_ib2_rem,
           (unsigned long long)smmu_info_[1]->ttbr0, (unsigned long long)ringMemptrsTtbr0(1));
#endif
    __atomic_store_n(&state_, uint32_t(A830PreemptFaulted), __ATOMIC_RELEASE);
    (void)io_.write32(io_.cookie, A8XX_GMUCX_PWR_COL_PREEMPTION_KEEPALIVE, 0u);
    return true;
}

void A830Preempt::report() const
{
#if defined(KERNEL)
    printf("ELDEN-A830-PREEMPT: mode=%u active=%u cur=%u state=%u trig=%llu sw=%llu l1=%llu r1to0=%llu r0to1=%llu fair=%llu pi=%llu drop0=%u drop1=%u faults=%u to=%u spur=%u\n",
           mode_, active() ? 1u : 0u, curRing(), state(),
           static_cast<unsigned long long>(__atomic_load_n(&stats_.triggers, __ATOMIC_RELAXED)),
           static_cast<unsigned long long>(__atomic_load_n(&stats_.sw_irqs, __ATOMIC_RELAXED)),
           static_cast<unsigned long long>(__atomic_load_n(&stats_.l1_switches, __ATOMIC_RELAXED)),
           static_cast<unsigned long long>(__atomic_load_n(&stats_.rb1_to_rb0, __ATOMIC_RELAXED)),
           static_cast<unsigned long long>(__atomic_load_n(&stats_.rb0_to_rb1, __ATOMIC_RELAXED)),
           static_cast<unsigned long long>(__atomic_load_n(&gFair.rb1_fair_grants, __ATOMIC_RELAXED)),
           static_cast<unsigned long long>(__atomic_load_n(&gFair.rb1_pi_boosts, __ATOMIC_RELAXED)),
           __atomic_load_n(&stats_.drop0_retries, __ATOMIC_RELAXED),
           __atomic_load_n(&stats_.drop1_retries, __ATOMIC_RELAXED),
           __atomic_load_n(&stats_.faults, __ATOMIC_RELAXED),
           __atomic_load_n(&stats_.timeouts, __ATOMIC_RELAXED),
           __atomic_load_n(&stats_.spurious_sw, __ATOMIC_RELAXED));
#endif
}
