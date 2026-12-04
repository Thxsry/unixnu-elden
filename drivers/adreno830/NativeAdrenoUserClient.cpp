/* SPDX-License-Identifier: MIT */
#include "NativeAdrenoUserClient.h"
#include "NativeAdrenoMeter.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <string.h>
#if defined(KERNEL)
#include <kern/task.h>
#include <sys/resource_private.h>
#endif

static_assert(uint32_t(NativeAdrenoSubmitRangeQueues)==uint32_t(NativeAdrenoAbiMaxQueues),"one submit range per client's queues");
static_assert(NativeAdrenoClientMaxObjects<=UINT32_MAX-1,"tokens are slot + 1 in 32 bits");
extern "C" {volatile uint64_t native_adreno_contig_backoff[2];}
/* 0 keeps user BOs cacheable and maintained by their user (int-070..097); 1 (default) write-combines them, as the GPU maps them
 * non-cacheable. The board's GPU context reads it to write-combine the BO pool once. */
extern "C" {volatile uint32_t native_adreno_wc_enabled=1;}
extern "C" {volatile uint32_t native_adreno_dyn_mode=0;volatile uint32_t native_adreno_owned_coherent=0;}
static bool ownedCoherent() {return native_adreno_owned_coherent && NativeAdrenoVm::coherence()>=NativeAdrenoCoherenceCached;}
/* ARCHITECTURE 6.5 step 3: the slot encoding of handles stays off until the Turnip order fix and the FIFO quarantine ran on the device. */
extern "C" {volatile uint32_t native_adreno_slot_handles=0;}
/* BoImport record: [0] calls, [1] refused, [2..5] last refusal (status, stage, bytes, address), [6..9] first refusal. Stages 1..3 are
 * this file's checks, 4 the memory object's own import (importTask / importDevice), 5 a scanout import. */
extern "C" {volatile uint64_t native_adreno_import_diag[10];}
/* Imports and their release (int-233/234: Core Animation's render thread waited in vm_deallocate for pages a kernel wiring held): [0] imports
 * alive, [1] frees of an import refused, [2] last refusal status; then the 8 newest imports as {address, pid<<40|bytes, handle, state}, state
 * 1 alive, 2 released, 3 free refused, 4 scanout. */
extern "C" {volatile uint64_t native_adreno_import_live[3+8*4];}
/* Per ABI method (1..16): [0] calls, [1] calls that returned non-zero, [2] last status. */
extern "C" {volatile uint32_t native_adreno_method_stats[20][3];}
/* Why BoMap fails: up to five distinct statuses with their counts, then the last failed request's iova page and handle. */
extern "C" {volatile uint32_t native_adreno_map_fail[6][2];}
/* {count, last size KiB, last end MiB} of the mappings that fell outside each client window (one row per submit range, which is the
 * publish shell's connection slot). */
extern "C" {volatile uint32_t native_adreno_window_overflow[NativeAdrenoSubmitRanges][3];}
extern "C" int proc_selfpid(void);
namespace {
unsigned gImportNext;
void noteImportState(uint64_t handle,uint64_t state)
{
    for(unsigned i=0;i<8;++i)if(native_adreno_import_live[3+i*4+2]==handle) {native_adreno_import_live[3+i*4+3]=state;return;}
}
void noteImport(IOReturn status,uint32_t stage,uint64_t bytes,uint64_t address)
{
    if(!status)return;
    const uint64_t count=__atomic_add_fetch(&native_adreno_import_diag[1],1u,__ATOMIC_RELAXED);
    native_adreno_import_diag[2]=(uint32_t)status;native_adreno_import_diag[3]=stage;native_adreno_import_diag[4]=bytes;
    native_adreno_import_diag[5]=address;
    if(count==1) {
        native_adreno_import_diag[6]=(uint32_t)status;native_adreno_import_diag[7]=stage;native_adreno_import_diag[8]=bytes;
        native_adreno_import_diag[9]=address;
    }
}
}
/* Per client slot (NativeAdrenoSubmitRanges of them, the kernel's own client last): [0] live objects now, [1] their peak, [2] refused
 * BoAllocs, [3] last refusal status, [4] bytes of the last refused request, [5] the window's highest mapped end in MiB above its start.
 * Turnip turns any refusal into VK_ERROR_OUT_OF_DEVICE_MEMORY, which its command streams do not check (int-237: backboardd wrote
 * through a NULL stream pointer). */
extern "C" {volatile uint32_t native_adreno_client_stats[NativeAdrenoSubmitRanges+1][6];}
static volatile uint32_t *clientStats(uint32_t queue_base,uint64_t window_bytes) {
    const uint32_t slot=window_bytes?queue_base/NativeAdrenoAbiMaxQueues:NativeAdrenoSubmitRanges;
    return native_adreno_client_stats[slot<NativeAdrenoSubmitRanges?slot:NativeAdrenoSubmitRanges];
}
static void noteLive(uint32_t queue_base,uint64_t window_bytes,size_t live) {
    volatile uint32_t *stats=clientStats(queue_base,window_bytes);
    stats[0]=(uint32_t)live;if(live>stats[1])stats[1]=(uint32_t)live;
}
/* The contiguous attempt of a BO outside the pool (upstream Adreno740 01ed692; pagani-gpu-kopt bit 1). A request the free memory cannot
 * serve scans every free page before it gives up, under the VM's page-queue and free-page locks (vm_page_find_contiguous), so a failed
 * search delays every page allocation of the system, not only this call. Upstream's 124 searches took 163 ms each at the median, and
 * every success was 64 to 128 KiB: so larger BOs never ask, and after a failure no request of that size or larger asks for 5 s. The
 * free memory is everyone's, so the backoff is too; the connections get here without a common lock and a race between its two words
 * costs at most one search more or fewer. */
static bool contiguousAllowed(uint64_t bytes,const NativeAdrenoRingClock *clock)
{
    if(bytes<NativeAdrenoClientContiguousFirstBytes)return false;
    if(!NativeAdrenoKoptOn(NativeAdrenoKoptContiguous))return true;
    if(bytes>NativeAdrenoClientContiguousMaxBytes)return false;
    const uint64_t failed=__atomic_load_n(&native_adreno_contig_backoff[0],__ATOMIC_RELAXED);
    if(!failed)return true;
    if(clock && clock->now_us && clock->now_us(clock->cookie)-__atomic_load_n(&native_adreno_contig_backoff[1],__ATOMIC_RELAXED)>=
        NativeAdrenoClientContiguousBackoffUs) {
        __atomic_store_n(&native_adreno_contig_backoff[0],uint64_t(0),__ATOMIC_RELAXED);
        return true;
    }
    return bytes<failed;
}
static void contiguousFailed(uint64_t bytes,const NativeAdrenoRingClock *clock)
{
    __atomic_fetch_add(&native_adreno_meter_contig[1],1u,__ATOMIC_RELAXED);
    if(!NativeAdrenoKoptOn(NativeAdrenoKoptContiguous) || !clock || !clock->now_us)return;
    __atomic_store_n(&native_adreno_contig_backoff[1],clock->now_us(clock->cookie),__ATOMIC_RELAXED);
    __atomic_store_n(&native_adreno_contig_backoff[0],bytes,__ATOMIC_RELAXED);
}

NativeAdrenoUserClient::Entry *NativeAdrenoUserClient::find(uint64_t handle)
{
    const uint32_t index=entries_?index_.find(handle):UINT32_MAX;
    if(index>=entry_count_)return nullptr;
    Entry &entry=entries_[index];
    return entry.used && entry.handle==handle?&entry:nullptr;
}
const NativeAdrenoUserClient::Entry *NativeAdrenoUserClient::find(uint64_t handle) const
{
    return const_cast<NativeAdrenoUserClient *>(this)->find(handle);
}
/* A slot for a new object (ARCHITECTURE 6.5 step 2): the oldest freed slot once NativeAdrenoClientSlotQuarantine allocations passed
 * since it was freed, else a slot never handed out, else (no fresh slot left) the oldest freed one anyway. */
NativeAdrenoUserClient::Entry *NativeAdrenoUserClient::free()
{
    if(!entries_ || !fifo_)return nullptr;
    const bool quarantined=fifo_count_ && allocations_-entries_[fifo_[fifo_head_]].freed_at<NativeAdrenoClientSlotQuarantine;
    if(!fifo_count_ || quarantined) {
        if(fresh_<entry_count_)return &entries_[fresh_++];
        if(!fifo_count_)return nullptr;
        ++early_reuses_;
    }
    Entry &entry=entries_[fifo_[fifo_head_]];
    fifo_head_=(fifo_head_+1)%entry_count_;--fifo_count_;
    return &entry;
}
/* A new live entry with a handle: counted and findable. */
void NativeAdrenoUserClient::publish(Entry &entry)
{
    const uint32_t index=(uint32_t)(&entry-entries_);
    ++allocations_;
    if(!++entry.generation)entry.generation=1;
    entry.used=true;
    entry.handle=native_adreno_slot_handles?(uint64_t)entry.generation<<32|(index+1):next_handle_++;
    entry.token=index+1;++live_;
    index_.insert(entry.handle,index);
    account(entry,true);
}
/* The live bytes by kind, from the backing object itself (valid from a successful allocate/import until its release). */
void NativeAdrenoUserClient::account(const Entry &entry,bool add)
{
    const NativeAdrenoMemory &memory=entry.memory;
    uint64_t *counter=memory.imported() || memory.scanout()?&import_bytes_:memory.pooled()?&pool_bytes_:&other_bytes_;
    const uint64_t bytes=memory.bytes(),now=__atomic_load_n(counter,__ATOMIC_RELAXED);
    __atomic_store_n(counter,add?now+bytes:now>=bytes?now-bytes:0,__ATOMIC_RELAXED);
}
void NativeAdrenoUserClient::usage(uint64_t *pool,uint64_t *other,uint64_t *imported) const
{
    if(pool)*pool=__atomic_load_n(&pool_bytes_,__ATOMIC_RELAXED);
    if(other)*other=__atomic_load_n(&other_bytes_,__ATOMIC_RELAXED);
    if(imported)*imported=__atomic_load_n(&import_bytes_,__ATOMIC_RELAXED);
}
/* Back to the free state, at the tail of the FIFO. */
void NativeAdrenoUserClient::clear(Entry &entry)
{
    if(entry.used && live_)--live_;
    index_.erase(entry.handle);
    entry.handle=0;entry.mapped=0;entry.iova=0;entry.used=false;
    entry.mapped_state=false;entry.unreleasable=false;entry.imported=false;entry.scanout=false;
    entry.validating_surface=false;entry.surface_id=0;entry.metadata_bytes=0;
    entry.token=0;entry.mapping_leases=0;entry.freed_at=allocations_;
    fifo_[(fifo_head_+fifo_count_)%entry_count_]=(uint32_t)(&entry-entries_);++fifo_count_;
}
/* A slot whose allocation or import failed (never published): released, or kept out of circulation for good when even that fails. */
void NativeAdrenoUserClient::releaseEntry(Entry &entry)
{
    if(entry.memory.release()!=kIOReturnSuccess) {
        entry.used=true;entry.unreleasable=true;entry.handle=0;++live_;
        return;
    }
    entry.used=false;
    clear(entry);
}
size_t NativeAdrenoUserClient::liveObjects() const
{
    return live_;
}
bool NativeAdrenoUserClient::mapped(uint64_t handle)
{
    Entry *entry=find(handle);return entry && entry->mapped_state;
}
NativeAdrenoMemory *NativeAdrenoUserClient::memoryOf(uint64_t handle)
{
    Entry *entry=find(handle);return entry && !entry->unreleasable?&entry->memory:nullptr;
}
IOReturn NativeAdrenoUserClient::open(uint32_t abi_version,NativeAdrenoVm *vm,
    NativeAdrenoSubmit *submit,NativeAdrenoRing *ring,uint32_t input_bits,uint32_t output_bits,size_t objects)
{
    if(open_ || vm_ || submit_)return kIOReturnBusy;
    if(abi_version!=NativeAdrenoAbiVersion)return kIOReturnUnsupported;
    if(!vm || !submit || !ring || input_bits<31 || input_bits>48 ||
        output_bits<32 || output_bits>48 || vm->poisoned() || submit->poisoned() ||
        ring->poisoned() || objects<NativeAdrenoClientMinObjects || objects>NativeAdrenoClientMaxObjects ||
        (objects&(objects-1)))return kIOReturnBadArgument;
    entries_=IONewData(Entry,objects);
    if(!entries_)return kIOReturnNoMemory;
    memset(static_cast<void *>(entries_),0,sizeof(Entry)*objects);
    fifo_=IONewData(uint32_t,objects);
    if(!fifo_ || !index_.allocate(objects)) {
        if(fifo_)IODeleteData(fifo_,uint32_t,objects);
        IODeleteData(entries_,Entry,objects);
        entries_=nullptr;fifo_=nullptr;
        return kIOReturnNoMemory;
    }
    entry_count_=objects;fifo_head_=fifo_count_=fresh_=live_=0;allocations_=early_reuses_=0;keep_objects_=keep_spans_=keep_pool_=0;
    __atomic_store_n(&pool_bytes_,uint64_t(0),__ATOMIC_RELAXED);__atomic_store_n(&other_bytes_,uint64_t(0),__ATOMIC_RELAXED);
    __atomic_store_n(&import_bytes_,uint64_t(0),__ATOMIC_RELAXED);
    vm_=vm;submit_=submit;ring_=ring;input_bits_=input_bits;output_bits_=output_bits;
    next_handle_=1;open_=true;retry_fence_=0;retry_wait_us_=0;retry_adaptive_defer_=false;scanout_={};source_=NativeAdrenoRingSourceExternal;
    __atomic_store_n(&fg_prio_,-1,__ATOMIC_RELEASE);__atomic_store_n(&bg_prio_,-1,__ATOMIC_RELEASE);
    __atomic_store_n(&high_prio_,false,__ATOMIC_RELEASE);allow_throttle_=true;allow_heavy_pace_=true;
    queues_[0]={0,true};
    /* Each client is a new GPU context for the CP (the ring's context entry when the submitting client changes). */
    static uint32_t contexts;
    do context_=__atomic_add_fetch(&contexts,1,__ATOMIC_RELAXED); while(!context_);
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoUserClient::setReserve(size_t keep_objects,size_t keep_spans,size_t keep_pool)
{
    if(!open_)return kIOReturnNotReady;
    keep_objects_=keep_objects;keep_spans_=keep_spans;keep_pool_=keep_pool;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoUserClient::setScope(uint32_t queue_base,uint64_t window_start,uint64_t window_bytes)
{
    if(!open_)return kIOReturnNotReady;
    if(queue_base%NativeAdrenoAbiMaxQueues || queue_base>=uint32_t(NativeAdrenoSubmitRanges)*uint32_t(NativeAdrenoAbiMaxQueues) ||
        (window_start&4095) || (window_bytes&4095) ||
        (window_bytes && (window_start+window_bytes<window_start || window_start+window_bytes>(UINT64_C(1)<<input_bits_))))
        return kIOReturnBadArgument;
    /* A client that owns no range yet has none to drain: its queue_base_ is the default 0, the render server's range, and the render server
     * nearly always has a job in flight, so every other process was refused here with kIOReturnBusy (int-200: WidgetRenderer_Default). */
    if(liveObjects() || ownRangeOutstanding() || submit_->rangeOutstanding(queue_base,NativeAdrenoAbiMaxQueues))return kIOReturnBusy;
    queue_base_=queue_base;scoped_=true;window_start_=window_start;window_bytes_=window_bytes;window_peak_=0;
    return kIOReturnSuccess;
}
bool NativeAdrenoUserClient::ownRangeOutstanding() const
{
    return (scoped_ || used_) && submit_->rangeOutstanding(queue_base_,NativeAdrenoAbiMaxQueues);
}
IOReturn NativeAdrenoUserClient::close()
{
    if(!open_)return kIOReturnNotReady;
    if(liveObjects() || ownRangeOutstanding())return kIOReturnBusy;
    for(size_t i=1;i<NativeAdrenoAbiMaxQueues;++i)if(queues_[i].active)return kIOReturnBusy;
    IODeleteData(entries_,Entry,entry_count_);IODeleteData(fifo_,uint32_t,entry_count_);entry_count_=0;index_.release();
    fifo_head_=fifo_count_=fresh_=0;
    queue_base_=0;scoped_=used_=false;window_start_=window_bytes_=window_peak_=0;scanout_={};retry_fence_=0;retry_wait_us_=0;retry_adaptive_defer_=false;
    keep_objects_=keep_spans_=keep_pool_=0;source_=NativeAdrenoRingSourceExternal;
    __atomic_store_n(&fg_prio_,-1,__ATOMIC_RELEASE);__atomic_store_n(&bg_prio_,-1,__ATOMIC_RELEASE);
    __atomic_store_n(&high_prio_,false,__ATOMIC_RELEASE);allow_throttle_=true;allow_heavy_pace_=true;
    open_=false;for(auto &queue:queues_)queue=Queue{};vm_=nullptr;submit_=nullptr;ring_=nullptr;timer_=nullptr;status_=nullptr;info_=nullptr;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoUserClient::releaseAll(const NativeAdrenoRingClock *clock,uint32_t timeout_us)
{
    if(!open_)return kIOReturnNotReady;
    if(!clock)return kIOReturnBadArgument;
    IOReturn status=(scoped_ || used_)?submit_->waitRange(queue_base_,NativeAdrenoAbiMaxQueues,clock,timeout_us):kIOReturnSuccess;
    if(status)return status;
    /* Every object that can go goes; the first refusal is the answer. Objects never handed out (unreleasable, handle 0) and objects
     * whose release failed before stay, so the connection stays an orphan, but it no longer keeps everything after them. */
    IOReturn first=kIOReturnSuccess;
    for(size_t index=0;index<fresh_;++index) {
        Entry &entry=entries_[index];
        if(!entry.used)continue;
        if(entry.unreleasable || !entry.handle) {if(!first)first=kIOReturnBusy;continue;}
        entry.mapping_leases=0;
        NativeAdrenoAbiBoFree request{entry.handle};
        status=freeBo(&request);
        if(status && !first)first=status;
    }
    if(first)return first;
    for(size_t i=1;i<NativeAdrenoAbiMaxQueues;++i)queues_[i]=Queue{};
    return close();
}
NativeAdrenoMemory *NativeAdrenoUserClient::memoryForToken(uint32_t token)
{
    if(!open_ || !token || token>entry_count_)return nullptr;
    Entry &entry=entries_[token-1];
    return entry.used && !entry.unreleasable && entry.token==token && entry.mapping_leases?&entry.memory:nullptr;
}
uint32_t NativeAdrenoUserClient::mappingLeases(uint32_t token) const
{
    if(!open_ || !token || token>entry_count_)return 0;
    const Entry &entry=entries_[token-1];
    return entry.used && entry.token==token?entry.mapping_leases:0;
}
uint32_t NativeAdrenoUserClient::tokenOf(uint64_t handle) const
{
    if(!open_)return 0;
    const Entry *entry=find(handle);
    return entry && !entry->unreleasable?entry->token:0;
}
IOReturn NativeAdrenoUserClient::query(NativeAdrenoAbiParams *params)
{
    if(!params)return kIOReturnBadArgument;
    *params={};
    if(!open_)return kIOReturnNotReady;
    params->abi_version=NativeAdrenoAbiVersion;
    params->input_bits=input_bits_;params->output_bits=output_bits_;
    params->flags=NativeAdrenoParamsHostImport|(ownedCoherent()?2u:0u);params->max_bo_bytes=UINT64_C(1)<<NativeAdrenoAbiMaxBoBytesShift;
    return kIOReturnSuccess;
}
bool NativeAdrenoUserClient::isHighPriorityFor(int32_t fg,int32_t bg,int32_t *out_role)
{
    int32_t role=0;
    bool background=false;
#if defined(KERNEL) && defined(PRIO_DARWIN_GPU)
    role=static_cast<int32_t>(task_get_gpu_role(current_task()));
    background=role==PRIO_DARWIN_GPU_DENY || role==PRIO_DARWIN_GPU_BACKGROUND || role==PRIO_DARWIN_GPU_UTILITY;
#endif
    if(out_role)*out_role=role;
    if(fg<0 && bg<0)return false;
    const int32_t eff=background?(bg>=0?bg:fg):(fg>=0?fg:bg);
    return isHighPriorityValue(eff);
}
bool NativeAdrenoUserClient::isFocalUiRole(int32_t role)
{
#if defined(KERNEL) && defined(PRIO_DARWIN_GPU)
    /* PRIO_DARWIN_GPU_* are C enum constants (bsd/sys/resource_private.h), NOT preprocessor macros.
     * Include UI_FOCAL (7), UI (6), and UI_NON_FOCAL (5) so hosted visible scenes (PosterBoard,
     * MercuryPosterExtension, Split-View, PiP) are never throttled like background batch jobs. */
    return role==PRIO_DARWIN_GPU_UI_FOCAL || role==PRIO_DARWIN_GPU_UI || role==PRIO_DARWIN_GPU_UI_NON_FOCAL;
#else
    return role==7 || role==6 || role==5;
#endif
}
bool NativeAdrenoUserClient::isInteractiveUi(int32_t role,int32_t fg)
{
    if(isFocalUiRole(role))return true;
#if defined(KERNEL) && defined(PRIO_DARWIN_GPU)
    if(role==PRIO_DARWIN_GPU_DENY || role==PRIO_DARWIN_GPU_BACKGROUND || role==PRIO_DARWIN_GPU_UTILITY)return false;
#else
    if(role==2 || role==3 || role==4)return false;
#endif
    /* Unmanaged system UI daemons (role=UNKNOWN/ALLOW with Normal/High MTLGPUPriority, never Low=2 or Bg=3). */
    return fg==0 || fg==1 || fg==4 || fg==5;
}
bool NativeAdrenoUserClient::effectiveHighPriority(int32_t *out_role) const
{
    return isHighPriorityFor(__atomic_load_n(&fg_prio_,__ATOMIC_ACQUIRE),
        __atomic_load_n(&bg_prio_,__ATOMIC_ACQUIRE),out_role);
}
IOReturn NativeAdrenoUserClient::setPriority(const NativeAdrenoAbiPriority *request,bool *changed,int32_t *out_role)
{
    if(changed)*changed=false;
    if(out_role)*out_role=0;
    if(!request) {__atomic_fetch_add(&native_adreno_prio_stats[6],1u,__ATOMIC_RELAXED);return kIOReturnBadArgument;}
    if(!open_) {__atomic_fetch_add(&native_adreno_prio_stats[6],1u,__ATOMIC_RELAXED);return kIOReturnNotReady;}
    if(request->foreground>5 || request->foreground==3 || request->background>5) {
        __atomic_fetch_add(&native_adreno_prio_stats[6],1u,__ATOMIC_RELAXED);
        return kIOReturnBadArgument;
    }
    const int32_t old_fg=__atomic_load_n(&fg_prio_,__ATOMIC_RELAXED);
    const int32_t old_bg=__atomic_load_n(&bg_prio_,__ATOMIC_RELAXED);
    const int32_t fg=static_cast<int32_t>(request->foreground);
    const int32_t bg=static_cast<int32_t>(request->background);
    const bool hi=isHighPriorityValue(fg);
    __atomic_store_n(&fg_prio_,fg,__ATOMIC_RELEASE);
    __atomic_store_n(&bg_prio_,bg,__ATOMIC_RELEASE);
    __atomic_store_n(&high_prio_,hi,__ATOMIC_RELEASE);
    if(changed)*changed=(fg!=old_fg || bg!=old_bg);
    (void)isHighPriorityFor(fg,bg,out_role);
    __atomic_fetch_add(&native_adreno_prio_stats[0],1u,__ATOMIC_RELAXED);
    if(hi)__atomic_fetch_add(&native_adreno_prio_stats[7],1u,__ATOMIC_RELAXED);
    return kIOReturnSuccess;
}
void NativeAdrenoUserClient::noteImportCall()
{
    __atomic_fetch_add(&native_adreno_import_diag[0],1u,__ATOMIC_RELAXED);
}
void NativeAdrenoUserClient::noteImportFailure(IOReturn status,uint32_t stage,uint64_t bytes,uint64_t address)
{
    noteImport(status,stage,bytes,address);
}
void NativeAdrenoUserClient::noteMethodStat(uint32_t method,IOReturn status)
{
    if(method<20) {
        __atomic_fetch_add(&native_adreno_method_stats[method][0],1u,__ATOMIC_RELAXED);
        if(status)__atomic_fetch_add(&native_adreno_method_stats[method][1],1u,__ATOMIC_RELAXED);
        __atomic_store_n(&native_adreno_method_stats[method][2],(uint32_t)status,__ATOMIC_RELAXED);
    }
}
void NativeAdrenoUserClient::noteAllocFailure(IOReturn status,uint64_t bytes)
{
    if(!status)return;
    volatile uint32_t *stats=clientStats(queue_base_,window_bytes_);
    stats[2]=stats[2]+1;stats[3]=(uint32_t)status;stats[4]=(uint32_t)bytes;
}
IOReturn NativeAdrenoUserClient::releasePreparedMemory(NativeAdrenoMemory *mem,NativeAdrenoSubmit *submit)
{
    if(!mem)return kIOReturnSuccess;
    IOReturn rel=kIOReturnSuccess;
    {
        NativeAdrenoSubmitGuard memory(mem->pooled()?submit:nullptr,NativeAdrenoSubmitLockMemory);
        rel=mem->release();
    }
    if(rel!=kIOReturnSuccess) {
        NativeAdrenoMemory::quarantineAbandoned(*mem);
    }
    return rel;
}
IOReturn NativeAdrenoUserClient::prepareBoMemory(const NativeAdrenoAbiBoAlloc *request,uint32_t output_bits,size_t keep_pool,
    NativeAdrenoSubmit *submit,const NativeAdrenoRingClock *clock,NativeAdrenoMemory *out_mem)
{
    if(!request || !out_mem)return kIOReturnBadArgument;
    const uint64_t limit=UINT64_C(1)<<NativeAdrenoAbiMaxBoBytesShift;
    if(!request->bytes || (request->bytes&4095) || request->bytes>limit ||
        request->align_log2<12 || request->align_log2>24 || request->contiguous>1)
        return kIOReturnBadArgument;
    IOReturn status=kIOReturnNoResources;
    const bool coherent=ownedCoherent();
    const bool wc=native_adreno_wc_enabled && !coherent;
    const uint32_t dyn=native_adreno_dyn_mode;
    const bool zero_outside=NativeAdrenoKoptOn(NativeAdrenoKoptPoolZero);
    auto zeroMem=[&](NativeAdrenoMemory &mem)->IOReturn {
        const bool timed=clock && clock->now_us && NativeAdrenoKoptOn(NativeAdrenoKoptMeter);
        const uint64_t began=timed?clock->now_us(clock->cookie):0;
        const IOReturn zr=mem.finishPooled(coherent && !wc);
        if(timed) {
            __atomic_fetch_add(&native_adreno_meter_zero[0],uint32_t(mem.bytes()>>10),__ATOMIC_RELAXED);
            __atomic_fetch_add(&native_adreno_meter_zero[1],uint32_t(clock->now_us(clock->cookie)-began),__ATOMIC_RELAXED);
        }
        return zr;
    };
    if(dyn==1 && request->contiguous==0) {
        status=out_mem->allocateSystem((size_t)request->bytes,output_bits,wc,coherent && !wc);
    } else {
        const bool pool_ok=(wc && NativeAdrenoMemory::poolWriteCombined()) ||
            (coherent && !wc && !NativeAdrenoMemory::poolWriteCombined());
        if(pool_ok) {
            /* The BO pool is shared by every connection: a pooled allocation runs under the Memory lock. A client with a pool reserve
             * (setReserve: every one but the render server) leaves keep_pool bytes of the pool free (read under the same lock, which every
             * pool allocation and release holds). */
            NativeAdrenoSubmitGuard memory(submit,NativeAdrenoSubmitLockMemory);
            if(!keep_pool || NativeAdrenoMemory::poolFreeBytes()>=keep_pool+(size_t)request->bytes) {
                status=out_mem->allocatePooled((size_t)request->bytes,output_bits);
                if(!status && !zero_outside)status=zeroMem(*out_mem);
            }
        }
        if(status==kIOReturnNoResources && dyn==2 && request->contiguous==0) {
            status=out_mem->allocateSystem((size_t)request->bytes,output_bits,wc,coherent && !wc);
        } else if(status==kIOReturnNoResources) {
            /* Outside the pool (none, full, or the render server's share) the BO is this connection's own pages: no Memory lock and no
             * connection lock, so contiguous search, scattered pages and page attribute changes never hold up submit(). */
            __atomic_fetch_add(&native_adreno_meter_contig[2],1u,__ATOMIC_RELAXED);
            status=kIOReturnUnsupported;
            if(request->contiguous==0 && contiguousAllowed(request->bytes,clock)) {
                __atomic_fetch_add(&native_adreno_meter_contig[0],1u,__ATOMIC_RELAXED);
                status=out_mem->allocate((size_t)request->bytes,output_bits,true,(size_t)request->bytes);
                if(status)contiguousFailed(request->bytes,clock);
                if(status && !out_mem->quarantined() && out_mem->release()==kIOReturnSuccess)status=kIOReturnUnsupported;
            }
            if(status && !out_mem->quarantined())status=out_mem->allocate((size_t)request->bytes,output_bits,request->contiguous!=0,(size_t)request->bytes);
        }
        else if(!status && zero_outside)status=zeroMem(*out_mem);
    }
    if(!status && wc && !out_mem->isSystem())status=out_mem->makeWriteCombined();
    if(status) {
        releasePreparedMemory(out_mem,submit);
        return status;
    }
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoUserClient::prepareImportMemory(const NativeAdrenoAbiBoImport *request,void *task,uint32_t output_bits,
    const NativeAdrenoScanoutMapping *scanout,NativeAdrenoMemory *out_mem,bool *out_is_scanout)
{
    if(out_is_scanout)*out_is_scanout=false;
    if(!request || !out_mem)return kIOReturnBadArgument;
    const uint64_t limit=UINT64_C(1)<<NativeAdrenoAbiMaxBoBytesShift;
    if(!task || !request->address || ((request->address|request->bytes)&4095) || !request->bytes || request->bytes>limit) {
        noteImport(kIOReturnBadArgument,1,request->bytes,request->address);
        return kIOReturnBadArgument;
    }
    bool is_scanout=false;
    uint64_t offset=0;
    if(scanout && scanout->task==task && scanout->memory && scanout->bytes &&
       !((scanout->start|scanout->bytes)&4095) && scanout->start+scanout->bytes>scanout->start &&
       request->address>=scanout->start && request->address-scanout->start<=scanout->bytes &&
       request->bytes<=scanout->bytes-(request->address-scanout->start)) {
        is_scanout=true;
        offset=request->address-scanout->start;
    }
    if(out_is_scanout)*out_is_scanout=is_scanout;
    const IOReturn status=is_scanout?out_mem->importDevice(scanout->memory,offset,(size_t)request->bytes):
        out_mem->importTask(task,request->address,(size_t)request->bytes,output_bits,(size_t)request->bytes);
    if(status) {
        (void)releasePreparedMemory(out_mem,nullptr);
        noteImport(status,is_scanout?5:4,request->bytes,request->address);
        return status;
    }
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoUserClient::adoptBo(NativeAdrenoMemory &mem,bool imported,bool scanout,uint64_t import_address,
    uint64_t import_bytes,NativeAdrenoAbiBoAllocReply *reply,uint32_t surface_id)
{
    if(!reply)return kIOReturnBadArgument;
    reply->handle=0;
    if(!open_)return kIOReturnNotReady;
    Entry *entry=free();
    if(!entry)return kIOReturnNoResources;
    const IOReturn moved=entry->memory.moveFrom(mem);
    if(moved) {
        clear(*entry);
        return moved;
    }
    publish(*entry);
    entry->mapped=0;entry->iova=0;entry->mapped_state=false;
    entry->imported=imported;entry->scanout=scanout;
    entry->surface_id=(imported && surface_id)?surface_id:0u;
    reply->handle=entry->handle;
    if(imported) {
        __atomic_fetch_add(&native_adreno_import_live[0],1u,__ATOMIC_RELAXED);
        const unsigned idx=__atomic_fetch_add(&gImportNext,1u,__ATOMIC_RELAXED);
        const unsigned slot=3+(idx%8)*4;
        native_adreno_import_live[slot]=import_address;
        native_adreno_import_live[slot+1]=(uint64_t)proc_selfpid()<<40|import_bytes;
        native_adreno_import_live[slot+2]=entry->handle;
        native_adreno_import_live[slot+3]=scanout?4:1;
    } else if(entries_) {
        noteLive(queue_base_,window_bytes_,liveObjects());
    }
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoUserClient::allocBo(const NativeAdrenoAbiBoAlloc *request,
    NativeAdrenoAbiBoAllocReply *reply,const NativeAdrenoRingClock *clock)
{
    const IOReturn status=allocBoInner(request,reply,clock);
    if(status && request)noteAllocFailure(status,request->bytes);
    if(entries_)noteLive(queue_base_,window_bytes_,liveObjects());
    return status;
}
IOReturn NativeAdrenoUserClient::allocBoInner(const NativeAdrenoAbiBoAlloc *request,
    NativeAdrenoAbiBoAllocReply *reply,const NativeAdrenoRingClock *clock)
{
    if(!request || !reply)return kIOReturnBadArgument;reply->handle=0;
    if(!open_)return kIOReturnNotReady;
    const uint64_t limit=UINT64_C(1)<<NativeAdrenoAbiMaxBoBytesShift;
    if(!request->bytes || (request->bytes&4095) || request->bytes>limit ||
        request->align_log2<12 || request->align_log2>24 || request->contiguous>1)
        return kIOReturnBadArgument;
    if(!hasFreeSlot())return kIOReturnNoResources;
    NativeAdrenoMemory local_mem;
    IOReturn status=prepareBoMemory(request,output_bits_,keep_pool_,submit_,clock,&local_mem);
    if(status)return status;
    status=adoptBo(local_mem,false,false,0,0,reply);
    if(status)releasePreparedMemory(&local_mem,submit_);
    return status;
}
void NativeAdrenoUserClient::setScanout(const NativeAdrenoScanoutMapping *mapping)
{
    const bool valid=mapping && mapping->task && mapping->memory && mapping->bytes && !((mapping->start|mapping->bytes)&4095) &&
        mapping->start+mapping->bytes>mapping->start;
    scanout_=valid?*mapping:NativeAdrenoScanoutMapping{};
}
bool NativeAdrenoUserClient::isScanoutAddress(void *task,uint64_t address,uint64_t bytes,uint64_t *offset) const
{
    if(offset)*offset=0;
    if(!task || task!=scanout_.task || !scanout_.memory || !bytes)return false;
    if(address<scanout_.start || address-scanout_.start>scanout_.bytes || bytes>scanout_.bytes-(address-scanout_.start))return false;
    if(offset)*offset=address-scanout_.start;
    return true;
}
IOReturn NativeAdrenoUserClient::importBo(const NativeAdrenoAbiBoImport *request,void *task,
    NativeAdrenoAbiBoAllocReply *reply)
{
    if(!request || !reply)return kIOReturnBadArgument;reply->handle=0;
    if(!open_)return kIOReturnNotReady;
    noteImportCall();
    const uint64_t limit=UINT64_C(1)<<NativeAdrenoAbiMaxBoBytesShift;
    if(!task || !request->address || ((request->address|request->bytes)&4095) || !request->bytes || request->bytes>limit) {
        noteImport(kIOReturnBadArgument,1,request->bytes,request->address);
        return kIOReturnBadArgument;
    }
    if(!hasFreeSlot()) {noteImport(kIOReturnNoResources,2,request->bytes,request->address);return kIOReturnNoResources;}
    NativeAdrenoMemory local_mem;
    bool scanout=false;
    IOReturn status=prepareImportMemory(request,task,output_bits_,scanout_.memory?&scanout_:nullptr,&local_mem,&scanout);
    if(status)return status;
    status=adoptBo(local_mem,true,scanout,request->address,request->bytes,reply);
    if(status) {
        releasePreparedMemory(&local_mem,submit_);
        if(status==kIOReturnNoResources)noteImport(status,2,request->bytes,request->address);
    }
    return status;
}
IOReturn NativeAdrenoUserClient::mapBo(const NativeAdrenoAbiBoMap *request,
    NativeAdrenoAbiBoMapReply *reply)
{
    if(!request || !reply)return kIOReturnBadArgument;reply->iova=0;
    if(!open_ || !vm_)return kIOReturnNotReady;
    if(!(request->permissions&1) || (request->permissions&~3u) || request->writeback>1 ||
        (request->shareability!=2 && request->shareability!=3) || request->reserved ||
        (request->iova&4095))return kIOReturnBadArgument;
    Entry *entry=find(request->handle);
    if(!entry || entry->unreleasable)return kIOReturnBadArgument;
    if(entry->mapped_state)return kIOReturnBusy;
    const uint64_t end=request->iova+entry->memory.bytes();
    if(window_bytes_ && (request->iova<window_start_ || end<request->iova || end>window_start_+window_bytes_)) {
        /* Per window: how often a mapping fell outside it, and the last one's size and end (MiB). */
        const uint32_t slot=queue_base_/NativeAdrenoAbiMaxQueues;
        if(slot<NativeAdrenoSubmitRanges) {
            native_adreno_window_overflow[slot][0]=native_adreno_window_overflow[slot][0]+1;
            native_adreno_window_overflow[slot][1]=uint32_t(entry->memory.bytes()>>10);
            native_adreno_window_overflow[slot][2]=uint32_t(end>>20);
        }
        return kIOReturnBadArgument;
    }
    /* The scanout is a GPU write target (the hand-off copy): it must be mapped writable; the VM maps it non-cacheable. */
    if(entry->scanout && !(request->permissions&2u))return kIOReturnBadArgument;
    /* Memory the owner maps read-only could only be pinned for reading: the GPU gets the read half of what was asked. */
    const unsigned permissions=entry->memory.readOnly()?(request->permissions&~2u):request->permissions;
    /* The VM chooses the attributes of ARCHITECTURE 4.14.1 for this memory at the current coherence level (NativeAdrenoVm::attributes):
     * GPU-read-only imports write-back inner-shareable from level 1, GPU-written imports and write-back requests for own BOs from
     * level 2, the scanout and everything else non-cacheable. */
    uint64_t handle=0;
    const bool own_wb=!entry->memory.imported() && !entry->scanout && ownedCoherent();
    const unsigned wb=own_wb?1u:request->writeback;
    const unsigned sh=own_wb?3u:request->shareability;
    const IOReturn status=vm_->mapClient(&entry->memory,request->iova,permissions,wb,sh,&handle,
        keep_objects_,keep_spans_);
    if(status)return status;
    entry->mapped=handle;entry->iova=request->iova;entry->mapped_state=true;
    if(end>window_peak_)window_peak_=end;
    if(window_bytes_ && window_peak_>window_start_)clientStats(queue_base_,window_bytes_)[5]=(uint32_t)((window_peak_-window_start_)>>20);
    reply->iova=request->iova;
    return kIOReturnSuccess;
}
static void noteFreeRefused(bool imported,uint64_t handle,IOReturn status)
{
    if(!imported)return;
    native_adreno_import_live[1]=native_adreno_import_live[1]+1;native_adreno_import_live[2]=(uint32_t)status;noteImportState(handle,3);
}
IOReturn NativeAdrenoUserClient::freeBo(const NativeAdrenoAbiBoFree *request)
{
    if(!request)return kIOReturnBadArgument;
    if(!open_ || !vm_ || !submit_)return kIOReturnNotReady;
    Entry *entry=find(request->handle);
    if(!entry)return kIOReturnBadArgument;
    if(entry->unreleasable || entry->mapping_leases || entry->validating_surface) {noteFreeRefused(entry->imported,entry->handle,kIOReturnBusy);return kIOReturnBusy;}
    if(entry->mapped_state) {
        /* Completed jobs must not pin the buffer: retire what the CP has passed before the unmap decides (one fence read; a
         * poisoned execbuf refuses and the unmap below stays refused too). */
        submit_->retireCompleted();
        const IOReturn unmap=vm_->unmap(entry->mapped);   /* refused while a job holds it or its last use is not complete */
        if(unmap) {noteFreeRefused(entry->imported,entry->handle,unmap);return unmap;}
        entry->mapped_state=false;entry->mapped=0;entry->iova=0;
    }
    IOReturn release;
    account(*entry,false);   /* while the backing object still describes itself */
    {
        /* Only pooled BOs return pages to the shared pool under the Memory lock; imported and dynamic BOs release lock-free. */
        NativeAdrenoSubmitGuard memory(entry->memory.pooled()?submit_:nullptr,NativeAdrenoSubmitLockMemory);
        release=entry->memory.release();
    }
    if(release) {account(*entry,true);noteFreeRefused(entry->imported,entry->handle,release);return release;}
    if(entry->imported) {__atomic_fetch_sub(&native_adreno_import_live[0],1u,__ATOMIC_RELAXED);noteImportState(entry->handle,2);}
    clear(*entry);
    noteLive(queue_base_,window_bytes_,liveObjects());
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoUserClient::detachBo(const NativeAdrenoAbiBoFree *request,NativeAdrenoMemory *out_mem,uint32_t *out_token)
{
    if(out_token)*out_token=0;
    if(!request || !out_mem)return kIOReturnBadArgument;
    if(!open_ || !vm_ || !submit_)return kIOReturnNotReady;
    Entry *entry=find(request->handle);
    if(!entry)return kIOReturnBadArgument;
    if(entry->unreleasable || entry->mapping_leases || entry->validating_surface) {noteFreeRefused(entry->imported,entry->handle,kIOReturnBusy);return kIOReturnBusy;}
    if(entry->mapped_state) {
        submit_->retireCompleted();
        const IOReturn unmap=vm_->unmap(entry->mapped);
        if(unmap) {noteFreeRefused(entry->imported,entry->handle,unmap);return unmap;}
        entry->mapped_state=false;entry->mapped=0;entry->iova=0;
    }
    if(out_token)*out_token=entry->token;
    account(*entry,false);
    const IOReturn moved=out_mem->moveFrom(entry->memory);
    if(moved) {account(*entry,true);noteFreeRefused(entry->imported,entry->handle,moved);return moved;}
    if(entry->imported) {__atomic_fetch_sub(&native_adreno_import_live[0],1u,__ATOMIC_RELAXED);noteImportState(entry->handle,2);}
    clear(*entry);
    noteLive(queue_base_,window_bytes_,liveObjects());
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoUserClient::beginSurfaceAssociation(uint64_t handle,const NativeAdrenoMemory **out_memory)
{
    if(!out_memory)return kIOReturnBadArgument;
    *out_memory=nullptr;
    if(!open_)return kIOReturnNotReady;
    Entry *entry=find(handle);
    if(!entry || !entry->imported || entry->scanout || entry->unreleasable)return kIOReturnBadArgument;
    if(entry->validating_surface)return kIOReturnBusy;
    entry->validating_surface=true;
    *out_memory=&entry->memory;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoUserClient::finishSurfaceAssociation(uint64_t handle,uint32_t surface_id)
{
    Entry *entry=find(handle);
    if(!entry || !entry->validating_surface)return kIOReturnNotReady;
    entry->validating_surface=false;
    if(!surface_id)return kIOReturnSuccess;
    if(entry->surface_id)return entry->surface_id==surface_id?kIOReturnSuccess:kIOReturnBadArgument;
    entry->surface_id=surface_id;
    return kIOReturnSuccess;
}
bool NativeAdrenoUserClient::matchesSurfaceBacking(const NativeAdrenoMemory &bo,IOMemoryDescriptor *memory)
{
    const uint64_t bytes=bo.bytes();
    if(!memory || !bytes || memory->getLength()!=bytes)return false;
#if defined(KERNEL) && defined(KERNEL_PRIVATE)
    alignas(IOMDDMAWalkSegmentArgs) IOMDDMAWalkSegmentState walk{};
    auto *const segment=reinterpret_cast<IOMDDMAWalkSegmentArgs *>(walk);
    bool use_cursor=true;
    uint64_t seg_off=0,seg_end=0,seg_pa=0;
#endif
    uint64_t offset=0;
    for(size_t index=0;index<bo.spanCount();++index) {
        const auto &span=bo.spans()[index];
        if(span.offset!=offset || !span.bytes || span.bytes>bytes-offset)return false;
        const uint64_t end=offset+span.bytes;
        while(offset<end) {
            uint64_t physical=0;
            uint64_t avail=0;
#if defined(KERNEL) && defined(KERNEL_PRIVATE)
            if(use_cursor) {
                if(offset>=seg_end) {
                    segment->fOffset=offset;
                    segment->fLength=bytes-offset;
                    const auto op=seg_end?kIOMDWalkSegments:kIOMDFirstSegment;
                    if(memory->dmaCommandOperation(op,walk,sizeof(walk))==kIOReturnSuccess && segment->fLength>=4096) {
                        seg_off=offset;
                        seg_end=offset+(static_cast<uint64_t>(segment->fLength)&~uint64_t(4095));
                        seg_pa=segment->fIOVMAddr;
                    } else {
                        use_cursor=false;
                    }
                }
                if(use_cursor) {
                    physical=seg_pa+(offset-seg_off);
                    avail=seg_end-offset;
                }
            }
            if(!use_cursor)
#endif
            {
                IOByteCount segment_bytes=0;
                physical=memory->getPhysicalSegment(offset,&segment_bytes,kIOMemoryMapperNone);
                avail=segment_bytes;
            }
            if(!physical || physical!=span.physical+(offset-span.offset))return false;
            const uint64_t step=(avail<end-offset)?avail:end-offset;
            if(!step || (step&4095))return false;
            offset+=step;
        }
    }
    return offset==bytes;
}
IOReturn NativeAdrenoUserClient::resolveSubmitSurfaces(const NativeAdrenoAbiSurfaceAccess *in,uint32_t count,
    NativeAdrenoSubmitSurface *out,uint32_t *out_count) const
{
    if(out_count)*out_count=0;
    if(!in || !count || count>NativeAdrenoAbiMaxSurfaceAccesses || !out || !out_count)return kIOReturnBadArgument;
    if(!open_ || !vm_)return kIOReturnNotReady;
    for(uint32_t i=0;i<count;++i) {
        const NativeAdrenoAbiSurfaceAccess &a=in[i];
        if(!a.handle || !a.bytes || a.reserved ||
           (a.access!=NativeAdrenoAbiSurfaceRead && a.access!=NativeAdrenoAbiSurfaceWrite))
            return kIOReturnBadArgument;
        const Entry *entry=find(a.handle);
        if(!entry || !entry->mapped_state)return kIOReturnBadArgument;
        uint64_t iova=0;size_t mapped_bytes=0;unsigned permissions=0;
        const IOReturn status=vm_->describe(entry->mapped,&iova,&mapped_bytes,&permissions);
        if(status)return status;
        const unsigned required=a.access==NativeAdrenoAbiSurfaceWrite?ArmSmmu4KWrite:ArmSmmu4KRead;
        if(!(permissions&required) || a.offset>mapped_bytes || a.bytes>mapped_bytes-a.offset)
            return kIOReturnBadArgument;
        if(!entry->surface_id)return kIOReturnNotFound;
        const uint64_t pa0=entry->memory.spanCount()?entry->memory.spans()[0].physical:0ull;
        out[i]={entry->surface_id,static_cast<uint8_t>(a.access),entry->mapped,pa0};
    }
    *out_count=count;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoUserClient::validateWaitFence(uint64_t fence) const
{
    if(!fence)return kIOReturnSuccess;
    if(!open_)return kIOReturnNotReady;
    return submit_->issued(fence)?kIOReturnSuccess:kIOReturnBadArgument;
}
IOReturn NativeAdrenoUserClient::submit(const NativeAdrenoAbiSubmit *request,
    NativeAdrenoAbiSubmitReply *reply,const NativeAdrenoRingClock *clock,
    const NativeAdrenoSubmitSurface *surfaces,uint32_t surface_count,
    uint64_t adaptive_until_us)
{
    if(!request || !reply)return kIOReturnBadArgument;
    reply->fence=0;retry_fence_=0;retry_wait_us_=0;retry_adaptive_defer_=false;
    if(!open_ || !vm_ || !submit_)return kIOReturnNotReady;
    if(!request->buffer_count || request->buffer_count>NativeAdrenoAbiMaxBuffers ||
        request->reserved)return kIOReturnBadArgument;
    if(request->queue>=NativeAdrenoAbiMaxQueues || !queues_[request->queue].active)
        return kIOReturnBadArgument;
    /* No CPU wait for an earlier fence (ARCHITECTURE 4.13.3): the one ring completes in order and every framed submission starts with
     * the BR/BV sync and a cache flush, so an issued fence is already satisfied by ring order. Only a fence never issued is refused. */
    const IOReturn waitable=validateWaitFence(request->wait_fence);
    if(waitable)return waitable;
    NativeAdrenoSubmitBuffer *buffers=submit_buffers_;
    for(uint32_t i=0;i<request->buffer_count;++i) {
        const NativeAdrenoAbiSubmitBuffer &wire=request->buffers[i];
        if(!wire.bytes || (wire.bytes&3))return kIOReturnBadArgument;
        Entry *entry=find(wire.handle);
        if(!entry || !entry->mapped_state)return kIOReturnBadArgument;
        buffers[i]={entry->mapped,wire.iova,(size_t)wire.bytes};
    }
    uint32_t fence=0,retry=0,retry_wait=0;
    uint8_t adaptive_defer=0;
    used_=true;
    const bool high_prio=effectiveHighPriority() && (source_!=NativeAdrenoRingSourceExternal);
    const uint64_t now_us=(clock && clock->now_us)?clock->now_us(clock->cookie):0;
    const IOReturn status=submit_->submit(vm_,buffers,request->buffer_count,queue_base_+static_cast<uint32_t>(request->queue),&fence,&retry,
        context_,source_,high_prio,now_us,allow_throttle_,&retry_wait,allow_heavy_pace_,static_cast<uint32_t>(request->wait_fence),
        surfaces,surface_count,adaptive_until_us,&adaptive_defer);
    if(status==NativeAdrenoSubmitRetry) {retry_fence_=retry;retry_wait_us_=retry_wait;retry_adaptive_defer_=adaptive_defer!=0u;}
    if(status)return status;
    reply->fence=fence;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoUserClient::attachTimer(const NativeAdrenoTimer *timer)
{
    if(!open_)return kIOReturnNotReady;
    if(!timer || timer_ )return kIOReturnBadArgument;
    timer_=timer;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoUserClient::timestamp(NativeAdrenoAbiTimestamp *reply)
{
    if(!reply)return kIOReturnBadArgument;*reply={};
    if(!open_)return kIOReturnNotReady;
    if(!timer_)return kIOReturnUnsupported;
    return timer_->read(&reply->ticks);
}
IOReturn NativeAdrenoUserClient::attachDeviceInfo(const NativeAdrenoAbiDeviceInfo *info)
{
    if(!open_)return kIOReturnNotReady;
    if(!info || info_ || info->reserved || !info->chip_id || !info->va_size)return kIOReturnBadArgument;
    info_=info;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoUserClient::deviceInfo(NativeAdrenoAbiDeviceInfo *reply)
{
    if(!reply)return kIOReturnBadArgument;*reply={};
    if(!open_)return kIOReturnNotReady;
    if(!info_)return kIOReturnUnsupported;
    *reply=*info_;
    if(window_bytes_){reply->va_start=window_start_;reply->va_size=window_bytes_;}
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoUserClient::attachStatus(const NativeAdrenoStatus *status)
{
    if(!open_)return kIOReturnNotReady;
    if(!status || status_)return kIOReturnBadArgument;
    status_=status;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoUserClient::status(NativeAdrenoAbiStatus *reply)
{
    if(!reply)return kIOReturnBadArgument;*reply={};
    if(!open_)return kIOReturnNotReady;
    if(!status_)return kIOReturnUnsupported;
    const NativeAdrenoStatusCounts counts=status_->counts();
    reply->faults=counts.faults;reply->suspends=counts.suspends;
    return kIOReturnSuccess;
}
size_t NativeAdrenoUserClient::inputSize(uint32_t method)
{
    switch(method) {
    case NativeAdrenoMethodQuery:
    case NativeAdrenoMethodGetTimestamp:
    case NativeAdrenoMethodGetStatus:
    case NativeAdrenoMethodGetDeviceInfo:return 0;
    case NativeAdrenoMethodBoAlloc:return sizeof(NativeAdrenoAbiBoAlloc);
    case NativeAdrenoMethodBoMap:return sizeof(NativeAdrenoAbiBoMap);
    case NativeAdrenoMethodBoImport:return sizeof(NativeAdrenoAbiBoImport);
    case NativeAdrenoMethodBoFree:return sizeof(NativeAdrenoAbiBoFree);
    case NativeAdrenoMethodSubmit:return sizeof(NativeAdrenoAbiSubmit);
    case NativeAdrenoMethodSetMetadata:
    case NativeAdrenoMethodGetMetadata:return sizeof(NativeAdrenoAbiMetadata);
    case NativeAdrenoMethodCreateQueue:
    case NativeAdrenoMethodCloseQueue:return sizeof(NativeAdrenoAbiQueue);
    case NativeAdrenoMethodBoCpuMap:return sizeof(NativeAdrenoAbiBoCpuMap);
    case NativeAdrenoMethodBoCpuUnmap:return sizeof(NativeAdrenoAbiBoCpuUnmap);
    case NativeAdrenoMethodWaitFence:return sizeof(NativeAdrenoAbiWaitFence);
    case NativeAdrenoMethodSetPriority:return sizeof(NativeAdrenoAbiPriority);
    default:return SIZE_MAX;
    }
}
size_t NativeAdrenoUserClient::outputSize(uint32_t method)
{
    switch(method) {
    case NativeAdrenoMethodQuery:return sizeof(NativeAdrenoAbiParams);
    case NativeAdrenoMethodBoAlloc:return sizeof(NativeAdrenoAbiBoAllocReply);
    case NativeAdrenoMethodBoMap:return sizeof(NativeAdrenoAbiBoMapReply);
    case NativeAdrenoMethodBoFree:return 0;
    case NativeAdrenoMethodSubmit:return sizeof(NativeAdrenoAbiSubmitReply);
    case NativeAdrenoMethodWaitFence:return 0;
    case NativeAdrenoMethodGetTimestamp:return sizeof(NativeAdrenoAbiTimestamp);
    case NativeAdrenoMethodGetStatus:return sizeof(NativeAdrenoAbiStatus);
    case NativeAdrenoMethodGetDeviceInfo:return sizeof(NativeAdrenoAbiDeviceInfo);
    case NativeAdrenoMethodGetMetadata:return sizeof(NativeAdrenoAbiMetadata);
    case NativeAdrenoMethodSetMetadata:return 0;
    case NativeAdrenoMethodCreateQueue:return sizeof(NativeAdrenoAbiQueueReply);
    case NativeAdrenoMethodCloseQueue:return 0;
    case NativeAdrenoMethodBoCpuMap:return sizeof(NativeAdrenoAbiBoCpuMapReply);
    case NativeAdrenoMethodBoCpuUnmap:return 0;
    case NativeAdrenoMethodBoImport:return sizeof(NativeAdrenoAbiBoAllocReply);
    case NativeAdrenoMethodSetPriority:return 0;
    default:return SIZE_MAX;
    }
}
IOReturn NativeAdrenoUserClient::dispatch(uint32_t method,const void *input,
    size_t input_size,void *output,size_t output_size,const NativeAdrenoRingClock *clock)
{
    const size_t expected_in=inputSize(method),expected_out=outputSize(method);
    if(expected_in==SIZE_MAX || expected_out==SIZE_MAX)return kIOReturnUnsupported;
    IOReturn status=kIOReturnSuccess;
    if(input_size!=expected_in || output_size!=expected_out)status=kIOReturnBadArgument;
    else if((expected_in && !input) || (expected_out && !output))status=kIOReturnBadArgument;
    else switch(method) {
    case NativeAdrenoMethodQuery: {
        NativeAdrenoAbiParams reply{};
        status=query(&reply);
        if(!status)memcpy(output,&reply,sizeof(reply));
        break;
    }
    case NativeAdrenoMethodBoAlloc: {
        NativeAdrenoAbiBoAlloc request{};
        memcpy(&request,input,sizeof(request));
        NativeAdrenoAbiBoAllocReply reply{};
        status=allocBo(&request,&reply,clock);
        if(!status)memcpy(output,&reply,sizeof(reply));
        break;
    }
    case NativeAdrenoMethodBoImport:
        status=kIOReturnUnsupported;   /* needs the calling task: the IOKit wrapper calls importBo itself */
        break;
    case NativeAdrenoMethodBoMap: {
        NativeAdrenoAbiBoMap request{};
        memcpy(&request,input,sizeof(request));
        NativeAdrenoAbiBoMapReply reply{};
        status=mapBo(&request,&reply);
        if(!status)memcpy(output,&reply,sizeof(reply));
        else {
            /* Why maps fail (int-135: 55 of 191, and the translator answers each as a device out-of-memory). */
            unsigned at=0;while(at<4 && native_adreno_map_fail[at][0] && native_adreno_map_fail[at][0]!=(uint32_t)status)++at;
            native_adreno_map_fail[at][0]=(uint32_t)status;native_adreno_map_fail[at][1]=native_adreno_map_fail[at][1]+1;
            native_adreno_map_fail[5][0]=(uint32_t)(request.iova>>12);native_adreno_map_fail[5][1]=(uint32_t)(request.handle);
        }
        break;
    }
    case NativeAdrenoMethodBoFree: {
        NativeAdrenoAbiBoFree request{};
        memcpy(&request,input,sizeof(request));
        status=freeBo(&request);
        break;
    }
    case NativeAdrenoMethodSubmit: {
        NativeAdrenoAbiSubmit &request=submit_request_;
        memcpy(&request,input,sizeof(request));
        NativeAdrenoAbiSubmitReply reply{};
        status=submit(&request,&reply,clock);
        if(!status)memcpy(output,&reply,sizeof(reply));
        break;
    }
    case NativeAdrenoMethodWaitFence: {
        NativeAdrenoAbiWaitFence request{};
        memcpy(&request,input,sizeof(request));
        status=waitFence(&request,clock);
        break;
    }
    case NativeAdrenoMethodGetDeviceInfo: {
        NativeAdrenoAbiDeviceInfo reply{};
        status=deviceInfo(&reply);
        if(!status)memcpy(output,&reply,sizeof(reply));
        break;
    }
    case NativeAdrenoMethodGetTimestamp: {
        NativeAdrenoAbiTimestamp reply{};
        status=timestamp(&reply);
        if(!status)memcpy(output,&reply,sizeof(reply));
        break;
    }
    case NativeAdrenoMethodBoCpuMap: {
        NativeAdrenoAbiBoCpuMap request{};
        memcpy(&request,input,sizeof(request));
        NativeAdrenoAbiBoCpuMapReply reply{};
        status=cpuMap(&request,&reply);
        if(!status)memcpy(output,&reply,sizeof(reply));
        break;
    }
    case NativeAdrenoMethodBoCpuUnmap: {
        NativeAdrenoAbiBoCpuUnmap request{};
        memcpy(&request,input,sizeof(request));
        status=cpuUnmap(&request);
        break;
    }
    case NativeAdrenoMethodCreateQueue: {
        NativeAdrenoAbiQueueReply reply{};
        status=createQueue(&reply);
        if(!status)memcpy(output,&reply,sizeof(reply));
        break;
    }
    case NativeAdrenoMethodCloseQueue: {
        NativeAdrenoAbiQueue request{};
        memcpy(&request,input,sizeof(request));
        status=closeQueue(&request);
        break;
    }
    case NativeAdrenoMethodSetMetadata: {
        NativeAdrenoAbiMetadata request{};
        memcpy(&request,input,sizeof(request));
        status=setMetadata(&request);
        break;
    }
    case NativeAdrenoMethodGetMetadata: {
        NativeAdrenoAbiMetadata request{};
        memcpy(&request,input,sizeof(request));
        NativeAdrenoAbiMetadata reply{};
        status=getMetadata(&request,&reply);
        if(!status)memcpy(output,&reply,sizeof(reply));
        break;
    }
    case NativeAdrenoMethodGetStatus: {
        NativeAdrenoAbiStatus reply{};
        status=this->status(&reply);
        if(!status)memcpy(output,&reply,sizeof(reply));
        break;
    }
    case NativeAdrenoMethodSetPriority: {
        NativeAdrenoAbiPriority request{};
        memcpy(&request,input,sizeof(request));
        status=setPriority(&request);
        break;
    }
    default:return kIOReturnUnsupported;
    }
    noteMethodStat(method,status);
    return status;
}
IOReturn NativeAdrenoUserClient::cpuMap(const NativeAdrenoAbiBoCpuMap *request,
    NativeAdrenoAbiBoCpuMapReply *reply)
{
    if(!request || !reply)return kIOReturnBadArgument;*reply={};
    if(!open_)return kIOReturnNotReady;
    Entry *entry=find(request->handle);
    if(!entry || entry->unreleasable)return kIOReturnBadArgument;
    /* An imported BO (and the scanout) is the caller's own memory, already mapped where it came from. */
    if(entry->memory.imported() || entry->imported)return kIOReturnUnsupported;
    if(entry->mapping_leases==UINT32_MAX)return kIOReturnNoResources;
    ++entry->mapping_leases;
    reply->token=entry->token;reply->bytes=entry->memory.bytes();
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoUserClient::cpuUnmap(const NativeAdrenoAbiBoCpuUnmap *request)
{
    if(!request)return kIOReturnBadArgument;
    if(!open_)return kIOReturnNotReady;
    if(request->reserved)return kIOReturnBadArgument;
    Entry *entry=find(request->handle);
    if(!entry || entry->unreleasable || !entry->token)return kIOReturnBadArgument;
    if(request->token!=entry->token)return kIOReturnBadArgument;
    if(!entry->mapping_leases)return kIOReturnBusy;
    --entry->mapping_leases;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoUserClient::createQueue(NativeAdrenoAbiQueueReply *reply)
{
    if(!reply)return kIOReturnBadArgument;
    if(!open_)return kIOReturnNotReady;
    for(size_t i=1;i<NativeAdrenoAbiMaxQueues;++i)if(!queues_[i].active) {
        queues_[i]={static_cast<uint32_t>(i),true};
        reply->queue=i;
        return kIOReturnSuccess;
    }
    return kIOReturnNoResources;
}
IOReturn NativeAdrenoUserClient::closeQueue(const NativeAdrenoAbiQueue *request)
{
    if(!request)return kIOReturnBadArgument;
    if(!open_)return kIOReturnNotReady;
    if(!request->queue || request->queue>=NativeAdrenoAbiMaxQueues)return kIOReturnBadArgument;
    Queue &queue=queues_[request->queue];
    if(!queue.active)return kIOReturnBadArgument;
    /* A queue must be drained by the caller before it disappears. */
    if(submit_->queueOutstanding(queue_base_+static_cast<uint32_t>(request->queue)))
        return kIOReturnBusy;
    queue={};
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoUserClient::setMetadata(const NativeAdrenoAbiMetadata *request)
{
    if(!request)return kIOReturnBadArgument;
    if(!open_)return kIOReturnNotReady;
    if(request->reserved || request->bytes>NativeAdrenoAbiMetadataBytes)return kIOReturnBadArgument;
    Entry *entry=find(request->handle);
    if(!entry || entry->unreleasable)return kIOReturnBadArgument;
    if(request->bytes)memcpy(entry->metadata,request->text,request->bytes);
    entry->metadata_bytes=request->bytes;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoUserClient::getMetadata(const NativeAdrenoAbiMetadata *request,
    NativeAdrenoAbiMetadata *reply)
{
    if(!request || !reply)return kIOReturnBadArgument;
    /* Snapshot the request so an in/out alias is still well defined. */
    const uint64_t handle=request->handle;
    const uint32_t asked=request->bytes;
    const uint32_t reserved=request->reserved;
    *reply={};
    if(!open_)return kIOReturnNotReady;
    if(reserved || asked>NativeAdrenoAbiMetadataBytes)return kIOReturnBadArgument;
    Entry *entry=find(handle);
    if(!entry || entry->unreleasable)return kIOReturnBadArgument;
    if(asked<entry->metadata_bytes)return kIOReturnBadArgument;
    reply->handle=entry->handle;reply->bytes=entry->metadata_bytes;
    if(entry->metadata_bytes)memcpy(reply->text,entry->metadata,entry->metadata_bytes);
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoUserClient::waitFence(const NativeAdrenoAbiWaitFence *request,
    const NativeAdrenoRingClock *clock)
{
    if(!request || !clock)return kIOReturnBadArgument;
    if(!open_)return kIOReturnNotReady;
    if(!request->fence || request->fence>UINT32_MAX)return kIOReturnBadArgument;
    const uint32_t timeout_us=request->timeout_ns==0?0:
        (request->timeout_ns>UINT64_C(0xffffffff)*1000u?0xffffffffu:
        (uint32_t)(request->timeout_ns/1000));
    return submit_->wait((uint32_t)request->fence,clock,timeout_us);
}
