/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_MEMORY_TRACE_H
#define NATIVE_ADRENO_MEMORY_TRACE_H
#include <stdint.h>

/* Keep a separate allowance for the largest requests: a startup storm of
 * smaller allocations must not consume the evidence for a 192 MiB BO. A
 * budget is never replenished on a hot render path. Totals/maxima remain in
 * MEM-PHASE even when an individual sample is no longer logged. */
inline unsigned NativeAdrenoMemoryTraceClass(uint64_t bytes, uint64_t elapsed_us)
{
    if (bytes >= (160ull << 20)) return 3;
    if (bytes >= (64ull << 20)) return 2;
    return elapsed_us >= 20000u ? 1 : 0;
}

inline bool NativeAdrenoMemoryTraceTake(volatile uint32_t *used, uint32_t limit)
{
    uint32_t current = __atomic_load_n(used, __ATOMIC_RELAXED);
    while (current < limit) {
        if (__atomic_compare_exchange_n(used, &current, current + 1, true,
                __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return true;
    }
    return false;
}
#endif
