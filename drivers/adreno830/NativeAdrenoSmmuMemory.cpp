/* SPDX-License-Identifier: MIT */
#include "NativeAdrenoSmmuMemory.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <kern/task.h>
#include <string.h>

extern "C" {volatile uint32_t native_adreno_table_pages[4];}

namespace {
constexpr size_t kTablePoolCap = 512u; /* max 2 MiB recycled wired 4 KiB page-table pages */
struct RecycledTablePage {
    uint64_t physical;
    volatile uint64_t *mapping;
    IOBufferMemoryDescriptor *descriptor;
};
struct TablePool {
    uint32_t lock = 0;
    bool enabled = false;
    size_t count = 0;
    uint64_t hits = 0;
    uint64_t misses = 0;
    RecycledTablePage items[kTablePoolCap]{};
} gTablePool;

struct TablePoolGuard {
    uint32_t *lock;
    explicit TablePoolGuard(uint32_t *l) : lock(l) {
        while (__atomic_exchange_n(lock, 1u, __ATOMIC_ACQUIRE)) {
#if defined(__aarch64__)
            __asm__ volatile("yield" ::: "memory");
#endif
        }
    }
    ~TablePoolGuard() { __atomic_store_n(lock, 0u, __ATOMIC_RELEASE); }
    TablePoolGuard(const TablePoolGuard &) = delete;
    TablePoolGuard &operator=(const TablePoolGuard &) = delete;
};

bool tablePoolPop(uint64_t limit, RecycledTablePage *out)
{
    if (!__atomic_load_n(&gTablePool.enabled, __ATOMIC_ACQUIRE)) return false;
    TablePoolGuard guard(&gTablePool.lock);
    if (!gTablePool.enabled || !gTablePool.count) return false;
    for (size_t i = gTablePool.count; i-- > 0;) {
        if (gTablePool.items[i].physical < limit) {
            *out = gTablePool.items[i];
            gTablePool.items[i] = gTablePool.items[--gTablePool.count];
            ++gTablePool.hits;
            return true;
        }
    }
    return false;
}

bool tablePoolPush(const RecycledTablePage &item)
{
    if (!__atomic_load_n(&gTablePool.enabled, __ATOMIC_ACQUIRE)) return false;
    TablePoolGuard guard(&gTablePool.lock);
    if (!gTablePool.enabled || gTablePool.count >= kTablePoolCap) return false;
    gTablePool.items[gTablePool.count++] = item;
    return true;
}
}

void NativeAdrenoTablePages::enableTablePool(bool enable)
{
    TablePoolGuard guard(&gTablePool.lock);
    __atomic_store_n(&gTablePool.enabled, enable, __ATOMIC_RELEASE);
}

void NativeAdrenoTablePages::drainTablePool()
{
    for (;;) {
        RecycledTablePage item{};
        bool have = false;
        {
            TablePoolGuard guard(&gTablePool.lock);
            if (gTablePool.count) {
                item = gTablePool.items[--gTablePool.count];
                have = true;
            }
        }
        if (!have) break;
        if (item.descriptor) {
            (void)item.descriptor->complete();
            item.descriptor->release();
        }
    }
}

void NativeAdrenoTablePages::tablePoolStats(uint64_t out[3])
{
    if (!out) return;
    TablePoolGuard guard(&gTablePool.lock);
    out[0] = gTablePool.hits;
    out[1] = gTablePool.misses;
    out[2] = gTablePool.count;
}

size_t NativeAdrenoTablePages::lowerBound(uint64_t physical) const
{
    size_t low=0,high=count_;
    while(low<high) {
        const size_t mid=low+(high-low)/2;
        if(pages_[mid].physical<physical)low=mid+1;else high=mid;
    }
    return low;
}
size_t NativeAdrenoTablePages::lowerBoundMapping(const volatile void *mapping) const
{
    const uintptr_t key=reinterpret_cast<uintptr_t>(mapping);
    size_t low=0,high=count_;
    while(low<high) {
        const size_t mid=low+(high-low)/2;
        if(reinterpret_cast<uintptr_t>(by_mapping_[mid])<key)low=mid+1;else high=mid;
    }
    return low;
}
IOReturn NativeAdrenoTablePages::begin(unsigned output_bits)
{
    if(count_ || pages_ || by_mapping_ || quarantined_)return kIOReturnBusy;
    if(output_bits<32 || output_bits>48)return kIOReturnBadArgument;
    limit_=UINT64_C(1)<<output_bits;
    provider_={this,allocatePage,findPage,overlapsPages};
    return kIOReturnSuccess;
}
int NativeAdrenoTablePages::allocatePage(void *cookie,uint64_t *physical,volatile uint64_t **mapping)
{
    auto *self=static_cast<NativeAdrenoTablePages *>(cookie);
    if(!self || !physical || !mapping || !self->limit_ || self->quarantined_)return 1;
    if(self->count_==self->capacity_) {
        const size_t size=self->capacity_?self->capacity_*2:16;
        Page *made=IONewData(Page,size);
        const volatile uint64_t **made_map=made?IONewData(const volatile uint64_t *,size):nullptr;
        if(!made || !made_map) {
            if(made)IODeleteData(made,Page,size);
            if(made_map)IODeleteData(made_map,const volatile uint64_t *,size);
            __atomic_fetch_add(&native_adreno_table_pages[3],1u,__ATOMIC_RELAXED);
            return 1;
        }
        if(self->count_) {
            memcpy(made,self->pages_,sizeof(Page)*self->count_);
            memcpy(made_map,self->by_mapping_,sizeof(const volatile uint64_t *)*self->count_);
        }
        if(self->pages_)IODeleteData(self->pages_,Page,self->capacity_);
        if(self->by_mapping_)IODeleteData(self->by_mapping_,const volatile uint64_t *,self->capacity_);
        self->pages_=made;self->by_mapping_=made_map;self->capacity_=size;
    }
    RecycledTablePage recycled{};
    addr64_t at=0;
    void *virt=nullptr;
    IOBufferMemoryDescriptor *page=nullptr;
    if(tablePoolPop(self->limit_,&recycled)) {
        at=recycled.physical;
        virt=const_cast<uint64_t *>(recycled.mapping);
        page=recycled.descriptor;
        if(!at || (at&4095) || at>=self->limit_ || !virt || ((uintptr_t)virt&4095) || findPage(self,at)) {
            if(page) {(void)page->complete();page->release();}
            __atomic_fetch_add(&native_adreno_table_pages[3],1u,__ATOMIC_RELAXED);
            return 1;
        }
    } else {
        if(__atomic_load_n(&gTablePool.enabled,__ATOMIC_ACQUIRE))
            __atomic_fetch_add(&gTablePool.misses,1u,__ATOMIC_RELAXED);
        page=IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
            static_cast<IOOptionBits>(kIODirectionInOut)|static_cast<IOOptionBits>(kIOMemoryMapperNone)|kIOMemoryPhysicallyContiguous,
            4096,(self->limit_-1)&~UINT64_C(4095));
        if(!page) {__atomic_fetch_add(&native_adreno_table_pages[3],1u,__ATOMIC_RELAXED);return 1;}
        if(page->prepare()!=kIOReturnSuccess) {
            page->release();__atomic_fetch_add(&native_adreno_table_pages[3],1u,__ATOMIC_RELAXED);return 1;
        }
        IOByteCount length=0;
        at=page->getPhysicalSegment(0,&length,kIOMemoryMapperNone);
        virt=page->getBytesNoCopy();
        if(!at || (at&4095) || at>=self->limit_ || length<4096 || !virt || ((uintptr_t)virt&4095) || findPage(self,at)) {
            (void)page->complete();page->release();
            __atomic_fetch_add(&native_adreno_table_pages[3],1u,__ATOMIC_RELAXED);
            return 1;
        }
        memset(virt,0,4096);
    }
    const size_t i=self->lowerBound(at);
    if(i<self->count_)memmove(self->pages_+i+1,self->pages_+i,sizeof(Page)*(self->count_-i));
    self->pages_[i]={at,static_cast<volatile uint64_t *>(virt),page};
    const size_t mi=self->lowerBoundMapping(virt);
    if(mi<self->count_)memmove(self->by_mapping_+mi+1,self->by_mapping_+mi,sizeof(const volatile uint64_t *)*(self->count_-mi));
    self->by_mapping_[mi]=static_cast<const volatile uint64_t *>(virt);
    ++self->count_;
    __atomic_fetch_add(&native_adreno_table_pages[0],1u,__ATOMIC_RELAXED);
    __atomic_fetch_add(&native_adreno_table_pages[1],1u,__ATOMIC_RELAXED);
    *physical=at;*mapping=static_cast<volatile uint64_t *>(virt);
    return 0;
}
volatile uint64_t *NativeAdrenoTablePages::findPage(void *cookie,uint64_t physical)
{
    auto *self=static_cast<NativeAdrenoTablePages *>(cookie);
    if(!self)return nullptr;
    const size_t i=self->lowerBound(physical);
    return i<self->count_ && self->pages_[i].physical==physical?self->pages_[i].mapping:nullptr;
}
int NativeAdrenoTablePages::overlapsPages(void *cookie,uint64_t physical,uint64_t bytes)
{
    auto *self=static_cast<NativeAdrenoTablePages *>(cookie);
    return self && self->overlaps(physical,bytes);
}
bool NativeAdrenoTablePages::overlaps(uint64_t physical,uint64_t bytes) const
{
    if(!bytes || !count_ || physical>UINT64_MAX-bytes)return !!bytes && !!count_;
    const size_t i=lowerBound(physical>4095?physical-4095:0);
    return i<count_ && pages_[i].physical<physical+bytes;
}
bool NativeAdrenoTablePages::contains(const volatile void *mapping) const
{
    if(!count_ || !by_mapping_)return false;
    const size_t i=lowerBoundMapping(mapping);
    return i<count_ && by_mapping_[i]==mapping;
}
IOReturn NativeAdrenoTablePages::release()
{
    if(quarantined_)return kIOReturnBusy;
    const bool recycle=__atomic_load_n(&gTablePool.enabled,__ATOMIC_ACQUIRE);
    for(size_t i=0;i<count_;++i) {
        IOBufferMemoryDescriptor *page=pages_[i].descriptor;
        if(recycle && page && pages_[i].mapping) {
            memset(const_cast<uint64_t *>(pages_[i].mapping),0,4096);
            if(tablePoolPush({pages_[i].physical,pages_[i].mapping,page})) {
                pages_[i].descriptor=nullptr;
                __atomic_fetch_sub(&native_adreno_table_pages[0],1u,__ATOMIC_RELAXED);
                __atomic_fetch_add(&native_adreno_table_pages[2],1u,__ATOMIC_RELAXED);
                continue;
            }
        }
        if(page->complete()!=kIOReturnSuccess) {quarantined_=true;return kIOReturnIOError;}
        page->release();pages_[i].descriptor=nullptr;
        __atomic_fetch_sub(&native_adreno_table_pages[0],1u,__ATOMIC_RELAXED);
        __atomic_fetch_add(&native_adreno_table_pages[2],1u,__ATOMIC_RELAXED);
    }
    if(pages_)IODeleteData(pages_,Page,capacity_);
    if(by_mapping_)IODeleteData(by_mapping_,const volatile uint64_t *,capacity_);
    pages_=nullptr;by_mapping_=nullptr;count_=capacity_=0;limit_=0;provider_={};
    return kIOReturnSuccess;
}
static int publishTable(void *cookie,volatile uint64_t *page,size_t bytes)
{
    auto *pages=static_cast<NativeAdrenoTablePages *>(cookie);
    if(!pages || pages->quarantined() || !page || bytes!=4096 || ((uintptr_t)page&4095) || !pages->contains(page))return 1;
    return NativeAdrenoMaintainOwnedPages(const_cast<uint64_t *>(page),bytes,NativeAdrenoClean)==kIOReturnSuccess?0:1;
}
static int publishTableCoherent(void *cookie,volatile uint64_t *page,size_t bytes)
{
    auto *pages=static_cast<NativeAdrenoTablePages *>(cookie);
    if(!pages || pages->quarantined() || !page || bytes!=4096 || ((uintptr_t)page&4095))return 1;
    NativeAdrenoStoreBarrier();
    return 0;
}
static IOReturn bindVisibility(NativeAdrenoTablePages *pages,ArmSmmu4KLiveVisibility *visibility,
    int (*publish)(void *,volatile uint64_t *,size_t))
{
    if(!visibility)return kIOReturnBadArgument;*visibility={};
    if(!pages || pages->quarantined() || !pages->provider() || !pages->pageCount())return kIOReturnBadArgument;
    *visibility={pages,publish};return kIOReturnSuccess;
}
IOReturn NativeAdrenoBindSmmuVisibility(NativeAdrenoTablePages *pages,ArmSmmu4KLiveVisibility *visibility)
{return bindVisibility(pages,visibility,publishTable);}
IOReturn NativeAdrenoBindSmmuVisibilityCoherent(NativeAdrenoTablePages *pages,ArmSmmu4KLiveVisibility *visibility)
{return bindVisibility(pages,visibility,publishTableCoherent);}
IOReturn NativeAdrenoPrepareSmmuMemory(NativeAdrenoTablePages *pages,unsigned input_bits,
    unsigned output_bits,uint64_t iova,uint64_t bytes,unsigned upper,size_t budget,
    ArmSmmu4KLiveArena *arena,ArmSmmu4KLiveState *state,ArmSmmu4KLiveVisibility *visibility)
{
    if(!pages || !arena || !state || !visibility)return kIOReturnBadArgument;
    *visibility={};
    if(state->prepared || state->poisoned || pages->quarantined() || pages->pageCount())return kIOReturnBusy;
    IOReturn result=pages->begin(output_bits);
    if(result!=kIOReturnSuccess)return result;
    const ArmSmmu4KTablePages *provider=pages->provider();
    uint64_t root=0;volatile uint64_t *mapping=nullptr;
    if(provider->allocate(provider->cookie,&root,&mapping))return kIOReturnNoMemory;
    *arena={{input_bits,output_bits,root,budget},iova,bytes,upper,provider,nullptr,0};
    ArmSmmu4KStatus status=ArmSmmu4KLivePrepare(arena,state);
    if(status!=ArmSmmu4KSuccess)return status==ArmSmmu4KCapacity?kIOReturnNoResources:kIOReturnBadArgument;
    ArmSmmu4KLiveResult audit;
    status=ArmSmmu4KLiveAudit(arena,state,nullptr,0,&audit);
    if(status!=ArmSmmu4KSuccess) {state->poisoned=1;return kIOReturnIOError;}
    result=NativeAdrenoBindSmmuVisibility(pages,visibility);
    if(result==kIOReturnSuccess && visibility->publish_table_page(visibility->cookie,mapping,4096))result=kIOReturnIOError;
    if(result!=kIOReturnSuccess) {*visibility={};state->poisoned=1;}
    return result;
}
IOReturn NativeAdrenoPrepareGuardTable(NativeAdrenoMemory *memory,unsigned output_bits)
{
    if(!memory)return kIOReturnBadArgument;
    IOReturn status=memory->allocate(4096,output_bits,true,4096);
    if(status!=kIOReturnSuccess)return status;
    if(!memory->mapping() || memory->spanCount()!=1) {(void)memory->release();return kIOReturnUnsupported;}
    memset(memory->mapping(),0,4096);
    status=memory->publishForDevice(0,4096,false);
    if(status==kIOReturnSuccess)status=memory->holdForDevice();
    return status;
}
