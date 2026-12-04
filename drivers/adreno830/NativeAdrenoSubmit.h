/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_SUBMIT_H
#define NATIVE_ADRENO_SUBMIT_H
#include "NativeAdrenoRing.h"
#include "NativeAdrenoVm.h"
#include "NativeAdrenoStatus.h"

/* IBs of one submission: a whole frame, so the ring prologue runs once per frame. */
enum : size_t {
    NativeAdrenoSubmitMaxBuffers=128,
    NativeAdrenoSubmitMaxSurfaces=16,
    NativeAdrenoSubmitMaxJobHandles=NativeAdrenoSubmitMaxBuffers+NativeAdrenoSubmitMaxSurfaces
};
enum : uint8_t {
    NativeAdrenoSubmitSurfaceRead=1,
    NativeAdrenoSubmitSurfaceWrite=2
};
struct NativeAdrenoSubmitSurface {
    uint32_t surface_id=0;
    uint8_t access=0;      /* NativeAdrenoSubmitSurfaceRead | Write */
    uint64_t mapping=0;    /* NativeAdrenoVm mapping handle held for job lifetime (0 in synthetic tests) */
    uint64_t pa0=0;        /* page-0 physical address for display lookup without private IOSurface::getID */
};
enum : uint32_t {
    NativeAdrenoSubmitJobs=44,
    NativeAdrenoSubmitRanges=32,
    NativeAdrenoSubmitRangeQueues=8,                       /* NativeAdrenoAbiMaxQueues: one client's queues */
    NativeAdrenoSubmitSharedJobs=NativeAdrenoSubmitJobs-NativeAdrenoSubmitRanges,
    NativeAdrenoSubmitInitialJobs=64,                      /* heap job pool initial/max capacity (Phase 2A) */
    NativeAdrenoSubmitMaxJobs=256,
    NativeAdrenoSubmitMaxPerClient=6,                      /* uniform per-client pipelining depth (no process whitelists) */
    NativeAdrenoSubmitRetryLimitUs=1000000,                /* longest in-kernel wait for ring space */
    NativeAdrenoSubmitHighContentionUs=250000,             /* contention window after high-prio activity (250 ms; prevents 141 ms heavy slip-ins) */
    NativeAdrenoSubmitHeavyEmaUs=6000,                     /* heavy low-prio client threshold (>6 ms EMA GPU time) */
    NativeAdrenoSubmitPostHighWindowUs=2500,               /* post-high-prio completion launch window (<=2.5 ms) */
    NativeAdrenoSubmitHeavyPaceUs=400000,                  /* 400 ms spacing for heavy non-focal clients under steady contention */
    NativeAdrenoSubmitActiveHeavyPaceUs=900000,            /* 900 ms spacing during active >=28 Hz high-prio animation bursts */
    NativeAdrenoSubmitHistory=64,                          /* fences remembered for fault attribution */
};

/* Priority admission stats: [0] set_prio_ok, [1] high_submits, [2] low_submits, [3] low_yields,
 * [4] low_depth_caps, [5] low_starve_bypass, [6] set_prio_err, [7] high_prio_sets, [8] low_heavy_pace. */
extern "C" {extern volatile uint64_t native_adreno_prio_stats[9];}

static constexpr IOReturn NativeAdrenoSubmitRetry=IOReturn(0xe00002dbu);
#if defined(kIOReturnNoSpace)
static_assert(NativeAdrenoSubmitRetry==kIOReturnNoSpace,"NativeAdrenoSubmitRetry is kIOReturnNoSpace's value");
#endif
struct NativeAdrenoSubmitBuffer {
    uint64_t handle;
    uint64_t iova;
    size_t bytes;      /* Complete indirect-buffer range in bytes. */
};
struct NativeAdrenoSubmitStats {
    uint32_t submissions,completed,timeouts,poisoned_jobs;
    uint32_t busy,retries,abandoned,sweeps;
    size_t references_held,references_retired,peak_jobs;
};
enum NativeAdrenoSubmitLock : uint32_t {NativeAdrenoSubmitLockRing,NativeAdrenoSubmitLockMemory};
struct NativeAdrenoSubmitLocks {
    void *cookie;
    void (*lock)(void *cookie,NativeAdrenoSubmitLock which);
    void (*unlock)(void *cookie,NativeAdrenoSubmitLock which);
};

class NativeAdrenoSubmit final {
    struct Job {
        NativeAdrenoVm *vm=nullptr;
        uint32_t fence=0;
        uint32_t queue=0;
        uint32_t context=0;
        uint32_t count=0;
        bool active=false;
        bool high_prio=false;
        bool render_hi=false;
        bool was_super_heavy=false;
        uint64_t submit_us=0;
        uint64_t start_us=0;
        uint32_t rot_idx=UINT32_MAX;
        uint64_t handles[NativeAdrenoSubmitMaxJobHandles]{};
    };
    struct RotTraceEntry {
        uint64_t t_enter_us=0;
        uint64_t t_enq_us=0;
        uint64_t t_retire_us=0;
        uint32_t fence=0;
        uint32_t range=0;
        uint32_t ema_us=0;
        uint32_t wait_us=0;
        uint16_t flags=0;
        uint8_t reason_mask=0;
        uint8_t retries=0;
        uint8_t mhz_div10=0;
        uint8_t bus_lvl=0;
    };
    struct ClientPacing {
        static constexpr uint32_t kRecentSamples=4u;
        uint32_t range=0;
        uint32_t context=0;
        bool valid=false;
        bool has_ema=false;
        uint8_t wake_grace=0;
        uint8_t pending_mask=0;
        uint8_t pending_retries=0;
        uint8_t recent_head=0;
        uint8_t recent_count=0;
        bool rb0_light_sticky=false;   /* hysteresis latch: proven-light client stays on RB0 across 1 isolated spike */
        uint32_t ema_samples=0;
        uint32_t recent_gpu_us[kRecentSamples]{};
        uint32_t prev_heavy_us=0;      /* decayed historical >14 ms GPU-duration hint (~10 s) */
        uint32_t ema_gpu_us=0;         /* clamped <= SubmitEmaClampUs (500 ms) */
        uint32_t max_gpu_us=0;
        uint64_t submits=0;
        uint64_t last_submit_us=0;
        uint64_t last_sample_us=0;
        uint64_t pending_enter_us=0;
        uint64_t prev_heavy_at_us=0;
        char name[16]{};
    };
    static_assert(sizeof(ClientPacing)<=104,"ClientPacing keeps zero __DATA growth");
    struct HistoryEntry {
        uint32_t fence=0;
        uint32_t client_id=0;
        bool valid=false;
    };
    enum : uint32_t {SurfaceFenceSlots=128u};
    struct SurfaceFenceSlot {
        uint32_t surface_id=0;
        uint32_t write_fence=0;
        uint32_t read_fence[2]{};
        uint64_t lru_seq=0;
        uint64_t pa0=0;
    };
    Job *jobs_=nullptr;
    size_t job_cap_=0;
    SurfaceFenceSlot *surface_fences_=nullptr;  /* dynamically allocated in attach() (0 B static __DATA) */
    uint64_t surface_lru_=0;
    NativeAdrenoVm *vm_=nullptr;         /* default/kernel VM */
    NativeAdrenoVm *table_vm_=nullptr;   /* VM currently installed/queued on RB0 */
    NativeAdrenoVm *table_vm1_=nullptr;  /* VM currently installed/queued on RB1 */
    NativeAdrenoRing *ring_=nullptr;
    NativeAdrenoRing *ring1_=nullptr;    /* secondary lower-priority ring (RB1) for Gen8 HW preemption */
    NativeAdrenoSubmitLocks locks_{};
    NativeAdrenoSubmitStats stats_{};
    unsigned table_mode_=0;              /* 0 shared VM, 1 CPU TTBR0 switch while idle, 2 CP_SMMU_TABLE_UPDATE */
    IOReturn (*write_table_)(void *,uint64_t)=nullptr;
    void *table_cookie_=nullptr;
    bool attached_=false,poisoned_=false,halted_=false,hi_anim_active_=false;
    uint8_t hi_anim_streak_=0;
    volatile uint32_t high_prio_waiters_=0;
    volatile uint32_t last_high_fence_=0;
    volatile uint32_t last_render_fence_=0;
    uint64_t last_high_submit_us_=0;
    uint64_t last_high_gap_us_=0;
    uint64_t ema_high_gap_us_=0;
    uint64_t last_high_complete_us_=0;
    uint64_t last_job_complete_us_=0;
    uint64_t last_super_heavy_submit_us_=0;
    /* Phase 3 render-only HW predictor for adaptive Level-0 RB0 post-HI launch budget. */
    uint32_t render_hw_ema_us_=0;
    uint32_t render_interval_ema_us_=0;
    uint32_t last_render_issue_fence_=0;
    uint32_t last_render_retire_fence_=0;
    uint64_t last_render_issue_us_=0;
    uint64_t last_render_retire_us_=0;
    uint8_t render_hw_samples_=0;
    bool render_heavy_=false;
    void resetRenderPredictorLocked();
    void noteRenderRetireLocked(uint32_t seq,uint32_t hw_us,uint64_t observed_us);
    ClientPacing client_pacing_[NativeAdrenoSubmitRanges]{};
    RotTraceEntry *rot_ring_=nullptr;
    uint32_t rot_head_=0;
    mutable uint32_t rot_dumped_=0;
    uint64_t scratch_handles_[NativeAdrenoSubmitMaxJobHandles]{};
    uint32_t scratch_words_[NativeAdrenoSubmitMaxBuffers*4]{};
    HistoryEntry history_[2][NativeAdrenoSubmitHistory]{};

    static uint64_t nowUs(uint64_t hint_us=0);
    NativeAdrenoRing *ringFor(uint32_t ring_id) const {return (ring_id && ring1_)?ring1_:ring_;}
    uint32_t completedValueFor(uint32_t ring_id) const;
    bool fenceCompletedLocked(uint32_t tagged_fence) const;
    uint32_t otherRingRangeFenceLocked(uint32_t range,uint32_t other_ring) const;
    struct SurfaceSlotPlan {
        uint32_t count=0;
        uint32_t ids[NativeAdrenoSubmitMaxSurfaces]{};
        uint16_t slots[NativeAdrenoSubmitMaxSurfaces]{};
        bool is_new[NativeAdrenoSubmitMaxSurfaces]{};
    };
    uint32_t surfaceHazardFenceLocked(const NativeAdrenoSubmitSurface *surfaces,uint32_t surface_count,uint32_t ring_id) const;
    bool surfaceSlotRetiredLocked(const SurfaceFenceSlot &slot) const;
    bool planSurfaceSlotsLocked(const NativeAdrenoSubmitSurface *surfaces,uint32_t surface_count,
        SurfaceSlotPlan *plan,uint32_t *out_blocker) const;
    IOReturn prepareSurfacesLocked(const NativeAdrenoSubmitSurface *surfaces,uint32_t surface_count,
        uint32_t ring_id,uint64_t eff_now_us,uint64_t *handles,size_t *handle_count,
        bool *flush_surface,uint32_t *retry_fence,SurfaceSlotPlan *plan);
    void recordSurfaceFencesLocked(const NativeAdrenoSubmitSurface *surfaces,uint32_t surface_count,
        uint32_t ring_id,uint32_t fence,const SurfaceSlotPlan &plan);
    Job *findLocked(uint32_t fence);
    Job *slotLocked(uint32_t range);
    bool growJobsLocked();
    bool rangeOutstandingLocked(uint32_t first,uint32_t count) const;
    uint32_t oldestRangeFenceLocked(uint32_t range,uint32_t *unfinished_count=nullptr) const;
    uint32_t newestHighFenceLocked(uint32_t *unfinished_count=nullptr) const;
    uint32_t oldestHeavyRb1FenceLocked(uint64_t now_us=0,uint32_t *unfinished_count=nullptr) const;
    bool hasUnfinishedJobLocked() const;
    static void expireClientSamples(ClientPacing &client,uint64_t now_us);
    bool hiAnimatingLocked(uint64_t eff_now_us) const;
    bool isSuperHeavyLocked(const ClientPacing &cp,uint64_t now_us) const;
    bool isProvenLightLocked(const ClientPacing &cp,uint64_t max_ema_us,uint64_t max_recent_us) const;
    bool isLightForRing0Locked(const ClientPacing &cp) const;
    bool isLightNonFocalLocked(const ClientPacing &cp,uint64_t now_us) const;
    void updateClientEmaLocked(uint32_t range,uint32_t context,uint64_t dur_us,uint64_t now_us);
    bool vmOutstandingLocked(const NativeAdrenoVm *vm) const;
    size_t outstandingLocked() const;
    IOReturn releaseLocked(Job &);
    IOReturn retireCompletedLocked(uint64_t now_us=0);
    IOReturn poison();
    void dropReferences(NativeAdrenoVm *vm,const uint64_t *handles,size_t count);
    uint32_t completedValue() const;
    NativeAdrenoRingFence state(uint32_t fence,uint32_t *observed) const;
public:
    NativeAdrenoSubmit()=default;
    ~NativeAdrenoSubmit()=default;
    NativeAdrenoSubmit(const NativeAdrenoSubmit &)=delete;
    NativeAdrenoSubmit &operator=(const NativeAdrenoSubmit &)=delete;

    IOReturn attach(NativeAdrenoVm *,NativeAdrenoRing *);
    void attachSecondaryRing(NativeAdrenoRing *ring1);
    NativeAdrenoRing *secondaryRing() const {return ring1_;}
    IOReturn detach();
    IOReturn attachLocks(const NativeAdrenoSubmitLocks *);
    void lock(NativeAdrenoSubmitLock which) const {if(locks_.lock)locks_.lock(locks_.cookie,which);}
    void unlock(NativeAdrenoSubmitLock which) const {if(locks_.unlock)locks_.unlock(locks_.cookie,which);}

    /* Per-process TTBR0 switching configuration (Phase 2A): mode 0 off, 1 CPU TTBR0 write, 2 CP_SMMU_TABLE_UPDATE. */
    IOReturn setTableSwitching(unsigned mode,IOReturn (*write)(void *,uint64_t),void *cookie);
    unsigned tableMode() const {return table_mode_;}
    /* Ensure CB0 TTBR0 no longer points at vm and no job references vm before destroyVm(). */
    IOReturn forgetVm(NativeAdrenoVm *vm,const NativeAdrenoRingClock *clock,uint32_t timeout_us);
    /* Reset software TTBR0 tracking back to the kernel VM (post-slumber wake / SMMU restore / CP restart). */
    void resetTableTracking();

    void enterHighPriority() {__atomic_fetch_add(&high_prio_waiters_,1u,__ATOMIC_ACQ_REL);}
    void leaveHighPriority() {__atomic_fetch_sub(&high_prio_waiters_,1u,__ATOMIC_ACQ_REL);}
    uint32_t highPrioWaiters() const {return __atomic_load_n(&high_prio_waiters_,__ATOMIC_ACQUIRE);}
    void setClientName(uint32_t range,const char *name);
    void reportClients() const;
    void reportRotTrace() const;
    struct ClientPolicy {
        bool super_heavy=false;
        bool proven_light=false;
        bool light_non_focal=false;
        bool hi_animating=false;
    };
    ClientPolicy clientPolicySnapshot(uint32_t range,uint64_t now_us=0) const;
    bool clientIsSuperHeavy(uint32_t range) const {return clientPolicySnapshot(range).super_heavy;}
    /* Ring index (0 = RB0 high-prio/proven-light, 1 = RB1 normal) that submit() would choose for this client right now. */
    uint32_t targetRingForClient(uint32_t range,bool high_prio,uint32_t source,uint64_t now_us=0) const;

    IOReturn submit(NativeAdrenoVm *vm,const NativeAdrenoSubmitBuffer *,size_t,uint32_t queue,uint32_t *fence,
        uint32_t *retry_fence=nullptr,uint32_t context=0,uint32_t source=NativeAdrenoRingSourceExternal,
        bool high_prio=false,uint64_t now_us=0,bool allow_throttle=true,uint32_t *retry_wait_us=nullptr,
        bool allow_heavy_pace=true,uint32_t wait_fence=0,
        const NativeAdrenoSubmitSurface *surfaces=nullptr,uint32_t surface_count=0,
        uint64_t adaptive_until_us=0,uint8_t *out_adaptive_defer=nullptr);
    IOReturn submit(const NativeAdrenoSubmitBuffer *buffers,size_t count,uint32_t queue,uint32_t *fence,
        uint32_t *retry_fence=nullptr,uint32_t context=0,uint32_t source=NativeAdrenoRingSourceExternal,
        bool high_prio=false,uint64_t now_us=0,bool allow_throttle=true,uint32_t *retry_wait_us=nullptr,
        bool allow_heavy_pace=true,uint32_t wait_fence=0,
        const NativeAdrenoSubmitSurface *surfaces=nullptr,uint32_t surface_count=0,
        uint64_t adaptive_until_us=0,uint8_t *out_adaptive_defer=nullptr)
    {return submit(vm_,buffers,count,queue,fence,retry_fence,context,source,high_prio,now_us,allow_throttle,retry_wait_us,allow_heavy_pace,wait_fence,surfaces,surface_count,adaptive_until_us,out_adaptive_defer);}

    bool findSurfaceWriteFence(uint32_t surface_id,uint64_t pa0,uint32_t *out_fence,bool *completed=nullptr) const;
    bool surfaceWriteFence(uint32_t surface_id,uint32_t *out_fence) const
    {return surface_id && findSurfaceWriteFence(surface_id,0,out_fence,nullptr);}
    bool surfaceWriteFenceByPa(uint64_t pa0,uint32_t *out_fence,bool *completed=nullptr) const
    {return pa0 && findSurfaceWriteFence(0,pa0,out_fence,completed);}

    NativeAdrenoRingFence observeFence(uint32_t fence,const NativeAdrenoRingClock *,uint32_t timeout_us,uint32_t *observed) const;

    bool queueOutstanding(uint32_t queue) const;
    bool rangeOutstanding(uint32_t first,uint32_t count) const;
    IOReturn waitRange(uint32_t first,uint32_t count,const NativeAdrenoRingClock *,uint32_t timeout_us);
    IOReturn retireCompleted(uint64_t now_us=0);
    IOReturn waitAll(const NativeAdrenoRingClock *,uint32_t timeout_us);
    IOReturn wait(uint32_t fence,const NativeAdrenoRingClock *,uint32_t timeout_us);
    bool issued(uint64_t fence) const;
    bool completed(uint32_t fence) const;
    uint32_t lastSubmitted() const;
    uint32_t lastHighSubmitted() const {return __atomic_load_n(&last_high_fence_,__ATOMIC_ACQUIRE);}
    uint32_t lastRenderSubmitted() const {return __atomic_load_n(&last_render_fence_,__ATOMIC_ACQUIRE);}
    IOReturn rangesInFlight(uint32_t completed,uint32_t issued,uint32_t *ranges) const;
    /* Returns kIOReturnSuccess and *client_id when every fence in (completed, issued] belongs to one client_id. */
    IOReturn clientInFlight(uint32_t completed,uint32_t issued,uint32_t *client_id) const;
    IOReturn halt(uint32_t *ranges_in_flight,uint32_t *oldest_range=nullptr,uint32_t *client_ids=nullptr,
        size_t max_client_ids=0,size_t *client_id_count=nullptr);
    void resume();
    bool halted() const {return __atomic_load_n(&halted_,__ATOMIC_ACQUIRE);}
    IOReturn recover(uint32_t *abandoned_ranges);
    bool poisoned() const {return poisoned_;}
    size_t outstanding() const;
    NativeAdrenoSubmitStats stats() const {return stats_;}
};

class NativeAdrenoSubmitGuard final {
    const NativeAdrenoSubmit *submit_;
    NativeAdrenoSubmitLock which_;
public:
    NativeAdrenoSubmitGuard(const NativeAdrenoSubmit *submit,NativeAdrenoSubmitLock which):submit_(submit),which_(which)
    {if(submit_)submit_->lock(which_);}
    ~NativeAdrenoSubmitGuard() {if(submit_)submit_->unlock(which_);}
    NativeAdrenoSubmitGuard(const NativeAdrenoSubmitGuard &)=delete;
    NativeAdrenoSubmitGuard &operator=(const NativeAdrenoSubmitGuard &)=delete;
};

template<class Call,class Sleep,class Now>
static inline IOReturn NativeAdrenoSubmitWithRetry(Call call,Sleep sleep,Now now,uint64_t limit_us=NativeAdrenoSubmitRetryLimitUs)
{
    const uint64_t began=now();
    for(;;) {
        uint32_t retry_fence=0;
        const IOReturn status=call(&retry_fence);
        if(status!=NativeAdrenoSubmitRetry)return status;
        const uint64_t at=now();
        if(at-began>=limit_us)return kIOReturnBusy;
        sleep(retry_fence,began+limit_us);
    }
}
#endif
