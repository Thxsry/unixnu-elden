/* SPDX-License-Identifier: MIT */
#ifndef A830_PREEMPT_H
#define A830_PREEMPT_H
#include "NativeAdrenoGpuContext.h"
#include "NativeAdrenoRing.h"
#include <IOKit/IOTypes.h>
#include <stddef.h>
#include <stdint.h>

class A830Cp;

/* Adreno 830 (Gen8 / 0x44050001) hardware 2-ring preemption coordinator (RB0 high-priority compositor/kernel,
 * RB1 normal apps/wallpapers/extensions). Matches upstream Linux a8xx_preempt.c & Qualcomm KGSL gen8 preemption. */
struct A830PreemptRecord {
    uint32_t magic;        /* +0x00: 0xAE399D6E */
    uint32_t info;         /* +0x04: 0 */
    uint32_t errno_;       /* +0x08: 0 */
    uint32_t data;         /* +0x0C: 0 */
    uint32_t cntl;         /* +0x10: A830_CP_RB_CNTL_VALUE (0x0000020C) */
    uint32_t rptr;         /* +0x14: 0 (HW maintains) */
    uint32_t wptr;         /* +0x18: target ring wptr written by CPU before trigger */
    uint32_t pad1c;        /* +0x1C: 0 */
    uint64_t rptr_addr;    /* +0x20: memptrs + 0 (BR RPTR shadow) */
    uint64_t rbase;        /* +0x28: ring buffer IOVA */
    uint64_t counter;      /* +0x30: 0 (NO_PERFCTR_SAVE) */
    uint64_t bv_rptr_addr; /* +0x38: memptrs + 8 (BV RPTR shadow) */
};
static_assert(sizeof(A830PreemptRecord) == 64, "Gen8 preempt record header is 64 bytes");
static_assert(offsetof(A830PreemptRecord, cntl) == 0x10, "cntl offset");
static_assert(offsetof(A830PreemptRecord, wptr) == 0x18, "wptr offset");
static_assert(offsetof(A830PreemptRecord, rptr_addr) == 0x20, "rptr_addr offset");
static_assert(offsetof(A830PreemptRecord, bv_rptr_addr) == 0x38, "bv_rptr_addr offset");

struct A830PreemptSmmuInfo {
    uint32_t magic;        /* +0x00: 0x241350D5 */
    uint32_t pad04;        /* +0x04: 0 */
    uint64_t ttbr0;        /* +0x08: copied from ring's memptrs+0x10..0x14 before trigger */
    uint32_t asid;         /* +0x10: 0xDECAFBAD */
    uint32_t context_idr;  /* +0x14: copied from ring's memptrs+0x18 */
    uint32_t context_bank; /* +0x18: 0 */
    uint32_t pad1c;        /* +0x1C: 0 */
};
static_assert(sizeof(A830PreemptSmmuInfo) == 32, "Gen8 smmu_info is 32 bytes");
static_assert(offsetof(A830PreemptSmmuInfo, ttbr0) == 0x08, "ttbr0 offset");
static_assert(offsetof(A830PreemptSmmuInfo, asid) == 0x10, "asid offset");

enum A830PreemptMode : uint32_t {
    A830PreemptOff = 0,            /* single-ring legacy SW pacing */
    A830PreemptLevel0 = 1,         /* Level 0: yield-only between submits (0x001) */
    A830PreemptLevel1SkipSR = 2,   /* Level 1 per-tile/IB1 + SKIP_SAVE_RESTORE, USES_GMEM=0 (0x241, Turnip bin_preamble) */
    A830PreemptLevel1FullSR = 3,   /* Level 1 per-tile/IB1 full reg save/restore, USES_GMEM=0 (0x041) */
    A830PreemptLevel1Gmem = 4,     /* Level 1 + USES_GMEM + SKIP_SAVE_RESTORE (0x341) */
};

enum A830PreemptState : uint32_t {
    A830PreemptNone = 0,
    A830PreemptStart = 1,
    A830PreemptTriggered = 2,
    A830PreemptPending = 3,
    A830PreemptFinish = 4,
    A830PreemptFaulted = 5,
};

struct A830PreemptIo {
    void *cookie;
    int (*write32)(void *cookie, uint32_t reg, uint32_t value);
    int (*read32)(void *cookie, uint32_t reg, uint32_t *value);
    int (*barrier)(void *cookie);
    void *fence_cookie;
    int (*fence_status)(void *cookie, int clear, uint32_t *status);
    void (*delay_us)(void *cookie, uint32_t us);
    uint64_t (*now_ns)(void *cookie);
};

struct A830PreemptStats {
    uint64_t triggers;
    uint64_t sw_irqs;
    uint64_t rb1_to_rb0;
    uint64_t rb0_to_rb1;
    uint64_t l1_switches;
    uint32_t drop0_retries;
    uint32_t drop1_retries;
    uint32_t faults;
    uint32_t timeouts;
    uint32_t spurious_sw;
};

class A830Preempt final {
public:
    static constexpr uint32_t kRings = 2;
    static constexpr uint32_t kPostambleDwords = 11;
    static constexpr uint32_t kRecordMagic = 0xAE399D6Eu;
    static constexpr uint32_t kSmmuInfoMagic = 0x241350D5u;
    static constexpr uint32_t kSmmuInfoAsid = 0xDECAFBADu;
    static constexpr uint64_t kTimeoutNs = 1000000000ull; /* 1 s preemption stall timeout */

    A830Preempt() = default;
    A830Preempt(const A830Preempt &) = delete;
    A830Preempt &operator=(const A830Preempt &) = delete;

    IOReturn init(const A830PreemptIo &io, NativeAdrenoRing *ring0, NativeAdrenoRing *ring1,
                  const NativeAdrenoGpuBuffer buffers[GpuBufferCount], uint32_t mode);
    void hwInit(uint64_t kernel_ttbr0);
    IOReturn start(A830Cp *cp, uint32_t timeout_us);
    void disable();
    void setMode(uint32_t mode);

    /* Called by NativeAdrenoRing::submitWords when preemption is enabled (ring lock held, no IRQ lock). */
    static IOReturn ringFlushCallback(void *cookie, uint32_t ring_id, uint32_t wptr, uint32_t seqno);
    IOReturn flushRing(uint32_t ring_id, uint32_t wptr, uint32_t seqno);

    /* Evaluate highest-priority pending ring and trigger hardware switch if needed. IRQ-safe. */
    void trigger();
    /* Primary IRQ top-half handler for RBBM_INT_0_CP_SW (BIT(8)). */
    void onSwIrq();
    /* Primary IRQ top-half hook for RBBM_INT_0_CP_CACHE_FLUSH_TS (BIT(20)). */
    void onRetire();
    /* Wave 2 priority inheritance: RB0 (compositor) is waiting on an uncompleted RB1 fence `seq31`
     * (surface hazard, wait_fence, or cross-ring timeline sync). Immediately grant RB1 a bounded
     * fairness turn targeting `seq31` instead of letting RB1 age behind RB0 for 8 ms. */
    void boostRing1ForFence(uint32_t seq31);

    /* Reset ring's memptrs+0x10..0x18 TTBR0 shadow back to kernel_ttbr0 (GPU idle / forgetVm / recovery). */
    void resetRingTable(uint32_t ring_id, uint64_t kernel_ttbr0);
    uint64_t ringMemptrsTtbr0(uint32_t ring_id) const;

    /* Watchdog hook (thread context): returns true if a triggered switch exceeded kTimeoutNs. */
    bool checkTimeout(uint64_t now_ns);

    bool active() const { return __atomic_load_n(&enabled_, __ATOMIC_ACQUIRE) && mode_ != A830PreemptOff; }
    uint32_t mode() const { return mode_; }
    uint32_t level() const { return (active() && mode_ >= A830PreemptLevel1SkipSR) ? 1u : 0u; }
    uint32_t curRing() const { return __atomic_load_n(&cur_ring_, __ATOMIC_ACQUIRE); }
    uint32_t state() const { return __atomic_load_n(&state_, __ATOMIC_ACQUIRE); }
    bool inProgress() const {
        const uint32_t s = state();
        return s != A830PreemptNone && s != A830PreemptFaulted;
    }
    const A830PreemptStats &stats() const { return stats_; }
    void report() const;

    static A830Preempt *instance();

private:
    IOReturn fencedWrite(uint32_t reg, uint32_t value, uint32_t drop_mask);
    bool waitGmuActive(uint32_t *waited_out = nullptr);
    bool ringHasPendingWorkLocked(uint32_t ring_id) const;
    uint32_t cntlValue() const;

    A830PreemptIo io_{};
    NativeAdrenoRing *rings_[kRings]{};
    volatile A830PreemptRecord *records_[kRings]{};
    volatile A830PreemptSmmuInfo *smmu_info_[kRings]{};
    volatile uint32_t *memptrs_[kRings]{};
    volatile uint32_t *postamble_ = nullptr;
    uint64_t record_iova_[kRings]{};
    uint64_t record_bytes_[kRings]{};
    uint64_t smmu_info_iova_[kRings]{};
    uint64_t postamble_iova_ = 0;

    uint32_t mode_ = A830PreemptOff;
    uint32_t spin_lock_ = 0;
    uint32_t state_ = A830PreemptNone;
    uint32_t cur_ring_ = 0;
    uint32_t next_ring_ = 0xFFu;
    uint32_t wptr_[kRings]{};
    uint32_t submitted_seq_[kRings]{};
    bool restore_wptr_[kRings]{};
    bool initialized_ = false;
    bool enabled_ = false;
    uint64_t trigger_ns_ = 0;
    A830PreemptStats stats_{};
};

extern "C" {
bool a830_preempt_active(void);
uint32_t a830_preempt_level(void);
void a830_preempt_boost_ring1(uint32_t seq31);
void elden_a830_preempt_report(void);
}
#endif
