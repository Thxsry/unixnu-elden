// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stddef.h>

// A pageable BO starts with small span metadata and grows only when a real
// physical discontinuity is observed. Bound by the number of 4 KiB pages.
static constexpr size_t NativeAdrenoNextSpanCapacity(size_t current,size_t maximum) {
    if(current>=maximum)return 0;
    if(!current)return maximum<64?maximum:64;
    return current>maximum-current?maximum:current*2;
}
