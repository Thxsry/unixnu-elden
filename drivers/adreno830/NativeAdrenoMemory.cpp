/* SPDX-License-Identifier: MIT */
#include "NativeAdrenoMemory.h"
#include "NativeAdrenoSpanGrowth.h"
#include "NativeAdrenoMeter.h"
/* Where a call that never returns is stuck: the free/unmap/release path stores a stage number here, the board page shows it. */
extern "C" {volatile uint32_t native_adreno_trace_stage;}
/* pagani-gpu-kopt and the call meter's figures (NativeAdrenoKopt.h, NativeAdrenoMeter.h): here because every file that reads or writes
 * them links this one. */
extern "C" {
volatile uint32_t native_adreno_kopt=NativeAdrenoKoptAll;
volatile uint32_t native_adreno_meter_calls[Adreno830CallKinds],native_adreno_meter_waits[Adreno830WaitKinds];
volatile uint32_t native_adreno_meter_zero[2],native_adreno_meter_contig[3],native_adreno_meter_fence;
}
void NativeAdrenoMemory::setKopt(uint32_t bits) {native_adreno_kopt=bits;}
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#ifdef KERNEL
#include <IOKit/IOLocks.h>
#endif
#include <kern/task.h>
#include <string.h>
#ifdef KERNEL
#include <kern/clock.h>
static uint64_t memNowUs()
{
    uint64_t ticks=0,ns=0;
    clock_get_uptime(&ticks);
    absolutetime_to_nanoseconds(ticks,&ns);
    return ns/1000ull;
}
#else
static uint64_t memNowUs() {return 0;}
#endif

static bool outputWidth(unsigned bits)
{return bits==32 || bits==36 || bits==40 || bits==42 || bits==44 || bits==48;}
/* Where the last import stopped (10..19, 19 = done), and for a refused page the physical address and offset: the board log shows them. */
enum : IOReturn {kNativeAdrenoProtectionFailure=2};   /* KERN_PROTECTION_FAILURE, as prepare() reports a range that cannot be wired for writing */
extern "C" {volatile uint32_t native_adreno_pool_mib=0,native_adreno_pool_status=0;volatile uint32_t native_adreno_import_stage;volatile uint64_t native_adreno_import_fail_pa,native_adreno_import_fail_offset;}
/* The pool (see reservePool): a free list of page extents over one contiguous block; best fit, neighbours merged on release. */
extern "C" {volatile uint32_t native_adreno_pool_stats[8];}
/* The pool's write-combine (writeCombinePool): bit 31 once tried, the low bits its status. */
extern "C" {volatile uint32_t native_adreno_pool_wc;}   /* [0] pool MiB, [1] BOs from the pool, [2] fell back, [3] MiB in use, [4] peak MiB, [5] scattered BOs, [6] their spans, [7] import spans */
/* The pool's shape: [0] free extents now, [1] their peak, [2] pooled BOs alive, [3] allocations sent past the pool because
 * PoolExtentCapacity - 1 pooled BOs were alive, [4] releases whose extent found no room (never: see Pool), [5] the MiB they lost. */
extern "C" {volatile uint32_t native_adreno_pool_shape[6];}
/* Dynamic system BO memory stats: [0] allocs, [1] total spans, [2] live MiB, [3] peak MiB. */
extern "C" {volatile uint32_t native_adreno_dyn_stats[4];}
/* Import stage timing stats (cumulative, relaxed atomics, zero runtime log spam):
 * [0]=task_cnt [1]=task_us [2]=surf_cnt [3]=surf_us [4]=assoc_cnt [5]=assoc_us [6]=surf_fail [7]=free_us */
extern "C" {volatile uint64_t native_adreno_imp_stats[8];}
extern "C" {volatile uint32_t native_adreno_quarantined_bos;}
extern "C" uint64_t gPhysBase,gPhysSize;
namespace {
/* Striped leaf lock table serializing KMD prepare()/complete() on shared IOSurface descriptors across
 * connections (belt-and-suspenders on top of XNU's kIOMemoryThreadSafe contract; zero static ctors). */
constexpr unsigned kSurfacePrepLockBuckets=64u;
IOLock *gSurfacePrepLocks[kSurfacePrepLockBuckets];
IOLock *surfacePrepLock(const IOMemoryDescriptor *desc)
{
    if(!desc)return nullptr;
    const unsigned bucket=static_cast<unsigned>((reinterpret_cast<uintptr_t>(desc)>>6)&(kSurfacePrepLockBuckets-1u));
    IOLock *lock=__atomic_load_n(&gSurfacePrepLocks[bucket],__ATOMIC_ACQUIRE);
    if(lock)return lock;
    IOLock *fresh=IOLockAlloc();
    if(!fresh)return nullptr;
    IOLock *expected=nullptr;
    if(!__atomic_compare_exchange_n(&gSurfacePrepLocks[bucket],&expected,fresh,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {
        IOLockFree(fresh);
        return expected;
    }
    return fresh;
}
IOReturn prepareSurfaceDesc(IOMemoryDescriptor *desc,IODirection dir)
{
    IOLock *lock=surfacePrepLock(desc);
    if(!lock)return kIOReturnNoMemory;
    IOLockLock(lock);
    const IOReturn st=desc->prepare(dir);
    IOLockUnlock(lock);
    return st;
}
IOReturn completeSurfaceDesc(IOMemoryDescriptor *desc,IODirection dir)
{
    IOLock *lock=surfacePrepLock(desc);
    if(lock)IOLockLock(lock);
    const IOReturn st=desc->complete(dir);
    if(lock)IOLockUnlock(lock);
    return st;
}
struct QuarantineNode {
    QuarantineNode *next;
    NativeAdrenoMemory mem;
};
QuarantineNode *gQuarantineHead;
QuarantineNode *gQuarantineFree;
IOLock *gQuarantineFreeLock;
IOLock *quarantineFreeLock()
{
    IOLock *lock=__atomic_load_n(&gQuarantineFreeLock,__ATOMIC_ACQUIRE);
    if(lock)return lock;
    IOLock *fresh=IOLockAlloc();
    if(!fresh)return nullptr;
    IOLock *expected=nullptr;
    if(!__atomic_compare_exchange_n(&gQuarantineFreeLock,&expected,fresh,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {
        IOLockFree(fresh);
        return expected;
    }
    return fresh;
}
QuarantineNode *allocQuarantineNode()
{
    IOLock *lock=quarantineFreeLock();
    if(!lock)return nullptr;
    IOLockLock(lock);
    QuarantineNode *node=gQuarantineFree;
    if(node) {
        gQuarantineFree=node->next;
        node->next=nullptr;
    }
    IOLockUnlock(lock);
    if(node)return node;
    return static_cast<QuarantineNode *>(IOMallocZero(sizeof(QuarantineNode)));
}
void recycleQuarantineNode(void *raw)
{
    if(!raw)return;
    IOLock *lock=quarantineFreeLock();
    if(!lock)return;
    auto *node=static_cast<QuarantineNode *>(raw);
    IOLockLock(lock);
    node->next=gQuarantineFree;
    gQuarantineFree=node;
    IOLockUnlock(lock);
}
uint64_t *ownedBits;
const uint64_t kOwnedLowPages=UINT64_C(1)<<20;
uint64_t dynLiveBytes,dynPeakBytes;
uint64_t *ownedMap()
{
    uint64_t *b=__atomic_load_n(&ownedBits,__ATOMIC_ACQUIRE);
    if(b)return b;
    static volatile uint32_t tried;
    if(__atomic_exchange_n(&tried,1u,__ATOMIC_ACQ_REL)!=0)return __atomic_load_n(&ownedBits,__ATOMIC_ACQUIRE);
    const size_t bytes=(size_t)((gPhysSize/4096+kOwnedLowPages+63)/64*8);
    uint64_t *fresh=bytes?static_cast<uint64_t *>(IOMallocZero(bytes)):nullptr;
    if(fresh)__atomic_store_n(&ownedBits,fresh,__ATOMIC_RELEASE);
    return fresh;
}
bool ownedIndex(uint64_t page,uint64_t *at)
{
    if(page>=gPhysBase) {
        if(page-gPhysBase>=gPhysSize)return false;
        *at=(page-gPhysBase)/4096;
        return true;
    }
    if(page>>32)return false;
    *at=gPhysSize/4096+page/4096;
    return true;
}
void noteOwned(const NativeAdrenoPhysicalSpan *spans,size_t count,bool owned)
{
    uint64_t *bits=ownedMap();
    if(!bits)return;
    for(size_t i=0;i<count;++i)for(uint64_t page=spans[i].physical;page<spans[i].physical+spans[i].bytes;page+=4096) {
        uint64_t at=0;
        if(!ownedIndex(page,&at))continue;
        const uint64_t bit=UINT64_C(1)<<(at%64);
        if(owned)__atomic_fetch_or(&bits[at/64],bit,__ATOMIC_RELAXED);else __atomic_fetch_and(&bits[at/64],~bit,__ATOMIC_RELAXED);
    }
}
void noteDynBytes(int64_t delta)
{
    uint64_t cur;
    if(delta>=0) {
        cur=__atomic_add_fetch(&dynLiveBytes,(uint64_t)delta,__ATOMIC_RELAXED);
        uint64_t pk=__atomic_load_n(&dynPeakBytes,__ATOMIC_RELAXED);
        while(cur>pk && !__atomic_compare_exchange_n(&dynPeakBytes,&pk,cur,true,__ATOMIC_RELAXED,__ATOMIC_RELAXED)) {}
        native_adreno_dyn_stats[3]=(uint32_t)(__atomic_load_n(&dynPeakBytes,__ATOMIC_RELAXED)>>20);
    } else {
        const uint64_t sub=(uint64_t)(-delta);
        uint64_t old=__atomic_load_n(&dynLiveBytes,__ATOMIC_RELAXED);
        do {cur=old>sub?old-sub:0;} while(!__atomic_compare_exchange_n(&dynLiveBytes,&old,cur,true,__ATOMIC_RELAXED,__ATOMIC_RELAXED));
    }
    native_adreno_dyn_stats[2]=(uint32_t)(cur>>20);
}
}
bool NativeAdrenoMemory::ownsAnyPage(const NativeAdrenoPhysicalSpan *spans,size_t count)
{
    const uint64_t *bits=ownedMap();
    if(!bits)return true;
    for(size_t i=0;i<count;++i)for(uint64_t page=spans[i].physical;page<spans[i].physical+spans[i].bytes;page+=4096) {
        uint64_t at=0;
        if(!ownedIndex(page,&at))continue;
        if(__atomic_load_n(&bits[at/64],__ATOMIC_RELAXED)>>(at%64)&1)return true;
    }
    return false;
}
namespace {
/* The free extents are kept sorted by address and fully merged, so every one of them is a gap between two pooled BOs (or an end of
 * the pool): with L pooled BOs alive there are at most L + 1. The table holds PoolExtentCapacity of them and a BO is taken from the
 * pool only while fewer than PoolExtentCapacity - 1 pooled BOs are alive, so a release always finds its slot or merges. The table of
 * 512 before this held too few: about 1000 live BOs of mixed sizes fragment the pool into some 500 gaps, and from then on every
 * release that needed a slot, a merge with a neighbour included, was dropped, so the pool drained for the rest of the boot while
 * its "used" figure went down, and every later BO fell back to contiguous or scattered pages (a contiguous search of the VM, page
 * attributes changed one page at a time under the Memory lock, wired memory of the system, one GPU span per page). Extents are in
 * pages: a pool is at most 2 GiB (pagani-gpu-pool <= 2048). */
enum : unsigned {PoolExtentCapacity=16384};
struct PoolExtent {uint32_t page,pages;};
struct Pool {
    IOBufferMemoryDescriptor *descriptor=nullptr;
    unsigned char *virt=nullptr;uint64_t physical=0;size_t bytes=0,used=0,peak=0;
    PoolExtent *free=nullptr;unsigned count=0,live=0;
    uint64_t *clean_bits=nullptr;size_t clean_words=0;uint32_t total_pages=0;
    bool write_combined=false;
} pool;
volatile uint64_t poolPrezeroStats[4];
bool poolRangeClean(uint32_t page,uint32_t pages)
{
    if(!pool.clean_bits || !pages || page>=pool.total_pages || pages>pool.total_pages-page)return false;
    uint32_t cur=page,rem=pages;
    if(cur&63u) {
        const uint32_t bit=cur&63u;
        const uint32_t take=(64u-bit)<rem?(64u-bit):rem;
        const uint64_t mask=(take==64u?~UINT64_C(0):((UINT64_C(1)<<take)-1u))<<bit;
        if((pool.clean_bits[cur>>6]&mask)!=mask)return false;
        cur+=take;rem-=take;
    }
    while(rem>=64u) {
        if(pool.clean_bits[cur>>6]!=~UINT64_C(0))return false;
        cur+=64u;rem-=64u;
    }
    if(rem) {
        const uint64_t mask=(UINT64_C(1)<<rem)-1u;
        if((pool.clean_bits[cur>>6]&mask)!=mask)return false;
    }
    return true;
}
void poolMarkClean(uint32_t page,uint32_t pages,bool clean)
{
    if(!pool.clean_bits || !pages || page>=pool.total_pages || pages>pool.total_pages-page)return;
    uint32_t cur=page,rem=pages;
    if(cur&63u) {
        const uint32_t bit=cur&63u;
        const uint32_t take=(64u-bit)<rem?(64u-bit):rem;
        const uint64_t mask=(take==64u?~UINT64_C(0):((UINT64_C(1)<<take)-1u))<<bit;
        if(clean)pool.clean_bits[cur>>6]|=mask;else pool.clean_bits[cur>>6]&=~mask;
        cur+=take;rem-=take;
    }
    while(rem>=64u) {
        pool.clean_bits[cur>>6]=clean?~UINT64_C(0):0u;
        cur+=64u;rem-=64u;
    }
    if(rem) {
        const uint64_t mask=(UINT64_C(1)<<rem)-1u;
        if(clean)pool.clean_bits[cur>>6]|=mask;else pool.clean_bits[cur>>6]&=~mask;
    }
}
bool poolFindDirtyRun(uint32_t start,uint32_t count,uint32_t max_pages,uint32_t *out_page,uint32_t *out_pages)
{
    if(!pool.clean_bits || !count || !max_pages || start>=pool.total_pages || count>pool.total_pages-start)return false;
    const uint32_t end=start+count;
    uint32_t cur=start;
    while(cur<end) {
        const uint64_t w=pool.clean_bits[cur>>6];
        const uint32_t bit=cur&63u;
        const uint32_t avail=64u-bit;
        const uint32_t step=avail<(end-cur)?avail:(end-cur);
        const uint64_t mask=(step==64u?~UINT64_C(0):((UINT64_C(1)<<step)-1u))<<bit;
        const uint64_t dirty=(~w)&mask;
        if(dirty) {
            const uint32_t first=cur+(uint32_t(__builtin_ctzll(dirty))-bit);
            uint32_t run_end=first+1u;
            const uint32_t cap=(end-first)<max_pages?(first+end-first):(first+max_pages);
            while(run_end<cap) {
                if((pool.clean_bits[run_end>>6]>>(run_end&63u))&1u)break;
                ++run_end;
            }
            *out_page=first;*out_pages=run_end-first;
            return true;
        }
        cur+=step;
    }
    return false;
}
void poolShape()
{
    native_adreno_pool_shape[0]=pool.count;
    if(pool.count>native_adreno_pool_shape[1])native_adreno_pool_shape[1]=pool.count;
    native_adreno_pool_shape[2]=pool.live;
}
void poolRemove(unsigned at)
{
    memmove(&pool.free[at],&pool.free[at+1],(pool.count-at-1)*sizeof(PoolExtent));
    --pool.count;
}
bool poolTake(size_t bytes,size_t *offset,bool *was_clean=nullptr) {
    if(was_clean)*was_clean=false;
    if(!pool.free)return false;
    if(pool.live>=PoolExtentCapacity-1) {native_adreno_pool_shape[3]=native_adreno_pool_shape[3]+1;return false;}
    const uint32_t pages=uint32_t(bytes>>12);
    int best=-1,best_clean=-1;
    for(unsigned i=0;i<pool.count;++i) {
        if(pool.free[i].pages<pages)continue;
        if(best<0 || pool.free[i].pages<pool.free[best].pages)best=(int)i;
        if(pool.clean_bits && (best_clean<0 || pool.free[i].pages<pool.free[best_clean].pages) &&
           poolRangeClean(pool.free[i].page,pages)) {
            best_clean=(int)i;
            if(pool.free[i].pages==pages)break;   /* exact clean fit is optimal */
        }
    }
    /* Prefer the tightest clean extent to avoid synchronous bzero on the hot path (taking from an extent's
     * head never increases free-extent count; only tighten to dirty best-fit if fragmentation grows high). */
    const int pick=(best_clean>=0 && (best<0 || pool.count<PoolExtentCapacity/2u ||
                                      pool.free[best_clean].pages<=pool.free[best].pages*2u))?best_clean:best;
    if(pick<0)return false;
    const uint32_t taken_page=pool.free[pick].page;
    const bool clean=poolRangeClean(taken_page,pages);
    poolMarkClean(taken_page,pages,false);
    if(was_clean)*was_clean=clean;
    *offset=size_t(taken_page)<<12;
    pool.free[pick].page+=pages;pool.free[pick].pages-=pages;
    if(!pool.free[pick].pages)poolRemove(unsigned(pick));
    ++pool.live;
    pool.used+=bytes;if(pool.used>pool.peak)pool.peak=pool.used;
    native_adreno_pool_stats[3]=(uint32_t)(pool.used>>20);native_adreno_pool_stats[4]=(uint32_t)(pool.peak>>20);
    poolShape();
    return true;
}
void poolGive(size_t offset,size_t bytes,bool mark_clean=false) {
    if(!pool.free)return;
    const uint32_t page=uint32_t(offset>>12),pages=uint32_t(bytes>>12);
    poolMarkClean(page,pages,mark_clean);
    /* The first extent at or after page (the extents are sorted by address and never overlap a live BO). */
    unsigned low=0,high=pool.count;
    while(low<high) {const unsigned mid=low+(high-low)/2;if(pool.free[mid].page<page)low=mid+1;else high=mid;}
    const unsigned at=low;
    const bool left=at && pool.free[at-1].page+pool.free[at-1].pages==page;
    const bool right=at<pool.count && page+pages==pool.free[at].page;
    if(left && right) {pool.free[at-1].pages+=pages+pool.free[at].pages;poolRemove(at);}
    else if(left)pool.free[at-1].pages+=pages;
    else if(right) {pool.free[at].page=page;pool.free[at].pages+=pages;}
    else if(pool.count<PoolExtentCapacity) {
        memmove(&pool.free[at+1],&pool.free[at],(pool.count-at)*sizeof(PoolExtent));
        pool.free[at]={page,pages};++pool.count;
    } else {
        /* Cannot happen (at most live + 1 gaps, and live stays below the capacity); counted, the extent stays out of use. */
        native_adreno_pool_shape[4]=native_adreno_pool_shape[4]+1;
        native_adreno_pool_shape[5]=native_adreno_pool_shape[5]+uint32_t((bytes+(1u<<20)-1)>>20);
    }
    if(pool.live)--pool.live;
    pool.used-=bytes;native_adreno_pool_stats[3]=(uint32_t)(pool.used>>20);
    poolShape();
}
bool poolClaimDirty(size_t max_bytes,size_t *out_offset,size_t *out_bytes,unsigned char **out_virt,bool *out_wc)
{
    if(!pool.descriptor || !pool.free || !pool.clean_bits || !pool.count || !max_bytes)return false;
    if(pool.live+1u>=PoolExtentCapacity-1u || pool.count+2u>=PoolExtentCapacity)return false;
    const size_t free_bytes=pool.bytes>pool.used?pool.bytes-pool.used:0;
    const size_t min_headroom=pool.bytes>=(128u<<20)?(64u<<20):max_bytes;
    if(free_bytes<min_headroom)return false;
    const uint32_t max_pages=uint32_t(max_bytes>>12);
    if(!max_pages)return false;
    for(unsigned i=0;i<pool.count;++i) {
        uint32_t d_page=0,d_pages=0;
        if(!poolFindDirtyRun(pool.free[i].page,pool.free[i].pages,max_pages,&d_page,&d_pages))continue;
        const uint32_t ext_page=pool.free[i].page,ext_end=ext_page+pool.free[i].pages;
        const uint32_t d_end=d_page+d_pages;
        if(d_page==ext_page && d_end==ext_end) {
            poolRemove(i);
        } else if(d_page==ext_page) {
            pool.free[i].page=d_end;pool.free[i].pages=ext_end-d_end;
        } else if(d_end==ext_end) {
            pool.free[i].pages=d_page-ext_page;
        } else {
            memmove(&pool.free[i+2],&pool.free[i+1],(pool.count-i-1)*sizeof(PoolExtent));
            pool.free[i].pages=d_page-ext_page;
            pool.free[i+1]={d_end,ext_end-d_end};
            ++pool.count;
        }
        ++pool.live;
        const size_t chunk_bytes=size_t(d_pages)<<12;
        pool.used+=chunk_bytes;
        *out_offset=size_t(d_page)<<12;
        *out_bytes=chunk_bytes;
        *out_virt=pool.virt+*out_offset;
        *out_wc=pool.write_combined;
        return true;
    }
    return false;
}
}
size_t NativeAdrenoMemory::poolBytes() {return pool.bytes;}
size_t NativeAdrenoMemory::poolFreeBytes() {return pool.descriptor && pool.bytes>pool.used?pool.bytes-pool.used:0;}
uint64_t NativeAdrenoMemory::poolPhysical() {return pool.descriptor?pool.physical:0;}
bool NativeAdrenoMemory::poolWriteCombined() {return pool.descriptor && pool.write_combined;}
void NativeAdrenoMemory::prezeroStats(uint64_t out[4])
{
    if(!out)return;
    for(unsigned i=0;i<4;++i)out[i]=__atomic_load_n(&poolPrezeroStats[i],__ATOMIC_RELAXED);
}
bool NativeAdrenoMemory::prezeroPoolStep(size_t max_bytes,bool skip_clean,void (*lockFn)(void *),void (*unlockFn)(void *),void *cookie)
{
    if(!max_bytes || (max_bytes&4095) || !lockFn || !unlockFn)return false;
    size_t offset=0,bytes=0;
    unsigned char *virt=nullptr;
    bool wc=false;
    lockFn(cookie);
    const bool claimed=poolClaimDirty(max_bytes,&offset,&bytes,&virt,&wc);
    unlockFn(cookie);
    if(!claimed)return false;
    bzero(virt,bytes);
    IOReturn status=kIOReturnSuccess;
    if(wc) {
#if defined(__aarch64__)
        __asm__ volatile("dsb sy":::"memory");
#else
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
    } else if(skip_clean) {
        NativeAdrenoStoreBarrier();
    } else {
        status=NativeAdrenoMaintainOwnedPages(virt,bytes,NativeAdrenoClean);
    }
    lockFn(cookie);
    poolGive(offset,bytes,status==kIOReturnSuccess);
    unlockFn(cookie);
    if(status==kIOReturnSuccess) {
        __atomic_fetch_add(&poolPrezeroStats[2],1u,__ATOMIC_RELAXED);
        __atomic_fetch_add(&poolPrezeroStats[3],uint64_t(bytes>>12),__ATOMIC_RELAXED);
    }
    return status==kIOReturnSuccess;
}
/* Imports alive (importTask and importDevice objects not yet released), for the MEM row. */
static uint32_t liveImports;
void NativeAdrenoMemory::usage(uint32_t *pool_mib,uint32_t *used_mib,uint32_t *imports)
{
    if(pool_mib)*pool_mib=pool.descriptor?uint32_t(pool.bytes>>20):0;
    if(used_mib)*used_mib=pool.descriptor?uint32_t(pool.used>>20):0;
    if(imports)*imports=__atomic_load_n(&liveImports,__ATOMIC_RELAXED);
}
/* int-152: a user BO's pages changed attribute one pmap_set_cache_attributes call at a time (each walks the page's mappings, flushes the
 * TLB and cleans the page), on allocation and again on release, under the connection lock: 3 ms a BO on average and 90-130 ms for a
 * surface-sized one, while every other GPU call of every client waited. The pool is the BOs' own block and nothing else maps it, so
 * its pages take the attribute once here and keep it while the pool lives. */
IOReturn NativeAdrenoMemory::writeCombinePool()
{
    if(!pool.descriptor || !pool.virt || !pool.bytes)return kIOReturnNotReady;
    if(pool.write_combined)return kIOReturnSuccess;
    IOReturn status=NativeAdrenoMaintainOwnedPages(pool.virt,pool.bytes,NativeAdrenoCleanInvalidate);
    if(status)return status;
    const NativeAdrenoPhysicalSpan span={0,pool.physical,pool.bytes};
    status=NativeAdrenoSetPagesCacheMode(&span,1,true);
    if(status)return status;
    pool.write_combined=true;return kIOReturnSuccess;
}
IOReturn NativeAdrenoMemory::reservePool(unsigned bits,size_t bytes)
{
    if(pool.descriptor)return kIOReturnBusy;
    if(!bytes || (bytes&4095) || (bytes>>12)>UINT32_MAX || !outputWidth(bits))return kIOReturnBadArgument;
    NativeAdrenoCpuState cpu{};
    IOReturn status=NativeAdrenoQueryCpu4K(&cpu);if(status!=kIOReturnSuccess)return status;
    const uint64_t limit=UINT64_C(1)<<bits;
    IOBufferMemoryDescriptor *descriptor=IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut)|static_cast<IOOptionBits>(kIOMemoryMapperNone)|kIOMemoryPhysicallyContiguous,
        bytes,(limit-1)&~UINT64_C(4095));
    if(!descriptor)return kIOReturnNoMemory;
    status=descriptor->prepare();
    if(status!=kIOReturnSuccess) {descriptor->release();return status;}
    IOByteCount length=0,tail=0;
    const addr64_t first=descriptor->getPhysicalSegment(0,&length,kIOMemoryMapperNone);
    const addr64_t last=descriptor->getPhysicalSegment(bytes-4096,&tail,kIOMemoryMapperNone);
    unsigned char *virt=static_cast<unsigned char *>(descriptor->getBytesNoCopy());
    if(!first || (first&4095) || !virt || ((uintptr_t)virt&4095) || last!=first+bytes-4096 || first>=limit || bytes>limit-first ||
        descriptor->getLength()!=bytes) {
        (void)descriptor->complete();descriptor->release();return kIOReturnUnsupported;
    }
    if(!pool.free) {
        pool.free=static_cast<PoolExtent *>(IOMallocZero(PoolExtentCapacity*sizeof(PoolExtent)));
        if(!pool.free) {(void)descriptor->complete();descriptor->release();return kIOReturnNoMemory;}
    }
    const uint32_t total_pages=uint32_t(bytes>>12);
    const size_t clean_words=(size_t(total_pages)+63u)/64u;
    if(pool.clean_bits && pool.clean_words!=clean_words) {
        IODeleteData(pool.clean_bits,uint64_t,pool.clean_words);
        pool.clean_bits=nullptr;pool.clean_words=0;
    }
    if(!pool.clean_bits && clean_words) {
        pool.clean_bits=IONewData(uint64_t,clean_words);
        if(pool.clean_bits) {
            bzero(pool.clean_bits,clean_words*sizeof(uint64_t));
            pool.clean_words=clean_words;
        }
    } else if(pool.clean_bits) {
        bzero(pool.clean_bits,pool.clean_words*sizeof(uint64_t));
    }
    pool.descriptor=descriptor;pool.virt=virt;pool.physical=first;pool.bytes=bytes;pool.used=pool.peak=0;
    pool.total_pages=total_pages;
    pool.free[0]={0,total_pages};pool.count=1;pool.live=0;
    poolShape();
    native_adreno_pool_stats[0]=(uint32_t)(bytes>>20);
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoMemory::reservePoolBestEffort(unsigned bits,uint32_t mib,uint32_t min_mib,bool write_combined,
    uint32_t *reserved_mib)
{
    (void)ownedMap();
    if(!reserved_mib)return kIOReturnBadArgument;
    *reserved_mib=0;
    if(!outputWidth(bits))return kIOReturnBadArgument;
    if(!pool.descriptor) {
        if(!min_mib)min_mib=16;
        /* Above 1024 MiB step down in 256 MiB increments (clamped to 1024 MiB so 1024 is never skipped), then halve until a
         * reservation succeeds; none is not an error: every BO is then scattered and changes its own pages' attribute. */
        for(uint32_t size=mib;size && size>=min_mib;) {
            const IOReturn status=reservePool(bits,(size_t)size<<20);
            native_adreno_pool_status=(uint32_t)status;
            if(status==kIOReturnSuccess)break;
            if(size>1024u)size=size-256u>1024u?size-256u:1024u;
            else size>>=1;
        }
    }
    if(!pool.descriptor)return kIOReturnSuccess;
    *reserved_mib=uint32_t(pool.bytes>>20);
    native_adreno_pool_stats[0]=*reserved_mib;
    if(write_combined && !pool.write_combined)native_adreno_pool_wc=(uint32_t)writeCombinePool()|1u<<31;
    return kIOReturnSuccess;
}
/* A BO from the pool: kIOReturnNoResources when the pool cannot take it (none, too small, no room: counted as fell back when the pool
 * could have held it), else what the pooled allocation returned. The pool's free list and figures: under the Memory lock. */
IOReturn NativeAdrenoMemory::takePooled(size_t bytes,uint64_t limit)
{
    if(!pool.descriptor || bytes>pool.bytes)return kIOReturnNoResources;
    size_t offset=0;
    bool was_clean=false;
    if(poolTake(bytes,&offset,&was_clean)) {
        const uint64_t physical=pool.physical+offset;
        if(physical>=limit || bytes>limit-physical) {poolGive(offset,bytes,was_clean);}
        else {
            spans_=IONewData(NativeAdrenoPhysicalSpan,1);
            if(!spans_) {poolGive(offset,bytes,was_clean);return kIOReturnNoMemory;}
            span_capacity_=1;span_count_=1;spans_[0]={0,physical,bytes};
            mapping_=pool.virt+offset;bytes_=bytes;pooled_=true;pool_offset_=offset;prepared_=true;
            unzeroed_=!was_clean;
            __atomic_fetch_add(&poolPrezeroStats[was_clean?0:1],1u,__ATOMIC_RELAXED);
            native_adreno_pool_stats[1]=native_adreno_pool_stats[1]+1;
            return kIOReturnSuccess;
        }
    }
    native_adreno_pool_stats[2]=native_adreno_pool_stats[2]+1;
    return kIOReturnNoResources;
}
IOReturn NativeAdrenoMemory::finishPooled(bool skip_clean)
{
    if(!unzeroed_)return kIOReturnSuccess;
    bzero(mapping_,bytes_);
    /* Through a write-combined pool's own mapping the zeros go to DRAM; the barrier completes them.
     * Under level-2 IO-coherent owned BOs (skip_clean), GPU snoops CPU caches so dsb ishst suffices. */
    if(pool.write_combined)__asm__ volatile("dsb sy":::"memory");
    else if(skip_clean)NativeAdrenoStoreBarrier();
    else {
        const IOReturn status=NativeAdrenoMaintainOwnedPages(mapping_,bytes_,NativeAdrenoClean);
        if(status)return status;
    }
    unzeroed_=false;
    return kIOReturnSuccess;
}
/* Largest backing object: the ABI limit (NativeAdrenoAbiMaxBoBytesShift, 1 GiB). A physically contiguous one stays at 256 MiB (the kernel scans
 * physical memory for it). */
static constexpr size_t kMaxBackingBytes=size_t(1)<<NativeAdrenoAbiMaxBoBytesShift;
static constexpr size_t kMaxContiguousBytes=256u*1024u*1024u;
IOReturn NativeAdrenoMemory::allocatePooled(size_t bytes,unsigned bits)
{
    if(descriptor_ || spans_ || quarantined_)return kIOReturnBusy;
    if(!bytes || (bytes&4095) || !outputWidth(bits) || bytes>256u*1024u*1024u)return kIOReturnBadArgument;
    NativeAdrenoCpuState cpu{};
    const IOReturn status=NativeAdrenoQueryCpu4K(&cpu);if(status!=kIOReturnSuccess)return status;
    return takePooled(bytes,UINT64_C(1)<<bits);
}
IOReturn NativeAdrenoMemory::allocate(size_t bytes,unsigned bits,bool contiguous,size_t budget,bool pooled)
{
    if(descriptor_ || spans_ || quarantined_)return kIOReturnBusy;
    if(!bytes || (bytes&4095) || !outputWidth(bits) || !budget || budget>kMaxBackingBytes ||
        (contiguous && bytes>kMaxContiguousBytes))
        return kIOReturnBadArgument;
    if(bytes>budget)return kIOReturnNoResources;
    NativeAdrenoCpuState cpu{};
    IOReturn status=NativeAdrenoQueryCpu4K(&cpu);if(status!=kIOReturnSuccess)return status;
    uint64_t limit=UINT64_C(1)<<bits;
    if(pooled) {
        status=takePooled(bytes,limit);
        if(status==kIOReturnSuccess) {
            status=finishPooled();
            if(status)(void)release();   /* its pages go back to the pool; the failure is the answer, as for every failed allocation */
            return status;
        }
        if(status!=kIOReturnNoResources)return status;
    }
    /* From here on nothing the pool or another BO shares: the caller needs no Memory lock (allocatePooled); the figures are atomic. */
    IOOptionBits options=static_cast<IOOptionBits>(kIODirectionInOut)|static_cast<IOOptionBits>(kIOMemoryMapperNone);
    if(contiguous)options|=kIOMemoryPhysicallyContiguous;
    descriptor_=IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,options,bytes,(limit-1)&~UINT64_C(4095));
    if(!descriptor_)return kIOReturnNoMemory;
    quarantine_node_=allocQuarantineNode();
    if(!quarantine_node_) {descriptor_->release();descriptor_=nullptr;return kIOReturnNoMemory;}
    status=descriptor_->prepare();
    if(status!=kIOReturnSuccess) {recycleQuarantineNode(quarantine_node_);quarantine_node_=nullptr;descriptor_->release();descriptor_=nullptr;return status;}
    prepared_=true;bytes_=bytes;mapping_=descriptor_->getBytesNoCopy();
    status=kIOReturnUnsupported;
    if(!mapping_ || ((uintptr_t)mapping_&4095) || bytes>UINTPTR_MAX-(uintptr_t)mapping_ ||
        descriptor_->getLength()!=bytes)goto failed;
    span_capacity_=bytes/4096;
    spans_=IONewData(NativeAdrenoPhysicalSpan,span_capacity_);
    if(!spans_) {status=kIOReturnNoMemory;goto failed;}
    {
#if defined(KERNEL) && defined(KERNEL_PRIVATE)
        alignas(IOMDDMAWalkSegmentArgs) IOMDDMAWalkSegmentState walk{};
        auto *const segment=reinterpret_cast<IOMDDMAWalkSegmentArgs *>(walk);
        bool use_cursor=true;
#endif
        for(size_t offset=0;offset<bytes;) {
            IOByteCount length=0;
            addr64_t physical=0;
#if defined(KERNEL) && defined(KERNEL_PRIVATE)
            if(use_cursor) {
                segment->fOffset=offset;
                segment->fLength=bytes-offset;
                const auto operation=offset?kIOMDWalkSegments:kIOMDFirstSegment;
                if(descriptor_->dmaCommandOperation(operation,walk,sizeof(walk))==kIOReturnSuccess) {
                    physical=segment->fIOVMAddr;
                    length=segment->fLength;
                } else {
                    use_cursor=false;
                }
            }
            if(!use_cursor)
#endif
                physical=descriptor_->getPhysicalSegment(offset,&length,kIOMemoryMapperNone);
            if(!physical || (physical&4095) || length<4096 || physical>=limit)
                {status=kIOReturnUnsupported;goto failed;}
            size_t step=static_cast<size_t>(length)&~size_t(4095);
            if(step>bytes-offset)step=bytes-offset;
            if(step>limit-physical)
                {status=kIOReturnUnsupported;goto failed;}
            if(contiguous && offset && physical!=spans_[0].physical+offset)
                {status=kIOReturnUnsupported;goto failed;}
            if(span_count_ && physical==spans_[span_count_-1].physical+spans_[span_count_-1].bytes)
                spans_[span_count_-1].bytes+=step;
            else spans_[span_count_++]={offset,physical,step};
            offset+=step;
        }
    }
    bzero(mapping_,bytes);
    status=NativeAdrenoMaintainOwnedPages(mapping_,bytes,NativeAdrenoClean);
    if(status!=kIOReturnSuccess)goto failed;
    noteOwned(spans_,span_count_,true);owned_=true;
    __atomic_fetch_add(&native_adreno_pool_stats[5],1u,__ATOMIC_RELAXED);
    __atomic_fetch_add(&native_adreno_pool_stats[6],(uint32_t)span_count_,__ATOMIC_RELAXED);
    return kIOReturnSuccess;
failed:
    /* release() deliberately retains descriptor/metadata if complete fails.
     * Preserve the allocation's original failure instead of reporting cleanup
     * as success. No object has been exposed to a GPU or userspace yet. */
    (void)release();return status;
}
IOReturn NativeAdrenoMemory::allocateSystem(size_t bytes,unsigned bits,bool write_combined,bool skip_clean)
{
    if(descriptor_ || imported_ || spans_ || quarantined_)return kIOReturnBusy;
    if(!bytes || (bytes&4095) || !outputWidth(bits) || bytes>kMaxBackingBytes)return kIOReturnBadArgument;
    NativeAdrenoCpuState cpu{};
    IOReturn status=NativeAdrenoQueryCpu4K(&cpu);if(status!=kIOReturnSuccess)return status;
    const uint64_t limit=UINT64_C(1)<<bits;
    IOOptionBits options=static_cast<IOOptionBits>(kIODirectionInOut)|static_cast<IOOptionBits>(kIOMemoryMapperNone)|
        static_cast<IOOptionBits>(kIOMemoryPageable);
    if(write_combined)options|=kIOMapWriteCombineCache;
    const uint64_t t0=memNowUs();
    descriptor_=IOBufferMemoryDescriptor::inTaskWithOptions(nullptr,options,bytes,4096);
    if(!descriptor_)return kIOReturnNoMemory;
    quarantine_node_=allocQuarantineNode();
    if(!quarantine_node_) {descriptor_->release();descriptor_=nullptr;return kIOReturnNoMemory;}
    const uint64_t t1=memNowUs();
    status=descriptor_->prepare();
    const uint64_t t2=memNowUs();
    if(status!=kIOReturnSuccess) {recycleQuarantineNode(quarantine_node_);quarantine_node_=nullptr;descriptor_->release();descriptor_=nullptr;return status;}
    prepared_=true;system_=true;bytes_=bytes;write_combined_=write_combined;mapping_=nullptr;
    status=kIOReturnUnsupported;
    const size_t maximum_spans=bytes/4096;
#if defined(KERNEL) && defined(KERNEL_PRIVATE)
    // This prepared, mapper-free virtual descriptor supports an unmapped
    // sequential walk. Keep the UPL cursor instead of restarting for each span.
    alignas(IOMDDMAWalkSegmentArgs) IOMDDMAWalkSegmentState walk{};
    auto *const segment=reinterpret_cast<IOMDDMAWalkSegmentArgs *>(walk);
    bool use_cursor=true;
#endif
    if(descriptor_->getLength()!=bytes)goto failed;
    /* Enumerate physical segments once. A 48 MiB fragmented IOSurface/BO
     * can otherwise walk thousands of wired pages twice on the render path.
     * Small/contiguous BOs still allocate only bounded metadata; grow only
     * on an actual discontinuity, preserving all alignment/range checks. */
    for(size_t offset=0;offset<bytes;) {
        IOByteCount length=0;
        addr64_t physical=0;
#if defined(KERNEL) && defined(KERNEL_PRIVATE)
        if(use_cursor) {
            segment->fOffset=offset;
            segment->fLength=bytes-offset;
            const auto operation=offset?kIOMDWalkSegments:kIOMDFirstSegment;
            if(descriptor_->dmaCommandOperation(operation,walk,sizeof(walk))==kIOReturnSuccess) {
                physical=segment->fIOVMAddr;
                length=segment->fLength;
            } else {
                use_cursor=false;
            }
        }
        if(!use_cursor)
#endif
            physical=descriptor_->getPhysicalSegment(offset,&length,kIOMemoryMapperNone);
        if(!physical || (physical&4095) || length<4096 || physical>=limit)
            {status=kIOReturnUnsupported;goto failed;}
        if(length>bytes-offset)length=bytes-offset;
        length&=~IOByteCount(4095);
        if(length>limit-physical)
            {status=kIOReturnUnsupported;goto failed;}
        if(span_count_ && physical==spans_[span_count_-1].physical+spans_[span_count_-1].bytes)
            spans_[span_count_-1].bytes+=length;
        else {
            if(span_count_==span_capacity_) {
                const size_t next=NativeAdrenoNextSpanCapacity(span_capacity_,maximum_spans);
                if(!next){status=kIOReturnNoMemory;goto failed;}
                auto *grown=IONewData(NativeAdrenoPhysicalSpan,next);
                if(!grown){status=kIOReturnNoMemory;goto failed;}
                if(spans_) {
                    memcpy(grown,spans_,span_count_*sizeof(*spans_));
                    IODeleteData(spans_,NativeAdrenoPhysicalSpan,span_capacity_);
                }
                spans_=grown;span_capacity_=next;
            }
            spans_[span_count_++]={offset,physical,length};
        }
        offset+=length;
    }
    if(!span_count_){status=kIOReturnUnsupported;goto failed;}
    if(!write_combined && !skip_clean) {
        status=maintainImported(0,bytes,NativeAdrenoClean);
        if(status!=kIOReturnSuccess)goto failed;
    }
    noteOwned(spans_,span_count_,true);owned_=true;
    noteDynBytes((int64_t)bytes);
    __atomic_fetch_add(&native_adreno_dyn_stats[0],1u,__ATOMIC_RELAXED);
    __atomic_fetch_add(&native_adreno_dyn_stats[1],(uint32_t)span_count_,__ATOMIC_RELAXED);
#ifdef KERNEL
    {
        const uint64_t t3=memNowUs();
        if(t3>=t0 && t3-t0>=50000ull) {
            IOLog("ELDEN-A830-SLOW-MEM: alloc bytes=%zu spans=%zu desc_ms=%llu prep_ms=%llu rest_ms=%llu\n",
                  bytes,span_count_,(unsigned long long)((t1-t0)/1000ull),
                  (unsigned long long)((t2-t1)/1000ull),(unsigned long long)((t3-t2)/1000ull));
        }
    }
#else
    (void)t0;(void)t1;(void)t2;
#endif
    return kIOReturnSuccess;
failed:
    system_=false;write_combined_=false;
    (void)release();return status;
}
/* An import holds the pages through a memory entry of its own (kIOMemoryPersistent), which references the VM object: the owner may unmap
 * its range while the GPU still uses it (Core Animation frees an image's Shmem once its no-copy buffer is released, before the runtime frees
 * the import), and the object then lives on until the import completes instead of being torn down under a wired UPL (int-233..235: the render
 * thread stuck in vm_deallocate). A range no memory entry can be made of is imported as before; [0] counts the persistent imports, [1] those. */
extern "C" {volatile uint32_t native_adreno_import_persistent[2];}
static IOMemoryDescriptor *importRange(uint64_t address,size_t bytes,IODirection direction,void *task)
{
    const IOOptionBits options=static_cast<IOOptionBits>(direction)|static_cast<IOOptionBits>(kIOMemoryMapperNone);
    IOMemoryDescriptor *range=IOMemoryDescriptor::withAddressRange(address,bytes,options|kIOMemoryPersistent,static_cast<task_t>(task));
    if(range) {__atomic_fetch_add(&native_adreno_import_persistent[0],1u,__ATOMIC_RELAXED);return range;}
    range=IOMemoryDescriptor::withAddressRange(address,bytes,options,static_cast<task_t>(task));
    if(range)__atomic_fetch_add(&native_adreno_import_persistent[1],1u,__ATOMIC_RELAXED);
    return range;
}
IOReturn NativeAdrenoMemory::importTask(void *task,uint64_t address,size_t bytes,unsigned bits,size_t budget)
{
    native_adreno_import_stage=10;
    if(descriptor_ || imported_ || spans_ || quarantined_)return kIOReturnBusy;
    native_adreno_import_stage=11;
    if(!task || !address || (address&4095) || !bytes || (bytes&4095) || address>UINT64_MAX-bytes || !outputWidth(bits) ||
        !budget || budget>kMaxBackingBytes)return kIOReturnBadArgument;
    native_adreno_import_stage=12;
    if(bytes>budget)return kIOReturnNoResources;
    NativeAdrenoCpuState cpu{};
    native_adreno_import_stage=13;
    IOReturn status=NativeAdrenoQueryCpu4K(&cpu);if(status!=kIOReturnSuccess)return status;
    const uint64_t limit=UINT64_C(1)<<bits;
    const uint64_t t0=memNowUs();
    imported_=importRange(address,bytes,kIODirectionInOut,task);
    native_adreno_import_stage=14;
    if(!imported_)return kIOReturnNoMemory;
    quarantine_node_=allocQuarantineNode();
    if(!quarantine_node_) {imported_->release();imported_=nullptr;return kIOReturnNoMemory;}
    native_adreno_import_stage=15;
    const uint64_t t1=memNowUs();
    status=imported_->prepare();
    if(status==kNativeAdrenoProtectionFailure) {
        /* Read-only memory of the owner (a mapped file, constant data): cannot be pinned for writing. Pin it for reading only; the GPU then maps it
         * read-only. Metal's no-copy buffers over such memory are only ever read by shaders. */
        imported_->release();imported_=nullptr;
        imported_=importRange(address,bytes,kIODirectionOut,task);
        if(!imported_) {recycleQuarantineNode(quarantine_node_);quarantine_node_=nullptr;return kIOReturnNoMemory;}
        status=imported_->prepare();
        if(status==kIOReturnSuccess)read_only_=true;
    }
    const uint64_t t2=memNowUs();
    if(status!=kIOReturnSuccess) {recycleQuarantineNode(quarantine_node_);quarantine_node_=nullptr;imported_->release();imported_=nullptr;return status;}
    prepared_=true;bytes_=bytes;
    status=kIOReturnUnsupported;
    native_adreno_import_stage=16;
    if(imported_->getLength()!=bytes)goto failed;
    native_adreno_import_stage=17;
    span_capacity_=bytes/4096;
    spans_=IONewData(NativeAdrenoPhysicalSpan,span_capacity_);
    if(!spans_) {status=kIOReturnNoMemory;goto failed;}
    {
#if defined(KERNEL) && defined(KERNEL_PRIVATE)
        alignas(IOMDDMAWalkSegmentArgs) IOMDDMAWalkSegmentState walk{};
        auto *const segment=reinterpret_cast<IOMDDMAWalkSegmentArgs *>(walk);
        bool use_cursor=true;
#endif
        for(size_t offset=0;offset<bytes;) {
            IOByteCount length=0;
            addr64_t physical=0;
#if defined(KERNEL) && defined(KERNEL_PRIVATE)
            if(use_cursor) {
                segment->fOffset=offset;
                segment->fLength=bytes-offset;
                const auto operation=offset?kIOMDWalkSegments:kIOMDFirstSegment;
                if(imported_->dmaCommandOperation(operation,walk,sizeof(walk))==kIOReturnSuccess) {
                    physical=segment->fIOVMAddr;
                    length=segment->fLength;
                } else {
                    use_cursor=false;
                }
            }
            if(!use_cursor)
#endif
                physical=imported_->getPhysicalSegment(offset,&length,kIOMemoryMapperNone);
            if(!physical || (physical&4095) || length<4096)
                {native_adreno_import_stage=18;native_adreno_import_fail_pa=physical;native_adreno_import_fail_offset=offset;
                 status=kIOReturnUnsupported;goto failed;}
            size_t step=static_cast<size_t>(length)&~size_t(4095);
            if(step>bytes-offset)step=bytes-offset;
            if(physical>=limit || step>limit-physical)
                {native_adreno_import_stage=18;native_adreno_import_fail_pa=physical;native_adreno_import_fail_offset=offset;
                 status=kIOReturnUnsupported;goto failed;}
            if(span_count_ && physical==spans_[span_count_-1].physical+spans_[span_count_-1].bytes)
                spans_[span_count_-1].bytes+=step;
            else spans_[span_count_++]={offset,physical,step};
            offset+=step;
        }
    }
    native_adreno_import_stage=19;
    __atomic_fetch_add(&native_adreno_pool_stats[7],(uint32_t)span_count_,__ATOMIC_RELAXED);
    __atomic_fetch_add(&liveImports,1u,__ATOMIC_RELAXED);live_import_=true;
#ifdef KERNEL
    {
        const uint64_t t3=memNowUs();
        __atomic_fetch_add(&native_adreno_imp_stats[0],1ull,__ATOMIC_RELAXED);
        if(t3>=t0)__atomic_fetch_add(&native_adreno_imp_stats[1],t3-t0,__ATOMIC_RELAXED);
        if(t3>=t0 && t3-t0>=50000ull) {
            IOLog("ELDEN-A830-SLOW-MEM: import bytes=%zu spans=%zu range_ms=%llu prep_ms=%llu seg_ms=%llu\n",
                  bytes,span_count_,(unsigned long long)((t1-t0)/1000ull),
                  (unsigned long long)((t2-t1)/1000ull),(unsigned long long)((t3-t2)/1000ull));
        }
    }
#else
    (void)t0;(void)t1;(void)t2;
#endif
    return kIOReturnSuccess;
failed:
    (void)release();return status;
}
IOReturn NativeAdrenoMemory::importSurface(OSObject *surface_owner,IOMemoryDescriptor *desc,size_t bytes,unsigned bits)
{
    if(descriptor_ || imported_ || surface_owner_ || spans_ || quarantined_)return kIOReturnBusy;
    if(!surface_owner || !desc || !bytes || (bytes&4095) || !outputWidth(bits) || bytes>kMaxBackingBytes)
        return kIOReturnBadArgument;
    if(static_cast<uint64_t>(desc->getLength())!=static_cast<uint64_t>(bytes))
        return kIOReturnBadArgument;
    /* Verify XNU shared-descriptor thread-safety and access-direction contracts before touching prepare().
     * Any descriptor lacking thread-safe prepare() or verifiable direction falls back to task-VA BoImport. */
    const uint64_t desc_flags=desc->getFlags();
    const IOOptionBits mem_type=static_cast<IOOptionBits>(desc_flags)&kIOMemoryTypeMask;
    const bool thread_safe=((desc_flags&kIOMemoryThreadSafe)!=0) ||
                           mem_type==kIOMemoryTypePhysical ||
                           mem_type==kIOMemoryTypePhysical64;
    if(!thread_safe) {
#ifdef KERNEL
        static volatile uint32_t skipTsLogs;
        if(__atomic_load_n(&skipTsLogs,__ATOMIC_RELAXED)<4u &&
           __atomic_fetch_add(&skipTsLogs,1u,__ATOMIC_RELAXED)<4u) {
            IOLog("ELDEN-A830-SURF-IMP-SKIP: reason=not-ts flags=0x%llx dir=0x%x bytes=%zu\n",
                  (unsigned long long)desc_flags,(unsigned)desc->getDirection(),bytes);
        }
#endif
        return kIOReturnUnsupported;
    }
    const IOOptionBits dir_bits=static_cast<IOOptionBits>(desc->getDirection())&kIODirectionOutIn;
    bool read_only=false;
    IODirection prep_dir=kIODirectionNone;
    if(dir_bits==kIODirectionOut) {
        read_only=true;
        prep_dir=kIODirectionOut;
    } else if(dir_bits==kIODirectionInOut) {
        if((desc_flags&kIOMemoryPreparedReadOnly)!=0) {
            read_only=true;
            prep_dir=kIODirectionOut;
        } else {
            read_only=false;
            prep_dir=kIODirectionInOut;
        }
    } else {
#ifdef KERNEL
        static volatile uint32_t skipDirLogs;
        if(__atomic_load_n(&skipDirLogs,__ATOMIC_RELAXED)<4u &&
           __atomic_fetch_add(&skipDirLogs,1u,__ATOMIC_RELAXED)<4u) {
            IOLog("ELDEN-A830-SURF-IMP-SKIP: reason=dir flags=0x%llx dir=0x%x bytes=%zu\n",
                  (unsigned long long)desc_flags,(unsigned)desc->getDirection(),bytes);
        }
#endif
        return kIOReturnUnsupported;
    }
    NativeAdrenoCpuState cpu{};
    IOReturn status=NativeAdrenoQueryCpu4K(&cpu);if(status!=kIOReturnSuccess)return status;
    /* Pre-reserve a quarantine holder BEFORE prepare() so rollback or release complete() failure
     * can NEVER lose ownership under OOM. */
    QuarantineNode *qnode=allocQuarantineNode();
    if(!qnode)return kIOReturnNoMemory;
    const uint64_t limit=UINT64_C(1)<<bits;
    const uint64_t t0=memNowUs();
    status=prepareSurfaceDesc(desc,prep_dir);
    if(status==kNativeAdrenoProtectionFailure && prep_dir==kIODirectionInOut) {
        prep_dir=kIODirectionOut;
        read_only=true;
        status=prepareSurfaceDesc(desc,prep_dir);
    }
    if(status!=kIOReturnSuccess) {recycleQuarantineNode(qnode);return status;}
    if((desc->getFlags()&kIOMemoryPreparedReadOnly)!=0)read_only=true;
    const size_t max_spans=bytes/4096;
    size_t local_count=0;
    auto *local_spans=IONewData(NativeAdrenoPhysicalSpan,max_spans);
    if(!local_spans) {status=kIOReturnNoMemory;goto fail_before_own;}
    {
#if defined(KERNEL) && defined(KERNEL_PRIVATE)
        alignas(IOMDDMAWalkSegmentArgs) IOMDDMAWalkSegmentState walk{};
        auto *const segment=reinterpret_cast<IOMDDMAWalkSegmentArgs *>(walk);
        bool use_cursor=true;
#endif
        for(size_t offset=0;offset<bytes;) {
            IOByteCount length=0;
            addr64_t physical=0;
#if defined(KERNEL) && defined(KERNEL_PRIVATE)
            if(use_cursor) {
                segment->fOffset=offset;
                segment->fLength=bytes-offset;
                const auto operation=offset?kIOMDWalkSegments:kIOMDFirstSegment;
                if(desc->dmaCommandOperation(operation,walk,sizeof(walk))==kIOReturnSuccess) {
                    physical=segment->fIOVMAddr;
                    length=segment->fLength;
                } else {
                    use_cursor=false;
                }
            }
            if(!use_cursor)
#endif
                physical=desc->getPhysicalSegment(offset,&length,kIOMemoryMapperNone);
            if(!physical || (physical&4095) || length<4096) {
                status=kIOReturnUnsupported;
                goto fail_before_own;
            }
            size_t step=static_cast<size_t>(length)&~size_t(4095);
            if(step>bytes-offset)step=bytes-offset;
            if(physical>=limit || step>limit-physical) {
                status=kIOReturnUnsupported;
                goto fail_before_own;
            }
            if(local_count && physical==local_spans[local_count-1].physical+local_spans[local_count-1].bytes)
                local_spans[local_count-1].bytes+=step;
            else local_spans[local_count++]={offset,physical,step};
            offset+=step;
        }
    }
    if(!local_count) {status=kIOReturnUnsupported;goto fail_before_own;}
    /* Take ownership of caller's retained surface_owner only on full success. */
    imported_=desc;surface_owner_=surface_owner;prepared_=true;prepared_dir_=static_cast<uint8_t>(prep_dir);bytes_=bytes;
    spans_=local_spans;span_count_=local_count;span_capacity_=max_spans;
    read_only_=read_only;device_=false;live_import_=true;quarantine_node_=qnode;
    __atomic_fetch_add(&native_adreno_pool_stats[7],(uint32_t)span_count_,__ATOMIC_RELAXED);
    __atomic_fetch_add(&liveImports,1u,__ATOMIC_RELAXED);
#ifdef KERNEL
    {
        const uint64_t t1=memNowUs();
        __atomic_fetch_add(&native_adreno_imp_stats[2],1ull,__ATOMIC_RELAXED);
        if(t1>=t0)__atomic_fetch_add(&native_adreno_imp_stats[3],t1-t0,__ATOMIC_RELAXED);
    }
#else
    (void)t0;
#endif
    return kIOReturnSuccess;
fail_before_own:
    if(local_spans)IODeleteData(local_spans,NativeAdrenoPhysicalSpan,max_spans);
    if(completeSurfaceDesc(desc,prep_dir)!=kIOReturnSuccess) {
        /* complete() failed: preserve surface_owner, prepared state, and pre-reserved qnode in quarantine. */
        imported_=desc;surface_owner_=surface_owner;prepared_=true;
        prepared_dir_=static_cast<uint8_t>(prep_dir);bytes_=bytes;
        read_only_=read_only;quarantined_=true;quarantine_node_=qnode;
    } else {
        recycleQuarantineNode(qnode);
    }
    return status;
}
IOReturn NativeAdrenoMemory::importDevice(IOMemoryDescriptor *scanout,uint64_t offset,size_t bytes)
{
    if(descriptor_ || imported_ || spans_ || device_ || pooled_ || quarantined_)return kIOReturnBusy;
    if(!scanout || (offset&4095) || !bytes || (bytes&4095) || offset>UINT64_MAX-bytes || bytes>256u*1024u*1024u ||
        offset+bytes>(uint64_t)scanout->getLength())return kIOReturnBadArgument;
    span_capacity_=bytes/4096;
    spans_=IONewData(NativeAdrenoPhysicalSpan,span_capacity_);
    if(!spans_) {span_capacity_=0;return kIOReturnNoMemory;}
    for(size_t at=0;at<bytes;) {
        IOByteCount length=0;
        const addr64_t physical=scanout->getPhysicalSegment(offset+at,&length,kIOMemoryMapperNone);
        if(!physical || (physical&4095) || length<4096) {
            IODeleteData(spans_,NativeAdrenoPhysicalSpan,span_capacity_);
            spans_=nullptr;span_count_=span_capacity_=0;
            return kIOReturnUnsupported;
        }
        size_t step=static_cast<size_t>(length)&~size_t(4095);
        if(step>bytes-at)step=bytes-at;
        if(physical>UINT64_MAX-step) {
            IODeleteData(spans_,NativeAdrenoPhysicalSpan,span_capacity_);
            spans_=nullptr;span_count_=span_capacity_=0;
            return kIOReturnUnsupported;
        }
        if(span_count_ && physical==spans_[span_count_-1].physical+spans_[span_count_-1].bytes)spans_[span_count_-1].bytes+=step;
        else spans_[span_count_++]={at,physical,step};
        at+=step;
    }
    /* Device memory: no wiring, no kernel mapping, no cache maintenance; the GPU writes it non-cacheable. */
    device_=true;prepared_=true;bytes_=bytes;mapping_=nullptr;read_only_=false;
    __atomic_fetch_add(&liveImports,1u,__ATOMIC_RELAXED);live_import_=true;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoMemory::makeWriteCombined()
{
    if(!(descriptor_ || pooled_) || imported_ || !prepared_ || quarantined_ || device_references_ || write_combined_ || !mapping_ || !span_count_)
        return kIOReturnNotReady;
    if(pooled_ && pool.write_combined) {write_combined_=true;return kIOReturnSuccess;}
    if(!quarantine_node_) {
        quarantine_node_=allocQuarantineNode();
        if(!quarantine_node_)return kIOReturnNoMemory;
    }
    IOReturn status=NativeAdrenoMaintainOwnedPages(mapping_,bytes_,NativeAdrenoCleanInvalidate);
    if(status)return status;
    status=NativeAdrenoSetPagesCacheMode(spans_,span_count_,true);
    if(status)return status;
    write_combined_=true;return kIOReturnSuccess;
}
IOReturn NativeAdrenoMemory::moveFrom(NativeAdrenoMemory &src)
{
    if(&src==this)return kIOReturnBadArgument;
    if(backed() || spans_ || quarantined_ || deviceReferences())return kIOReturnBusy;
    if(src.deviceReferences() || src.quarantined_)return kIOReturnBusy;
    descriptor_=src.descriptor_;
    imported_=src.imported_;
    surface_owner_=src.surface_owner_;
    read_only_=src.read_only_;
    device_=src.device_;
    live_import_=src.live_import_;
    mapping_=src.mapping_;
    spans_=src.spans_;
    bytes_=src.bytes_;
    span_count_=src.span_count_;
    span_capacity_=src.span_capacity_;
    __atomic_store_n(&device_references_,0u,__ATOMIC_RELAXED);
    prepared_=src.prepared_;
    quarantined_=false;
    write_combined_=src.write_combined_;
    pooled_=src.pooled_;
    unzeroed_=src.unzeroed_;
    system_=src.system_;
    owned_=src.owned_;
    prepared_dir_=src.prepared_dir_;
    pool_offset_=src.pool_offset_;
    quarantine_node_=src.quarantine_node_;
    src.descriptor_=nullptr;
    src.imported_=nullptr;
    src.surface_owner_=nullptr;
    src.read_only_=false;
    src.device_=false;
    src.live_import_=false;
    src.mapping_=nullptr;
    src.spans_=nullptr;
    src.bytes_=0;
    src.span_count_=0;
    src.span_capacity_=0;
    __atomic_store_n(&src.device_references_,0u,__ATOMIC_RELAXED);
    src.prepared_=false;
    src.quarantined_=false;
    src.write_combined_=false;
    src.pooled_=false;
    src.unzeroed_=false;
    src.system_=false;
    src.owned_=false;
    src.prepared_dir_=0;
    src.pool_offset_=0;
    src.quarantine_node_=nullptr;
    return kIOReturnSuccess;
}
bool NativeAdrenoMemory::quarantineAbandoned(NativeAdrenoMemory &src)
{
    if(!src.quarantined_ && !src.backed() && !src.spans_)return true;
    auto *node=static_cast<QuarantineNode *>(src.quarantine_node_);
    if(!node)return false;   /* invariant: never allocate on failure path; caller retains ownership if false */
    src.quarantine_node_=nullptr;
    NativeAdrenoMemory &dst=node->mem;
    dst.descriptor_=src.descriptor_;
    dst.imported_=src.imported_;
    dst.surface_owner_=src.surface_owner_;
    dst.read_only_=src.read_only_;
    dst.device_=src.device_;
    dst.live_import_=src.live_import_;
    dst.mapping_=src.mapping_;
    dst.spans_=src.spans_;
    dst.bytes_=src.bytes_;
    dst.span_count_=src.span_count_;
    dst.span_capacity_=src.span_capacity_;
    __atomic_store_n(&dst.device_references_,__atomic_load_n(&src.device_references_,__ATOMIC_RELAXED),__ATOMIC_RELAXED);
    dst.prepared_=src.prepared_;
    dst.quarantined_=true;
    dst.write_combined_=src.write_combined_;
    dst.pooled_=src.pooled_;
    dst.unzeroed_=src.unzeroed_;
    dst.system_=src.system_;
    dst.owned_=src.owned_;
    dst.prepared_dir_=src.prepared_dir_;
    dst.pool_offset_=src.pool_offset_;
    dst.quarantine_node_=nullptr;
    QuarantineNode *head=__atomic_load_n(&gQuarantineHead,__ATOMIC_RELAXED);
    do {node->next=head;} while(!__atomic_compare_exchange_n(&gQuarantineHead,&head,node,true,__ATOMIC_RELEASE,__ATOMIC_RELAXED));
    __atomic_fetch_add(&native_adreno_quarantined_bos,1u,__ATOMIC_RELAXED);
    src.descriptor_=nullptr;src.imported_=nullptr;src.surface_owner_=nullptr;
    src.read_only_=false;src.device_=false;src.live_import_=false;src.mapping_=nullptr;
    src.spans_=nullptr;src.bytes_=0;src.span_count_=0;src.span_capacity_=0;
    __atomic_store_n(&src.device_references_,0u,__ATOMIC_RELAXED);
    src.prepared_=false;src.quarantined_=false;src.write_combined_=false;src.pooled_=false;
    src.unzeroed_=false;src.system_=false;src.owned_=false;src.prepared_dir_=0;src.pool_offset_=0;
    return true;
}
uint32_t NativeAdrenoMemory::quarantinedCount()
{
    return __atomic_load_n(&native_adreno_quarantined_bos,__ATOMIC_RELAXED);
}
bool NativeAdrenoMemory::quarantinedContains(const OSObject *owner,const IOMemoryDescriptor *desc)
{
    for(QuarantineNode *n=__atomic_load_n(&gQuarantineHead,__ATOMIC_ACQUIRE);n;n=n->next) {
        if(!n->mem.quarantined_)continue;
        if(owner) {
            if(n->mem.surface_owner_==owner && n->mem.imported_==desc)return true;
        } else if(desc && n->mem.imported_==desc) {
            return true;
        }
    }
    return false;
}
IOReturn NativeAdrenoMemory::release()
{
    native_adreno_trace_stage=30;
    if(__atomic_load_n(&device_references_,__ATOMIC_ACQUIRE) || quarantined_)return kIOReturnBusy;
    if(write_combined_ && ((pooled_ && pool.write_combined) || system_))write_combined_=false;   /* pool keeps attr; system pages return to VM */
    if(write_combined_) {
        /* The pages go back to the VM cacheable, as they came. */
        const IOReturn status=NativeAdrenoSetPagesCacheMode(spans_,span_count_,false);
        if(status) {quarantined_=true;return status;}
        write_combined_=false;
    }
    if(imported_) {
        const uint64_t r0=memNowUs();
        if(prepared_) {
            const IOReturn status=surface_owner_
                ?completeSurfaceDesc(imported_,static_cast<IODirection>(prepared_dir_))
                :imported_->complete();
            if(status!=kIOReturnSuccess) {quarantined_=true;return status;}
            prepared_=false;
            prepared_dir_=0;
        }
        if(surface_owner_) {
#if defined(KERNEL)
            surface_owner_->release();
#endif
            surface_owner_=nullptr;
            imported_=nullptr;
        } else {
            imported_->release();imported_=nullptr;
        }
#ifdef KERNEL
        const uint64_t r1=memNowUs();
        if(r1>=r0)__atomic_fetch_add(&native_adreno_imp_stats[7],r1-r0,__ATOMIC_RELAXED);
#else
        (void)r0;
#endif
    }
    /* The presenter's descriptor of a device import was never retained or wired: only the spans go. */
    if(device_) {device_=false;prepared_=false;}
    if(live_import_) {live_import_=false;__atomic_fetch_sub(&liveImports,1u,__ATOMIC_RELAXED);}
    if(owned_) {noteOwned(spans_,span_count_,false);owned_=false;}
    if(descriptor_) {
        if(prepared_) {
            native_adreno_trace_stage=31;
            IOReturn status=descriptor_->complete();
            native_adreno_trace_stage=32;
            if(status!=kIOReturnSuccess) {quarantined_=true;return status;}
            prepared_=false;
        }
        native_adreno_trace_stage=33;
        descriptor_->release();descriptor_=nullptr;
        native_adreno_trace_stage=34;
    }
    if(system_) {noteDynBytes(-(int64_t)bytes_);system_=false;}
    if(pooled_) {poolGive(pool_offset_,bytes_);pooled_=false;prepared_=false;pool_offset_=0;unzeroed_=false;}
    if(spans_)IODeleteData(spans_,NativeAdrenoPhysicalSpan,span_capacity_);
    if(quarantine_node_) {recycleQuarantineNode(quarantine_node_);quarantine_node_=nullptr;}
    mapping_=nullptr;spans_=nullptr;bytes_=span_count_=span_capacity_=0;read_only_=false;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoMemory::holdForDevice()
{
    if(!backed() || !prepared_ || !span_count_ || quarantined_ || unzeroed_)return kIOReturnNotReady;
    uint32_t cur=__atomic_load_n(&device_references_,__ATOMIC_RELAXED);
    for(;;) {
        if(cur==UINT32_MAX)return kIOReturnNoResources;
        if(__atomic_compare_exchange_n(&device_references_,&cur,cur+1,true,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED))
            return kIOReturnSuccess;
    }
}
IOReturn NativeAdrenoMemory::retireAfterQuiescence()
{
    if(quarantined_)return kIOReturnNotReady;
    uint32_t cur=__atomic_load_n(&device_references_,__ATOMIC_RELAXED);
    for(;;) {
        if(!cur)return kIOReturnBadArgument;
        if(__atomic_compare_exchange_n(&device_references_,&cur,cur-1,true,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED))
            return kIOReturnSuccess;
    }
}
IOReturn NativeAdrenoMemory::publishForDevice(size_t offset,size_t bytes,bool writes,bool include_write_combined)
{
    if(!backed() || !prepared_ || quarantined_)return kIOReturnNotReady;
    if(!bytes || ((offset|bytes)&4095) || offset>bytes_ || bytes>bytes_-offset)return kIOReturnBadArgument;
    if(device_)return kIOReturnSuccess;   /* device memory (the scanout): no CPU cache holds it */
    if(imported_)return maintainImported(offset,bytes,writes?NativeAdrenoCleanInvalidate:NativeAdrenoClean);
    if(write_combined_)   /* no CPU mapping should cache these pages; if one does, reach its lines through the physical pages */
        return include_write_combined?maintainImported(offset,bytes,writes?NativeAdrenoCleanInvalidate:NativeAdrenoClean):kIOReturnSuccess;
    if(!mapping_)return maintainImported(offset,bytes,writes?NativeAdrenoCleanInvalidate:NativeAdrenoClean);
    return NativeAdrenoMaintainOwnedPages(static_cast<unsigned char *>(mapping_)+offset,bytes,
        writes?NativeAdrenoCleanInvalidate:NativeAdrenoClean);
}
IOReturn NativeAdrenoMemory::acquireDeviceWrites(size_t offset,size_t bytes)
{
    if(!backed() || !prepared_ || quarantined_)return kIOReturnNotReady;
    if(!bytes || ((offset|bytes)&4095) || offset>bytes_ || bytes>bytes_-offset)return kIOReturnBadArgument;
    if(device_)return kIOReturnSuccess;
    /* Imported pages may hold the owner's unrelated dirty lines next to the GPU's writes: clean as well as invalidate. */
    if(imported_)return maintainImported(offset,bytes,NativeAdrenoCleanInvalidate);
    if(write_combined_)return kIOReturnSuccess;
    if(!mapping_)return maintainImported(offset,bytes,NativeAdrenoInvalidate);
    return NativeAdrenoMaintainOwnedPages(static_cast<unsigned char *>(mapping_)+offset,bytes,NativeAdrenoInvalidate);
}
/* Imported pages have no kernel mapping here (and write-combined ones only a non-cacheable one); maintain each span's part of
 * [offset, offset+bytes) by physical address. */
IOReturn NativeAdrenoMemory::maintainImported(size_t offset,size_t bytes,NativeAdrenoCacheOperation op)
{
    for(size_t i=0;i<span_count_;++i) {
        const NativeAdrenoPhysicalSpan &span=spans_[i];
        const size_t begin=offset>span.offset?offset:span.offset;
        const size_t end=offset+bytes<span.offset+span.bytes?offset+bytes:span.offset+span.bytes;
        if(begin>=end)continue;
        const IOReturn status=NativeAdrenoMaintainPhysicalPages(span.physical+(begin-span.offset),end-begin,op);
        if(status)return status;
    }
    return kIOReturnSuccess;
}
