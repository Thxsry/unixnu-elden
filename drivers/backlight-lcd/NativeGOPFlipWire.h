// SPDX-License-Identifier: BSD-2-Clause-Patent
// Versioned scanout handoff with a kernel-selected destination buffer.
#pragma once
#include "NativeGOPWire.h"

enum {
    NGP_METHOD_FLIP_MODE = 4,
    NGP_METHOD_WAIT_FLIP = 5,
    NGP_METHOD_COMPLETE_FLIP = 6,
    NGP_METHOD_WAIT_ORDERED_FLIP = 7,
    NGP_METHOD_QUEUED_FLIP = 8,
    NGP_FLIP_VERSION = 2,
    NGP_FLIP_MAX_SLOTS = 3,
    NGP_FLIP_MEMORY_BASE = 0x5344,
};

struct NGPFlipMode { NGPMode mode; uint64_t generation; uint32_t slots, reserved; };
struct NGPFlipWait { uint64_t timeout_ms, generation; };
struct NGPFlipSwap { NGPSwap frame; uint64_t generation; uint32_t slot, reserved; };
struct NGPFlipComplete { NGPComplete frame; uint64_t generation; uint32_t slot, reserved; };
// Acknowledges native submission. COMPLETE_FLIP carries the separate GPU fence result.
struct NGPFlipQueued { uint64_t sequence, generation; uint32_t slot, reserved; };

// Optional tail on COMPLETE_FLIP. Absolute CLOCK_UPTIME_RAW microseconds, or zero for an unreached stage.
struct NGPFlipTimedComplete {
    NGPFlipComplete complete;
    uint64_t received_us, source_begin_us, source_end_us, encoded_us, committed_us, waited_us;
};

// Optional runtime observations on the same completion. The submit end is the last batch's
// Vulkan submission call start or grouping boundary. All fields use CLOCK_UPTIME_RAW microseconds.
struct NGPFlipGpuTimingComplete {
    NGPFlipTimedComplete timed;
    uint64_t submit_begin_us, submit_end_us, gpu_begin_us, gpu_end_us, fence_seen_us;
};

static_assert(sizeof(NGPFlipMode) == 56 && sizeof(NGPFlipWait) == 16, "GOP flip negotiation ABI");
static_assert(sizeof(NGPFlipSwap) == 64 && sizeof(NGPFlipComplete) == 32, "GOP flip command ABI");
static_assert(sizeof(NGPFlipQueued) == 24, "GOP flip submission ABI");
static_assert(sizeof(NGPFlipTimedComplete) == 80, "GOP flip timing ABI");
static_assert(sizeof(NGPFlipGpuTimingComplete) == 120, "GOP flip GPU timing ABI");
