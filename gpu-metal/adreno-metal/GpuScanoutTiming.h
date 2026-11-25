// SPDX-License-Identifier: MIT
#pragma once

#include <stdint.h>
#include <time.h>
#include <TargetConditionals.h>
#include "../GopFramebuffer/NativeGOPFlipWire.h"

namespace gpupresent {

// metal2vulkan applies its Apple uptime clock to macOS only. The pinned iOS
// runtime uses CLOCK_MONOTONIC_RAW, whose origin can differ after sleep.
struct ClockOffset {
    int64_t low, high;
    bool valid;
};

inline ClockOffset scanoutClockOffset() {
#if TARGET_OS_OSX
    return {0, 0, true};
#else
    constexpr uint64_t maxSampleNs = 20000;
    const uint64_t before = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    const uint64_t runtime = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    const uint64_t after = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (!before || !runtime || after < before || after - before > maxSampleNs ||
        after > INT64_MAX || runtime > INT64_MAX) return {};
    return {(int64_t)before - (int64_t)runtime, (int64_t)after - (int64_t)runtime, true};
#endif
}

inline uint64_t runtimeToUptimeUs(uint64_t runtime, int64_t offset) {
    if (!runtime) return 0;
    const __int128 uptime = (__int128)runtime + offset;
    return uptime > 0 && uptime <= UINT64_MAX ? (uint64_t)uptime / 1000 : 0;
}

inline void recordGpuTiming(NGPFlipGpuTimingComplete &record, const uint64_t (&raw)[5],
                            ClockOffset before, ClockOffset after) {
    if (!before.valid || !after.valid) return;
    // Both brackets must admit one common offset. A sleep or a preempted
    // clock read makes the sample unavailable instead of shifting its times.
    const int64_t low = before.low > after.low ? before.low : after.low;
    const int64_t high = before.high < after.high ? before.high : after.high;
    if (low > high) return;
    const int64_t offset = low + (high - low) / 2;
    const uint64_t seen = runtimeToUptimeUs(raw[4], offset);
    if (!seen || seen < record.timed.encoded_us || seen > record.timed.waited_us) return;
    record.fence_seen_us = seen;
    const uint64_t submitBegin = runtimeToUptimeUs(raw[0], offset);
    const uint64_t submitEnd = runtimeToUptimeUs(raw[1], offset);
    if (!submitBegin || submitBegin < record.timed.encoded_us || submitEnd < submitBegin || submitEnd > seen)
        return;
    record.submit_begin_us = submitBegin;
    record.submit_end_us = submitEnd;
    const uint64_t gpuBegin = runtimeToUptimeUs(raw[2], offset);
    const uint64_t gpuEnd = runtimeToUptimeUs(raw[3], offset);
    if (gpuBegin >= submitBegin && gpuEnd >= gpuBegin && gpuEnd <= seen) {
        record.gpu_begin_us = gpuBegin;
        record.gpu_end_us = gpuEnd;
    }
}

}  // namespace gpupresent
