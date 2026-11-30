// SPDX-License-Identifier: MIT
#pragma once
#include <chrono>
#include <cstddef>
#include <cstdint>

namespace TelemetryMarkerPacer {

// The original kernel table protocol is intentionally unchanged: one row
// marker and one IOServiceOpen progress marker for every two ASCII characters.
// Keep a whole row contiguous, then pace later rows, not individual characters.
constexpr size_t rowMarkers(size_t length) {
    return 1 + (length + 1) / 2;
}

// At most one row can burst. Count the completed row's calls against the next
// release, even when the sender ran late; never compensate by sending several
// rows at once. 1000 calls/s is a diagnostic transport budget, not a render or
// GPU frequency limit. The maximum 64 x 91-character snapshot fits in ~3 s.
constexpr uint64_t markersPerSecond = 1000;
constexpr std::chrono::microseconds cooldown(size_t markers) {
    return std::chrono::microseconds((markers * 1000000u + markersPerSecond - 1) / markersPerSecond);
}

template<class Mark>
size_t sendRow(unsigned row, const char *text, size_t length, Mark mark) {
    mark(0xC000u | row);
    for (size_t i = 0; i < length; i += 2) {
        const unsigned a = static_cast<unsigned char>(text[i]) & 0x7f;
        const unsigned b = i + 1 < length ? static_cast<unsigned char>(text[i + 1]) & 0x7f : 0;
        mark(0x8000u | (a << 7) | b);
    }
    return rowMarkers(length);
}

using Clock = std::chrono::steady_clock;
struct Pacer {
    Clock::time_point next{};
    void sent(Clock::time_point completed, size_t markers) {
        next = completed + cooldown(markers);
    }
};

// Preserve the established six-second telemetry cadence when the whole pass
// fits. If CPU scheduling or a system call stalled the pass, do not catch up
// immediately: even a slow pass gets an idle interval before the next sample.
inline Clock::time_point nextPass(Clock::time_point began, Clock::time_point finished) {
    const auto interval = std::chrono::seconds(6);
    if (finished < began + interval) {
        return began + interval;
    }
    return finished + interval;
}

} // namespace TelemetryMarkerPacer
