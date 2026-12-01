/* SPDX-License-Identifier: MIT */
/* Real XNU memory adapter plus real table builder/auditor; IOKit peers only. */
#include "XnuMemoryFixture.h"
#include "NativeAdrenoSmmuMemory.h"
#include <cstdio>
#define CHECK(x) do {if(!(x)){std::fprintf(stderr,"line %d: %s\n",__LINE__,#x);std::exit(1);}}while(0)
IOReturn NativeAdrenoQueryCpu4K(NativeAdrenoCpuState *out)
{CHECK(out);*out={};return kIOReturnSuccess;}
IOReturn NativeAdrenoMaintainOwnedPages(void *mapping,size_t bytes,NativeAdrenoCacheOperation op)
{
    CHECK(mapping && bytes && !(((uintptr_t)mapping|bytes)&4095));
    CHECK(op==NativeAdrenoClean);++fixture.cache_calls;
    return fixture.cache_calls==fixture.cache_fail_call?kIOReturnIOError:kIOReturnSuccess;
}
static unsigned tableLookups;
static const ArmSmmu4KTablePages *originalProvider;

static volatile uint64_t *countLookup(void *cookie,uint64_t physical)
{
    ++tableLookups;
    return originalProvider->find(cookie,physical);
}

static void scatteredGalleryMapping(unsigned upper)
{
    constexpr size_t pages=24576;   // A 96 MiB BO in single-page physical spans.
    fixture=MemoryFixture{};
    NativeAdrenoTablePages tables;
    ArmSmmu4KLiveArena arena{};
    ArmSmmu4KLiveState state{};
    ArmSmmu4KLiveVisibility visibility{};
    const uint64_t base=(upper?UINT64_C(0xffff000000000000):0)+0x1ff000;
    CHECK(!NativeAdrenoPrepareSmmuMemory(&tables,48,40,base,pages*4096,upper,pages,&arena,&state,&visibility));

    originalProvider=tables.provider();
    auto counted=*originalProvider;
    counted.find=countLookup;
    arena.pages=&counted;
    ArmSmmu4KLiveRegion view={&arena,&state,nullptr,0};
    ArmSmmu4KContextConfig context{};
    if(upper) {context.upper=&arena.config;context.upper_tables=&state.tables;}
    else {context.lower=&arena.config;context.lower_tables=&state.tables;}
    // The VM records an already-verified context before mapping client BOs.
    state.generation=1;
    state.context_offset=0x20000;
    std::vector<ArmSmmu4KRange> changes(pages);
    for(size_t i=0;i<pages;++i)
        changes[i]={base+i*4096,UINT64_C(0x180000000)+(pages-i)*8192,4096,3,0,2};
    ArmSmmu4KLiveResult result{};
    tableLookups=0;
    CHECK(!ArmSmmu4KLiveMapContextBatchExclusive(nullptr,0,&context,upper?nullptr:&view,upper?&view:nullptr,
                                                 upper,&visibility,changes.data(),pages,4,&result));
    // Empty-path validation still visits every span, but the link phase
    // should add work proportional to distinct 2 MiB blocks.
    CHECK(tableLookups<2*pages);
    CHECK(result.complete && state.tables.leaf_pages==pages);
    for(size_t i=0;i<pages;++i) {
        const uint64_t va=changes[i].iova;
        volatile uint64_t *table=originalProvider->find(counted.cookie,arena.config.table_physical);
        for(unsigned shift:{39u,30u,21u}) {
            const uint64_t physical=table[(va>>shift)&511]&UINT64_C(0x0000fffffffff000);
            table=originalProvider->find(counted.cookie,physical);
            CHECK(table);
        }
        const auto slot=(va>>12)&511;
        CHECK((table[slot]&UINT64_C(0x0000fffffffff000))==changes[i].physical);
    }
    CHECK(!tables.release() && fixture.live.empty() && fixture.metadata.empty());
}

int main()
{
    scatteredGalleryMapping(0);
    scatteredGalleryMapping(1);
    unsigned profiles=0;
    for(unsigned bits=32;bits<=48;++bits)for(unsigned upper=0;upper<2;++upper) {
        fixture=MemoryFixture{};
        NativeAdrenoTablePages tables;ArmSmmu4KLiveArena arena;ArmSmmu4KLiveState state{};
        ArmSmmu4KLiveVisibility visibility;
        uint64_t va=(upper?UINT64_MAX-(UINT64_C(1)<<bits)+1:0)+0x1ff000;
        CHECK(NativeAdrenoPrepareSmmuMemory(&tables,bits,40,va,8192,upper,16,&arena,&state,&visibility)==kIOReturnSuccess);
        CHECK(tables.pageCount()==1 && arena.config.table_physical==tables.pagePhysical(0) && arena.pages==tables.provider());
        CHECK(state.prepared && !state.poisoned && fixture.prepared==1 && fixture.cache_calls==1);
        auto *root=arena.pages->find(arena.pages->cookie,arena.config.table_physical);
        CHECK(root && root==tables.pageMapping(0));
        CHECK(arena.pages->overlaps(arena.pages->cookie,arena.config.table_physical,4096));
        CHECK(!arena.pages->find(arena.pages->cookie,arena.config.table_physical+4096));
        ArmSmmu4KLiveResult audit;
        CHECK(ArmSmmu4KLiveAudit(&arena,&state,nullptr,0,&audit)==ArmSmmu4KSuccess);
        CHECK(!visibility.publish_table_page(visibility.cookie,root,4096));
        /* Use an independently allocated aligned page for the non-owned test,
         * not undefined pointer arithmetic beyond the root allocation. */
        alignas(4096) uint64_t other[512]={};
        CHECK(visibility.publish_table_page(visibility.cookie,other,4096));
        CHECK(visibility.publish_table_page(visibility.cookie,root,8192));
        CHECK(visibility.publish_table_page(visibility.cookie,root+1,4096));
        /* Native table pages grow on demand; the inactive context never
         * enabled a DMA walker and can release its complete provider. */
        uint64_t physical=0;volatile uint64_t *mapping=nullptr;
        CHECK(!arena.pages->allocate(arena.pages->cookie,&physical,&mapping));
        CHECK(tables.pageCount()==2 && physical!=arena.config.table_physical && mapping!=root);
        CHECK(arena.pages->find(arena.pages->cookie,physical)==mapping);
        CHECK(!visibility.publish_table_page(visibility.cookie,mapping,4096));
        CHECK(tables.release()==kIOReturnSuccess && fixture.completed==2 && fixture.released==2);
        CHECK(fixture.live.empty() && fixture.metadata.empty());++profiles;
    }
    unsigned refusals=0;
    for(unsigned failure=0;failure<4;++failure) {
        fixture=MemoryFixture{};
        NativeAdrenoTablePages tables;ArmSmmu4KLiveArena arena;ArmSmmu4KLiveState state{};
        ArmSmmu4KLiveVisibility visibility;
        // One-page table provider rejects a bad physical descriptor. The old
        // contiguous-pool scatter failure no longer exists for tables.
        if(failure==0)fixture.next_physical=0;
        if(failure==2)fixture.cache_fail_call=1;
        if(failure==3) {
            CHECK(tables.begin(40)==kIOReturnSuccess);
            uint64_t physical=0;volatile uint64_t *mapping=nullptr;
            CHECK(!tables.provider()->allocate(tables.provider()->cookie,&physical,&mapping));
        }
        IOReturn expected=failure==0?kIOReturnNoMemory:failure==1?kIOReturnBadArgument:
            failure==2?kIOReturnIOError:kIOReturnBusy;
        const IOReturn status=NativeAdrenoPrepareSmmuMemory(&tables,48,40,0xffff0000001ff000,8192,1,failure==1?1:16,&arena,&state,&visibility);
        if(status!=expected)std::fprintf(stderr,"failure control %u: expected %d, got %d\n",failure,expected,status);
        CHECK(status==expected);
        CHECK(!visibility.publish_table_page && state.poisoned==(failure==2));
        CHECK(tables.release()==kIOReturnSuccess && fixture.live.empty() && fixture.metadata.empty());++refusals;
    }
    /* M10: the coherent-walk publisher orders stores only (no clean); the TTBR1 guard page is zeroed, cleaned, held. */
    unsigned m10=0;
    {
        fixture=MemoryFixture{};
        NativeAdrenoTablePages tables;ArmSmmu4KLiveArena arena;ArmSmmu4KLiveState state{};ArmSmmu4KLiveVisibility visibility,coherent;
        CHECK(NativeAdrenoBindSmmuVisibilityCoherent(&tables,&coherent)==kIOReturnBadArgument && !coherent.publish_table_page);
        CHECK(NativeAdrenoPrepareSmmuMemory(&tables,32,40,0x1ff000,8192,0,16,&arena,&state,&visibility)==kIOReturnSuccess);
        CHECK(NativeAdrenoBindSmmuVisibilityCoherent(&tables,&coherent)==kIOReturnSuccess && coherent.cookie==&tables);
        auto *root=arena.pages->find(arena.pages->cookie,arena.config.table_physical);
        const unsigned calls=fixture.cache_calls;
        CHECK(!coherent.publish_table_page(coherent.cookie,root,4096) && fixture.cache_calls==calls);
        CHECK(coherent.publish_table_page(coherent.cookie,root+1,4096) && coherent.publish_table_page(coherent.cookie,root,8192));
        CHECK(!visibility.publish_table_page(visibility.cookie,root,4096) && fixture.cache_calls==calls+1);
        CHECK(tables.release()==kIOReturnSuccess);++m10;
        NativeAdrenoMemory guard;
        CHECK(NativeAdrenoPrepareGuardTable(nullptr,36)==kIOReturnBadArgument);
        CHECK(NativeAdrenoPrepareGuardTable(&guard,36)==kIOReturnSuccess && guard.bytes()==4096 && guard.deviceReferences()==1);
        for(unsigned i=0;i<512;++i)CHECK(!static_cast<volatile uint64_t *>(guard.mapping())[i]);
        CHECK(fixture.cache_calls==calls+3 && guard.spans()[0].physical+4096<=(UINT64_C(1)<<36));
        CHECK(NativeAdrenoPrepareGuardTable(&guard,36)==kIOReturnBusy);
        CHECK(guard.retireAfterQuiescence()==kIOReturnSuccess && guard.release()==kIOReturnSuccess);++m10;
        CHECK(fixture.live.empty() && fixture.metadata.empty());
    }
    std::printf("PASS: %u M10 coherent-walk publisher and TTBR1 guard-page controls\n",m10);
    std::printf("PASS: %u native allocator/table-pool bindings and %u capacity/scatter/publication/ownership refusals; no hardware context enabled\n",profiles,refusals);
}
/* Physical-page maintenance (imported BOs): record it; no host page is touched. */
/* Host double: the page attribute change of user BOs has no host equivalent (no host page is touched). */
IOReturn NativeAdrenoSetPagesCacheMode(const NativeAdrenoPhysicalSpan *spans,size_t count,bool){return spans && count?kIOReturnSuccess:kIOReturnBadArgument;}
IOReturn NativeAdrenoReassertWriteCombined(const NativeAdrenoPhysicalSpan *spans,size_t count,uint32_t *reset)
{return spans && count && reset?kIOReturnSuccess:kIOReturnBadArgument;}
IOReturn NativeAdrenoMaintainPhysicalPages(uint64_t physical,size_t bytes,NativeAdrenoCacheOperation op)
{
    if(!physical || !bytes || ((physical|bytes)&4095) || op>NativeAdrenoInvalidate)std::abort();
    ++fixture.physical_calls;fixture.physical_bytes+=bytes;return kIOReturnSuccess;
}
