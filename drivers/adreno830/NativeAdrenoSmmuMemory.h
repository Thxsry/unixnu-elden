/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_SMMU_MEMORY_H
#define NATIVE_ADRENO_SMMU_MEMORY_H
#include "NativeAdrenoMemory.h"
#include "ArmSmmu4KLive.h"

/* On-demand 4 KiB page-table pages for one GPU or GMU address space (ArmSmmu4KTablePages):
 * no upfront 32 MiB contiguous pool is reserved; each L2/L3 table page is allocated from XNU
 * when a walk first needs it and returned to XNU on release(). A quarantined set keeps its
 * pages for good. All methods on one instance are serialized by its owning VM lock. */
extern "C" volatile uint32_t native_adreno_table_pages[4];   /* [0] live, [1] taken, [2] freed, [3] refused */

class NativeAdrenoTablePages final {
    struct Page {uint64_t physical;volatile uint64_t *mapping;IOBufferMemoryDescriptor *descriptor;};
    Page *pages_=nullptr;       /* sorted by physical address */
    const volatile uint64_t **by_mapping_=nullptr; /* sorted by mapping pointer for O(log N) contains() */
    size_t count_=0,capacity_=0;
    uint64_t limit_=0;          /* every page lies below 1 << output_bits */
    bool quarantined_=false;
    ArmSmmu4KTablePages provider_{};
    size_t lowerBound(uint64_t physical) const;
    size_t lowerBoundMapping(const volatile void *mapping) const;
    static int allocatePage(void *,uint64_t *,volatile uint64_t **);
    static volatile uint64_t *findPage(void *,uint64_t);
    static int overlapsPages(void *,uint64_t,uint64_t);
public:
    /* Wave 2 recycled 4 KiB page-table slab cache (up to 512 wired, pre-zeroed pages = 2 MiB max).
     * Enabled in kernel native_adreno_publish() so process VM create/teardown and BoMap L3 table
     * growth skip XNU IOBufferMemoryDescriptor wire/unwire churn. */
    static void enableTablePool(bool enable);
    static void drainTablePool();
    static void tablePoolStats(uint64_t out[3]); /* [0] hits, [1] misses, [2] resident */
    NativeAdrenoTablePages()=default;
    ~NativeAdrenoTablePages()=default;
    NativeAdrenoTablePages(const NativeAdrenoTablePages &)=delete;
    NativeAdrenoTablePages &operator=(const NativeAdrenoTablePages &)=delete;
    IOReturn begin(unsigned output_bits);
    const ArmSmmu4KTablePages *provider() const {return limit_?&provider_:nullptr;}
    bool contains(const volatile void *mapping) const;
    bool overlaps(uint64_t physical,uint64_t bytes) const;
    size_t pageCount() const {return count_;}
    uint64_t pagePhysical(size_t i) const {return i<count_?pages_[i].physical:0;}
    const volatile uint64_t *pageMapping(size_t i) const {return i<count_?pages_[i].mapping:nullptr;}
    void quarantine() {quarantined_=true;}
    bool quarantined() const {return quarantined_;}
    IOReturn release();
};

/* Prepare an INACTIVE empty native4K arena whose tables come on demand from `pages`:
 * allocates its zeroed root table page, prepares & audits the arena, publishes the root. */
IOReturn NativeAdrenoPrepareSmmuMemory(NativeAdrenoTablePages *,unsigned input_bits,
    unsigned output_bits,uint64_t iova,uint64_t bytes,unsigned upper_region,
    size_t leaf_budget,ArmSmmu4KLiveArena *,ArmSmmu4KLiveState *,ArmSmmu4KLiveVisibility *);
/* Bind the PoC clean publisher to an arena's on-demand table pages. */
IOReturn NativeAdrenoBindSmmuVisibility(NativeAdrenoTablePages *,ArmSmmu4KLiveVisibility *);
/* Bind the coherent table-walk publisher (dsb ishst only, proved by V4). */
IOReturn NativeAdrenoBindSmmuVisibilityCoherent(NativeAdrenoTablePages *,ArmSmmu4KLiveVisibility *);
/* One zeroed 4 KiB guard table page for CB0 TTBR1. */
IOReturn NativeAdrenoPrepareGuardTable(NativeAdrenoMemory *,unsigned output_bits);
#endif
