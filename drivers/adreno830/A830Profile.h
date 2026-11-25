/* SPDX-License-Identifier: MIT */
#ifndef A830_PROFILE_H
#define A830_PROFILE_H
#include <stdint.h>

/* Bring-up profile, boot-arg pagani-gpu-profile (Adreno830Start sets it before S1):
 *  - A830ProfileDesign (0): the design defaults derived from Linux/KGSL.
 *  - A830ProfileAnnibale (1): SM8750/Gunyah quirks + bring-up lite mode (HWCG/IFPC/full-RBBM/SMMU-IRQs disabled).
 *  - A830ProfileNative (2): SM8750/Gunyah quirks + full production features (HWCG, OOB_GPU clear for IFPC/slumber,
 *    full RBBM_INT_0_MASK, SMMU CB0/CB2 fault IRQs 710/712, perf counters, bicubic TABLE_0, GMEM save/restore).
 * Every module reads it at run time through adreno830_profile(); host tests set adreno830_profile_value. */
enum {A830ProfileDesign = 0, A830ProfileAnnibale = 1, A830ProfileNative = 2, A830ProfileCount = 3};

#ifdef __cplusplus
extern "C" {
#endif
/* Weak so that every translation unit may define it; the linker keeps one. */
__attribute__((weak)) volatile uint32_t adreno830_profile_value = A830ProfileAnnibale;
#ifdef __cplusplus
}
#endif

static inline uint32_t adreno830_profile(void)
{
    return adreno830_profile_value;
}
/* SM8750/Gunyah silicon & firmware quirks shared by Annibale (1) and Native (2). */
static inline int adreno830_sm8750_quirks(void)
{
    const uint32_t p = adreno830_profile();
    return p == A830ProfileAnnibale || p == A830ProfileNative;
}
/* Bring-up training wheels (HWCG off, OOB_GPU held, RBBM fence-only, SMMU IRQs off): Annibale (1) only. */
static inline int adreno830_bringup_lite(void)
{
    return adreno830_profile() == A830ProfileAnnibale;
}
/* Compatibility predicate: SM8750/Gunyah quirks (true for Annibale and Native). */
static inline int adreno830_annibale(void)
{
    return adreno830_sm8750_quirks();
}
#endif
