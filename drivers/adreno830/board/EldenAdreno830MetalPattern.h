/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef ELDEN_ADRENO830_METAL_PATTERN_H
#define ELDEN_ADRENO830_METAL_PATTERN_H

#include <stdbool.h>
#include <stdint.h>

enum {
    EldenPatternWidth = 192,
    EldenPatternHeight = 64,
    EldenPatternPixels = EldenPatternWidth * EldenPatternHeight,
    EldenPatternBytes = EldenPatternPixels * sizeof(uint32_t),
};

#ifdef __cplusplus
extern "C" {
#endif
bool elden_a830_metal_fence_range(uint32_t *submitted, uint32_t *retired);
int elden_a830_metal_present_pattern(const uint32_t *pixels);
#ifdef __cplusplus
}
#endif
#endif
