/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_OWNED_WORDS_H
#define NATIVE_ADRENO_OWNED_WORDS_H
#include <stddef.h>
#include <stdint.h>

/* The native ownership ledger has one bit per 4 KiB page in gPhysBase's
 * range, followed by the same low-4-GiB fallback range as ownedIndex().
 * Combine visits to the same adjacent bitmap word, including separate
 * physical spans. Each visit still covers exactly the input pages, not
 * holes in the backing. The callback can stop on its first match. No page
 * is added or removed from ownership by the batching itself. */
static constexpr uint64_t NativeAdrenoOwnedLowPages=UINT64_C(1)<<20;
template<class Span,class Visit>
static inline bool NativeAdrenoVisitOwnedWords(const Span *spans,size_t count,
    uint64_t phys_base,uint64_t phys_size,Visit visit)
{
    uint64_t pending_word=0,pending_mask=0;
    for(size_t i=0;i<count;++i) {
        uint64_t page=spans[i].physical;
        const uint64_t bytes=spans[i].bytes;
        if(!bytes || bytes>UINT64_MAX-page)continue;
        uint64_t pages=((bytes-1)>>12)+1;
        while(pages) {
            uint64_t index,available;
            if(page>=phys_base) {
                const uint64_t offset=page-phys_base;
                if(offset>=phys_size)break;
                index=offset>>12;
                available=((phys_size-1-offset)>>12)+1;
            } else if(page>>32) {
                /* A span crossing the unmapped low-bank/high-bank gap. */
                const uint64_t gap=((phys_base-1-page)>>12)+1;
                if(gap>=pages)break;
                page+=gap<<12;pages-=gap;
                continue;
            } else {
                const uint64_t end=phys_base<(UINT64_C(1)<<32)?phys_base:(UINT64_C(1)<<32);
                index=(phys_size>>12)+(page>>12);
                available=((end-1-page)>>12)+1;
            }
            /* Clip to the valid region, the span end and one bitmap word.
             * Shifts by 64 are undefined even when the resulting mask would
             * be full; handle that case explicitly. */
            const unsigned bit=unsigned(index&63);
            uint64_t step=64-bit;
            if(step>pages)step=pages;
            if(step>available)step=available;
            const uint64_t word=index>>6;
            const uint64_t mask=step==64?UINT64_MAX:((UINT64_C(1)<<step)-1)<<bit;
            if(pending_mask && pending_word!=word) {
                if(!visit(pending_word,pending_mask))return false;
                pending_mask=0;
            }
            pending_word=word;pending_mask|=mask;
            pages-=step;
            if(!pages)break;
            page+=step<<12;
        }
    }
    return !pending_mask || visit(pending_word,pending_mask);
}
#endif
