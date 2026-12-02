#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host ASan+UBSan (and TSan) unit test for EldenTouchProbe's 4-entry lock-free SPSC IrqTimestampRing.

Extracts the real struct IrqTimestampRing directly from EldenTouchProbe.cpp and verifies:
  1. Empty pop / pending semantics
  2. Exact 4-entry FIFO capacity and non-corrupting overflow drop counting
  3. 32-bit unsigned index wrap-around across UINT32_MAX -> 0
  4. Consumer-side drain() safety (advances head without touching producer-owned tail)
  5. 500,000-event concurrent SPSC producer/consumer stress test (strict monotonicity, zero corruption)
"""
from pathlib import Path
import os
import subprocess
import sys
import tempfile

def locate_source():
    if len(sys.argv) > 1:
        return Path(sys.argv[1])
    here = Path(__file__).resolve().parent
    for cand in (
        here / 'EldenTouchProbe.cpp',
        here.parent / '.24b156-home-direct.v3/board/package/EldenTouchProbe.cpp',
    ):
        if cand.is_file():
            return cand
    raise SystemExit('Could not locate EldenTouchProbe.cpp; pass its path as argv[1]')

source = locate_source()
text = source.read_text()
start = text.index('    struct IrqTimestampRing {')
end = text.index('    };\n', start) + len('    };\n')
ring_src = text[start:end]

harness = r'''
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <vector>

#include "ring.inc"

int main() {
    // 1. Empty state
    {
        IrqTimestampRing r{};
        uint64_t ts = 0xdeadbeefull;
        assert(!r.pending());
        assert(!r.pop(&ts) && ts == 0xdeadbeefull);
        assert(r.droppedCount() == 0u);
        std::puts("  [1/5] PASS: Empty state & non-mutating pop");
    }

    // 2. Exact 4-entry capacity, FIFO order, and non-corrupting overflow drops
    {
        IrqTimestampRing r{};
        assert(r.push(1001ull));
        assert(r.push(2002ull));
        assert(r.push(3003ull));
        assert(r.push(4004ull));
        assert(r.pending());
        assert(r.droppedCount() == 0u);

        // 5th & 6th pushes must fail, increment droppedCount, and leave entries 0..3 untouched!
        assert(!r.push(5005ull));
        assert(!r.push(6006ull));
        assert(r.droppedCount() == 2u);

        uint64_t v = 0;
        assert(r.pop(&v) && v == 1001ull);
        assert(r.pop(&v) && v == 2002ull);
        // Push two more while half-full (wrap index around kCap=4)
        assert(r.push(7007ull));
        assert(r.push(8008ull));
        assert(!r.push(9009ull));
        assert(r.droppedCount() == 3u);

        assert(r.pop(&v) && v == 3003ull);
        assert(r.pop(&v) && v == 4004ull);
        assert(r.pop(&v) && v == 7007ull);
        assert(r.pop(&v) && v == 8008ull);
        assert(!r.pending());
        assert(!r.pop(&v));
        std::puts("  [2/5] PASS: 4-entry FIFO capacity & overflow drop preservation");
    }

    // 3. 32-bit unsigned index wrap-around across UINT32_MAX -> 0
    {
        IrqTimestampRing r{};
        r.head = UINT32_MAX - 1u;
        r.tail = UINT32_MAX - 1u;
        assert(!r.pending());
        for (uint64_t i = 1; i <= 4; ++i) assert(r.push(i * 100ull));
        assert(r.tail == 2u); // Wrapped cleanly past UINT32_MAX!
        assert(!r.push(999ull));
        assert(r.droppedCount() == 1u);
        for (uint64_t i = 1; i <= 4; ++i) {
            uint64_t v = 0;
            assert(r.pop(&v) && v == i * 100ull);
        }
        assert(!r.pending() && r.head == 2u && r.tail == 2u);
        // Continue pushing/popping after wrap
        for (uint64_t i = 0; i < 64; ++i) {
            assert(r.push(10000ull + i));
            uint64_t v = 0;
            assert(r.pop(&v) && v == 10000ull + i);
        }
        std::puts("  [3/5] PASS: 32-bit head/tail wrap-around across UINT32_MAX");
    }

    // 4. Consumer-side drain() advances head cleanly without clobbering producer tail
    {
        IrqTimestampRing r{};
        assert(r.push(11ull));
        assert(r.push(22ull));
        assert(r.push(33ull));
        const uint32_t savedTail = r.tail;
        r.drain();
        assert(!r.pending());
        assert(r.tail == savedTail && r.head == savedTail);
        assert(r.push(44ull));
        uint64_t v = 0;
        assert(r.pop(&v) && v == 44ull);
        assert(!r.pending());
        std::puts("  [4/5] PASS: Lock-free consumer drain() semantics");
    }

    // 5. Concurrent SPSC producer/consumer stress test (500,000 events)
    {
        IrqTimestampRing r{};
        static constexpr uint64_t kTotal = 500000ull;
        std::atomic<bool> done{false};
        uint64_t pushed = 0, popped = 0;

        std::thread producer([&]() {
            for (uint64_t seq = 1; seq <= kTotal; ++seq) {
                // Encode checksum in upper bits so any torn read / corruption fails immediately.
                const uint64_t val = (seq ^ 0x5a5a5a5au) << 32 | seq;
                if (r.push(val)) ++pushed;
                if ((seq & 15u) == 0u) std::this_thread::yield();
            }
            done.store(true, std::memory_order_release);
        });

        std::thread consumer([&]() {
            uint64_t lastSeq = 0;
            uint64_t val = 0;
            while (!done.load(std::memory_order_acquire) || r.pending()) {
                if (r.pop(&val)) {
                    const uint64_t seq = val & 0xffffffffull;
                    const uint64_t chk = val >> 32;
                    assert(chk == (seq ^ 0x5a5a5a5au)); // Zero torn reads!
                    assert(seq > lastSeq);              // Strictly monotonic FIFO!
                    lastSeq = seq;
                    ++popped;
                }
            }
        });

        producer.join();
        consumer.join();
        assert(pushed + r.droppedCount() == kTotal);
        assert(popped == pushed);
        assert(!r.pending());
        std::printf("  [5/5] PASS: Concurrent SPSC stress (%llu total = %llu delivered + %u dropped, 0 torn reads)\n",
                    (unsigned long long)kTotal, (unsigned long long)popped, r.droppedCount());
    }

    std::puts("PASS: All 5 Touch 4-entry lock-free SPSC IrqTimestampRing tests passed!");
    return 0;
}
'''

with tempfile.TemporaryDirectory(prefix='touch-irq-ring-') as directory:
    root = Path(directory)
    (root / 'ring.inc').write_text(ring_src)
    (root / 'test.cpp').write_text(harness)
    cxx = os.environ.get('CXX', 'c++')
    print('--- Running under ASan + UBSan ---')
    subprocess.run([cxx, '-std=c++17', '-O2', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
                    str(root / 'test.cpp'), '-o', str(root / 'test-asan')], check=True)
    subprocess.run([str(root / 'test-asan')], check=True)
    print('--- Running under TSan (ThreadSanitizer) ---')
    subprocess.run([cxx, '-std=c++17', '-O2', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=thread', '-fno-omit-frame-pointer',
                    str(root / 'test.cpp'), '-o', str(root / 'test-tsan')], check=True)
    subprocess.run([str(root / 'test-tsan')], check=True)
