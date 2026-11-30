// SPDX-License-Identifier: MIT
#include "../TelemetryMarkerPacer.h"
#include <cassert>
#include <chrono>
#include <string>
#include <vector>

using namespace TelemetryMarkerPacer;
using namespace std::chrono;

int main() {
    static_assert(rowMarkers(0) == 1);
    static_assert(rowMarkers(1) == 2);
    static_assert(rowMarkers(2) == 2);
    static_assert(rowMarkers(91) == 47);
    static_assert(cooldown(47) == milliseconds(47));

    // Every character pair and row clear remains an identical marker.
    auto verify = [](unsigned row, const std::string &line) {
        std::vector<uint32_t> marks;
        const auto sent = sendRow(row, line.c_str(), line.size(), [&](uint32_t value) {marks.push_back(value);});
        assert(sent == marks.size());
        assert(marks.size() == rowMarkers(line.size()));
        assert(marks[0] == (0xC000u | row));
        std::string recovered;
        for (size_t i = 1; i < marks.size(); ++i) {
            assert(marks[i] >= 0x8000 && marks[i] < 0xC000);
            const auto a = char((marks[i] >> 7) & 0x7f);
            const auto b = char(marks[i] & 0x7f);
            if (a) recovered += a;
            if (b) recovered += b;
        }
        assert(recovered == line);
    };
    verify(0, "");
    verify(1, "hello");
    verify(2, "even");
    verify(63, std::string(91, 'z'));

    // End-to-end worst case: old transport bursts 3008 IOServiceOpen RPCs.
    // The paced transport allows a maximum of 47 consecutive marks per
    // row, with ~3 s between first and last row. The pass still fits at 6 s.
    Pacer pacer;
    Clock::time_point begin{}, now{};
    size_t total = 0;
    for (unsigned row = 0; row < 64; ++row) {
        now = pacer.next;
        // Simulate row transport taking 2 ms. Even delayed calls do not borrow
        // throughput from previous time slots.
        now += milliseconds(2);
        total += rowMarkers(91);
        pacer.sent(now, rowMarkers(91));
    }
    assert(total == 3008);
    assert(now - begin > seconds(3) && now - begin < seconds(4));
    assert(nextPass(begin, now) == begin + seconds(6));

    const auto delayed = begin + seconds(8);
    pacer.sent(delayed, 47);
    assert(pacer.next == delayed + milliseconds(47));
    assert(nextPass(begin, delayed) == delayed + seconds(6));
}
