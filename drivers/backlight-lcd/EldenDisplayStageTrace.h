// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

#if defined(__clang__)
#define ELDEN_STAGE_COMPACT __attribute__((noinline,minsize))
#else
#define ELDEN_STAGE_COMPACT __attribute__((noinline))
#endif

// Optional observation only. A zero timestamp/token means not observed;
// swapIndexPlusOne links to the original ELDEN-SWAP index without treating
// index zero as missing. No addresses, guessed completions or ownership.
struct EldenDisplayStageRecord {
    uint64_t serial, swapIndexPlusOne;
    uint64_t validatedUs, kickUs, pollUs, hookUs, fenceWorkUs, fenceObservedUs;
    uint64_t flipUs, latchUs, retireBeginUs, retireEnterUs, retireReturnUs;
    uint64_t validatedSubmitted, validatedRetired, target, observeRetired, hookRetired;
    uint64_t flags;
};

enum : uint64_t {
    EldenStageValidatedFenceKnown = 1u << 0,
    EldenStageFenceTargetKnown = 1u << 1,
    EldenStageFenceObservationKnown = 1u << 2,
    EldenStageDirect = 1u << 3,
    EldenStageCopied = 1u << 4,
};

// Single work-loop writer, any console reader. Publish only a completed
// retirement record, with real timestamps. Each field is atomically copied
// and the publication generation is checked twice to avoid a torn record on
// wrap; no lock, allocation or printing in the writer. Reentrant retirement
// may publish a later validation first: record.serial retains its identity.
template<unsigned Capacity> struct EldenDisplayStageRing {
    static_assert(Capacity && (Capacity & (Capacity-1))==0, "power of two ring");
    static constexpr unsigned words = sizeof(EldenDisplayStageRecord)/sizeof(uint64_t);
    static_assert(sizeof(EldenDisplayStageRecord)==words*sizeof(uint64_t), "word record");
    struct Slot { uint64_t generation; uint64_t data[words]; };
    Slot slots[Capacity];
    uint64_t written;

    ELDEN_STAGE_COMPACT void publish(const EldenDisplayStageRecord &record) {
        const uint64_t n=__atomic_load_n(&written,__ATOMIC_RELAXED);
        Slot &slot=slots[n&(Capacity-1)];
        __atomic_store_n(&slot.generation,0ull,__ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_RELEASE);
        uint64_t copy[words];__builtin_memcpy(copy,&record,sizeof(record));
        for(unsigned i=0;i<words;++i)__atomic_store_n(&slot.data[i],copy[i],__ATOMIC_RELAXED);
        __atomic_store_n(&slot.generation,n+1,__ATOMIC_RELEASE);
        __atomic_store_n(&written,n+1,__ATOMIC_RELEASE);
    }
    uint64_t count() const {return __atomic_load_n(&written,__ATOMIC_ACQUIRE);}
    ELDEN_STAGE_COMPACT bool read(uint64_t n,EldenDisplayStageRecord *record) const {
        const Slot &slot=slots[n&(Capacity-1)];
        if(__atomic_load_n(&slot.generation,__ATOMIC_ACQUIRE)!=n+1)return false;
        uint64_t copy[words];
        for(unsigned i=0;i<words;++i)copy[i]=__atomic_load_n(&slot.data[i],__ATOMIC_RELAXED);
        // Do not allow reading new payload words to be reordered after the
        // final generation check on ARM.
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if(__atomic_load_n(&slot.generation,__ATOMIC_ACQUIRE)!=n+1)return false;
        __builtin_memcpy(record,copy,sizeof(*record));return true;
    }
};
