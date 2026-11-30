/* SPDX-License-Identifier: MIT */
#include "NativeAdrenoOwnedWords.h"
#include <assert.h>
#include <stdio.h>
#include <thread>
#include <vector>

struct Span {uint64_t physical,bytes;};
static constexpr uint64_t Page=4096;

/* Original scalar ownership indexing; compare the union of every bit and
 * never assume that unlike adjacent physical spans fill a whole word. */
static std::vector<uint64_t> oracle(const std::vector<Span> &spans,uint64_t base,uint64_t size)
{
    std::vector<uint64_t> result((size/Page+NativeAdrenoOwnedLowPages+63)/64);
    for(const Span &s:spans)for(uint64_t p=s.physical;p<s.physical+s.bytes;p+=Page) {
        uint64_t at;
        if(p>=base) {
            if(p-base>=size)continue;
            at=(p-base)/Page;
        } else {
            if(p>>32)continue;
            at=size/Page+p/Page;
        }
        result.at(at/64)|=UINT64_C(1)<<(at%64);
    }
    return result;
}
static size_t compare(const std::vector<Span> &spans,uint64_t base,uint64_t size)
{
    const auto expected=oracle(spans,base,size);
    std::vector<uint64_t> actual(expected.size());
    size_t calls=0;
    assert(NativeAdrenoVisitOwnedWords(spans.data(),spans.size(),base,size,[&](uint64_t word,uint64_t mask) {
        assert(mask);++calls;actual.at(word)|=mask;return true;
    }));
    assert(actual==expected);
    /* Exercise the query's exact match and early exit on a real shared bit,
     * not all bits of a word or holes between spans. */
    for(size_t n=0;n<expected.size();++n)if(expected[n]) {
        const uint64_t match=expected[n]&(~expected[n]+1);
        size_t visited=0;
        assert(!NativeAdrenoVisitOwnedWords(spans.data(),spans.size(),base,size,[&](uint64_t word,uint64_t mask) {
            ++visited;return word!=n || !(mask&match);
        }));
        assert(visited<=calls);
        break;
    }
    return calls;
}
static uint64_t randomWord(uint64_t &r)
{
    r^=r<<13;r^=r>>7;r^=r<<17;return r;
}
int main()
{
    const uint64_t base=UINT64_C(0x180000000),size=128*1024*1024;
    const uint64_t lowEnd=UINT64_C(1)<<32;
    assert(compare({},base,size)==0);
    assert(compare({{base,64*Page}},base,size)==1); // full word, no shift by 64
    assert(compare({{base+63*Page,2*Page}},base,size)==2);
    assert(compare({{base+63*Page,Page},{base+61*Page,Page},{base+61*Page,Page}},base,size)==1);
    assert(compare({{base+size,Page},{lowEnd,Page}},base,size)==0);
    compare({{0,Page},{lowEnd-Page,2*Page},{base-Page,2*Page},{base+size-Page,2*Page}},base,size);
    /* Skip a real gap, not the first valid page above it. */
    compare({{lowEnd-Page,base-lowEnd+2*Page}},base,size);
    compare({{base-2*Page,4*Page}},base+8,size-3);
    compare({{base-Page,Page+1},{base+size-Page,Page+1}},base,size);

    uint64_t rng=UINT64_C(0x743b8ae127c9f5d3);
    for(unsigned trial=0;trial<128;++trial) {
        const uint64_t bases[]={base,UINT64_C(0x90000000),base+8};
        const uint64_t start=bases[trial%3];
        const uint64_t ends[]={0,start,lowEnd,start+size};
        std::vector<Span> pages;
        for(unsigned i=0;i<96;++i) {
            uint64_t p=(ends[randomWord(rng)%4]&~(Page-1));
            const uint64_t delta=(randomWord(rng)%128)*Page;
            if(randomWord(rng)&1)p+=delta;
            else if(delta<=p)p-=delta;
            const uint64_t bytes=(randomWord(rng)%138)*Page;
            pages.push_back({p,bytes});
        }
        compare(pages,start,size-(trial%2));
    }

    /* Same atomic RMW used by the real allocator: two independent owners may
     * concurrently set/clear DIFFERENT bits in a shared word. No lost update
     * and no clearing adjacent ownership. Each thread's marker remains live
     * while its other bit is acquired/released. */
    uint64_t bits=0;
    const auto set=[&](const Span *spans,size_t count,bool owned) {
        assert(NativeAdrenoVisitOwnedWords(spans,count,base,size,[&](uint64_t word,uint64_t mask) {
            assert(word==0);
            if(owned)__atomic_fetch_or(&bits,mask,__ATOMIC_RELAXED);
            else __atomic_fetch_and(&bits,~mask,__ATOMIC_RELAXED);
            return true;
        }));
    };
    const auto owner=[&](uint64_t page) {
        const Span permanent{base+page*Page,Page},temporary{base+(page+2)*Page,Page};
        const Span both[]={permanent,temporary};
        const auto mask=UINT64_C(1)<<page;
        set(both,2,true);
        for(unsigned j=0;j<20000;++j) {
            set(&temporary,1,false);
            assert(__atomic_load_n(&bits,__ATOMIC_RELAXED)&mask);
            set(both,2,true);
        }
        set(&temporary,1,false);
    };
    std::thread a(owner,2),b(owner,3);a.join();b.join();
    assert(__atomic_load_n(&bits,__ATOMIC_RELAXED)==((UINT64_C(1)<<2)|(UINT64_C(1)<<3)));

    /* Deterministic operation counts, not wall-clock claims about the tablet. */
    const size_t dense=compare({{base,size}},base,size);
    std::vector<Span> scattered;
    for(uint64_t i=0;i<size/(2*Page);++i)scattered.push_back({base+i*2*Page,Page});
    const size_t sparse=compare(scattered,base,size);
    assert(dense==512 && sparse==512);
    printf("PASS: native owned-page word batching matches scalar oracle; 128 MiB contiguous 32768->%zu, ordered scattered 16384->%zu atomic visits\n",dense,sparse);
}
