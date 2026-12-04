/* SPDX-License-Identifier: MIT */
#include "NativeAdrenoSubmit.h"
#include "NativeAdrenoPacing.h"
#include "A830Preempt.h"
#include "Adreno830Status.h"
#include "A830Regs.h"
#include "AdrenoPM4.h"
#if defined(KERNEL)
#include "NativeAdrenoKernelTime.h"
#endif
#include <IOKit/IOLib.h>
#include <string.h>

extern "C" volatile uint32_t native_adreno_table_switches[8];
extern "C" {volatile uint64_t native_adreno_prio_stats[9];}
extern "C" {volatile uint64_t native_adreno_p3_stats[8];}
extern "C" {volatile uint64_t native_adreno_p3_admit[8];}
extern "C" {volatile uint64_t native_adreno_surf_stats[8];}
extern "C" {volatile uint64_t native_adreno_l120_omit;}
#if defined(KERNEL)
extern "C" volatile uint32_t elden_a830_p3_adapt;
#else
extern "C" volatile uint32_t elden_a830_p3_adapt=1u;
#endif
static inline bool p3AdaptEnabled() {
    return __atomic_load_n(&elden_a830_p3_adapt,__ATOMIC_RELAXED)!=0u;
}

enum : uint32_t {SubmitIndirectBuffer=0x3f,SubmitIbWords=3,SubmitMaxBuffers=(uint32_t)NativeAdrenoSubmitMaxBuffers,
    SubmitMaxIbBytes=0xfffffu*4u,SubmitEmaClampUs=500000u};

extern "C" void adreno830_dcvs_heavy_submit(void);
extern "C" void adreno830_dcvs_note_render_hw(uint32_t render_hw_ema_us,uint32_t hi_gap_us,uint32_t backlog);
extern "C" uint32_t adreno830_dcvs_light120_allowed(void);
#if defined(KERNEL)
extern "C" uint32_t elden_rot_diag_enabled(void);
extern "C" uint32_t adreno830_dcvs_touch_active(void);
extern "C" uint32_t adreno830_dcvs_orient_active(void);
#endif

#if !defined(KERNEL)
extern "C" uint32_t native_adreno_host_touch_active=0;
#endif
namespace {
enum : uint32_t {RotTraceCap=1024u};
bool rotDiagOn() {
#if defined(KERNEL)
    return elden_rot_diag_enabled()!=0u;
#else
    return false;
#endif
}
bool touchProtectNow() {
#if defined(KERNEL)
    return (adreno830_dcvs_orient_active()==0u) && (adreno830_dcvs_touch_active()!=0u);
#else
    return (adreno830_dcvs_orient_active()==0u) && (native_adreno_host_touch_active!=0u);
#endif
}
}

uint64_t NativeAdrenoSubmit::nowUs(uint64_t hint_us)
{
    if(hint_us)return hint_us;
#if defined(KERNEL)
    return NativeAdrenoKernelTime::monotonic_us();
#else
    return 0;
#endif
}

IOReturn NativeAdrenoSubmit::poison()
{
    poisoned_=true;return kIOReturnIOError;
}
uint32_t NativeAdrenoSubmit::completedValue() const
{
    return completedValueFor(0);
}
uint32_t NativeAdrenoSubmit::completedValueFor(uint32_t ring_id) const
{
    NativeAdrenoRing *r=ringFor(ring_id);
    const volatile uint32_t *memptrs=r?r->memptrs():nullptr;
    return memptrs?(__atomic_load_n(const_cast<const uint32_t *>(&memptrs[1]),__ATOMIC_ACQUIRE)&NativeAdrenoFenceSeqMask):0u;
}
bool NativeAdrenoSubmit::fenceCompletedLocked(uint32_t tagged_fence) const
{
    if(!tagged_fence)return true;
    const uint32_t r=NativeAdrenoFenceRing(tagged_fence),s=NativeAdrenoFenceSeq(tagged_fence);
    return NativeAdrenoSeqAtOrAfter(completedValueFor(r),s);
}
NativeAdrenoRingFence NativeAdrenoSubmit::state(uint32_t fence,uint32_t *observed) const
{
    const uint32_t r=NativeAdrenoFenceRing(fence),s=NativeAdrenoFenceSeq(fence);
    NativeAdrenoRing *ring=ringFor(r);
    const uint32_t value=completedValueFor(r);
    if(observed)*observed=value;
    if(!ring || !s || !NativeAdrenoSeqAtOrAfter(ring->lastSubmitted(),s))return NativeAdrenoRingFenceArgument;
    return NativeAdrenoSeqAtOrAfter(value,s)?NativeAdrenoRingFenceComplete:NativeAdrenoRingFenceTimeout;
}
NativeAdrenoRingFence NativeAdrenoSubmit::observeFence(uint32_t fence,const NativeAdrenoRingClock *clock,uint32_t timeout_us,uint32_t *observed) const
{
    const uint32_t r=NativeAdrenoFenceRing(fence),s=NativeAdrenoFenceSeq(fence);
    NativeAdrenoRing *ring=ringFor(r);
    if(!ring || !s)return NativeAdrenoRingFenceArgument;
    return ring->observeFence(s,clock,timeout_us,observed);
}
uint32_t NativeAdrenoSubmit::otherRingRangeFenceLocked(uint32_t range,uint32_t other_ring) const
{
    const uint32_t done=completedValueFor(other_ring);
    uint32_t newest=0,max_ahead=0;
    for(size_t i=0;jobs_ && i<job_cap_;++i) {
        const Job &job=jobs_[i];
        if(!job.active || !job.fence || job.queue/NativeAdrenoSubmitRangeQueues!=range)continue;
        if(NativeAdrenoFenceRing(job.fence)!=other_ring)continue;
        const uint32_t s=NativeAdrenoFenceSeq(job.fence);
        if(NativeAdrenoSeqAtOrAfter(done,s))continue;
        const uint32_t ahead=(s-done)&NativeAdrenoFenceSeqMask;
        if(ahead>max_ahead) {max_ahead=ahead;newest=job.fence;}
    }
    return newest;
}
uint32_t NativeAdrenoSubmit::surfaceHazardFenceLocked(const NativeAdrenoSubmitSurface *surfaces,uint32_t surface_count,uint32_t ring_id) const
{
    if(!surface_fences_ || !surfaces || !surface_count || !ring1_)return 0u;
    const uint32_t other=ring_id^1u;
    const uint32_t done_other=completedValueFor(other);
    uint32_t hazard=0u,max_ahead=0u;
    for(uint32_t i=0;i<surface_count;++i) {
        const uint32_t sid=surfaces[i].surface_id;
        for(uint32_t j=0;j<SurfaceFenceSlots;++j) {
            const SurfaceFenceSlot &slot=surface_fences_[j];
            if(slot.surface_id!=sid)continue;
            const uint32_t check[2]={slot.write_fence,
                surfaces[i].access==NativeAdrenoSubmitSurfaceWrite?slot.read_fence[other]:0u};
            for(uint32_t k=0;k<2;++k) {
                const uint32_t tf=check[k];
                if(!tf || NativeAdrenoFenceRing(tf)!=other)continue;
                const uint32_t s=NativeAdrenoFenceSeq(tf);
                if(NativeAdrenoSeqAtOrAfter(done_other,s))continue;
                const uint32_t ahead=(s-done_other)&NativeAdrenoFenceSeqMask;
                if(ahead>max_ahead) {max_ahead=ahead;hazard=tf;}
            }
            break;
        }
    }
    return hazard;
}
bool NativeAdrenoSubmit::surfaceSlotRetiredLocked(const SurfaceFenceSlot &slot) const
{
    if(!slot.surface_id)return true;
    const uint32_t fences[3]={slot.write_fence,slot.read_fence[0],slot.read_fence[1]};
    for(unsigned k=0;k<3;++k) {
        if(fences[k] && !fenceCompletedLocked(fences[k]))return false;
    }
    return true;
}
bool NativeAdrenoSubmit::planSurfaceSlotsLocked(const NativeAdrenoSubmitSurface *surfaces,uint32_t surface_count,
    SurfaceSlotPlan *plan,uint32_t *out_blocker) const
{
    if(plan)*plan=SurfaceSlotPlan{};
    if(out_blocker)*out_blocker=0u;
    if(!surface_fences_ || !surfaces || !surface_count || !plan)return true;
    /* Pass 1: deduplicate surface_ids in this batch and pin every already-present slot first so a
     * retired slot belonging to an ID in THIS batch is NEVER double-counted as reusable for a new ID. */
    bool claimed[SurfaceFenceSlots]{};
    uint32_t missing_count=0u;
    for(uint32_t i=0;i<surface_count;++i) {
        const uint32_t sid=surfaces[i].surface_id;
        bool dup=false;
        for(uint32_t d=0;d<plan->count;++d)if(plan->ids[d]==sid){dup=true;break;}
        if(dup)continue;
        if(plan->count>=NativeAdrenoSubmitMaxSurfaces)return false;
        const uint32_t u=plan->count++;
        plan->ids[u]=sid;
        plan->slots[u]=UINT16_MAX;
        plan->is_new[u]=true;
        for(uint32_t j=0;j<SurfaceFenceSlots;++j) {
            if(surface_fences_[j].surface_id==sid) {
                plan->slots[u]=uint16_t(j);
                plan->is_new[u]=false;
                claimed[j]=true;
                break;
            }
        }
        if(plan->is_new[u])++missing_count;
    }
    if(!missing_count)return true;
    /* Pass 2: assign distinct UNCLAIMED empty or fully-retired slots to each missing ID.
     * Re-scan (bounded) if the chosen active blocker completes mid-scan so we never return
     * blocker==0 without a complete slot plan. */
    for(unsigned attempt=0;attempt<3u;++attempt) {
        bool trial_claimed[SurfaceFenceSlots]{};
        for(uint32_t j=0;j<SurfaceFenceSlots;++j)trial_claimed[j]=claimed[j];
        bool all_assigned=true;
        for(uint32_t u=0;u<plan->count;++u) {
            if(!plan->is_new[u])continue;
            uint16_t pick_empty=UINT16_MAX,pick_retired=UINT16_MAX;
            uint64_t best_retired_lru=UINT64_MAX;
            for(uint32_t j=0;j<SurfaceFenceSlots;++j) {
                if(trial_claimed[j])continue;
                const SurfaceFenceSlot &slot=surface_fences_[j];
                if(!slot.surface_id) {pick_empty=uint16_t(j);break;}
                if(surfaceSlotRetiredLocked(slot) && slot.lru_seq<best_retired_lru) {
                    best_retired_lru=slot.lru_seq;
                    pick_retired=uint16_t(j);
                }
            }
            const uint16_t pick=(pick_empty!=UINT16_MAX)?pick_empty:pick_retired;
            if(pick==UINT16_MAX) {all_assigned=false;break;}
            trial_claimed[pick]=true;
            plan->slots[u]=pick;
        }
        if(all_assigned)return true;
        /* Capacity full: select the oldest UNCLAIMED active slot's unfinished fence as blocker. */
        const SurfaceFenceSlot *oldest_busy=nullptr;
        for(uint32_t j=0;j<SurfaceFenceSlots;++j) {
            if(claimed[j])continue;
            const SurfaceFenceSlot &slot=surface_fences_[j];
            if(!slot.surface_id || surfaceSlotRetiredLocked(slot))continue;
            if(!oldest_busy || slot.lru_seq<oldest_busy->lru_seq)oldest_busy=&slot;
        }
        if(oldest_busy) {
            const uint32_t cand[3]={oldest_busy->write_fence,oldest_busy->read_fence[0],oldest_busy->read_fence[1]};
            for(unsigned k=0;k<3;++k) {
                if(cand[k] && !fenceCompletedLocked(cand[k])) {
                    if(out_blocker)*out_blocker=cand[k];
                    return false;
                }
            }
            /* Blocker retired during scan: retry Pass 2 cleanly. */
            continue;
        }
    }
    return false;
}
__attribute__((noinline))
IOReturn NativeAdrenoSubmit::prepareSurfacesLocked(const NativeAdrenoSubmitSurface *surfaces,uint32_t surface_count,
    uint32_t ring_id,uint64_t eff_now_us,uint64_t *handles,size_t *handle_count,
    bool *flush_surface,uint32_t *retry_fence,SurfaceSlotPlan *plan)
{
    if(plan)*plan=SurfaceSlotPlan{};
    if(surface_count>NativeAdrenoSubmitMaxSurfaces || (surface_count && !surfaces))return kIOReturnBadArgument;
    for(uint32_t i=0;i<surface_count;++i) {
        const NativeAdrenoSubmitSurface &s=surfaces[i];
        if(!s.surface_id || (s.access!=NativeAdrenoSubmitSurfaceRead && s.access!=NativeAdrenoSubmitSurfaceWrite))
            return kIOReturnBadArgument;
        if(s.access==NativeAdrenoSubmitSurfaceWrite)*flush_surface=true;
        if(s.mapping) {
            bool known=false;
            for(size_t j=0;j<*handle_count;++j)if(handles[j]==s.mapping) {known=true;break;}
            if(!known)handles[(*handle_count)++]=s.mapping;
        }
    }
    if(surface_count && surface_fences_) {
        uint32_t hazard=surfaceHazardFenceLocked(surfaces,surface_count,ring_id);
        if(hazard) {
            const IOReturn swept=retireCompletedLocked(eff_now_us);
            if(swept)return swept;
            hazard=surfaceHazardFenceLocked(surfaces,surface_count,ring_id);
            if(hazard) {
                if(retry_fence)*retry_fence=hazard;
                __atomic_fetch_add(&native_adreno_surf_stats[3],1u,__ATOMIC_RELAXED);
                ++stats_.retries;
                return NativeAdrenoSubmitRetry;
            }
        }
        uint32_t cap_block=0u;
        if(!planSurfaceSlotsLocked(surfaces,surface_count,plan,&cap_block)) {
            const IOReturn swept=retireCompletedLocked(eff_now_us);
            if(swept)return swept;
            cap_block=0u;
            if(!planSurfaceSlotsLocked(surfaces,surface_count,plan,&cap_block)) {
                if(retry_fence)*retry_fence=cap_block;
                __atomic_fetch_add(&native_adreno_surf_stats[4],1u,__ATOMIC_RELAXED);
                ++stats_.retries;
                return NativeAdrenoSubmitRetry;
            }
        }
    }
    return kIOReturnSuccess;
}
void NativeAdrenoSubmit::recordSurfaceFencesLocked(const NativeAdrenoSubmitSurface *surfaces,uint32_t surface_count,
    uint32_t ring_id,uint32_t fence,const SurfaceSlotPlan &plan)
{
    if(!surface_fences_ || !surfaces || !surface_count || !fence)return;
    __atomic_fetch_add(&native_adreno_surf_stats[0],1u,__ATOMIC_RELAXED);
    __atomic_fetch_add(&native_adreno_surf_stats[ring_id?7u:6u],1u,__ATOMIC_RELAXED);
    bool initialized[NativeAdrenoSubmitMaxSurfaces]{};
    for(uint32_t i=0;i<surface_count;++i) {
        const NativeAdrenoSubmitSurface &s=surfaces[i];
        uint32_t pidx=UINT32_MAX;
        for(uint32_t k=0;k<plan.count;++k) {
            if(plan.ids[k]==s.surface_id) {pidx=k;break;}
        }
        if(pidx==UINT32_MAX || plan.slots[pidx]>=SurfaceFenceSlots)continue;
        SurfaceFenceSlot *pick=&surface_fences_[plan.slots[pidx]];
        if(plan.is_new[pidx] && !initialized[pidx]) {
            *pick=SurfaceFenceSlot{};
            pick->surface_id=s.surface_id;
            initialized[pidx]=true;
        }
        ++surface_lru_;
        if(s.pa0)pick->pa0=s.pa0;
        pick->lru_seq=surface_lru_;
        if(s.access==NativeAdrenoSubmitSurfaceWrite) {
            pick->write_fence=fence;
            __atomic_fetch_add(&native_adreno_surf_stats[1],1u,__ATOMIC_RELAXED);
        } else {
            pick->read_fence[ring_id&1u]=fence;
            __atomic_fetch_add(&native_adreno_surf_stats[2],1u,__ATOMIC_RELAXED);
        }
    }
    uint32_t busy_slots=0u;
    for(uint32_t j=0;j<SurfaceFenceSlots;++j) {
        if(surface_fences_[j].surface_id && !surfaceSlotRetiredLocked(surface_fences_[j]))++busy_slots;
    }
    uint64_t cur_hwm=__atomic_load_n(&native_adreno_surf_stats[5],__ATOMIC_RELAXED);
    if(busy_slots>cur_hwm)__atomic_store_n(&native_adreno_surf_stats[5],busy_slots,__ATOMIC_RELAXED);
}
bool NativeAdrenoSubmit::findSurfaceWriteFence(uint32_t surface_id,uint64_t pa0,uint32_t *out_fence,bool *completed) const
{
    if((!surface_id && !pa0) || !out_fence)return false;
    *out_fence=0u;
    if(completed)*completed=false;
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    if(!attached_ || !surface_fences_)return false;
    const SurfaceFenceSlot *best=nullptr;
    for(uint32_t j=0;j<SurfaceFenceSlots;++j) {
        const SurfaceFenceSlot &slot=surface_fences_[j];
        if(!slot.surface_id || !slot.write_fence)continue;
        if(surface_id) {
            if(slot.surface_id==surface_id) {best=&slot;break;}
        } else if(slot.pa0==pa0 && (!best || slot.lru_seq>best->lru_seq)) {
            best=&slot;
        }
    }
    if(!best)return false;
    *out_fence=best->write_fence;
    if(completed)*completed=fenceCompletedLocked(best->write_fence);
    return true;
}
NativeAdrenoSubmit::Job *NativeAdrenoSubmit::findLocked(uint32_t fence)
{
    if(fence && jobs_)for(size_t i=0;i<job_cap_;++i)if(jobs_[i].active && jobs_[i].fence==fence)return &jobs_[i];
    return nullptr;
}
bool NativeAdrenoSubmit::growJobsLocked()
{
    if(job_cap_>=NativeAdrenoSubmitMaxJobs)return false;
    const size_t next_cap=job_cap_?job_cap_*2:NativeAdrenoSubmitInitialJobs;
    if(next_cap>NativeAdrenoSubmitMaxJobs)return false;
    Job *next=IONewData(Job,next_cap);
    if(!next)return false;
    if(job_cap_)memcpy(next,jobs_,sizeof(Job)*job_cap_);
    for(size_t i=job_cap_;i<next_cap;++i)next[i]=Job{};
    if(jobs_)IODeleteData(jobs_,Job,job_cap_);
    jobs_=next;job_cap_=next_cap;
    return true;
}
NativeAdrenoSubmit::Job *NativeAdrenoSubmit::slotLocked(uint32_t range)
{
    if(!jobs_)return nullptr;
    if(!table_mode_) {
        /* Legacy shared-VM fallback: 32 reserved ranges + shared slots. */
        if(range>=NativeAdrenoSubmitRanges)return nullptr;
        if(!jobs_[range].active)return &jobs_[range];
        if(range) {
            uint32_t free_shared=0,used_by_range=0;
            Job *pick=nullptr;
            for(size_t i=NativeAdrenoSubmitRanges;i<job_cap_;++i) {
                if(!jobs_[i].active) {++free_shared;if(!pick)pick=&jobs_[i];}
                else if(jobs_[i].queue/NativeAdrenoSubmitRangeQueues==range)++used_by_range;
            }
            return (used_by_range==0 && free_shared>4u)?pick:nullptr;
        }
        for(size_t i=NativeAdrenoSubmitRanges;i<job_cap_;++i)if(!jobs_[i].active)return &jobs_[i];
        return nullptr;
    }
    /* Per-process TTBR0 mode: fair, process-name-free admission with unlimited monotonic client ranges. */
    uint32_t used_by_range=0,total_active=0;
    Job *free_slot=nullptr;
    for(size_t i=0;i<job_cap_;++i) {
        if(!jobs_[i].active) {if(!free_slot)free_slot=&jobs_[i];}
        else {
            ++total_active;
            if(jobs_[i].queue/NativeAdrenoSubmitRangeQueues==range)++used_by_range;
        }
    }
    const uint32_t limit=total_active<16u?8u:uint32_t(NativeAdrenoSubmitMaxPerClient);
    if(used_by_range>=limit)return nullptr;
    if(!free_slot && growJobsLocked()) {
        for(size_t i=0;i<job_cap_;++i)if(!jobs_[i].active) {free_slot=&jobs_[i];break;}
    }
    return free_slot;
}
bool NativeAdrenoSubmit::rangeOutstandingLocked(uint32_t first,uint32_t count) const
{
    if(!jobs_)return false;
    for(size_t i=0;i<job_cap_;++i)if(jobs_[i].active && jobs_[i].queue-first<count)return true;
    return false;
}
uint32_t NativeAdrenoSubmit::oldestRangeFenceLocked(uint32_t range,uint32_t *unfinished_count) const
{
    // The GPU can advance each cursor while we scan. Use one observation for both tests.
    const uint32_t done0=completedValueFor(0);
    const uint32_t completed[2]={done0,ring1_?completedValueFor(1):done0};
    uint32_t oldest=0,distance=UINT32_MAX,count=0;
    for(size_t i=0;jobs_ && i<job_cap_;++i) {
        const Job &job=jobs_[i];
        if(!job.active || job.queue/NativeAdrenoSubmitRangeQueues!=range)continue;
        if(!job.fence)continue;
        const uint32_t r=NativeAdrenoFenceRing(job.fence),s=NativeAdrenoFenceSeq(job.fence);
        if(NativeAdrenoSeqAtOrAfter(completed[r],s))continue;
        ++count;
        const uint32_t ahead=(s-completed[r])&NativeAdrenoFenceSeqMask;
        if(ahead<distance) {distance=ahead;oldest=job.fence;}
    }
    if(unfinished_count)*unfinished_count=count;
    return oldest;
}
uint32_t NativeAdrenoSubmit::newestHighFenceLocked(uint32_t *unfinished_count) const
{
    const uint32_t done0=completedValueFor(0);
    const uint32_t completed[2]={done0,ring1_?completedValueFor(1):done0};
    uint32_t newest=0,max_ahead=0,count=0;
    for(size_t i=0;jobs_ && i<job_cap_;++i) {
        const Job &job=jobs_[i];
        if(!job.active || !job.high_prio || !job.fence)continue;
        const uint32_t r=NativeAdrenoFenceRing(job.fence),s=NativeAdrenoFenceSeq(job.fence);
        if(NativeAdrenoSeqAtOrAfter(completed[r],s))continue;
        ++count;
        const uint32_t ahead=(s-completed[r])&NativeAdrenoFenceSeqMask;
        if(ahead>max_ahead) {max_ahead=ahead;newest=job.fence;}
    }
    if(unfinished_count)*unfinished_count=count;
    return newest;
}
uint32_t NativeAdrenoSubmit::oldestHeavyRb1FenceLocked(uint64_t now_us,uint32_t *unfinished_count) const
{
    if(unfinished_count)*unfinished_count=0;
    if(!ring1_)return 0;
    const uint32_t completed=completedValueFor(1u);
    uint32_t oldest=0,distance=UINT32_MAX,count=0;
    for(size_t i=0;jobs_ && i<job_cap_;++i) {
        const Job &job=jobs_[i];
        if(!job.active || job.high_prio || !job.fence)continue;
        if(NativeAdrenoFenceRing(job.fence)!=1u)continue;
        const uint32_t s=NativeAdrenoFenceSeq(job.fence);
        if(NativeAdrenoSeqAtOrAfter(completed,s))continue;
        const uint32_t cid=job.queue/NativeAdrenoSubmitRangeQueues;
        const ClientPacing &cp=client_pacing_[cid%NativeAdrenoSubmitRanges];
        const bool heavy=job.was_super_heavy ||
            (cp.valid && cp.range==cid &&
             ((cp.has_ema && cp.ema_gpu_us>NativeAdrenoSubmitHeavyEmaUs &&
               !NativeAdrenoPacing::samplesExpired(now_us,cp.last_sample_us)) ||
              NativeAdrenoPacing::prevHeavyActive(cp.prev_heavy_us,cp.prev_heavy_at_us,now_us)));
        if(!heavy)continue;
        ++count;
        const uint32_t ahead=(s-completed)&NativeAdrenoFenceSeqMask;
        if(ahead<distance) {distance=ahead;oldest=job.fence;}
    }
    if(unfinished_count)*unfinished_count=count;
    return oldest;
}
void NativeAdrenoSubmit::expireClientSamples(ClientPacing &client,uint64_t now_us)
{
    if(client.prev_heavy_us && !NativeAdrenoPacing::prevHeavyActive(client.prev_heavy_us,client.prev_heavy_at_us,now_us)) {
        client.prev_heavy_us=0;
        client.prev_heavy_at_us=0;
    }
    if(!NativeAdrenoPacing::samplesExpired(now_us,client.last_sample_us))return;
    client.has_ema=false;
    client.ema_gpu_us=0;
    client.recent_count=0;
    client.recent_head=0;
    client.rb0_light_sticky=false;
    client.last_sample_us=0;
}
bool NativeAdrenoSubmit::isSuperHeavyLocked(const ClientPacing &cp,uint64_t now_us) const
{
    if(!cp.valid || !cp.has_ema)return false;
    /* Expire super-heavy classification after 500 ms idle so a transient heavy burst
     * (e.g. cold compile or wallpaper wake) never permanently throttles later UI work. */
    if(NativeAdrenoPacing::samplesExpired(now_us,cp.last_sample_us))
        return false;
    /* Immediate fast-exit when the last 2 consecutive hardware-measured submissions are below 16.5 ms,
     * so interactive system UI (~10-15.5 ms Liquid Glass) never lingers under
     * super-heavy throttling while genuine >18 ms runaway background renders stay isolated. */
    if(cp.recent_count>=2u) {
        const uint8_t i1=uint8_t((cp.recent_head+ClientPacing::kRecentSamples-1u)%ClientPacing::kRecentSamples);
        const uint8_t i2=uint8_t((cp.recent_head+ClientPacing::kRecentSamples-2u)%ClientPacing::kRecentSamples);
        if(cp.recent_gpu_us[i1]<16500u && cp.recent_gpu_us[i2]<16500u)return false;
    }
    /* Reserve super-heavy throttling for genuinely runaway >18.0 ms EMA (or >=2 of last 4 >=18.5 ms)
     * workloads so interactive Switcher UI (10-15.7 ms) stays on heavy_focal
     * (yield to hi-prio, max_in_flight=1, zero 66-160 ms artificial pacing stalls). */
    if(cp.ema_gpu_us>18000u)return true;
    uint32_t heavy_recent=0;
    for(uint8_t i=0;i<cp.recent_count && i<ClientPacing::kRecentSamples;++i) {
        if(cp.recent_gpu_us[i]>=18500u)++heavy_recent;
    }
    return heavy_recent>=2u;
}
bool NativeAdrenoSubmit::hiAnimatingLocked(uint64_t eff_now_us) const
{
    if(!hi_anim_active_)return false;
    const uint64_t ref=last_high_complete_us_>last_high_submit_us_?last_high_complete_us_:last_high_submit_us_;
    if(!eff_now_us || !ref)return false;
    return eff_now_us>=ref && (eff_now_us-ref)<80000u;
}
bool NativeAdrenoSubmit::isProvenLightLocked(const ClientPacing &cp,uint64_t max_ema_us,uint64_t max_recent_us) const
{
    if(!cp.valid || !cp.has_ema || cp.recent_count<ClientPacing::kRecentSamples || cp.ema_gpu_us>max_ema_us)
        return false;
    for(uint8_t i=0;i<ClientPacing::kRecentSamples;++i) {
        if(cp.recent_gpu_us[i]>max_recent_us)return false;
    }
    return true;
}
bool NativeAdrenoSubmit::isLightForRing0Locked(const ClientPacing &cp) const
{
    if(!cp.valid || !cp.has_ema || cp.recent_count<ClientPacing::kRecentSamples)
        return false;
    /* Strict entry bar: 4 recent completions <= 6.0 ms and EMA <= 3.5 ms. */
    if(isProvenLightLocked(cp,3500u,6000u))return true;
    /* Hysteresis retention: once proven light on RB0, tolerate a single isolated (6..12 ms) spike
     * while EMA stays <= 4.5 ms so ~2.5-3.5 ms light UI clients don't
     * bounce to RB1 and incur cross-ring m=0x40 CPU fence waits or Level-0 ring-switch stalls.
     * Evict immediately on any >= 12 ms heavyweight frame, >= 2 of 4 > 6 ms, or EMA > 4.5 ms. */
    if(!cp.rb0_light_sticky || cp.ema_gpu_us>4500u)return false;
    uint32_t over6ms=0u;
    for(uint8_t i=0;i<ClientPacing::kRecentSamples;++i) {
        if(cp.recent_gpu_us[i]>=12000u)return false;
        if(cp.recent_gpu_us[i]>6000u)++over6ms;
    }
    return over6ms<2u;
}
bool NativeAdrenoSubmit::isLightNonFocalLocked(const ClientPacing &cp,uint64_t now_us) const
{
    if(!cp.valid)return true;
    if(NativeAdrenoPacing::prevHeavyActive(cp.prev_heavy_us,cp.prev_heavy_at_us,now_us))return false;
    if(NativeAdrenoPacing::samplesExpired(now_us,cp.last_sample_us) || cp.recent_count==0u)return true;
    if(!cp.has_ema)return true;
    const uint8_t latest_idx=uint8_t((cp.recent_head+ClientPacing::kRecentSamples-1u)%ClientPacing::kRecentSamples);
    const uint32_t latest_sample=cp.recent_gpu_us[latest_idx];
    return cp.ema_gpu_us<=3000u && latest_sample<=4000u;
}
NativeAdrenoSubmit::ClientPolicy NativeAdrenoSubmit::clientPolicySnapshot(uint32_t range,uint64_t now_us) const
{
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    ClientPolicy out{};
    if(!attached_)return out;
    const uint64_t eff_now=nowUs(now_us);
    out.hi_animating=hiAnimatingLocked(eff_now);
    const ClientPacing &cp=client_pacing_[range%NativeAdrenoSubmitRanges];
    if(!cp.valid || cp.range!=range) {
        out.light_non_focal=true;
        return out;
    }
    if(NativeAdrenoPacing::samplesExpired(eff_now,cp.last_sample_us)) {
        out.light_non_focal=!NativeAdrenoPacing::prevHeavyActive(cp.prev_heavy_us,cp.prev_heavy_at_us,eff_now);
        return out;
    }
    out.super_heavy=isSuperHeavyLocked(cp,eff_now);
    out.proven_light=isProvenLightLocked(cp,2500u,4000u);
    out.light_non_focal=out.proven_light || isLightNonFocalLocked(cp,eff_now);
    return out;
}
uint32_t NativeAdrenoSubmit::targetRingForClient(uint32_t range,bool high_prio,uint32_t source,uint64_t now_us) const
{
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    if(!attached_)return 0u;
    const bool hw_preempt=(ring1_!=nullptr) && (table_mode_!=1) && a830_preempt_active();
    if(!hw_preempt || high_prio || source==NativeAdrenoRingSourceRender || source==NativeAdrenoRingSourceKernel)
        return 0u;
    const uint64_t eff_now=nowUs(now_us);
    const ClientPacing &cp=client_pacing_[range%NativeAdrenoSubmitRanges];
    const bool fresh=cp.valid && cp.range==range && !NativeAdrenoPacing::samplesExpired(eff_now,cp.last_sample_us);
    if(fresh && isLightForRing0Locked(cp))return 0u;
    return 1u;
}
bool NativeAdrenoSubmit::hasUnfinishedJobLocked() const
{
    for(size_t i=0;jobs_ && i<job_cap_;++i) {
        const Job &job=jobs_[i];
        if(job.active && job.fence && !fenceCompletedLocked(job.fence))return true;
    }
    return false;
}
__attribute__((noinline,minsize)) void NativeAdrenoSubmit::setClientName(uint32_t range,const char *name)
{
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    ClientPacing &cp=client_pacing_[range%NativeAdrenoSubmitRanges];
    if(!cp.valid || cp.range!=range) {cp=ClientPacing{};cp.valid=true;cp.range=range;}
    size_t i=0;
    if(name)while(i+1<sizeof(cp.name) && name[i]){cp.name[i]=name[i];++i;}
    cp.name[i]='\0';
}
__attribute__((noinline,minsize)) void NativeAdrenoSubmit::reportClients() const
{
#if defined(KERNEL)
    printf("ELDEN-A830-CLIENTS:");
    for(uint32_t i=0;i<NativeAdrenoSubmitRanges;++i) {
        const ClientPacing &cp=client_pacing_[i];
        if(!cp.valid || !cp.submits)continue;
        printf(" %u:%s(%llu,%llu/%llu)",cp.range,cp.name[0]?cp.name:"?",
               (unsigned long long)cp.submits,(unsigned long long)cp.ema_gpu_us,(unsigned long long)cp.max_gpu_us);
    }
    printf("\n");
#endif
}
__attribute__((noinline,minsize)) void NativeAdrenoSubmit::reportRotTrace() const
{
#if defined(KERNEL)
    if(!rotDiagOn())return;
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    if(!rot_ring_ || !rot_head_)return;
    uint32_t start=rot_dumped_;
    if(rot_head_>start+256u)start=rot_head_-256u;
    if(rot_head_>RotTraceCap && start<rot_head_-RotTraceCap)start=rot_head_-RotTraceCap;
    printf("ELDEN-ROT-RING: head=%u dump=%u..%u\n",rot_head_,start,rot_head_);
    for(uint32_t idx=start;idx<rot_head_;++idx) {
        const RotTraceEntry &e=rot_ring_[idx&(RotTraceCap-1u)];
        const ClientPacing &cp=client_pacing_[e.range%NativeAdrenoSubmitRanges];
        const char *nm=(cp.valid && cp.range==e.range && cp.name[0])?cp.name:"?";
        const uint64_t q2r=(e.t_retire_us && e.t_retire_us>=e.t_enq_us)?(e.t_retire_us-e.t_enq_us):0ull;
        printf("ELDEN-ROT-EV: #%u t=%llu c=%u:%s r=%u f=%#x fl=%#x w=%u q2r=%llu ema=%u ret=%u m=%#x mhz=%u b=%u\n",
               idx,(unsigned long long)e.t_enq_us,e.range,nm,(unsigned)(e.flags&1u),e.fence,
               (unsigned)e.flags,e.wait_us,(unsigned long long)q2r,e.ema_us,(unsigned)e.retries,
               (unsigned)e.reason_mask,(unsigned)e.mhz_div10*10u,(unsigned)e.bus_lvl);
    }
    rot_dumped_=rot_head_;
#endif
}
void NativeAdrenoSubmit::updateClientEmaLocked(uint32_t range,uint32_t context,uint64_t dur_us,uint64_t now_us)
{
    ClientPacing &cp=client_pacing_[range%NativeAdrenoSubmitRanges];
    if(!cp.valid || cp.range!=range || (context && cp.context && cp.context!=context)) {
        char saved[16]{};
        const bool same_range=cp.valid && cp.range==range;
        if(same_range)memcpy(saved,cp.name,sizeof(saved));
        cp=ClientPacing{};cp.valid=true;cp.range=range;cp.context=context;
        memcpy(cp.name,saved,sizeof(saved));
    } else if(context && !cp.context) {
        cp.context=context;
    }
    expireClientSamples(cp,now_us);
    const uint32_t sample=uint32_t(dur_us>SubmitEmaClampUs?SubmitEmaClampUs:dur_us);
    if(sample>cp.max_gpu_us)cp.max_gpu_us=sample;
    if(cp.ema_samples<UINT32_MAX)++cp.ema_samples;
    cp.recent_gpu_us[cp.recent_head]=sample;
    cp.recent_head=uint8_t((cp.recent_head+1u)%ClientPacing::kRecentSamples);
    if(cp.recent_count<ClientPacing::kRecentSamples)++cp.recent_count;
    if(now_us)cp.last_sample_us=now_us;
    if(!cp.has_ema) {
        cp.ema_gpu_us=sample;
        cp.has_ema=true;
    } else if(sample<cp.ema_gpu_us) {
        /* Fast downward decay (alpha=1/2) so a client leaving a heavy wallpaper/compile burst
         * recovers within 2-3 light frames instead of lingering in super-heavy pacing. */
        cp.ema_gpu_us=uint32_t((uint64_t(cp.ema_gpu_us)+sample+1u)>>1);
    } else {
        cp.ema_gpu_us=uint32_t((uint64_t(cp.ema_gpu_us)*3u+sample+2u)>>2);
    }
    /* Maintain RB0 proven-light hysteresis latch (enter <=3.5ms EMA & 4/4 <=6ms; evict on >=12ms, >=2/4 >6ms, or >4.5ms EMA). */
    if(!cp.rb0_light_sticky) {
        if(isProvenLightLocked(cp,3500u,6000u))cp.rb0_light_sticky=true;
    } else if(!isLightForRing0Locked(cp)) {
        cp.rb0_light_sticky=false;
    }
    if(now_us) {
        const uint32_t heavy_obs=sample>cp.ema_gpu_us?sample:cp.ema_gpu_us;
        if(heavy_obs>NativeAdrenoPacing::kPrevHeavyThresholdUs) {
            const uint32_t cur_prev=NativeAdrenoPacing::decayedHeavyUs(cp.prev_heavy_us,cp.prev_heavy_at_us,now_us);
            cp.prev_heavy_us=heavy_obs>cur_prev?heavy_obs:cur_prev;
            cp.prev_heavy_at_us=now_us;
        } else if(cp.prev_heavy_us && isProvenLightLocked(cp,2500u,4000u)) {
            cp.prev_heavy_us=0;
            cp.prev_heavy_at_us=0;
        }
    }
}
bool NativeAdrenoSubmit::vmOutstandingLocked(const NativeAdrenoVm *vm) const
{
    if(!jobs_ || !vm)return false;
    for(size_t i=0;i<job_cap_;++i)if(jobs_[i].active && jobs_[i].vm==vm)return true;
    return false;
}
size_t NativeAdrenoSubmit::outstandingLocked() const
{
    size_t count=0;
    if(jobs_)for(size_t i=0;i<job_cap_;++i)if(jobs_[i].active)++count;
    return count;
}
void NativeAdrenoSubmit::dropReferences(NativeAdrenoVm *vm,const uint64_t *handles,size_t count)
{
    NativeAdrenoVm *target=vm?vm:vm_;
    while(count) {target->retireJobAfterCompletion(handles[--count]);++stats_.references_retired;}
}
void NativeAdrenoSubmit::resetRenderPredictorLocked()
{
    render_hw_ema_us_=0;
    render_interval_ema_us_=0;
    last_render_issue_fence_=0;
    last_render_retire_fence_=0;
    last_render_issue_us_=0;
    last_render_retire_us_=0;
    render_hw_samples_=0;
    render_heavy_=false;
    __atomic_store_n(&native_adreno_p3_stats[6],0ull,__ATOMIC_RELAXED);
    __atomic_store_n(&native_adreno_p3_stats[7],0ull,__ATOMIC_RELAXED);
}
void NativeAdrenoSubmit::noteRenderRetireLocked(uint32_t seq,uint32_t hw_us,uint64_t observed_us)
{
    if(!seq || !hw_us || !observed_us)return;
    const uint32_t clamped=hw_us>SubmitEmaClampUs?SubmitEmaClampUs:hw_us;
    if(last_render_retire_us_ && NativeAdrenoPacing::samplesExpired(observed_us,last_render_retire_us_)) {
        render_hw_ema_us_=0;render_hw_samples_=0;render_heavy_=false;
    }
    if(render_hw_samples_==0u) {
        render_hw_ema_us_=clamped;
        render_hw_samples_=1u;
    } else {
        render_hw_ema_us_=static_cast<uint32_t>((uint64_t(render_hw_ema_us_)*3u+clamped+2u)>>2);
        if(render_hw_samples_<NativeAdrenoPacing::kRenderHeavyMinSamples)++render_hw_samples_;
    }
    last_render_retire_fence_=seq;
    last_render_retire_us_=observed_us;
    const bool was_heavy=render_heavy_;
    render_heavy_=NativeAdrenoPacing::renderHeavy(was_heavy,render_hw_ema_us_,render_hw_samples_);
    if(!was_heavy && render_heavy_)
        __atomic_fetch_add(&native_adreno_p3_stats[3],1u,__ATOMIC_RELAXED);
    __atomic_store_n(&native_adreno_p3_stats[6],uint64_t(render_hw_ema_us_),__ATOMIC_RELAXED);
    __atomic_store_n(&native_adreno_p3_stats[7],render_heavy_?1ull:0ull,__ATOMIC_RELAXED);
    uint32_t rb0_inf=0u,rb1_inf=0u;
    if(jobs_) {
        const uint32_t done0=completedValueFor(0u);
        const uint32_t done1=ring1_?completedValueFor(1u):done0;
        for(size_t i=0;i<job_cap_;++i) {
            const Job &j=jobs_[i];
            if(!j.active || !j.fence)continue;
            const uint32_t jr=NativeAdrenoFenceRing(j.fence),js=NativeAdrenoFenceSeq(j.fence);
            if(NativeAdrenoSeqAtOrAfter(jr?done1:done0,js))continue;
            if(jr)++rb1_inf;else ++rb0_inf;
        }
    }
    const bool backlog=(rb1_inf>0u) || (rb0_inf>1u);
    adreno830_dcvs_note_render_hw(render_hw_ema_us_,render_interval_ema_us_,backlog?1u:0u);
}
IOReturn NativeAdrenoSubmit::releaseLocked(Job &job)
{
    IOReturn status=kIOReturnSuccess;
    NativeAdrenoVm *target=job.vm?job.vm:vm_;
    for(uint32_t i=0;i<job.count;++i) {
        const IOReturn retired=target->retireJobAfterCompletion(job.handles[i]);
        if(retired)status=retired;else ++stats_.references_retired;
    }
    if(status)return poison();
    job.active=false;job.vm=nullptr;job.count=0;job.fence=0;job.queue=0;
    job.context=0;job.high_prio=false;job.render_hi=false;job.was_super_heavy=false;job.submit_us=0;job.start_us=0;job.rot_idx=UINT32_MAX;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::retireCompletedLocked(uint64_t now_us)
{
    if(!jobs_)return kIOReturnSuccess;
    const uint32_t obs0=completedValueFor(0),obs1=ring1_?completedValueFor(1):0u;
    auto isDone=[&](uint32_t f)->bool {
        const uint32_t r=NativeAdrenoFenceRing(f),s=NativeAdrenoFenceSeq(f);
        return NativeAdrenoSeqAtOrAfter(r?obs1:obs0,s);
    };
    uint32_t completed_count[2]={0,0};
    bool any_high=false,same_client[2]={true,true};
    uint32_t common_range[2]={0,0},common_ctx[2]={0,0};
    uint64_t earliest_start[2]={0,0};
    Job *single_done[2]={nullptr,nullptr};
    Job *next_inflight[2]={nullptr,nullptr};
    uint32_t next_ahead[2]={UINT32_MAX,UINT32_MAX};
    uint32_t inflight_count[2]={0,0};
    for(size_t i=0;i<job_cap_;++i) {
        Job &job=jobs_[i];
        if(!job.active || !job.fence)continue;
        const uint32_t ring=NativeAdrenoFenceRing(job.fence);
        if(isDone(job.fence)) {
            ++completed_count[ring];
            if(job.high_prio)any_high=true;
            const uint32_t r=job.queue/NativeAdrenoSubmitRangeQueues;
            if(completed_count[ring]==1) {
                single_done[ring]=&job;common_range[ring]=r;common_ctx[ring]=job.context;
            } else if(r!=common_range[ring] || job.context!=common_ctx[ring]) {
                same_client[ring]=false;
            }
            const uint64_t st=job.start_us?job.start_us:
                (last_job_complete_us_>job.submit_us?last_job_complete_us_:job.submit_us);
            if(st && (!earliest_start[ring] || st<earliest_start[ring]))earliest_start[ring]=st;
        } else {
            ++inflight_count[ring];
            const uint32_t s=NativeAdrenoFenceSeq(job.fence);
            const uint32_t ahead=(s-(ring?obs1:obs0))&NativeAdrenoFenceSeqMask;
            if(ahead<next_ahead[ring]) {next_ahead[ring]=ahead;next_inflight[ring]=&job;}
        }
    }
    if(!completed_count[0] && !completed_count[1])return kIOReturnSuccess;
    const uint64_t done_us=nowUs(now_us);
    if(done_us) {
        /* Prefer exact per-submission hardware GPU execution durations from CP_EVENT_WRITE7
         * (RB_DONE_TS | EV_WRITE_ALWAYSON) so neither RB0 preemption nor wake/polling latency
         * ever inflates a 3-4 ms UI client into >9 ms super-heavy throttling. Fall back to
         * wall-clock accounting only when hardware timestamps are unavailable (e.g. host tests). */
        bool ring_has_hw[2]={false,false};
        const uint32_t newest_rb0=ring_?ring_->lastSubmitted():0u;
        uint32_t best_render_seq=0,best_render_hw_us=0;
        for(size_t i=0;i<job_cap_;++i) {
            Job &job=jobs_[i];
            if(!job.active || !job.fence || !isDone(job.fence))continue;
            const uint32_t ring=NativeAdrenoFenceRing(job.fence);
            const uint32_t seq=NativeAdrenoFenceSeq(job.fence);
            uint64_t hw_us=0;
            const bool valid_hw=ringFor(ring)->submissionGpuUs(seq,&hw_us);
            if(valid_hw) {
                ring_has_hw[ring]=true;
                updateClientEmaLocked(job.queue/NativeAdrenoSubmitRangeQueues,job.context,hw_us,done_us);
                if(hw_us && job.render_hi && ring==0 &&
                   ((newest_rb0-seq)&NativeAdrenoFenceSeqMask)<A830_MEMPTRS_TS_SLOTS &&
                   (!best_render_seq || NativeAdrenoSeqAtOrAfter(seq,best_render_seq))) {
                    best_render_seq=seq;
                    best_render_hw_us=hw_us>SubmitEmaClampUs?SubmitEmaClampUs:static_cast<uint32_t>(hw_us);
                }
            }
        }
        if(best_render_seq && best_render_seq!=last_render_retire_fence_ &&
           (!last_render_retire_fence_ || NativeAdrenoSeqAtOrAfter(best_render_seq,last_render_retire_fence_))) {
            noteRenderRetireLocked(best_render_seq,best_render_hw_us,done_us);
        }
        for(unsigned ring=0;ring<2;++ring) {
            if(!completed_count[ring] || ring_has_hw[ring])continue;
            if(completed_count[ring]==1 && single_done[ring]) {
                uint64_t started=single_done[ring]->start_us;
                if(!started)started=last_job_complete_us_>single_done[ring]->submit_us?last_job_complete_us_:single_done[ring]->submit_us;
                if(started && done_us>=started) {
                    const uint64_t dur=done_us-started;
                    updateClientEmaLocked(single_done[ring]->queue/NativeAdrenoSubmitRangeQueues,single_done[ring]->context,dur,done_us);
                }
            } else if(same_client[ring] && earliest_start[ring] && done_us>=earliest_start[ring]) {
                const uint64_t dur=(done_us-earliest_start[ring])/completed_count[ring];
                updateClientEmaLocked(common_range[ring],common_ctx[ring],dur,done_us);
            }
        }
        last_job_complete_us_=done_us;
        if(any_high)last_high_complete_us_=done_us;
        if(next_inflight[0] && !next_inflight[0]->start_us && inflight_count[1]==0) {
            next_inflight[0]->start_us=done_us>next_inflight[0]->submit_us?done_us:next_inflight[0]->submit_us;
        } else if(next_inflight[1] && !next_inflight[1]->start_us && inflight_count[0]==0) {
            next_inflight[1]->start_us=done_us>next_inflight[1]->submit_us?done_us:next_inflight[1]->submit_us;
        }
    }
    for(size_t i=0;i<job_cap_;++i) {
        Job &job=jobs_[i];
        if(!job.active || !job.fence || !isDone(job.fence))continue;
        if(rot_ring_ && job.rot_idx!=UINT32_MAX && done_us) {
            RotTraceEntry &e=rot_ring_[job.rot_idx&(RotTraceCap-1u)];
            if(e.fence==job.fence) {
                e.t_retire_us=done_us;
#if defined(KERNEL)
                uint64_t hw_us=0;
                const uint32_t r=NativeAdrenoFenceRing(job.fence);
                const bool have_hw=ringFor(r)->submissionGpuUs(NativeAdrenoFenceSeq(job.fence),&hw_us);
                if(!job.high_prio && done_us>=e.t_enq_us && (done_us-e.t_enq_us)>=10000u) {
                    const ClientPacing &cp=client_pacing_[e.range%NativeAdrenoSubmitRanges];
                    const char *nm=(cp.valid && cp.range==e.range && cp.name[0])?cp.name:"?";
                    printf("ELDEN-ROT-RET: t=%llu c=%u:%s r=%u f=%#x q2r=%llu hw=%llu w=%u ema=%u\n",
                           (unsigned long long)done_us,e.range,nm,(unsigned)(e.flags&1u),e.fence,
                           (unsigned long long)(done_us-e.t_enq_us),(unsigned long long)(have_hw?hw_us:0ull),
                           e.wait_us,e.ema_us);
                }
#endif
            }
        }
        const IOReturn status=releaseLocked(job);
        if(status)return status;
        ++stats_.completed;
        adreno830_status_add64(&adreno830_status.retired,1);
    }
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::attach(NativeAdrenoVm *vm,NativeAdrenoRing *ring)
{
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    if(attached_ || poisoned_ || vm_ || ring_)return kIOReturnBusy;
    if(!vm || !ring || vm->poisoned() || ring->poisoned())return kIOReturnBadArgument;
    Job *pool=IONewData(Job,NativeAdrenoSubmitInitialJobs);
    if(!pool)return kIOReturnNoMemory;
    SurfaceFenceSlot *sf=IONewData(SurfaceFenceSlot,SurfaceFenceSlots);
    if(!sf) {IODeleteData(pool,Job,NativeAdrenoSubmitInitialJobs);return kIOReturnNoMemory;}
    for(size_t i=0;i<NativeAdrenoSubmitInitialJobs;++i)pool[i]=Job{};
    memset(sf,0,sizeof(SurfaceFenceSlot)*SurfaceFenceSlots);
    jobs_=pool;job_cap_=NativeAdrenoSubmitInitialJobs;
    surface_fences_=sf;surface_lru_=0;
    vm_=vm;table_vm_=vm;table_vm1_=vm;ring_=ring;ring1_=nullptr;attached_=true;hi_anim_active_=false;hi_anim_streak_=0;stats_={};
    __atomic_store_n(&high_prio_waiters_,0u,__ATOMIC_RELEASE);
    last_high_submit_us_=0;last_high_gap_us_=0;ema_high_gap_us_=0;last_high_complete_us_=0;last_job_complete_us_=0;last_super_heavy_submit_us_=0;
    resetRenderPredictorLocked();
    for(auto &cp:client_pacing_)cp=ClientPacing{};
    table_mode_=0;write_table_=nullptr;table_cookie_=nullptr;
    for(unsigned r=0;r<2;++r)for(auto &entry:history_[r])entry=HistoryEntry{};
    return kIOReturnSuccess;
}
void NativeAdrenoSubmit::attachSecondaryRing(NativeAdrenoRing *ring1)
{
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    ring1_=ring1;
    table_vm1_=vm_;
    if(ring1_ && table_mode_==2 && vm_)ring1_->tableInstalled(vm_->ttbr0());
}
IOReturn NativeAdrenoSubmit::detach()
{
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    if(poisoned_ || outstandingLocked())return kIOReturnBusy;
    if(!attached_)return kIOReturnNotReady;
    if(jobs_)IODeleteData(jobs_,Job,job_cap_);
    jobs_=nullptr;job_cap_=0;
    if(surface_fences_)IODeleteData(surface_fences_,SurfaceFenceSlot,SurfaceFenceSlots);
    surface_fences_=nullptr;surface_lru_=0;
    if(rot_ring_)IODeleteData(rot_ring_,RotTraceEntry,RotTraceCap);
    rot_ring_=nullptr;rot_head_=0;rot_dumped_=0;
    attached_=false;hi_anim_active_=false;hi_anim_streak_=0;vm_=nullptr;table_vm_=nullptr;table_vm1_=nullptr;ring_=nullptr;ring1_=nullptr;
    __atomic_store_n(&high_prio_waiters_,0u,__ATOMIC_RELEASE);
    last_high_submit_us_=0;last_high_gap_us_=0;ema_high_gap_us_=0;last_high_complete_us_=0;last_job_complete_us_=0;last_super_heavy_submit_us_=0;
    resetRenderPredictorLocked();
    for(auto &cp:client_pacing_)cp=ClientPacing{};
    table_mode_=0;write_table_=nullptr;table_cookie_=nullptr;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::attachLocks(const NativeAdrenoSubmitLocks *locks)
{
    if(outstandingLocked())return kIOReturnBusy;
    if(locks && (!locks->lock || !locks->unlock))return kIOReturnBadArgument;
    locks_=locks?*locks:NativeAdrenoSubmitLocks{};
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::setTableSwitching(unsigned mode,IOReturn (*write)(void *,uint64_t),void *cookie)
{
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    if(mode>2 || (mode && !write) || outstandingLocked())return kIOReturnBadArgument;
    table_mode_=mode;write_table_=write;table_cookie_=cookie;table_vm_=vm_;table_vm1_=vm_;
    const uint64_t kt=(mode==2 && vm_)?vm_->ttbr0():0ull;
    ring_->tableInstalled(kt);
    if(ring1_)ring1_->tableInstalled(kt);
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::forgetVm(NativeAdrenoVm *vm,const NativeAdrenoRingClock *clock,uint32_t timeout_us)
{
    if(!vm)return kIOReturnBadArgument;
    const uint64_t began=clock && clock->now_us?clock->now_us(clock->cookie):0;
    for(;;) {
        {
            NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
            if(!attached_ || poisoned_)return kIOReturnNotReady;
            if(vm==vm_)return kIOReturnBadArgument;
            const IOReturn swept=retireCompletedLocked();
            if(swept)return swept;
            const uint64_t ttbr0=vm->ttbr0();
            const bool active_jobs=vmOutstandingLocked(vm);
            A830Preempt *preempt=A830Preempt::instance();
            const bool installed=(table_vm_==vm) || (table_vm1_==vm) ||
                (ttbr0 && (ring_->table()==ttbr0 || (ring1_ && ring1_->table()==ttbr0) ||
                           (preempt && (preempt->ringMemptrsTtbr0(0)==ttbr0 || preempt->ringMemptrsTtbr0(1)==ttbr0))));
            if(!active_jobs && !installed)return kIOReturnSuccess;
            if(!active_jobs && !outstandingLocked()) {
                /* GPU is completely idle and vm was installed on CB0 or a ring's memptrs shadow: restore kernel VM everywhere. */
                const uint64_t kt=vm_->ttbr0();
                if(table_mode_ && write_table_) {
                    const IOReturn sw=write_table_(table_cookie_,kt);
                    if(sw)return poison();
                    __atomic_fetch_add(&native_adreno_table_switches[1],1u,__ATOMIC_RELAXED);
                }
                if(table_mode_==2) {
                    ring_->tableInstalled(kt);
                    ring_->requestContextReset();
                    if(ring1_) {ring1_->tableInstalled(kt);ring1_->requestContextReset();}
                }
                if(preempt) {
                    preempt->resetRingTable(0,kt);
                    preempt->resetRingTable(1,kt);
                }
                table_vm_=vm_;table_vm1_=vm_;
                return kIOReturnSuccess;
            }
            if(!timeout_us || !clock || !clock->now_us || clock->now_us(clock->cookie)-began>=timeout_us) {
                ++stats_.timeouts;
                return kIOReturnTimeout;
            }
        }
        if(!clock->idle || clock->idle(clock->cookie)) {
            NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
            ++stats_.timeouts;
            return kIOReturnTimeout;
        }
    }
}
bool NativeAdrenoSubmit::queueOutstanding(uint32_t queue) const
{
    return rangeOutstanding(queue,1);
}
bool NativeAdrenoSubmit::rangeOutstanding(uint32_t first,uint32_t count) const
{
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    return rangeOutstandingLocked(first,count);
}
size_t NativeAdrenoSubmit::outstanding() const
{
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    return outstandingLocked();
}
IOReturn NativeAdrenoSubmit::submit(NativeAdrenoVm *vm,const NativeAdrenoSubmitBuffer *buffers,size_t count,uint32_t queue,
    uint32_t *fence,uint32_t *retry_fence,uint32_t context,uint32_t source,bool high_prio,uint64_t now_us,bool allow_throttle,
    uint32_t *retry_wait_us,bool allow_heavy_pace,uint32_t wait_fence,
    const NativeAdrenoSubmitSurface *surfaces,uint32_t surface_count,
    uint64_t adaptive_until_us,uint8_t *out_adaptive_defer)
{
    if(!fence)return kIOReturnBadArgument;
    *fence=0;
    if(retry_fence)*retry_fence=0;
    if(retry_wait_us)*retry_wait_us=0;
    if(out_adaptive_defer)*out_adaptive_defer=0u;
    if(!buffers || !count || count>SubmitMaxBuffers)return kIOReturnBadArgument;
    if(surface_count>NativeAdrenoSubmitMaxSurfaces || (surface_count && !surfaces))return kIOReturnBadArgument;
    const uint32_t range=queue/NativeAdrenoSubmitRangeQueues;
    NativeAdrenoSubmitGuard ring_lock(this,NativeAdrenoSubmitLockRing);
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    NativeAdrenoVm *target_vm=vm?vm:vm_;
    if(!target_vm || target_vm->poisoned())return kIOReturnNotReady;
    if(!table_mode_ && range>=NativeAdrenoSubmitRanges)return kIOReturnBadArgument;
    const uint64_t eff_now_us=nowUs(now_us);
    ClientPacing *pacing=&client_pacing_[range%NativeAdrenoSubmitRanges];
    if(!pacing->valid || pacing->range!=range || (context && pacing->context && pacing->context!=context)) {
        char saved[16]{};
        const bool same_range=pacing->valid && pacing->range==range;
        if(same_range)for(size_t i=0;i<sizeof(saved);++i)saved[i]=pacing->name[i];
        *pacing=ClientPacing{};
        pacing->valid=true;
        pacing->range=range;
        pacing->context=context;
        for(size_t i=0;i<sizeof(saved);++i)pacing->name[i]=saved[i];
    } else if(context && !pacing->context) {
        pacing->context=context;
    }
    expireClientSamples(*pacing,eff_now_us);
    if(halted_) {
        if(rangeOutstandingLocked(range*NativeAdrenoSubmitRangeQueues,NativeAdrenoSubmitRangeQueues)) {++stats_.busy;return kIOReturnBusy;}
        ++stats_.retries;
        return NativeAdrenoSubmitRetry;
    }
    /* Hardware 2-ring routing (Gen8): RB0 = high-prio/compositor/kernel + proven-light clients
     * (4 recent measured completions <=6.0 ms, EMA <=3.5 ms, e.g. lightweight ~1.8-2.6 ms UI/media
     * clients). Keeping proven-light clients on
     * RB0 even during touch/scroll eliminates cross-ring m=0x40 CPU fence waits (6-10 ms) and Level-0
     * RB0<->RB1 ring switches (sawtooth 15ms/3ms frame drops), while heavier workloads stay on RB1. */
    const bool hw_preempt=(ring1_!=nullptr) && (table_mode_!=1) && a830_preempt_active();
    const uint32_t hw_level=hw_preempt?a830_preempt_level():0u;
    const bool light_interactive=!high_prio && pacing &&
        isLightForRing0Locked(*pacing);
    const uint32_t ring_id=(!hw_preempt || high_prio || light_interactive ||
        source==NativeAdrenoRingSourceRender || source==NativeAdrenoRingSourceKernel)?0u:1u;
    NativeAdrenoRing *target_ring=ringFor(ring_id);
    if(!target_ring || target_ring->poisoned())return kIOReturnNotReady;
    auto noteRetry=[&](uint8_t bit) {
        if(!pacing || !rotDiagOn())return;
        if(!pacing->pending_enter_us && eff_now_us)pacing->pending_enter_us=eff_now_us;
        pacing->pending_mask|=bit;
        if(pacing->pending_retries<255u)++pacing->pending_retries;
    };
    bool rot_super_heavy=false,rot_fresh_wake=false,rot_hi_anim=false,rot_bypass=false;
    uint8_t p3_admit_bucket=0xffu;
    /* Cross-ring wait_fence ordering: if waiting on a fence issued on the OTHER ring that has not yet retired,
     * ask the caller to drop locks and sleep on wait_fence before enqueuing on ring_id (prevents cross-ring inversion). */
    if(hw_preempt && wait_fence && NativeAdrenoFenceRing(wait_fence)!=ring_id && !fenceCompletedLocked(wait_fence)) {
        const IOReturn swept=retireCompletedLocked(eff_now_us);
        if(swept)return swept;
        if(!fenceCompletedLocked(wait_fence)) {
            if(retry_fence)*retry_fence=wait_fence;
            noteRetry(0x40u);
            ++stats_.retries;
            return NativeAdrenoSubmitRetry;
        }
    }
    /* Same-client priority migration guard: never let one client have concurrent unfinished jobs on BOTH rings. */
    if(hw_preempt) {
        uint32_t other_fence=otherRingRangeFenceLocked(range,ring_id^1u);
        if(other_fence) {
            const IOReturn swept=retireCompletedLocked(eff_now_us);
            if(swept)return swept;
            other_fence=otherRingRangeFenceLocked(range,ring_id^1u);
            if(other_fence) {
                if(retry_fence)*retry_fence=other_fence;
                noteRetry(0x40u);
                ++stats_.retries;
                return NativeAdrenoSubmitRetry;
            }
        }
    }
    /* Mode 1 (CPU TTBR0 switch while idle): if switching VMs while another VM has work in flight, ask caller
     * to drop locks and wait for the newest fence rather than sleeping under RingLock. */
    if(table_mode_==1 && target_vm!=table_vm_) {
        const IOReturn swept=retireCompletedLocked(eff_now_us);
        if(swept)return swept;
        if(outstandingLocked()) {
            const uint32_t newest=NativeAdrenoMakeFence(0,ring_->lastSubmitted());
            if(retry_fence)*retry_fence=newest;
            ++stats_.retries;
            return NativeAdrenoSubmitRetry;
        }
    }
    /* Software priority admission + single-ring heavy low-prio GPU pacing:
     * Bypassed when Level-1 hardware preemption is active (hw_level >= 1), because Gen8 hardware interrupts RB1
     * within ~0.3-1.5 ms whenever RB0 submits without throttling normal clients! */
    if(!high_prio && hw_level==0) {
        const bool high_waiting=highPrioWaiters()>0;
        uint32_t hi_unfinished=0;
        uint32_t hi_newest=newestHighFenceLocked(&hi_unfinished);
        const uint64_t last_high_ref=last_high_complete_us_>last_high_submit_us_?last_high_complete_us_:last_high_submit_us_;
        const bool high_recent=hi_unfinished>0 ||
            (eff_now_us && last_high_ref && eff_now_us>=last_high_ref &&
             (eff_now_us-last_high_ref)<NativeAdrenoSubmitHighContentionUs);
        if(high_waiting || high_recent) {
            const IOReturn swept=retireCompletedLocked(eff_now_us);
            if(swept)return swept;
            hi_unfinished=0;
            hi_newest=newestHighFenceLocked(&hi_unfinished);
            const uint64_t ref_after=last_high_complete_us_>last_high_submit_us_?last_high_complete_us_:last_high_submit_us_;
            const bool still_recent=hi_unfinished>0 ||
                (eff_now_us && ref_after && eff_now_us>=ref_after &&
                 (eff_now_us-ref_after)<NativeAdrenoSubmitHighContentionUs);
            uint32_t own_unfinished=0;
            const uint32_t own_oldest=oldestRangeFenceLocked(range,&own_unfinished);
            /* Physics-based single-ring / Level-0 isolation:
             * - Light focal UI (<=4 ms EMA): up to 2 in-flight for 120 Hz pipelining.
             * - Medium-heavy focal UI (4..12.8 ms EMA): 1 in-flight, yield while high-prio is active.
             * - Super-heavy focal UI (>12.8 ms EMA or >=2 of last 4 >=13.4 ms): paced during active
             *   high-prio animation bursts or orientation transitions; snaps back immediately once idle. */
            const bool prev_heavy=pacing && NativeAdrenoPacing::prevHeavyActive(pacing->prev_heavy_us,pacing->prev_heavy_at_us,eff_now_us);
            const bool fresh_wake=!prev_heavy && pacing && (!pacing->last_submit_us ||
                (eff_now_us>=pacing->last_submit_us && (eff_now_us-pacing->last_submit_us)>150000u) ||
                pacing->wake_grace>0u);
            const bool heavy_focal=!allow_heavy_pace && pacing &&
                ((pacing->has_ema && pacing->ema_gpu_us>4000u) || prev_heavy) && !fresh_wake;
            /* Classify super-heavy focal UI strictly from recent attributed samples (500 ms expiry,
             * EMA >12.8 ms or >=2 of last 4 samples >=13.4 ms) so a single historical cold compile never
             * permanently throttles light UI or interactive font-weight sliders. */
            const bool super_heavy_any=pacing && isSuperHeavyLocked(*pacing,eff_now_us);
            const bool super_heavy_focal=!allow_heavy_pace && super_heavy_any;
            rot_fresh_wake=fresh_wake;
            rot_super_heavy=super_heavy_focal;
            const bool heavy_non_focal=allow_heavy_pace && pacing && pacing->has_ema && pacing->ema_gpu_us>4000u;
            /* Hysteresis animation state: latches only after >=4 consecutive high-prio submits
             * at <20 ms spacing (true 60-120 Hz animation, never 30 Hz wallpaper recomposite),
             * resets streak on >=35 ms gap, and exits after 80 ms without high-prio activity. */
            if(hi_anim_active_ && eff_now_us>=ref_after && (eff_now_us-ref_after)>=80000u) {
                hi_anim_active_=false;
                hi_anim_streak_=0u;
            }
            const bool hi_animating=hi_anim_active_ && eff_now_us>=ref_after && (eff_now_us-ref_after)<80000u;
            /* During sustained 120 Hz animation (<=12 ms high-prio spacing), medium (>=1.5 ms EMA)
             * non-high-prio clients such as screen-recording BGRA->NV12 conversion (mediaplaybackd
             * ~2.5 ms) run on RB0 with zero ring-switch cost, but must not stack 2-deep or launch
             * right before the next 8.33 ms VSync ahead of the render server. Cap to 1 in-flight, yield
             * while the render server is on GPU, and launch in the 1.8 ms post-hi gap immediately after
             * the render server retires. */
            const bool high_rate_anim=hi_animating && ema_high_gap_us_>0u && ema_high_gap_us_<=12000u;
            const bool med_120hz_yield=high_rate_anim && pacing && pacing->has_ema &&
                pacing->ema_gpu_us>=1500u && !fresh_wake;
            const uint32_t max_in_flight=(heavy_non_focal || heavy_focal || super_heavy_focal || med_120hz_yield)?1u:2u;
            /* Non-bypassable hardware concurrency caps under high-prio contention:
             * even when allow_throttle == false (anti-starvation bypass), never exceed max_in_flight
             * per client or stack >1 active heavy (>6 ms) RB1 job across all clients simultaneously.
             * Waiting on an already-executing RB1 fence wakes immediately on fence IRQ (<=16 ms) and
             * remains bounded by NativeAdrenoSubmitWithRetry's 1 s ceiling. */
            if(still_recent && own_unfinished>=max_in_flight) {
                if(retry_fence)*retry_fence=own_oldest;
                noteRetry(0x04u);
                __atomic_fetch_add(&native_adreno_prio_stats[4],1u,__ATOMIC_RELAXED);
                ++stats_.retries;
                return NativeAdrenoSubmitRetry;
            }
            if(still_recent && pacing && (super_heavy_any || prev_heavy || (pacing->has_ema && pacing->ema_gpu_us>NativeAdrenoSubmitHeavyEmaUs))) {
                const uint32_t heavy_oldest=oldestHeavyRb1FenceLocked(eff_now_us);
                if(heavy_oldest) {
                    if(retry_fence)*retry_fence=heavy_oldest;
                    noteRetry(0x04u);
                    __atomic_fetch_add(&native_adreno_prio_stats[4],1u,__ATOMIC_RELAXED);
                    ++stats_.retries;
                    return NativeAdrenoSubmitRetry;
                }
            }
            if(allow_throttle) {
                if(high_waiting) {
                    if(retry_fence)*retry_fence=own_oldest;
                    if(retry_wait_us)*retry_wait_us=350u;
                    noteRetry(0x01u);
                    __atomic_fetch_add(&native_adreno_prio_stats[3],1u,__ATOMIC_RELAXED);
                    ++stats_.retries;
                    return NativeAdrenoSubmitRetry;
                }
                if((heavy_focal || super_heavy_focal || med_120hz_yield) && hi_unfinished>0) {
                    if(retry_fence)*retry_fence=hi_newest;
                    noteRetry(0x02u);
                    __atomic_fetch_add(&native_adreno_prio_stats[3],1u,__ATOMIC_RELAXED);
                    ++stats_.retries;
                    return NativeAdrenoSubmitRetry;
                }
                const bool orient_active=adreno830_dcvs_orient_active()!=0u;
                // The compositor may be waiting for rotated content. After four
                // empty 120 Hz refreshes its last completion no longer reserves
                // a launch window. Heavy-client cadence still applies.
                constexpr uint64_t rotationIdleUs=33334u;
                const bool rotation_idle=orient_active && !hi_unfinished && ref_after &&
                    eff_now_us>=ref_after && eff_now_us-ref_after>=rotationIdleUs;
                if(med_120hz_yield && !orient_active && !rotation_idle && last_high_complete_us_ &&
                   eff_now_us>=last_high_complete_us_) {
                    const uint64_t since_hi=eff_now_us-last_high_complete_us_;
                    if(since_hi>2800u && since_hi<10000u) {
                        if(retry_fence)*retry_fence=0;
                        if(retry_wait_us)*retry_wait_us=500u;
                        noteRetry(0x10u);
                        __atomic_fetch_add(&native_adreno_prio_stats[3],1u,__ATOMIC_RELAXED);
                        ++stats_.retries;
                        return NativeAdrenoSubmitRetry;
                    }
                    if(hw_preempt && ring_id==0 && source==NativeAdrenoRingSourceExternal) {
                        if(since_hi>2800u) {
                            p3_admit_bucket=6u;
                        } else if(!p3AdaptEnabled()) {
                            p3_admit_bucket=7u;
                        } else if(!render_heavy_) {
                            p3_admit_bucket=5u;
                        } else if(!last_render_issue_fence_ || last_render_issue_fence_!=last_render_retire_fence_) {
                            p3_admit_bucket=3u;
                        } else {
                            const uint64_t pnow=nowUs();
                            const uint64_t eval_now=pnow?pnow:eff_now_us;
                            if(!adaptive_until_us || !eval_now || eval_now>=adaptive_until_us) {
                                p3_admit_bucket=4u;
                            } else if(!last_render_issue_us_ || !last_render_retire_us_ ||
                                      eval_now<last_render_issue_us_ || eval_now<last_render_retire_us_ ||
                                      NativeAdrenoPacing::samplesExpired(eval_now,last_render_retire_us_)) {
                                p3_admit_bucket=3u;
                            } else {
                                const NativeAdrenoPacing::LaunchBudget b{
                                    render_hw_ema_us_,
                                    pacing->ema_gpu_us,
                                    render_interval_ema_us_,
                                    eval_now-last_render_issue_us_,
                                    eval_now-last_render_retire_us_
                                };
                                const NativeAdrenoPacing::LaunchDecision dec=NativeAdrenoPacing::postHiBudget(b);
                                if(dec==NativeAdrenoPacing::LaunchDecision::NoFit) {
                                    const uint32_t wait_us=NativeAdrenoPacing::adaptiveWaitUs(eval_now,adaptive_until_us);
                                    if(wait_us) {
                                        if(retry_fence)*retry_fence=0;
                                        if(retry_wait_us)*retry_wait_us=wait_us;
                                        if(out_adaptive_defer)*out_adaptive_defer=1u;
                                        noteRetry(0x10u);
                                        __atomic_fetch_add(&native_adreno_p3_stats[0],1u,__ATOMIC_RELAXED);
                                        __atomic_fetch_add(&native_adreno_prio_stats[3],1u,__ATOMIC_RELAXED);
                                        ++stats_.retries;
                                        return NativeAdrenoSubmitRetry;
                                    }
                                    p3_admit_bucket=4u;
                                } else if(dec==NativeAdrenoPacing::LaunchDecision::Fits) {
                                    p3_admit_bucket=0u;
                                } else {
                                    p3_admit_bucket=(!b.render_us || !b.client_us ||
                                        b.interval_us<NativeAdrenoPacing::kAdaptiveMinIntervalUs)?2u:1u;
                                }
                            }
                        }
                    }
                } else if(hw_preempt && ring_id==0 && source==NativeAdrenoRingSourceExternal && hi_animating) {
                    p3_admit_bucket=6u;
                }
                const uint64_t post_hi_window_us=orient_active?5000u:NativeAdrenoSubmitPostHighWindowUs;
                const bool outside_post_hi_window=!rotation_idle && (!last_high_complete_us_ ||
                    eff_now_us<last_high_complete_us_ || eff_now_us-last_high_complete_us_>post_hi_window_us);
                if(super_heavy_focal && still_recent) {
                    rot_hi_anim=hi_animating;
                    const bool touch_protect=touchProtectNow();
                    /* Zero-whitelist Level-0 isolation:
                     * - Active orientation transition: 64 ms (~15.6 Hz) per-client pacing + 5 ms post-hi
                     *   slot with <=1 ms wait for next completion (<=10 ms cap) so rotated wallpapers
                     *   catch the next compositor completion cleanly without bouncing into bypass.
                     * - Active 60-120 Hz animations (hi_animating && !orient_active): per-client
                     *   120 ms (160 ms under touch_protect) pacing so concurrent Switcher cards
                     *   share turns fairly instead of starving behind one global timestamp.
                     * - Stationary touch / non-animating (!hi_animating && !orient_active):
                     *   zero super-heavy gate (normal heavy_focal yield + max_in_flight=1 only),
                     *   so Lock-Screen long-press never freezes live wallpaper previews to 1.8 FPS. */
                    const uint64_t sh_pace_us=orient_active?64000u:(touch_protect?160000u:120000u);
                    const uint64_t last_sh_us=pacing->last_submit_us;
                    const bool within_sh_pace=last_sh_us && eff_now_us>=last_sh_us &&
                        (eff_now_us-last_sh_us)<sh_pace_us;
                    const bool active_gesture=hi_animating || orient_active;
                    const bool gate_hit=within_sh_pace || outside_post_hi_window;
                    if(active_gesture && gate_hit) {
                        if(!within_sh_pace && hi_unfinished>0) {
                            if(retry_fence)*retry_fence=hi_newest;
                        } else if(!within_sh_pace) {
                            if(retry_fence)*retry_fence=0;
                            if(retry_wait_us)*retry_wait_us=orient_active?1000u:2000u;
                        } else {
                            const uint64_t rem=sh_pace_us-(eff_now_us-last_sh_us);
                            if(retry_fence)*retry_fence=0;
                            if(retry_wait_us)*retry_wait_us=uint32_t(rem<10000u?(rem<500u?500u:rem):10000u);
                        }
                        noteRetry(within_sh_pace?0x08u:0x10u);
                        __atomic_fetch_add(&native_adreno_prio_stats[8],1u,__ATOMIC_RELAXED);
                        ++stats_.retries;
                        return NativeAdrenoSubmitRetry;
                    }
                }
                if(allow_heavy_pace && still_recent && pacing && pacing->ema_gpu_us>NativeAdrenoSubmitHeavyEmaUs) {
                    const bool hi_in_flight=hi_unfinished>0;
                    const bool touch_protect=touchProtectNow();
                    rot_hi_anim=hi_animating;
                    const bool active_touch_anim=touch_protect && hi_animating;
                    const uint64_t eff_pace_us=active_touch_anim
                        ?180000u
                        :(orient_active?48000u:(hi_animating?100000u:48000u));
                    const uint64_t last_heavy_ref=pacing->last_submit_us;
                    const bool within_pace_interval=last_heavy_ref && eff_now_us>=last_heavy_ref &&
                        (eff_now_us-last_heavy_ref)<eff_pace_us;
                    const bool post_hi_block=hi_animating && outside_post_hi_window;
                    if(hi_in_flight || post_hi_block || within_pace_interval) {
                        uint32_t wait_us=0;
                        if(hi_in_flight) {
                            if(retry_fence)*retry_fence=hi_newest;
                        } else {
                            if(retry_fence)*retry_fence=0;
                            const uint64_t until_idle=(eff_now_us>=ref_after &&
                                (eff_now_us-ref_after)<NativeAdrenoSubmitHighContentionUs)
                                ?(NativeAdrenoSubmitHighContentionUs-(eff_now_us-ref_after)):1000u;
                            uint64_t want_us=orient_active?2000u:4000u;
                            if(within_pace_interval) {
                                const uint64_t pace_rem=eff_pace_us-(eff_now_us-last_heavy_ref);
                                const uint64_t cap=orient_active?10000u:40000u;
                                want_us=pace_rem<cap?pace_rem:cap;
                            }
                            if(want_us>until_idle)want_us=until_idle;
                            if(want_us<350u)want_us=350u;
                            wait_us=uint32_t(want_us);
                        }
                        if(retry_wait_us)*retry_wait_us=wait_us;
                        noteRetry(0x20u);
                        __atomic_fetch_add(&native_adreno_prio_stats[8],1u,__ATOMIC_RELAXED);
                        ++stats_.retries;
                        return NativeAdrenoSubmitRetry;
                    }
                }
            } else {
                rot_bypass=true;
                if(hw_preempt && ring_id==0 && source==NativeAdrenoRingSourceExternal && hi_animating)
                    p3_admit_bucket=6u;
                noteRetry(0x80u);
                __atomic_fetch_add(&native_adreno_prio_stats[5],1u,__ATOMIC_RELAXED);
            }
        }
    }
    uint64_t *handles=scratch_handles_;size_t handle_count=0;
    uint32_t *words=scratch_words_;size_t word_count=0;
    static_assert(sizeof(scratch_words_)/sizeof(scratch_words_[0])>=SubmitMaxBuffers*(1+SubmitIbWords),"ring words");
    for(size_t i=0;i<count;++i) {
        const NativeAdrenoSubmitBuffer &buffer=buffers[i];
        if(!buffer.handle || !buffer.bytes || (buffer.bytes&3) || buffer.bytes>SubmitMaxIbBytes)return kIOReturnBadArgument;
        uint64_t iova=0;size_t bytes=0;unsigned permissions=0;
        const IOReturn status=target_vm->describe(buffer.handle,&iova,&bytes,&permissions);
        if(status)return status;
        if(!(permissions&ArmSmmu4KRead) || buffer.iova<iova || buffer.iova-iova>bytes || buffer.bytes>bytes-(buffer.iova-iova))
            return kIOReturnBadArgument;
        uint32_t header=0;
        if(AdrenoPM4Type7(SubmitIndirectBuffer,SubmitIbWords,&header)!=AdrenoPM4Success)return poison();
        words[word_count++]=header;
        words[word_count++]=(uint32_t)buffer.iova;
        words[word_count++]=(uint32_t)(buffer.iova>>32);
        words[word_count++]=(uint32_t)(buffer.bytes/4);
        bool known=false;
        for(size_t j=0;j<handle_count;++j)if(handles[j]==buffer.handle) {known=true;break;}
        if(!known)handles[handle_count++]=buffer.handle;
    }
    bool flush_surface=false;
    SurfaceSlotPlan surface_plan{};
    if(surface_count) {
        const IOReturn sst=prepareSurfacesLocked(surfaces,surface_count,ring_id,eff_now_us,handles,&handle_count,&flush_surface,retry_fence,&surface_plan);
        if(sst) {
            if(sst==NativeAdrenoSubmitRetry)noteRetry(0x40u);
            return sst;
        }
    }
    Job *job=slotLocked(range);
    if(!job) {
        ++stats_.sweeps;
        const IOReturn swept=retireCompletedLocked(eff_now_us);
        if(swept)return swept;
        job=slotLocked(range);
    }
    if(!job) {
        if(!rangeOutstandingLocked(range*NativeAdrenoSubmitRangeQueues,NativeAdrenoSubmitRangeQueues)) {
            const uint32_t done=completedValueFor(ring_id),newest=target_ring->lastSubmitted();
            const uint32_t wait_seq=NativeAdrenoSeqAtOrAfter(done,newest)?newest:NativeAdrenoNextSeq31(done);
            if(retry_fence)*retry_fence=NativeAdrenoMakeFence(ring_id,wait_seq);
            ++stats_.retries;
            return NativeAdrenoSubmitRetry;
        }
        ++stats_.busy;
        return kIOReturnBusy;
    }
    for(size_t i=0;i<handle_count;++i) {
        const IOReturn status=target_vm->holdJob(handles[i]);
        if(status) {
            dropReferences(target_vm,handles,i);
            return status;
        }
        ++stats_.references_held;
    }
    IOReturn status=target_vm->cleanForSubmission();
    if(status) {
        dropReferences(target_vm,handles,handle_count);
        return status;
    }
    const bool ring_busy=hasUnfinishedJobLocked();
    uint32_t pre_rb0_inf=0u,pre_rb1_inf=0u;
    if(ring_busy && jobs_) {
        const uint32_t done0=completedValueFor(0u);
        const uint32_t done1=ring1_?completedValueFor(1u):done0;
        for(size_t i=0;i<job_cap_;++i) {
            const Job &j=jobs_[i];
            if(!j.active || !j.fence)continue;
            const uint32_t jr=NativeAdrenoFenceRing(j.fence),js=NativeAdrenoFenceSeq(j.fence);
            if(NativeAdrenoSeqAtOrAfter(jr?done1:done0,js))continue;
            if(jr)++pre_rb1_inf;else ++pre_rb0_inf;
        }
    }
    const bool light120_now=(adreno830_dcvs_light120_allowed()!=0u);
    const bool omit_light_hi=(source==NativeAdrenoRingSourceRender && ring_id==0u && high_prio &&
                              pre_rb1_inf==0u && pre_rb0_inf<=1u &&
                              render_hw_ema_us_>0u && render_hw_ema_us_<=3500u &&
                              last_render_retire_us_ && eff_now_us>=last_render_retire_us_ &&
                              (eff_now_us-last_render_retire_us_)<=80000u &&
                              light120_now);
    if(!high_prio && (ring_id!=0u || (pacing && pacing->has_ema && pacing->ema_gpu_us>3500u)))
        adreno830_dcvs_note_render_hw(0u,0u,1u);
    /* Pre-submit heavy DCVS wake boost: kick GMU toward 1050 MHz / bus=7 BEFORE ringing the
     * doorbell on cold wakes (both high-prio compositor and >4 ms heavy clients) so Frame 1
     * never executes at 160-389 MHz. Omit continuous renewals only during proven light 120 Hz steady state. */
    if(high_prio && omit_light_hi)
        __atomic_fetch_add(&native_adreno_l120_omit,1ull,__ATOMIC_RELAXED);
    if((high_prio && !omit_light_hi) || (!high_prio && pacing && pacing->has_ema && pacing->ema_gpu_us>4000u))
        adreno830_dcvs_heavy_submit();
    /* Apply per-process SMMU Stage-1 TTBR0 switch before queueing the framed ring submission. */
    if(table_mode_==2) {
        target_ring->useTable(target_vm->ttbr0());
        if(ring_id==0)table_vm_=target_vm;
        else table_vm1_=target_vm;
    } else if(table_mode_==1 && target_vm!=table_vm_) {
        const IOReturn sw=write_table_(table_cookie_,target_vm->ttbr0());
        if(sw) {
            dropReferences(target_vm,handles,handle_count);
            return poison();
        }
        __atomic_fetch_add(&native_adreno_table_switches[1],1u,__ATOMIC_RELAXED);
        table_vm_=target_vm;
        target_ring->requestContextReset();
    }
    if(context)target_ring->useContext(context);
    uint32_t seq31=0;
    status=target_ring->submitFramed(words,word_count,&seq31,source,flush_surface);
    if(status==kIOReturnBusy) {
        dropReferences(target_vm,handles,handle_count);
        if(rangeOutstandingLocked(range*NativeAdrenoSubmitRangeQueues,NativeAdrenoSubmitRangeQueues)) {++stats_.busy;return kIOReturnBusy;}
        const uint32_t done=completedValueFor(ring_id),newest=target_ring->lastSubmitted();
        const uint32_t wait_seq=NativeAdrenoSeqAtOrAfter(done,newest)?newest:NativeAdrenoNextSeq31(done);
        if(retry_fence)*retry_fence=NativeAdrenoMakeFence(ring_id,wait_seq);
        ++stats_.retries;
        return NativeAdrenoSubmitRetry;
    }
    if(status) {
        if(target_ring->poisoned()) {
            job->vm=target_vm;job->fence=0;job->queue=queue;job->context=context;job->count=(uint32_t)handle_count;
            job->active=true;job->high_prio=high_prio;job->render_hi=false;job->submit_us=eff_now_us;job->start_us=0;
            for(size_t i=0;i<handle_count;++i)job->handles[i]=handles[i];
            ++stats_.poisoned_jobs;
            return poison();
        }
        dropReferences(target_vm,handles,handle_count);
        return status;
    }
    const uint32_t value=NativeAdrenoMakeFence(ring_id,seq31);
    const bool is_render_hi=(source==NativeAdrenoRingSourceRender && high_prio && ring_id==0);
    if(is_render_hi) {
        uint64_t ahead_est=0;
        const uint32_t obs0=completedValueFor(0);
        for(size_t i=0;jobs_ && i<job_cap_;++i) {
            const Job &j=jobs_[i];
            if(!j.active || !j.fence || j.high_prio)continue;
            if(NativeAdrenoFenceRing(j.fence)!=0u)continue;
            if(NativeAdrenoSeqAtOrAfter(obs0,NativeAdrenoFenceSeq(j.fence)))continue;
            const uint32_t jr=j.queue/NativeAdrenoSubmitRangeQueues;
            const ClientPacing &jcp=client_pacing_[jr%NativeAdrenoSubmitRanges];
            ahead_est+=(jcp.valid && jcp.has_ema)?jcp.ema_gpu_us:1500u;
        }
        if(ahead_est) {
            __atomic_fetch_add(&native_adreno_p3_stats[4],1u,__ATOMIC_RELAXED);
            __atomic_fetch_add(&native_adreno_p3_stats[5],ahead_est,__ATOMIC_RELAXED);
        }
        const uint64_t fresh_issue=nowUs();
        const uint64_t issue_us=fresh_issue?fresh_issue:eff_now_us;
        if(issue_us) {
            if(last_render_issue_us_) {
                if(issue_us<last_render_issue_us_ || (issue_us-last_render_issue_us_)>=80000u) {
                    resetRenderPredictorLocked();
                } else {
                    const uint64_t rgap=issue_us-last_render_issue_us_;
                    const uint32_t rclamp=rgap>200000u?200000u:static_cast<uint32_t>(rgap);
                    render_interval_ema_us_=render_interval_ema_us_
                        ?static_cast<uint32_t>((uint64_t(render_interval_ema_us_)*3u+rclamp+2u)>>2)
                        :rclamp;
                }
            }
            last_render_issue_fence_=seq31;
            last_render_issue_us_=issue_us;
        }
    }
    const bool admitted_super_heavy=!high_prio && pacing && (rot_super_heavy || isSuperHeavyLocked(*pacing,eff_now_us));
    job->vm=target_vm;job->fence=value;job->queue=queue;job->context=context;job->count=(uint32_t)handle_count;
    job->active=true;job->high_prio=high_prio;job->render_hi=is_render_hi;job->was_super_heavy=admitted_super_heavy;
    job->submit_us=eff_now_us;job->start_us=ring_busy?0:eff_now_us;
    job->rot_idx=UINT32_MAX;
    if(rotDiagOn() && eff_now_us) {
        if(!rot_ring_)rot_ring_=IONewData(RotTraceEntry,RotTraceCap);
        if(rot_ring_) {
            const uint32_t ridx=rot_head_++;
            RotTraceEntry &e=rot_ring_[ridx&(RotTraceCap-1u)];
            const uint64_t enter_us=(pacing && pacing->pending_enter_us)?pacing->pending_enter_us:eff_now_us;
            const uint32_t wait_us=(eff_now_us>=enter_us)?uint32_t((eff_now_us-enter_us)>0xffffffffull?0xffffffffu:(eff_now_us-enter_us)):0u;
            const uint8_t rmask=pacing?pacing->pending_mask:0u;
            const uint8_t rret=pacing?pacing->pending_retries:0u;
            const uint32_t mhz=__atomic_load_n(&adreno830_status.mhz,__ATOMIC_RELAXED);
            const uint32_t bus=__atomic_load_n(&adreno830_status.bus_level,__ATOMIC_RELAXED);
            e=RotTraceEntry{};
            e.t_enter_us=enter_us;e.t_enq_us=eff_now_us;e.fence=value;e.range=range;
            e.ema_us=(pacing && pacing->has_ema)?uint32_t(pacing->ema_gpu_us):0u;
            e.wait_us=wait_us;e.reason_mask=rmask;e.retries=rret;
            e.mhz_div10=uint8_t(mhz/10u>255u?255u:mhz/10u);
            e.bus_lvl=uint8_t(bus>255u?255u:bus);
            e.flags=uint16_t((ring_id&1u)|(high_prio?2u:0u)|(!allow_heavy_pace?4u:0u)|(rot_super_heavy?8u:0u)|
                             (rot_fresh_wake?16u:0u)|(rot_hi_anim?32u:0u)|(rot_bypass?64u:0u));
            job->rot_idx=ridx;
#if defined(KERNEL)
            if(!high_prio && (wait_us>=8000u || (rmask&0xC8u)!=0u || (pacing && pacing->ema_gpu_us>9000u))) {
                const char *nm=(pacing && pacing->name[0])?pacing->name:"?";
                printf("ELDEN-ROT-SUB: t=%llu c=%u:%s r=%u f=%#x fl=%#x w=%u ema=%u ret=%u m=%#x mhz=%u b=%u\n",
                       (unsigned long long)eff_now_us,range,nm,ring_id,value,(unsigned)e.flags,
                       wait_us,e.ema_us,(unsigned)rret,(unsigned)rmask,mhz,bus);
            }
#endif
        }
    }
    if(pacing) {
        pacing->pending_enter_us=0;pacing->pending_mask=0;pacing->pending_retries=0;
    }
    if(pacing) {
        ++pacing->submits;
        if(eff_now_us) {
            const bool prev_heavy=NativeAdrenoPacing::prevHeavyActive(pacing->prev_heavy_us,pacing->prev_heavy_at_us,eff_now_us);
            if(prev_heavy) {
                pacing->wake_grace=0u;
            } else if(!pacing->last_submit_us || (eff_now_us>=pacing->last_submit_us && (eff_now_us-pacing->last_submit_us)>150000u)) {
                pacing->wake_grace=1u; /* this frame is #1 of 2-frame transition/rotation grace */
            } else if(pacing->wake_grace>0u) {
                --pacing->wake_grace;
            }
            pacing->last_submit_us=eff_now_us;
            if(!high_prio && (admitted_super_heavy || (allow_heavy_pace && pacing->has_ema && pacing->ema_gpu_us>NativeAdrenoSubmitHeavyEmaUs)))
                last_super_heavy_submit_us_=eff_now_us;
        }
        const uint32_t non_hi_heavy_us=(ring_id==0u && light120_now)?3500u:2000u;
        if((high_prio && !omit_light_hi) || (!high_prio && pacing->has_ema && pacing->ema_gpu_us>non_hi_heavy_us)) {
            adreno830_dcvs_heavy_submit();
        }
    }
    history_[ring_id][seq31%NativeAdrenoSubmitHistory]={value,range,true};
    for(size_t i=0;i<handle_count;++i) {
        job->handles[i]=handles[i];
        (void)target_vm->noteUse(handles[i],value);
    }
    if(surface_count)recordSurfaceFencesLocked(surfaces,surface_count,ring_id,value,surface_plan);
    ++stats_.submissions;
    if(source==NativeAdrenoRingSourceRender) {
        __atomic_store_n(&last_render_fence_,value,__ATOMIC_RELEASE);
    }
    if(high_prio) {
        __atomic_store_n(&last_high_fence_,value,__ATOMIC_RELEASE);
        if(eff_now_us) {
            if(last_high_submit_us_ && eff_now_us>last_high_submit_us_) {
                const uint64_t gap=eff_now_us-last_high_submit_us_;
                last_high_gap_us_=gap<1000000u?gap:1000000u;
                if(gap<200000u) {
                    ema_high_gap_us_=ema_high_gap_us_?((ema_high_gap_us_*3u+gap+2u)>>2):gap;
                } else {
                    ema_high_gap_us_=last_high_gap_us_;
                }
                if(gap<20000u) {
                    if(hi_anim_streak_<255u)++hi_anim_streak_;
                    if(hi_anim_streak_>=4u)hi_anim_active_=true;
                } else if(gap>=35000u) {
                    hi_anim_streak_=0u;
                    if(gap>=80000u)hi_anim_active_=false;
                }
            }
            last_high_submit_us_=eff_now_us;
        }
        __atomic_fetch_add(&native_adreno_prio_stats[1],1u,__ATOMIC_RELAXED);
    } else {
        __atomic_fetch_add(&native_adreno_prio_stats[2],1u,__ATOMIC_RELAXED);
    }
    if(p3_admit_bucket<8u) {
        __atomic_fetch_add(&native_adreno_p3_admit[p3_admit_bucket],1u,__ATOMIC_RELAXED);
    }
    const size_t now_outstanding=outstandingLocked();
    if(now_outstanding>stats_.peak_jobs)stats_.peak_jobs=now_outstanding;
    *fence=value;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::wait(uint32_t fence,const NativeAdrenoRingClock *clock,uint32_t timeout_us)
{
    const uint64_t began=clock && clock->now_us?clock->now_us(clock->cookie):0;
    for(;;) {
        {
            NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
            if(!attached_ || poisoned_)return kIOReturnNotReady;
            const NativeAdrenoRingFence result=state(fence,nullptr);
            if(result==NativeAdrenoRingFenceArgument)return kIOReturnBadArgument;
            if(result==NativeAdrenoRingFenceComplete) {
                const uint64_t done_us=clock && clock->now_us?clock->now_us(clock->cookie):0;
                const IOReturn swept=retireCompletedLocked(done_us);
                if(swept)return swept;
                return kIOReturnSuccess;
            }
            if(!timeout_us || !clock || !clock->now_us || clock->now_us(clock->cookie)-began>=timeout_us) {
                ++stats_.timeouts;
                return kIOReturnTimeout;
            }
        }
        if(!clock->idle || clock->idle(clock->cookie)) {
            NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
            ++stats_.timeouts;
            return kIOReturnTimeout;
        }
    }
}
IOReturn NativeAdrenoSubmit::waitRange(uint32_t first,uint32_t count,const NativeAdrenoRingClock *clock,uint32_t timeout_us)
{
    const uint64_t began=clock && clock->now_us?clock->now_us(clock->cookie):0;
    for(;;) {
        {
            NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
            if(!attached_ || poisoned_)return kIOReturnNotReady;
            const uint64_t cur_us=clock && clock->now_us?clock->now_us(clock->cookie):0;
            const IOReturn swept=retireCompletedLocked(cur_us);
            if(swept)return swept;
            if(!rangeOutstandingLocked(first,count))return kIOReturnSuccess;
            if(!clock || !clock->now_us || clock->now_us(clock->cookie)-began>=timeout_us) {
                ++stats_.timeouts;
                return kIOReturnTimeout;
            }
        }
        if(!clock->idle || clock->idle(clock->cookie)) {
            NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
            ++stats_.timeouts;
            return kIOReturnTimeout;
        }
    }
}
IOReturn NativeAdrenoSubmit::waitAll(const NativeAdrenoRingClock *clock,uint32_t timeout_us)
{
    return waitRange(0,UINT32_MAX,clock,timeout_us);
}
IOReturn NativeAdrenoSubmit::retireCompleted(uint64_t now_us)
{
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    return retireCompletedLocked(now_us);
}
bool NativeAdrenoSubmit::issued(uint64_t fence) const
{
    if(!attached_ || !fence || fence>UINT32_MAX)return false;
    const uint32_t f=uint32_t(fence),r=NativeAdrenoFenceRing(f),s=NativeAdrenoFenceSeq(f);
    NativeAdrenoRing *ring=ringFor(r);
    return ring && s && NativeAdrenoSeqAtOrAfter(ring->lastSubmitted(),s);
}
bool NativeAdrenoSubmit::completed(uint32_t fence) const
{
    return attached_ && state(fence,nullptr)==NativeAdrenoRingFenceComplete;
}
uint32_t NativeAdrenoSubmit::lastSubmitted() const
{
    return attached_ && ring_?ring_->lastSubmitted():0;
}
IOReturn NativeAdrenoSubmit::rangesInFlight(uint32_t completed,uint32_t issued,uint32_t *ranges) const
{
    if(!ranges)return kIOReturnBadArgument;
    *ranges=0;
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    if(!attached_)return kIOReturnNotReady;
    const uint32_t r=NativeAdrenoFenceRing(issued);
    const uint32_t cs=NativeAdrenoFenceSeq(completed),is=NativeAdrenoFenceSeq(issued);
    const uint32_t count=(is-cs)&NativeAdrenoFenceSeqMask;
    if(count>NativeAdrenoSubmitHistory)return kIOReturnUnsupported;
    uint32_t mask=0;
    for(uint32_t i=1;i<=count;++i) {
        const uint32_t s=(cs+i)&NativeAdrenoFenceSeqMask;
        const uint32_t fence=NativeAdrenoMakeFence(r,s);
        const HistoryEntry &entry=history_[r][s%NativeAdrenoSubmitHistory];
        if(!entry.valid || entry.fence!=fence)return kIOReturnUnsupported;
        if(entry.client_id<NativeAdrenoSubmitRanges)mask|=1u<<entry.client_id;
    }
    *ranges=mask;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::clientInFlight(uint32_t completed,uint32_t issued,uint32_t *client_id) const
{
    if(!client_id)return kIOReturnBadArgument;
    *client_id=UINT32_MAX;
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    if(!attached_)return kIOReturnNotReady;
    const uint32_t r=NativeAdrenoFenceRing(issued);
    const uint32_t cs=NativeAdrenoFenceSeq(completed),is=NativeAdrenoFenceSeq(issued);
    const uint32_t count=(is-cs)&NativeAdrenoFenceSeqMask;
    if(!count || count>NativeAdrenoSubmitHistory)return kIOReturnUnsupported;
    uint32_t who=UINT32_MAX;
    for(uint32_t i=1;i<=count;++i) {
        const uint32_t s=(cs+i)&NativeAdrenoFenceSeqMask;
        const uint32_t fence=NativeAdrenoMakeFence(r,s);
        const HistoryEntry &entry=history_[r][s%NativeAdrenoSubmitHistory];
        if(!entry.valid || entry.fence!=fence)return kIOReturnUnsupported;
        if(who==UINT32_MAX)who=entry.client_id;
        else if(who!=entry.client_id)return kIOReturnUnsupported;
    }
    *client_id=who;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::halt(uint32_t *ranges_in_flight,uint32_t *oldest_range,uint32_t *client_ids,
    size_t max_client_ids,size_t *client_id_count)
{
    if(ranges_in_flight)*ranges_in_flight=0;
    if(oldest_range)*oldest_range=UINT32_MAX;
    if(client_id_count)*client_id_count=0;
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    if(!attached_)return kIOReturnNotReady;
    __atomic_store_n(&halted_,true,__ATOMIC_RELEASE);
    if(!poisoned_)(void)retireCompletedLocked();
    const uint32_t done0=completedValueFor(0);
    const uint32_t completed[2]={done0,ring1_?completedValueFor(1):done0};
    uint32_t ranges=0,oldest=UINT32_MAX,distance=UINT32_MAX;
    size_t id_count=0;
    for(size_t i=0;jobs_ && i<job_cap_;++i) {
        const Job &job=jobs_[i];
        if(!job.active)continue;
        const uint32_t cid=job.queue/NativeAdrenoSubmitRangeQueues;
        if(cid<NativeAdrenoSubmitRanges)ranges|=1u<<cid;
        if(client_ids && id_count<max_client_ids) {
            bool seen=false;
            for(size_t k=0;k<id_count;++k)if(client_ids[k]==cid) {seen=true;break;}
            if(!seen)client_ids[id_count++]=cid;
        }
        if(!job.fence)continue;
        const uint32_t r=NativeAdrenoFenceRing(job.fence),s=NativeAdrenoFenceSeq(job.fence);
        if(NativeAdrenoSeqAtOrAfter(completed[r],s))continue;
        const uint32_t ahead=(s-completed[r])&NativeAdrenoFenceSeqMask;
        if(ahead<distance) {distance=ahead;oldest=cid;}
    }
    if(ranges_in_flight)*ranges_in_flight=ranges;
    if(oldest_range)*oldest_range=oldest;
    if(client_id_count)*client_id_count=id_count;
    return kIOReturnSuccess;
}
void NativeAdrenoSubmit::resume()
{
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    __atomic_store_n(&halted_,false,__ATOMIC_RELEASE);
}
IOReturn NativeAdrenoSubmit::recover(uint32_t *abandoned_ranges)
{
    if(abandoned_ranges)*abandoned_ranges=0;
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    if(!attached_)return kIOReturnNotReady;
    uint32_t ranges=0;
    IOReturn result=kIOReturnSuccess;
    for(size_t i=0;jobs_ && i<job_cap_;++i) {
        Job &job=jobs_[i];
        if(!job.active)continue;
        const uint32_t cid=job.queue/NativeAdrenoSubmitRangeQueues;
        if(cid<NativeAdrenoSubmitRanges)ranges|=1u<<cid;
        const IOReturn status=releaseLocked(job);
        if(status && !result)result=status;
        if(!status)++stats_.abandoned;
    }
    if(abandoned_ranges)*abandoned_ranges=ranges;
    if(result)return poison();
    /* Recovery/restore reprogrammed CB0 to the kernel VM's TTBR0: synchronize software tracking on BOTH rings. */
    table_vm_=vm_;table_vm1_=vm_;
    const uint64_t kt=vm_?vm_->ttbr0():0ull;
    if(table_mode_==2) {
        ring_->tableInstalled(kt);
        if(ring1_)ring1_->tableInstalled(kt);
    }
    if(A830Preempt *preempt=A830Preempt::instance()) {
        preempt->resetRingTable(0,kt);
        preempt->resetRingTable(1,kt);
    }
    last_job_complete_us_=0;
    last_super_heavy_submit_us_=0;
    hi_anim_active_=false;
    hi_anim_streak_=0;
    resetRenderPredictorLocked();
    for(auto &cp:client_pacing_) {
        cp.has_ema=false;cp.ema_gpu_us=0;cp.ema_samples=0;
        cp.recent_head=0;cp.recent_count=0;cp.last_sample_us=0;
        cp.prev_heavy_us=0;cp.prev_heavy_at_us=0;
    }
    if(surface_fences_) {
        memset(surface_fences_,0,sizeof(SurfaceFenceSlot)*SurfaceFenceSlots);
        surface_lru_=0;
    }
    poisoned_=false;
    return kIOReturnSuccess;
}
void NativeAdrenoSubmit::resetTableTracking()
{
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    if(!attached_ || !vm_ || !ring_)return;
    /* Post-wake / SMMU restore / CP restart: reset software tracking to KernelVm on BOTH rings. */
    table_vm_=vm_;table_vm1_=vm_;
    const uint64_t kt=vm_->ttbr0();
    if(table_mode_==2) {
        ring_->tableInstalled(kt);
        if(ring1_)ring1_->tableInstalled(kt);
    } else {
        ring_->tableInstalled(0);
        if(ring1_)ring1_->tableInstalled(0);
    }
    if(A830Preempt *preempt=A830Preempt::instance()) {
        preempt->resetRingTable(0,kt);
        preempt->resetRingTable(1,kt);
    }
    resetRenderPredictorLocked();
}
