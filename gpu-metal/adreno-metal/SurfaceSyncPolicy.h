// SPDX-License-Identifier: MIT
#pragma once
#include <stdint.h>

// Process-local surface-producer GPU execution tracker for gating pipelined
// waitUntilScheduled (_kmdSurfaceSync) to light/normal (<= 20 ms) producers.
// Heavy surface producers (> 20 ms GPU execution on >= 2 of last 4 surface CBs
// within 500 ms, or passes attaching an msaaCapped texture) stay synchronous
// via _surfaceReady so RB1 heavy producers cannot pipeline extra frames ahead
// of GPU completion during rotation or gestures, while normal 8.5-16.6 ms app
// frames remain pipelined without degrading waitUntilScheduled into a full
// synchronous CPU nmb_command_buffer_wait() stall.
namespace SurfaceSyncPolicy {
constexpr uint32_t kWindowSamples = 4u;
constexpr uint64_t kHeavyExecUs = 20000ull;
constexpr uint64_t kIdleExpiryUs = 500000ull;

struct ProducerWindow {
    uint64_t execUs[kWindowSamples]{};
    uint64_t atUs[kWindowSamples]{};
    uint32_t head = 0;
    uint32_t count = 0;
    uint64_t lastSampleUs = 0;

    static constexpr bool expired(uint64_t now, uint64_t sampleAt) {
        return !sampleAt || now < sampleAt || (now - sampleAt) >= kIdleExpiryUs;
    }

    void record(uint64_t now, uint64_t exec) {
        if (lastSampleUs && now >= lastSampleUs && (now - lastSampleUs) >= kIdleExpiryUs) {
            head = 0;
            count = 0;
        }
        execUs[head] = exec;
        atUs[head] = now;
        head = (head + 1u) % kWindowSamples;
        if (count < kWindowSamples) ++count;
        lastSampleUs = now;
    }

    bool isHeavy(uint64_t now) const {
        if (!count || !lastSampleUs) return false;
        if (expired(now, lastSampleUs)) return false;
        // Fast-exit: 2 consecutive recent fast frames (<= 8.5 ms) re-enable pipelining.
        if (count >= 2u) {
            const uint32_t i1 = (head + kWindowSamples - 1u) % kWindowSamples;
            const uint32_t i2 = (head + kWindowSamples - 2u) % kWindowSamples;
            if (!expired(now, atUs[i1]) && !expired(now, atUs[i2]) &&
                execUs[i1] <= kHeavyExecUs && execUs[i2] <= kHeavyExecUs) {
                return false;
            }
        }
        uint32_t heavy = 0;
        for (uint32_t n = 0; n < count; ++n) {
            const uint32_t idx = (head + kWindowSamples - 1u - n) % kWindowSamples;
            if (expired(now, atUs[idx])) continue;
            if (execUs[idx] > kHeavyExecUs) ++heavy;
        }
        return heavy >= 2u;
    }
};
} // namespace SurfaceSyncPolicy
