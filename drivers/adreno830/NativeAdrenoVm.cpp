/* SPDX-License-Identifier: MIT */
#include "NativeAdrenoVm.h"
#include "NativeAdrenoVmAlias.h"
#include "NativeAdrenoMeter.h"
extern "C" volatile uint32_t native_adreno_trace_stage;
extern "C" {int (*native_adreno_dram_read32)(uint64_t,uint32_t *);int (*native_adreno_cached_read32)(uint64_t,uint32_t *);
    int (*native_adreno_line_audit)(uint64_t,size_t,uint32_t *,uint32_t *);}
#include <string.h>
#include <IOKit/IOLib.h>
#ifdef ADRENO830_HOST_TEST
#include <mutex>
#else
#include <IOKit/IOLocks.h>
#endif

extern "C" {volatile uint32_t native_adreno_io_coherent;volatile uint32_t native_adreno_coherent_skips[4];}
static bool coherentMapping(unsigned writeback) {return writeback && native_adreno_io_coherent;}
static bool overlap(uint64_t a,uint64_t ab,uint64_t b,uint64_t bb)
{return a<b+bb && b<a+ab;}
static unsigned aliasClass(unsigned permissions,unsigned writeback,unsigned shareability)
{return writeback|(shareability<<1)|((permissions&ArmSmmu4KPrivileged)?8u:0u);}

static bool validBinding(const NativeAdrenoVmRegion &r,unsigned upper)
{
    return r.tables && r.arena && r.state && !r.tables->quarantined() &&
        r.tables->provider() && r.tables->pageCount() &&
        r.arena->pages==r.tables->provider() && r.arena->upper_region==upper &&
        r.arena->pages->find(r.arena->pages->cookie,r.arena->config.table_physical) &&
        r.state->prepared && !r.state->poisoned && !r.state->tables.leaf_pages;
}

#ifdef ADRENO830_HOST_TEST
static void *lockAlloc() {return new std::mutex;}
static void lockFree(void *lock) {delete static_cast<std::mutex *>(lock);}
static void lockTake(void *lock)
{
    std::mutex *mutex=static_cast<std::mutex *>(lock);
    NativeAdrenoMeterLock(Adreno830WaitVm,native_adreno_vm_now_us,[&] {return mutex->try_lock();},[&] {mutex->lock();});
}
static void lockDrop(void *lock) {static_cast<std::mutex *>(lock)->unlock();}
#else
static void *lockAlloc() {return IOLockAlloc();}
static void lockFree(void *lock) {IOLockFree(static_cast<IOLock *>(lock));}
static void lockTake(void *lock)
{
    IOLock *held=static_cast<IOLock *>(lock);
    NativeAdrenoMeterLock(Adreno830WaitVm,native_adreno_vm_now_us,[&] {return IOLockTryLock(held)!=0;},[&] {IOLockLock(held);});
}
static void lockDrop(void *lock) {IOLockUnlock(static_cast<IOLock *>(lock));}
#endif
void NativeAdrenoVm::lock() const {if(lock_)lockTake(lock_);}
void NativeAdrenoVm::unlock() const {if(lock_)lockDrop(lock_);}
namespace {
struct Locked {
    const NativeAdrenoVm *vm;void (NativeAdrenoVm::*drop)() const;
    ~Locked() {(vm->*drop)();}
};
}
#define VM_LOCKED Locked locked_scope{this,&NativeAdrenoVm::unlock};lock();(void)locked_scope

ArmSmmu4KLiveRegion NativeAdrenoVm::regionEmpty(unsigned upper) const
{
    return {regions_[upper].arena,regions_[upper].state,nullptr,0};
}
ArmSmmu4KLiveRegion NativeAdrenoVm::regionWith(unsigned upper,const ArmSmmu4KRange *ranges,size_t count) const
{
    return {regions_[upper].arena,regions_[upper].state,ranges,count};
}

extern "C" {uint64_t (*native_adreno_vm_now_us)(void)=nullptr;volatile uint64_t native_adreno_vm_phase_us[2][8];}
extern "C" {volatile uint64_t native_adreno_vm_kind_us[NativeAdrenoVmKinds][3];}
extern "C" {volatile uint32_t native_adreno_vm_reserve_refused[2];}
namespace {
struct PhaseClock {
    uint64_t last=native_adreno_vm_now_us?native_adreno_vm_now_us():0,began=last;
    void lap(unsigned row,unsigned slot) {
        if(!native_adreno_vm_now_us)return;
        const uint64_t now=native_adreno_vm_now_us();native_adreno_vm_phase_us[row][slot]+=now-last;last=now;
    }
    uint64_t elapsed() const {return native_adreno_vm_now_us?native_adreno_vm_now_us()-began:0;}
    void done(unsigned row,uint64_t bytes) {
        if(!native_adreno_vm_now_us)return;
        const uint64_t total=native_adreno_vm_now_us()-began;
        native_adreno_vm_phase_us[row][0]+=1;native_adreno_vm_phase_us[row][7]+=bytes;
        if(total>native_adreno_vm_phase_us[row][6])native_adreno_vm_phase_us[row][6]=total;
    }
};
}

/* ---- Intrusive Red-Black Tree (O(log M) IOVA index) ------------------------------------------------------------------------ */
void NativeAdrenoVm::rbRotateLeft(unsigned u,uint32_t x)
{
    const uint32_t y=mappings_[x].rb_right;
    mappings_[x].rb_right=mappings_[y].rb_left;
    if(mappings_[y].rb_left!=kNil)mappings_[mappings_[y].rb_left].rb_parent=x;
    mappings_[y].rb_parent=mappings_[x].rb_parent;
    if(mappings_[x].rb_parent==kNil)rb_root_[u]=y;
    else if(x==mappings_[mappings_[x].rb_parent].rb_left)mappings_[mappings_[x].rb_parent].rb_left=y;
    else mappings_[mappings_[x].rb_parent].rb_right=y;
    mappings_[y].rb_left=x;
    mappings_[x].rb_parent=y;
}
void NativeAdrenoVm::rbRotateRight(unsigned u,uint32_t y)
{
    const uint32_t x=mappings_[y].rb_left;
    mappings_[y].rb_left=mappings_[x].rb_right;
    if(mappings_[x].rb_right!=kNil)mappings_[mappings_[x].rb_right].rb_parent=y;
    mappings_[x].rb_parent=mappings_[y].rb_parent;
    if(mappings_[y].rb_parent==kNil)rb_root_[u]=x;
    else if(y==mappings_[mappings_[y].rb_parent].rb_left)mappings_[mappings_[y].rb_parent].rb_left=x;
    else mappings_[mappings_[y].rb_parent].rb_right=x;
    mappings_[x].rb_right=y;
    mappings_[y].rb_parent=x;
}
void NativeAdrenoVm::rbTransplant(unsigned u,uint32_t a,uint32_t b)
{
    if(mappings_[a].rb_parent==kNil)rb_root_[u]=b;
    else if(a==mappings_[mappings_[a].rb_parent].rb_left)mappings_[mappings_[a].rb_parent].rb_left=b;
    else mappings_[mappings_[a].rb_parent].rb_right=b;
    if(b!=kNil)mappings_[b].rb_parent=mappings_[a].rb_parent;
}
uint32_t NativeAdrenoVm::rbMin(uint32_t n) const
{
    while(n!=kNil && mappings_[n].rb_left!=kNil)n=mappings_[n].rb_left;
    return n;
}
uint32_t NativeAdrenoVm::rbNext(uint32_t n) const
{
    if(n==kNil)return kNil;
    if(mappings_[n].rb_right!=kNil)return rbMin(mappings_[n].rb_right);
    uint32_t p=mappings_[n].rb_parent;
    while(p!=kNil && n==mappings_[p].rb_right) {n=p;p=mappings_[p].rb_parent;}
    return p;
}
/* First mapping in region u whose last byte (iova + bytes - 1) >= iova, or kNil. */
uint32_t NativeAdrenoVm::rbLowerBound(unsigned u,uint64_t iova) const
{
    uint32_t cur=rb_root_[u],best=kNil;
    while(cur!=kNil) {
        const Mapping &m=mappings_[cur];
        if(m.iova+(m.bytes-1)>=iova) {best=cur;cur=m.rb_left;}
        else cur=m.rb_right;
    }
    return best;
}
uint32_t NativeAdrenoVm::rbFindContaining(unsigned u,uint64_t iova) const
{
    uint32_t cur=rb_root_[u];
    while(cur!=kNil) {
        const Mapping &m=mappings_[cur];
        if(iova<m.iova)cur=m.rb_left;
        else if(iova-m.iova>=m.bytes)cur=m.rb_right;
        else return cur;
    }
    return kNil;
}
bool NativeAdrenoVm::rbOverlaps(unsigned u,uint64_t iova,uint64_t bytes) const
{
    const uint32_t n=rbLowerBound(u,iova);
    if(n==kNil)return false;
    return mappings_[n].iova<=iova+(bytes-1);
}
void NativeAdrenoVm::rbInsert(unsigned u,uint32_t z)
{
    uint32_t y=kNil,x=rb_root_[u];
    const uint64_t key=mappings_[z].iova;
    while(x!=kNil) {
        y=x;
        x=key<mappings_[x].iova?mappings_[x].rb_left:mappings_[x].rb_right;
    }
    mappings_[z].rb_parent=y;
    mappings_[z].rb_left=mappings_[z].rb_right=kNil;
    mappings_[z].rb_red=1;
    if(y==kNil)rb_root_[u]=z;
    else if(key<mappings_[y].iova)mappings_[y].rb_left=z;
    else mappings_[y].rb_right=z;
    while(z!=rb_root_[u] && mappings_[mappings_[z].rb_parent].rb_red) {
        const uint32_t p=mappings_[z].rb_parent;
        const uint32_t g=mappings_[p].rb_parent;
        if(g==kNil)break;
        if(p==mappings_[g].rb_left) {
            const uint32_t uncle=mappings_[g].rb_right;
            if(uncle!=kNil && mappings_[uncle].rb_red) {
                mappings_[p].rb_red=0;mappings_[uncle].rb_red=0;mappings_[g].rb_red=1;z=g;
            } else {
                if(z==mappings_[p].rb_right) {z=p;rbRotateLeft(u,z);}
                const uint32_t np=mappings_[z].rb_parent;
                const uint32_t ng=mappings_[np].rb_parent;
                mappings_[np].rb_red=0;mappings_[ng].rb_red=1;rbRotateRight(u,ng);
            }
        } else {
            const uint32_t uncle=mappings_[g].rb_left;
            if(uncle!=kNil && mappings_[uncle].rb_red) {
                mappings_[p].rb_red=0;mappings_[uncle].rb_red=0;mappings_[g].rb_red=1;z=g;
            } else {
                if(z==mappings_[p].rb_left) {z=p;rbRotateRight(u,z);}
                const uint32_t np=mappings_[z].rb_parent;
                const uint32_t ng=mappings_[np].rb_parent;
                mappings_[np].rb_red=0;mappings_[ng].rb_red=1;rbRotateLeft(u,ng);
            }
        }
    }
    mappings_[rb_root_[u]].rb_red=0;
}
void NativeAdrenoVm::rbEraseFixup(unsigned u,uint32_t x,uint32_t p)
{
    auto isRed=[&](uint32_t n) -> bool {return n!=kNil && mappings_[n].rb_red!=0;};
    while(x!=rb_root_[u] && !isRed(x)) {
        if(p==kNil)break;
        if(x==mappings_[p].rb_left) {
            uint32_t w=mappings_[p].rb_right;
            if(isRed(w)) {
                mappings_[w].rb_red=0;mappings_[p].rb_red=1;
                rbRotateLeft(u,p);
                w=mappings_[p].rb_right;
            }
            if(w==kNil) {x=p;p=mappings_[x].rb_parent;continue;}
            if(!isRed(mappings_[w].rb_left) && !isRed(mappings_[w].rb_right)) {
                mappings_[w].rb_red=1;x=p;p=mappings_[x].rb_parent;
            } else {
                if(!isRed(mappings_[w].rb_right)) {
                    if(mappings_[w].rb_left!=kNil)mappings_[mappings_[w].rb_left].rb_red=0;
                    mappings_[w].rb_red=1;
                    rbRotateRight(u,w);
                    w=mappings_[p].rb_right;
                }
                mappings_[w].rb_red=mappings_[p].rb_red;
                mappings_[p].rb_red=0;
                if(mappings_[w].rb_right!=kNil)mappings_[mappings_[w].rb_right].rb_red=0;
                rbRotateLeft(u,p);
                x=rb_root_[u];break;
            }
        } else {
            uint32_t w=mappings_[p].rb_left;
            if(isRed(w)) {
                mappings_[w].rb_red=0;mappings_[p].rb_red=1;
                rbRotateRight(u,p);
                w=mappings_[p].rb_left;
            }
            if(w==kNil) {x=p;p=mappings_[x].rb_parent;continue;}
            if(!isRed(mappings_[w].rb_right) && !isRed(mappings_[w].rb_left)) {
                mappings_[w].rb_red=1;x=p;p=mappings_[x].rb_parent;
            } else {
                if(!isRed(mappings_[w].rb_left)) {
                    if(mappings_[w].rb_right!=kNil)mappings_[mappings_[w].rb_right].rb_red=0;
                    mappings_[w].rb_red=1;
                    rbRotateLeft(u,w);
                    w=mappings_[p].rb_left;
                }
                mappings_[w].rb_red=mappings_[p].rb_red;
                mappings_[p].rb_red=0;
                if(mappings_[w].rb_left!=kNil)mappings_[mappings_[w].rb_left].rb_red=0;
                rbRotateRight(u,p);
                x=rb_root_[u];break;
            }
        }
    }
    if(x!=kNil)mappings_[x].rb_red=0;
}
void NativeAdrenoVm::rbErase(unsigned u,uint32_t z)
{
    uint32_t y=z;
    uint8_t y_red=mappings_[y].rb_red;
    uint32_t x=kNil,x_parent=kNil;
    if(mappings_[z].rb_left==kNil) {
        x=mappings_[z].rb_right;x_parent=mappings_[z].rb_parent;
        rbTransplant(u,z,x);
    } else if(mappings_[z].rb_right==kNil) {
        x=mappings_[z].rb_left;x_parent=mappings_[z].rb_parent;
        rbTransplant(u,z,x);
    } else {
        y=rbMin(mappings_[z].rb_right);
        y_red=mappings_[y].rb_red;
        x=mappings_[y].rb_right;
        if(mappings_[y].rb_parent==z) {
            x_parent=y;
        } else {
            x_parent=mappings_[y].rb_parent;
            rbTransplant(u,y,x);
            mappings_[y].rb_right=mappings_[z].rb_right;
            mappings_[mappings_[y].rb_right].rb_parent=y;
        }
        rbTransplant(u,z,y);
        mappings_[y].rb_left=mappings_[z].rb_left;
        mappings_[mappings_[y].rb_left].rb_parent=y;
        mappings_[y].rb_red=mappings_[z].rb_red;
    }
    mappings_[z].rb_parent=mappings_[z].rb_left=mappings_[z].rb_right=kNil;
    mappings_[z].rb_red=0;
    if(!y_red)rbEraseFixup(u,x,x_parent);
}

bool NativeAdrenoVm::growMappings()
{
    if(mapping_cap_>=NativeAdrenoVmMaxObjects)return false;
    const size_t next_cap=mapping_cap_?mapping_cap_*2:NativeAdrenoVmInitialObjects;
    if(next_cap>NativeAdrenoVmMaxObjects)return false;
    Mapping *next=IONewData(Mapping,next_cap);
    if(!next)return false;
    NativeAdrenoHandleIndex<NativeAdrenoVmMaxObjects> next_index;
    if(!next_index.allocate(next_cap)) {IODeleteData(next,Mapping,next_cap);return false;}
    if(mapping_cap_)memcpy(next,mappings_,sizeof(Mapping)*mapping_cap_);
    for(size_t i=mapping_cap_;i<next_cap;++i)next[i]=Mapping{};
    for(size_t i=0;i<high_;++i)if(next[i].memory && next[i].handle)next_index.insert(next[i].handle,uint32_t(i));
    if(mappings_)IODeleteData(mappings_,Mapping,mapping_cap_);
    index_.release();
    mappings_=next;mapping_cap_=next_cap;index_=next_index;
    return true;
}
bool NativeAdrenoVm::ensureChanges(size_t spans)
{
    if(spans<=change_cap_)return true;
    size_t next_cap=change_cap_?change_cap_:64;
    while(next_cap<spans) {
        if(next_cap>SIZE_MAX/2) {next_cap=spans;break;}
        next_cap*=2;
    }
    ArmSmmu4KRange *next=IONewData(ArmSmmu4KRange,next_cap);
    if(!next)return false;
    if(changes_)IODeleteData(changes_,ArmSmmu4KRange,change_cap_);
    changes_=next;change_cap_=next_cap;
    return true;
}

IOReturn NativeAdrenoVm::fail(ArmSmmu4KStatus status)
{
    poisoned_=true;result_.operation=status;result_.complete=false;
    for(size_t i=0;mappings_ && i<high_;++i)if(mappings_[i].memory)mappings_[i].memory->quarantine();
    for(auto &r:regions_)if(r.arena) {r.tables->quarantine();r.state->poisoned=1;}
    if(keep_streams_on_failure_) {
        result_.quarantine=ArmSmmu4KSuccess;
    } else if(has_programmer_) {
        result_.quarantine=programmer_.fault(programmer_.cookie,bank_,streams_,stream_count_)==kIOReturnSuccess?
            ArmSmmu4KSuccess:ArmSmmu4KIoError;
    } else if(kit_streams_) {
        ArmSmmu4KStreamResult routes;
        result_.quarantine=ArmSmmu4KFaultStreams(&io_,kit_streams_,&routes);
    }
    return kIOReturnIOError;
}

IOReturn NativeAdrenoVm::attachCommon(const ArmSmmu4KIo *io,ArmSmmu4KContextConfig *context,const NativeAdrenoVmRegion *lower,
    const NativeAdrenoVmRegion *upper,size_t capacity,unsigned budget)
{
    if(attached_ || mappings_ || poisoned_)return kIOReturnBusy;
    if(!io || !io->read32 || !io->write32 || !io->write64 || !io->barrier || !context || (!lower && !upper) || !capacity ||
        capacity>2097152 || !budget || budget>1048576 || (lower && !validBinding(*lower,0)) || (upper && !validBinding(*upper,1)))
        return kIOReturnBadArgument;
    if(lower && (context->lower!=&lower->arena->config || context->lower_tables!=&lower->state->tables))return kIOReturnBadArgument;
    if(upper && (context->upper!=&upper->arena->config || context->upper_tables!=&upper->state->tables))return kIOReturnBadArgument;
    if(!lock_ && !(lock_=lockAlloc()))return kIOReturnNoMemory;
    mappings_=IONewData(Mapping,NativeAdrenoVmInitialObjects);
    if(!mappings_ || !index_.allocate(NativeAdrenoVmInitialObjects)) {
        if(mappings_)IODeleteData(mappings_,Mapping,NativeAdrenoVmInitialObjects);
        index_.release();lockFree(lock_);lock_=nullptr;mappings_=nullptr;
        return kIOReturnNoMemory;
    }
    mapping_cap_=NativeAdrenoVmInitialObjects;
    for(size_t i=0;i<mapping_cap_;++i)mappings_[i]=Mapping{};
    free_hint_=0;high_=0;rb_root_[0]=rb_root_[1]=kNil;
    memset(class_spans_,0,sizeof(class_spans_));memset(import_spans_,0,sizeof(import_spans_));
    maintained_head_=kNil;maintained_count_=0;window_count_=0;
    capacity_=capacity;io_=*io;context_=context;budget_=budget;
    if(lower)regions_[0]=*lower;
    if(upper)regions_[1]=*upper;
    for(unsigned i=0;i<2;++i)if(regions_[i].arena) {
        if(NativeAdrenoBindSmmuVisibility(regions_[i].tables,&visibility_[i])!=kIOReturnSuccess) {
            IODeleteData(mappings_,Mapping,mapping_cap_);index_.release();
            regions_[0]={};regions_[1]={};mappings_=nullptr;mapping_cap_=0;capacity_=0;lockFree(lock_);lock_=nullptr;
            return kIOReturnBadArgument;
        }
    }
    attached_=true;coherent_walk_=false;
    return kIOReturnSuccess;
}

IOReturn NativeAdrenoVm::verifyAndSeed()
{
    ArmSmmu4KLiveRegion lower=regionEmpty(0),upper=regionEmpty(1);
    ArmSmmu4KLiveResult audit;
    ArmSmmu4KStatus status=ArmSmmu4KLiveAuditContext(context_,lower.arena?&lower:nullptr,upper.arena?&upper:nullptr,&audit);
    if(status)return fail(status);
    const bool detached=(regions_[0].state && regions_[0].state->detached) || (regions_[1].state && regions_[1].state->detached);
    if(!detached) {
        if(has_programmer_) {
            if(programmer_.verify(programmer_.cookie,bank_,streams_,stream_count_)!=kIOReturnSuccess)return fail(ArmSmmu4KStateMismatch);
        } else {
            ArmSmmu4KStreamResult routes;
            status=ArmSmmu4KObserveStreams(&io_,kit_streams_,context_,&routes);
            if(status)return fail(status);
            context_offset_=routes.context.context_offset;
        }
    }
    if(!context_offset_ || context_offset_>io_.register_bytes || io_.register_bytes-context_offset_<0x7f8)
        return fail(ArmSmmu4KBadRange);
    for(auto &r:regions_)if(r.state) {
        if(r.state->generation==UINT64_MAX)return fail(ArmSmmu4KStateMismatch);
        if(!r.state->generation)r.state->generation=1;
        r.state->context_offset=context_offset_;
    }
    return kIOReturnSuccess;
}

IOReturn NativeAdrenoVm::attach(const NativeAdrenoSmmuBinding &smmu,const NativeAdrenoVmRegion *lower,
    const NativeAdrenoVmRegion *upper,size_t capacity,unsigned budget)
{
    const NativeAdrenoSmmuProgrammer *p=smmu.programmer;
    if(attached_ || mappings_ || poisoned_)return kIOReturnBusy;
    if(!p || !p->io || !p->verify || !p->fault || !smmu.streams || !smmu.stream_count ||
        smmu.stream_count>NativeAdrenoSmmuContext::MaxStreams || !smmu.context_offset || smmu.bank>255)return kIOReturnBadArgument;
    IOReturn status=attachCommon(p->io,smmu.context,lower,upper,capacity,budget);
    if(status!=kIOReturnSuccess)return status;
    VM_LOCKED;
    programmer_=*p;has_programmer_=true;kit_streams_=nullptr;sync_after_map_=p->sync_after_map;
    for(size_t i=0;i<smmu.stream_count;++i)streams_[i]=smmu.streams[i];
    stream_count_=smmu.stream_count;bank_=smmu.bank;context_offset_=smmu.context_offset;
    return verifyAndSeed();
}

IOReturn NativeAdrenoVm::attach(const ArmSmmu4KIo *io,ArmSmmu4KContextConfig *context,
    ArmSmmu4KStreamState *streams,const NativeAdrenoVmRegion *lower,const NativeAdrenoVmRegion *upper,
    size_t capacity,unsigned budget)
{
    if(attached_ || mappings_ || poisoned_)return kIOReturnBusy;
    if(!streams || !streams->attached || streams->poisoned || !streams->count || streams->count>8)return kIOReturnBadArgument;
    IOReturn status=attachCommon(io,context,lower,upper,capacity,budget);
    if(status!=kIOReturnSuccess)return status;
    VM_LOCKED;
    has_programmer_=false;sync_after_map_=false;kit_streams_=streams;bank_=streams->bank;stream_count_=streams->count;
    for(size_t i=0;i<stream_count_;++i)streams_[i]=streams->streams[i];
    return verifyAndSeed();
}

IOReturn NativeAdrenoVm::detach()
{
    if(!attached_)return kIOReturnNotReady;
    {
        VM_LOCKED;
        if(poisoned_ || objects_ || spanCount())return kIOReturnBusy;
        if(changes_)IODeleteData(changes_,ArmSmmu4KRange,change_cap_);
        if(mappings_)IODeleteData(mappings_,Mapping,mapping_cap_);
        index_.release();
        attached_=false;regions_[0]={};regions_[1]={};context_=nullptr;kit_streams_=nullptr;has_programmer_=false;
        sync_after_map_=false;
        capacity_=0;changes_=nullptr;change_cap_=0;mappings_=nullptr;mapping_cap_=0;
        rb_root_[0]=rb_root_[1]=kNil;stream_count_=0;window_count_=0;fence_=nullptr;fence1_=nullptr;
    }
    lockFree(lock_);lock_=nullptr;
    return kIOReturnSuccess;
}

IOReturn NativeAdrenoVm::reserveWindow(uint64_t iova,uint64_t bytes)
{
    if(!attached_)return kIOReturnNotReady;
    VM_LOCKED;
    if(poisoned_)return kIOReturnNotReady;
    if(!bytes || ((iova|bytes)&4095) || iova>UINT64_MAX-bytes+1)return kIOReturnBadArgument;
    if(window_count_>=NativeAdrenoVmMaxWindows)return kIOReturnNoResources;
    for(unsigned u=0;u<2;++u) {
        const ArmSmmu4KLiveArena *a=regions_[u].arena;
        if(!a || iova<a->iova || iova-a->iova>=a->bytes)continue;
        if(rbOverlaps(u,iova,bytes))return kIOReturnBusy;
        windows_[window_count_++]={iova,bytes,u};
        return kIOReturnSuccess;
    }
    return kIOReturnBadArgument;
}

bool NativeAdrenoVm::forbidden(uint64_t iova,uint64_t bytes) const
{
    for(size_t i=0;i<window_count_;++i)
        if(iova<=windows_[i].iova+(windows_[i].bytes-1) && windows_[i].iova<=iova+(bytes-1))return true;
    return false;
}

IOReturn NativeAdrenoVm::findAddress(unsigned upper,size_t bytes,uint64_t alignment,uint64_t *out) const
{
    if(!out)return kIOReturnBadArgument;*out=0;
    if(!attached_)return kIOReturnNotReady;
    VM_LOCKED;
    if(poisoned_)return kIOReturnNotReady;
    if(upper>1 || !regions_[upper].arena || !bytes || (bytes&4095) || alignment<4096 ||
        (alignment&(alignment-1)))return kIOReturnBadArgument;
    const ArmSmmu4KLiveArena *a=regions_[upper].arena;
    uint64_t offset=0;
    uint32_t cur=rbMin(rb_root_[upper]);
    for(;;) {
        const uint64_t rem=(a->iova+offset)&(alignment-1),padding=rem?alignment-rem:0;
        if(padding>a->bytes-offset)return kIOReturnNoResources;
        offset+=padding;
        if(bytes>a->bytes-offset)return kIOReturnNoResources;
        bool moved=false;
        for(size_t w=0;w<window_count_;++w) {
            if(windows_[w].upper!=upper)continue;
            const uint64_t ws=windows_[w].iova-a->iova,we=ws+windows_[w].bytes;
            if(offset<we && ws<offset+bytes) {offset=we;moved=true;}
        }
        if(moved) {cur=rbLowerBound(upper,a->iova+offset);continue;}
        while(cur!=kNil && mappings_[cur].iova-a->iova+mappings_[cur].bytes<=offset)cur=rbNext(cur);
        if(cur==kNil || mappings_[cur].iova-a->iova>=offset+bytes) {*out=a->iova+offset;return kIOReturnSuccess;}
        offset=mappings_[cur].iova-a->iova+mappings_[cur].bytes;
    }
}

IOReturn NativeAdrenoVm::preflight(const NativeAdrenoMemory *memory,unsigned upper,uint64_t iova,
    unsigned permissions,unsigned writeback,unsigned shareability,bool exclusive) const
{
    if(!memory || upper>1 || !regions_[upper].arena || !memory->backed() || memory->quarantined() ||
        !memory->bytes() || !memory->spanCount() || !(permissions&ArmSmmu4KRead) || (permissions&~15u) ||
        writeback>1 || (shareability!=2 && shareability!=3))return kIOReturnBadArgument;
    const ArmSmmu4KLiveArena *a=regions_[upper].arena;
    if((iova&4095) || iova<a->iova || iova-a->iova>=a->bytes || memory->bytes()>a->bytes-(iova-a->iova))
        return kIOReturnBadArgument;
    if(forbidden(iova,memory->bytes()))return kIOReturnBadArgument;
    if((memory->readOnly() && (permissions&ArmSmmu4KWrite)) || (memory->scanout() && writeback))return kIOReturnBadArgument;
    if(objects_>=NativeAdrenoVmMaxObjects || memory->spanCount()>capacity_-spanCount())return kIOReturnNoResources;
    if(rbOverlaps(upper,iova,memory->bytes()))return kIOReturnBusy;
    if(a->config.output_bits<32 || a->config.output_bits>48)return kIOReturnBadArgument;
    uint64_t offset=0,limit=UINT64_C(1)<<a->config.output_bits;
    for(size_t j=0;j<memory->spanCount();++j) {
        const auto &span=memory->spans()[j];
        if(span.offset!=offset || !span.physical || !span.bytes || ((span.physical|span.bytes)&4095) ||
            span.bytes>memory->bytes()-offset || span.physical>=limit || span.bytes>limit-span.physical)
            return kIOReturnBadArgument;
        for(const auto &r:regions_)if(r.tables && r.tables->overlaps(span.physical,span.bytes))return kIOReturnBadArgument;
        offset+=span.bytes;
    }
    if(offset!=memory->bytes())return kIOReturnBadArgument;
    if(exclusive)return kIOReturnSuccess;
    const unsigned mine=aliasClass(permissions,writeback,shareability)&15;
    const size_t other=spanCount()-class_spans_[mine];
    if(!other)return kIOReturnSuccess;
    /* Non-exclusive mapping (rare mixed-class import): check against mappings of other classes only. */
    const auto *nspans=memory->spans();
    const size_t ncount=memory->spanCount();
    uint32_t *order=ncount>=16?IONewData(uint32_t,ncount):nullptr;
    if(order) {
        for(size_t i=0;i<ncount;++i)order[i]=uint32_t(i);
        NativeAdrenoPhysicalIndex index(nspans,order,ncount);
        IOReturn conflict=kIOReturnSuccess;
        for(size_t i=0;i<high_ && !conflict;++i) {
            const Mapping &m=mappings_[i];
            if(!m.memory || (aliasClass(m.permissions,m.writeback,m.shareability)&15)==mine)continue;
            const auto *mspans=m.memory->spans();
            for(size_t j=0;j<m.spans;++j)
                if(index.overlaps(mspans[j].physical,mspans[j].bytes)) {conflict=kIOReturnBadArgument;break;}
        }
        IODeleteData(order,uint32_t,ncount);
        return conflict;
    }
    for(size_t i=0;i<high_;++i) {
        const Mapping &m=mappings_[i];
        if(!m.memory || (aliasClass(m.permissions,m.writeback,m.shareability)&15)==mine)continue;
        const auto *mspans=m.memory->spans();
        for(size_t j=0;j<m.spans;++j)
            for(size_t k=0;k<ncount;++k)
                if(overlap(nspans[k].physical,nspans[k].bytes,mspans[j].physical,mspans[j].bytes))return kIOReturnBadArgument;
    }
    return kIOReturnSuccess;
}

bool NativeAdrenoVm::exclusivePages(const NativeAdrenoMemory *memory,unsigned cls) const
{
    if(!memory->imported() && !memory->scanout())return true;
    size_t imports=0;for(size_t k=0;k<16;++k)imports+=import_spans_[k];
    if(memory->scanout()) {
        if(imports!=0)return false;
    } else if(imports!=import_spans_[cls&15])return false;
    const uint64_t pool=NativeAdrenoMemory::poolPhysical();const size_t poolBytes=NativeAdrenoMemory::poolBytes();
    const auto *spans=memory->spans();const size_t n=memory->spanCount();
    if(pool)for(size_t j=0;j<n;++j)if(overlap(spans[j].physical,spans[j].bytes,pool,poolBytes))return false;
    if(NativeAdrenoMemory::ownsAnyPage(spans,n))return false;
    return true;
}

NativeAdrenoVm::Mapping *NativeAdrenoVm::find(uint64_t handle)
{return const_cast<Mapping *>(static_cast<const NativeAdrenoVm *>(this)->find(handle));}
const NativeAdrenoVm::Mapping *NativeAdrenoVm::find(uint64_t handle) const
{
    const uint32_t slot=mappings_?index_.find(handle):kNil;
    if(slot>=mapping_cap_)return nullptr;
    const Mapping *m=&mappings_[slot];
    return m->handle==handle && m->memory?m:nullptr;
}

void NativeAdrenoVm::linkMaintained(Mapping &m)
{
    const uint32_t slot=uint32_t(&m-mappings_);
    m.prev=kNil;m.next=maintained_head_;
    if(maintained_head_!=kNil)mappings_[maintained_head_].prev=slot;
    maintained_head_=slot;m.maintained=true;++maintained_count_;
}
void NativeAdrenoVm::unlinkMaintained(Mapping &m)
{
    if(!m.maintained)return;
    if(m.prev!=kNil)mappings_[m.prev].next=m.next;else maintained_head_=m.next;
    if(m.next!=kNil)mappings_[m.next].prev=m.prev;
    m.prev=m.next=kNil;m.maintained=false;--maintained_count_;
}

static bool needsSubmitMaintenance(const NativeAdrenoMemory *memory,unsigned permissions,unsigned writeback)
{
    if(coherentMapping(writeback) || memory->scanout())return false;
    if(memory->imported())return !(permissions&ArmSmmu4KWrite);
    return !memory->writeCombined() && memory->mapping();
}

IOReturn NativeAdrenoVm::mapLocked(NativeAdrenoMemory *memory,unsigned upper,uint64_t iova,
    unsigned permissions,unsigned writeback,unsigned shareability,uint64_t *handle)
{
    if(!handle)return kIOReturnBadArgument;*handle=0;result_={};
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    PhaseClock clock;
    if(!memory)return kIOReturnBadArgument;
    const unsigned cls=aliasClass(permissions,writeback,shareability)&15;
    const bool exclusive=exclusivePages(memory,cls);
    IOReturn checked=preflight(memory,upper,iova,permissions,writeback,shareability,exclusive);if(checked)return checked;
    if(next_handle_==UINT64_MAX)return kIOReturnNoResources;
    const size_t spans=memory->spanCount();
    if(!ensureChanges(spans))return kIOReturnNoMemory;
    if(objects_>=mapping_cap_ && !growMappings())return kIOReturnNoMemory;
    clock.lap(0,5);
    checked=memory->holdForDevice();if(checked)return checked;
    clock.lap(0,1);
    size_t slot=mapping_cap_;
    for(size_t i=free_hint_;i<mapping_cap_;++i)if(!mappings_[i].memory) {slot=i;break;}
    if(slot>=mapping_cap_) {
        for(size_t i=0;i<free_hint_;++i)if(!mappings_[i].memory) {slot=i;break;}
    }
    if(slot>=mapping_cap_) {
        if(!growMappings()) {(void)memory->retireAfterQuiescence();return kIOReturnNoMemory;}
        slot=objects_;
        for(size_t i=0;i<mapping_cap_;++i)if(!mappings_[i].memory) {slot=i;break;}
    }
    if(slot>=mapping_cap_) {memory->quarantine();return fail(ArmSmmu4KStateMismatch);}
    free_hint_=slot+1;if(high_<slot+1)high_=slot+1;
    Mapping *record=&mappings_[slot];
    *record=Mapping{};
    record->memory=memory;record->iova=iova;record->bytes=memory->bytes();record->spans=spans;
    record->permissions=permissions;record->writeback=writeback;record->shareability=shareability;
    record->upper=uint8_t(upper);
    ++objects_;
    __atomic_store_n(&bytes_,bytes_+memory->bytes(),__ATOMIC_RELAXED);
    if(coherentMapping(writeback))native_adreno_coherent_skips[0]=native_adreno_coherent_skips[0]+1;
    else if(!memory->scanout()) {
        checked=memory->publishForDevice(0,memory->bytes(),permissions&ArmSmmu4KWrite,distrust_write_combined_);
        if(checked)return fail(ArmSmmu4KIoError);
    }
    clock.lap(0,2);
    for(size_t i=0;i<spans;++i) {
        const auto &span=memory->spans()[i];
        changes_[i]={iova+span.offset,span.physical,span.bytes,permissions,writeback,shareability};
    }
    /* preflight() already proved disjoint IOVA + no physical alias conflicts, and state->generation >= 1
     * from verifyAndSeed(), so the kit checks only the changed leaves in the real hardware tables. */
    ArmSmmu4KLiveRegion lower=regionEmpty(0),high=regionEmpty(1);
    ArmSmmu4KLiveResult update;
    const ArmSmmu4KStatus status=ArmSmmu4KLiveMapContextBatchExclusive(&io_,bank_,context_,
        lower.arena?&lower:nullptr,high.arena?&high:nullptr,upper,&visibility_[upper],changes_,spans,budget_,&update);
    if(status==ArmSmmu4KCapacity) {
        /* Out of memory allocating a new L2/L3 table page before any leaf was written: clean rollback, no poison. */
        (void)memory->retireAfterQuiescence();
        __atomic_store_n(&bytes_,bytes_-memory->bytes(),__ATOMIC_RELAXED);
        *record=Mapping{};--objects_;
        if(slot<free_hint_)free_hint_=slot;
        while(high_ && !mappings_[high_-1].memory)--high_;
        return kIOReturnNoMemory;
    }
    if(status)return fail(status);
    if(sync_after_map_) {
        ArmSmmu4KProgramResult synced;
        const ArmSmmu4KStatus sync=ArmSmmu4KSyncContextTlb(&io_,context_offset_,context_->asid,0,budget_,&synced);
        if(sync)return fail(sync);
    }
    clock.lap(0,3);
    rbInsert(upper,uint32_t(slot));
    class_spans_[cls]+=spans;
    if(upper)upper_count_+=spans;else lower_count_+=spans;
    record->mapped_spans=spans;result_.completed_spans=spans;
    if(memory->imported())import_spans_[cls]+=spans;
    if(needsSubmitMaintenance(memory,permissions,writeback))linkMaintained(*record);
    clock.lap(0,4);clock.done(0,memory->bytes());
    {
        const unsigned kind=!memory->imported()?0:exclusive?1:2;
        __atomic_fetch_add(&native_adreno_vm_kind_us[kind][0],1ull,__ATOMIC_RELAXED);
        __atomic_fetch_add(&native_adreno_vm_kind_us[kind][1],clock.elapsed(),__ATOMIC_RELAXED);
        __atomic_fetch_add(&native_adreno_vm_kind_us[kind][2],static_cast<uint64_t>(spans),__ATOMIC_RELAXED);
    }
    record->handle=next_handle_++;*handle=record->handle;index_.insert(record->handle,uint32_t(slot));
    result_.complete=true;return kIOReturnSuccess;
}

IOReturn NativeAdrenoVm::map(NativeAdrenoMemory *memory,unsigned upper,uint64_t iova,
    unsigned permissions,unsigned writeback,unsigned shareability,uint64_t *handle)
{
    if(!handle)return kIOReturnBadArgument;
    *handle=0;
    if(!attached_)return kIOReturnNotReady;
    VM_LOCKED;
    return mapLocked(memory,upper,iova,permissions,writeback,shareability,handle);
}

void NativeAdrenoVm::setCoherence(unsigned level)
{
    __atomic_store_n(&native_adreno_io_coherent,level>NativeAdrenoCoherenceCached?uint32_t(NativeAdrenoCoherenceCached):level,
                     __ATOMIC_RELEASE);
}
unsigned NativeAdrenoVm::coherence() {return __atomic_load_n(&native_adreno_io_coherent,__ATOMIC_ACQUIRE);}
void NativeAdrenoVm::attributes(const NativeAdrenoMemory &memory,unsigned permissions,unsigned requested_writeback,
    unsigned requested_shareability,unsigned *writeback,unsigned *shareability)
{
    (void)requested_shareability;
    const unsigned level=coherence();
    bool cached=false;
    if(memory.scanout())cached=false;
    else if(memory.imported())
        cached=(permissions&ArmSmmu4KWrite)?level>=NativeAdrenoCoherenceCached:level>=NativeAdrenoCoherenceReadImports;
    else cached=level>=NativeAdrenoCoherenceCached && requested_writeback;
    if(writeback)*writeback=cached?1u:0u;
    if(shareability)*shareability=cached?3u:2u;
}

IOReturn NativeAdrenoVm::mapClient(NativeAdrenoMemory *memory,uint64_t iova,unsigned permissions,unsigned writeback,
    unsigned shareability,uint64_t *handle,size_t keep_objects,size_t keep_spans)
{
    if(!handle)return kIOReturnBadArgument;
    *handle=0;
    if(!memory || writeback>1 || (shareability!=2 && shareability!=3) || (permissions&ArmSmmu4KPrivileged))
        return kIOReturnBadArgument;
    if(memory->readOnly())permissions&=~unsigned(ArmSmmu4KWrite);
    unsigned wb=0,sh=2;
    attributes(*memory,permissions,writeback,shareability,&wb,&sh);
    if(!attached_)return kIOReturnNotReady;
    VM_LOCKED;
    if(keep_objects && objects_+1+keep_objects>NativeAdrenoVmMaxObjects) {
        native_adreno_vm_reserve_refused[0]=native_adreno_vm_reserve_refused[0]+1;
        return kIOReturnNoResources;
    }
    if(keep_spans && memory->spanCount()+keep_spans>capacity_-spanCount()) {
        native_adreno_vm_reserve_refused[1]=native_adreno_vm_reserve_refused[1]+1;
        return kIOReturnNoResources;
    }
    return mapLocked(memory,0,iova,permissions,wb,sh,handle);
}

bool NativeAdrenoVm::completed(uint64_t fence) const
{
    if(!fence)return true;
    /* Packed dual-ring last_use: low 32 bits = RB0 31-bit seqno, high 32 bits = RB1 31-bit seqno. */
    const uint32_t s0=uint32_t(fence & 0x7FFFFFFFu);
    const uint32_t s1=uint32_t((fence >> 32) & 0x7FFFFFFFu);
    if(s0) {
        if(!fence_)return false;
        const uint32_t done0=__atomic_load_n(fence_,__ATOMIC_ACQUIRE);
        if(int32_t((done0-s0)<<1)<0)return false;
    }
    if(s1) {
        if(!fence1_)return false;
        const uint32_t done1=__atomic_load_n(fence1_,__ATOMIC_ACQUIRE);
        if(int32_t((done1-s1)<<1)<0)return false;
    }
    return true;
}

IOReturn NativeAdrenoVm::unmap(uint64_t handle)
{
    native_adreno_trace_stage=10;
    result_={};
    if(!attached_)return kIOReturnNotReady;
    VM_LOCKED;
    if(poisoned_)return kIOReturnNotReady;
    Mapping *record=find(handle);if(!record)return kIOReturnBadArgument;
    if(record->jobs || !completed(record->last_use))return kIOReturnBusy;
    PhaseClock clock;
    native_adreno_trace_stage=11;
    clock.lap(1,1);
    const unsigned upper=record->upper;
    if(coherentMapping(record->writeback))native_adreno_coherent_skips[1]=native_adreno_coherent_skips[1]+1;
    else if((record->permissions&ArmSmmu4KWrite) && !record->memory->imported() && !record->memory->scanout()) {
        if(record->memory->acquireDeviceWrites(0,record->memory->bytes())!=kIOReturnSuccess)
            return fail(ArmSmmu4KIoError);
    }
    clock.lap(1,2);
    const size_t spans=record->spans;
    if(spans>change_cap_ || spans>record->memory->spanCount())return fail(ArmSmmu4KStateMismatch);
    for(size_t i=0;i<spans;++i) {
        const auto &span=record->memory->spans()[i];
        changes_[i]={record->iova+span.offset,span.physical,span.bytes,record->permissions,record->writeback,record->shareability};
    }
    ArmSmmu4KLiveRegion lower=upper?regionEmpty(0):regionWith(0,changes_,spans);
    ArmSmmu4KLiveRegion high=upper?regionWith(1,changes_,spans):regionEmpty(1);
    ArmSmmu4KLiveResult update;
    native_adreno_trace_stage=12;
    const ArmSmmu4KStatus status=ArmSmmu4KLiveUpdateContextBatch(&io_,bank_,context_,
        lower.arena?&lower:nullptr,high.arena?&high:nullptr,upper,&visibility_[upper],changes_,spans,0,budget_,&update);
    native_adreno_trace_stage=13;
    if(status)return fail(status);
    clock.lap(1,3);
    const size_t slot=size_t(record-mappings_);
    rbErase(upper,uint32_t(slot));
    const unsigned cls=aliasClass(record->permissions,record->writeback,record->shareability)&15;
    class_spans_[cls]-=spans;
    if(upper)upper_count_-=spans;else lower_count_-=spans;
    record->mapped_spans=0;result_.completed_spans=spans;
    native_adreno_trace_stage=14;
    clock.lap(1,4);
    if(record->memory->retireAfterQuiescence()!=kIOReturnSuccess)return fail(ArmSmmu4KStateMismatch);
    clock.lap(1,5);clock.done(1,record->memory->bytes());
    if(record->memory->imported())import_spans_[cls]-=spans;
    {
        const unsigned kind=record->memory->bytes()<=(size_t)ArmSmmu4KTlbPageLimit*4096?3:4;
        __atomic_fetch_add(&native_adreno_vm_kind_us[kind][0],1ull,__ATOMIC_RELAXED);
        __atomic_fetch_add(&native_adreno_vm_kind_us[kind][1],clock.elapsed(),__ATOMIC_RELAXED);
        __atomic_fetch_add(&native_adreno_vm_kind_us[kind][2],static_cast<uint64_t>(spans),__ATOMIC_RELAXED);
    }
    unlinkMaintained(*record);
    index_.erase(record->handle);
    if(slot<free_hint_)free_hint_=slot;
    __atomic_store_n(&bytes_,bytes_-record->bytes,__ATOMIC_RELAXED);
    *record=Mapping{};--objects_;
    while(high_ && !mappings_[high_-1].memory)--high_;
    result_.complete=true;return kIOReturnSuccess;
}

IOReturn NativeAdrenoVm::describe(uint64_t handle,uint64_t *iova,size_t *bytes,unsigned *permissions) const
{
    if(!iova || !bytes || !permissions)return kIOReturnBadArgument;
    *iova=0;*bytes=0;*permissions=0;
    if(!attached_)return kIOReturnNotReady;
    VM_LOCKED;
    if(poisoned_)return kIOReturnNotReady;
    const Mapping *mapping=find(handle);if(!mapping)return kIOReturnBadArgument;
    *iova=mapping->iova;*bytes=mapping->memory->bytes();*permissions=mapping->permissions;
    return mapping->mapped_spans==mapping->spans?kIOReturnSuccess:kIOReturnNotReady;
}

IOReturn NativeAdrenoVm::invalidateTlb()
{
    if(!attached_)return kIOReturnNotReady;
    VM_LOCKED;
    if(poisoned_)return kIOReturnNotReady;
    ArmSmmu4KProgramResult r;
    const ArmSmmu4KStatus status=ArmSmmu4KSyncContextTlb(&io_,context_offset_,context_->asid,1,budget_,&r);
    return status?fail(status):kIOReturnSuccess;
}

IOReturn NativeAdrenoVm::invalidateAsid()
{
    if(!attached_)return kIOReturnNotReady;
    VM_LOCKED;
    if(poisoned_)return kIOReturnNotReady;
    ArmSmmu4KProgramResult r;
    const ArmSmmu4KStatus status=ArmSmmu4KSyncContextTlb(&io_,context_offset_,context_->asid,0,budget_,&r);
    return status?fail(status):kIOReturnSuccess;
}

IOReturn NativeAdrenoVm::setTableWalkCoherent(bool coherent)
{
    if(!attached_)return kIOReturnNotReady;
    VM_LOCKED;
    if(poisoned_)return kIOReturnNotReady;
    ArmSmmu4KLiveVisibility next[2]={};
    for(unsigned i=0;i<2;++i)if(regions_[i].arena) {
        const IOReturn status=coherent?NativeAdrenoBindSmmuVisibilityCoherent(regions_[i].tables,&next[i]):
            NativeAdrenoBindSmmuVisibility(regions_[i].tables,&next[i]);
        if(status!=kIOReturnSuccess)return status;
    }
    for(unsigned i=0;i<2;++i)if(regions_[i].arena)visibility_[i]=next[i];
    coherent_walk_=coherent;
    return kIOReturnSuccess;
}

IOReturn NativeAdrenoVm::cleanForSubmission()
{
    if(!attached_)return kIOReturnNotReady;
    VM_LOCKED;
    if(poisoned_)return kIOReturnNotReady;
    for(uint32_t slot=maintained_head_;slot!=kNil;slot=mappings_[slot].next) {
        const Mapping &m=mappings_[slot];
        if(m.memory->publishForDevice(0,m.memory->bytes(),false,distrust_write_combined_))return fail(ArmSmmu4KIoError);
    }
    native_adreno_coherent_skips[2]=native_adreno_coherent_skips[2]+(maintained_count_?0:1);
    return kIOReturnSuccess;
}
size_t NativeAdrenoVm::maintainedCount() const
{
    if(!attached_)return 0;
    VM_LOCKED;
    return maintained_count_;
}
IOReturn NativeAdrenoVm::publishMapped() {return cleanForSubmission();}
IOReturn NativeAdrenoVm::acquireImported()
{
    if(!attached_)return kIOReturnNotReady;
    VM_LOCKED;
    if(poisoned_)return kIOReturnNotReady;
    for(uint32_t slot=maintained_head_;slot!=kNil;slot=mappings_[slot].next) {
        const Mapping &m=mappings_[slot];
        if(m.memory->imported() || !(m.permissions&ArmSmmu4KWrite))continue;
        if(m.memory->acquireDeviceWrites(0,m.memory->bytes()))return fail(ArmSmmu4KIoError);
    }
    native_adreno_coherent_skips[3]=native_adreno_coherent_skips[3]+1;
    return kIOReturnSuccess;
}
void NativeAdrenoVm::setFenceSource(const volatile uint32_t *completed)
{
    lock();fence_=completed;unlock();
}
void NativeAdrenoVm::setSecondaryFenceSource(const volatile uint32_t *completed1)
{
    lock();fence1_=completed1;unlock();
}
IOReturn NativeAdrenoVm::noteUse(uint64_t handle,uint64_t fence)
{
    if(!attached_)return kIOReturnNotReady;
    VM_LOCKED;
    if(poisoned_)return kIOReturnNotReady;
    Mapping *record=find(handle);if(!record || !fence)return kIOReturnBadArgument;
    const uint32_t f32=uint32_t(fence);
    const uint32_t ring=(f32>>31)&1u;
    const uint32_t seq=f32&0x7FFFFFFFu;
    if(!seq)return kIOReturnBadArgument;
    if(ring==0) {
        const uint32_t cur0=uint32_t(record->last_use & 0x7FFFFFFFu);
        if(!cur0 || int32_t((seq-cur0)<<1)>0)
            record->last_use=(record->last_use & ~uint64_t(0xFFFFFFFFull)) | uint64_t(seq);
    } else {
        const uint32_t cur1=uint32_t((record->last_use >> 32) & 0x7FFFFFFFu);
        if(!cur1 || int32_t((seq-cur1)<<1)>0)
            record->last_use=(record->last_use & uint64_t(0xFFFFFFFFull)) | (uint64_t(seq) << 32);
    }
    return kIOReturnSuccess;
}
uint64_t NativeAdrenoVm::lastUse(uint64_t handle) const
{
    if(!attached_)return 0;
    VM_LOCKED;
    const Mapping *record=find(handle);
    return record?record->last_use:0;
}
bool NativeAdrenoVm::idle(uint64_t handle) const
{
    if(!attached_)return false;
    VM_LOCKED;
    const Mapping *record=find(handle);
    return record && !record->jobs && completed(record->last_use);
}
IOReturn NativeAdrenoVm::sampleWord(uint64_t iova,uint32_t *cached,uint32_t *dram) const
{
    if(!cached || !dram)return kIOReturnBadArgument;
    *cached=*dram=~0u;
    if(!attached_)return kIOReturnNotReady;
    VM_LOCKED;
    if(poisoned_)return kIOReturnNotReady;
    if(iova&3)return kIOReturnBadArgument;
    const unsigned u=regions_[1].arena && iova>=regions_[1].arena->iova?1u:0u;
    const uint32_t slot=rbFindContaining(u,iova);
    if(slot==kNil)return kIOReturnBadArgument;
    const Mapping &m=mappings_[slot];
    const size_t offset=(size_t)(iova-m.iova);
    if(m.memory->mapping())*cached=static_cast<const volatile uint32_t *>(m.memory->mapping())[offset/4];
    for(size_t j=0;j<m.memory->spanCount();++j) {
        const auto &span=m.memory->spans()[j];
        if(offset<span.offset || offset-span.offset>=span.bytes)continue;
        uint32_t value=0;
        if(native_adreno_dram_read32 && !native_adreno_dram_read32(span.physical+(offset-span.offset),&value))*dram=value;
        if(native_adreno_cached_read32 && !native_adreno_cached_read32(span.physical+(offset-span.offset),&value))*cached=value;
        break;
    }
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoVm::reassertWriteCombined(uint32_t *reset) const
{
    if(!reset)return kIOReturnBadArgument;
    if(!attached_)return kIOReturnNotReady;
    VM_LOCKED;
    if(poisoned_)return kIOReturnNotReady;
    for(size_t i=0;i<high_;++i) {
        const Mapping &m=mappings_[i];
        if(!m.memory)continue;
        const IOReturn status=m.memory->reassertWriteCombined(reset);
        if(status)return status;
    }
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoVm::auditRange(uint64_t iova,size_t bytes,uint32_t *lines,uint32_t *dirty,uint32_t *stale) const
{
    if(!lines || !dirty || !stale)return kIOReturnBadArgument;
    if(!attached_)return kIOReturnNotReady;
    VM_LOCKED;
    if(poisoned_)return kIOReturnNotReady;
    if(!native_adreno_line_audit)return kIOReturnUnsupported;
    if(!bytes || iova>UINT64_MAX-bytes)return kIOReturnBadArgument;
    const unsigned u=regions_[1].arena && iova>=regions_[1].arena->iova?1u:0u;
    const uint32_t slot=rbFindContaining(u,iova);
    if(slot==kNil)return kIOReturnBadArgument;
    const Mapping &m=mappings_[slot];
    if(!m.memory->writeCombined())return kIOReturnSuccess;
    size_t at=(size_t)(iova-m.iova)&~(size_t)63;
    const size_t end=(size_t)(iova-m.iova)+bytes>m.memory->bytes()?m.memory->bytes():(size_t)(iova-m.iova)+bytes;
    while(at<end) {
        const NativeAdrenoPhysicalSpan *span=nullptr;
        for(size_t j=0;j<m.memory->spanCount();++j) {
            const auto &s=m.memory->spans()[j];
            if(at>=s.offset && at-s.offset<s.bytes) {span=&s;break;}
        }
        if(!span)return kIOReturnBadArgument;
        const uint64_t physical=span->physical+(at-span->offset);
        size_t chunk=4096-(size_t)(physical&4095);
        if(chunk>span->offset+span->bytes-at)chunk=span->offset+span->bytes-at;
        if(chunk>end-at)chunk=(end-at+63)&~(size_t)63;
        if(native_adreno_line_audit(physical,chunk,dirty,stale))return kIOReturnIOError;
        *lines+=(uint32_t)(chunk/64);at+=chunk;
    }
    return kIOReturnSuccess;
}
static IOReturn peekMapped(const NativeAdrenoMemory *memory,size_t offset,uint32_t *out,size_t count)
{
    for(size_t k=0;k<count && offset+4*k+4<=memory->bytes();++k)out[k]=static_cast<const volatile uint32_t *>(memory->mapping())[offset/4+k];
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoVm::peekWords(uint64_t iova,uint32_t *out,size_t count) const
{
    if(!out || !attached_)return kIOReturnBadArgument;
    VM_LOCKED;
    if(poisoned_)return kIOReturnBadArgument;
    for(size_t k=0;k<count;++k)out[k]=0;
    const unsigned u=regions_[1].arena && iova>=regions_[1].arena->iova?1u:0u;
    const uint32_t slot=rbFindContaining(u,iova);
    if(slot==kNil || !mappings_[slot].memory->mapping())return kIOReturnBadArgument;
    return peekMapped(mappings_[slot].memory,(size_t)(iova-mappings_[slot].iova),out,count);
}
IOReturn NativeAdrenoVm::peekWordsUncached(uint64_t iova,uint32_t *out,size_t count) const
{
    if(!out || !attached_ || !count)return kIOReturnBadArgument;
    VM_LOCKED;
    if(poisoned_)return kIOReturnBadArgument;
    for(size_t k=0;k<count;++k)out[k]=0;
    const unsigned u=regions_[1].arena && iova>=regions_[1].arena->iova?1u:0u;
    const uint32_t slot=rbFindContaining(u,iova);
    if(slot==kNil || !mappings_[slot].memory->mapping())return kIOReturnBadArgument;
    const Mapping &m=mappings_[slot];
    const size_t offset=(size_t)(iova-m.iova),first=offset&~(size_t)4095;
    const size_t end=offset+4*count<m.memory->bytes()?offset+4*count:m.memory->bytes();
    const size_t bytes=((end+4095)&~(size_t)4095)-first;
    IOReturn status=NativeAdrenoMaintainOwnedPages(static_cast<unsigned char *>(m.memory->mapping())+first,bytes,NativeAdrenoCleanInvalidate);
    if(status)return status;
    return peekMapped(m.memory,offset,out,count);
}
uint64_t NativeAdrenoVm::handleAt(uint64_t iova) const
{
    if(!attached_ || !mappings_)return 0;
    VM_LOCKED;
    if(!mappings_)return 0;
    const unsigned u=regions_[1].arena && iova>=regions_[1].arena->iova?1u:0u;
    const uint32_t slot=rbFindContaining(u,iova);
    return slot!=kNil?mappings_[slot].handle:0;
}
IOReturn NativeAdrenoVm::faultState(uint32_t out[4]) const
{
    if(!out || !attached_)return kIOReturnBadArgument;
    VM_LOCKED;
    if(poisoned_)return kIOReturnBadArgument;
    if(!context_offset_)return kIOReturnNotReady;
    static const uint32_t regs[4]={0x58,0x60,0x64,0x68};
    for(unsigned i=0;i<4;++i)if(io_.read32(io_.cookie,(size_t)context_offset_+regs[i],&out[i]))return kIOReturnIOError;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoVm::holdJob(uint64_t handle)
{
    if(!attached_)return kIOReturnNotReady;
    VM_LOCKED;
    if(poisoned_)return kIOReturnNotReady;
    Mapping *record=find(handle);if(!record)return kIOReturnBadArgument;
    if(record->jobs==UINT32_MAX)return kIOReturnNoResources;
    IOReturn status=record->memory->holdForDevice();if(status)return status;
    ++record->jobs;return kIOReturnSuccess;
}
IOReturn NativeAdrenoVm::retireJobAfterCompletion(uint64_t handle)
{
    if(!attached_)return kIOReturnNotReady;
    VM_LOCKED;
    if(poisoned_)return kIOReturnNotReady;
    Mapping *record=find(handle);if(!record || !record->jobs)return kIOReturnBadArgument;
    IOReturn status=record->memory->retireAfterQuiescence();if(status)return status;
    --record->jobs;return kIOReturnSuccess;
}
