// SPDX-License-Identifier: MIT
#include "EncodeByteSnapshot.h"
#include <cassert>
#include <cstdlib>
#include <new>
#include <optional>
#include <type_traits>

// Count real C++ heap allocations in the test executable, not estimates of
// runtime performance. None of the assertions/sinks allocates a container.
static std::size_t allocations, liveAllocations;
static bool failNextAllocation;
void *operator new(std::size_t size) {
    if (failNextAllocation) {
        failNextAllocation = false;
        throw std::bad_alloc();
    }
    if (void *p = std::malloc(size ? size : 1)) {
        ++allocations;
        ++liveAllocations;
        return p;
    }
    throw std::bad_alloc();
}
void operator delete(void *p) noexcept { if (p) --liveAllocations; std::free(p); }
void operator delete(void *p, std::size_t) noexcept { if (p) --liveAllocations; std::free(p); }

template<std::size_t N> static void verifySnapshot() {
    std::array<std::uint8_t, N> original{}, expected{};
    for (std::size_t i = 0; i < N; ++i) original[i] = expected[i] = static_cast<std::uint8_t>(i * 17u + 3u);
    const auto before = allocations;
    // Exercise the actual capture dispatcher, move-only closure capture,
    // and the optional move used for traced EncodeBatch calls. The caller
    // overwrites its original bytes before the work gets executed.
    EncodeByteSnapshot::capture(original.data(), original.size(), [&](auto &&snap) {
        using Snapshot = std::decay_t<decltype(snap)>;
        static_assert(!std::is_copy_constructible_v<Snapshot>);
        static_assert(std::is_nothrow_move_constructible_v<Snapshot>);
        const auto stored = snap.data();
        auto delayed = [owned = std::move(snap), &expected, stored] {
            (void)stored;
            assert(owned.data());
            assert(std::memcmp(owned.data(), expected.data(), N) == 0);
            if constexpr (std::is_same_v<Snapshot, EncodeByteSnapshot::Heap>)
                assert(owned.data() == stored); // vector allocation transferred, not copied
        };
        std::optional<decltype(delayed)> queued(std::move(delayed));
        original.fill(0xff);
        (*queued)();
        queued.reset();
    });
    assert(allocations - before == (N <= EncodeByteSnapshot::inlineCapacity ? 0 : 1));
}

template<std::size_t N> static void verifyLegacyCount() {
    // The original setBytes implementation's vector plus [=] capture.
    std::array<std::uint8_t, N> source{};
    source.fill(0x33);
    const auto before = allocations;
    const std::vector<std::uint8_t> copy(source.begin(), source.end());
    auto delayed = [=] {
        assert(copy.size() == N && copy.front() == 0x33 && copy.back() == 0x33);
    };
    source.fill(0xff);
    delayed();
    assert(allocations - before == 2);
}

int main() {
    verifyLegacyCount<16>();
    verifyLegacyCount<4096>();
    for (unsigned i = 0; i < 10000; ++i) {
        verifySnapshot<1>();
        verifySnapshot<16>();
        verifySnapshot<128>();
        verifySnapshot<129>();
        verifySnapshot<4096>();
    }
    const auto before = allocations;
    std::uint8_t source = 5;
    for (auto length : {std::size_t(0), std::size_t(1), std::size_t(4096)})
        EncodeByteSnapshot::capture(nullptr, length, [](auto &&snap) { assert(!snap.data()); });
    EncodeByteSnapshot::capture(&source, 0, [](auto &&snap) { assert(!snap.data()); });
    assert(!EncodeByteSnapshot::immediateDeferredPointer(&source, 0));
    assert(!EncodeByteSnapshot::immediateDeferredPointer(nullptr, 4096));
    assert(EncodeByteSnapshot::immediateDeferredPointer(&source, 1) == &source);
    assert(allocations == before);

    // Heap allocation failure must not enqueue a partial binding, and an
    // exception while constructing its deferred closure releases the owned
    // snapshot exactly once. Existing native refusal handling is untouched.
    std::array<std::uint8_t, 4096> large{};
    const auto liveBefore = liveAllocations;
    bool called = false;
    failNextAllocation = true;
    try {
        EncodeByteSnapshot::capture(large.data(), large.size(), [&](auto &&) { called = true; });
        assert(false);
    } catch (const std::bad_alloc &) {}
    assert(!called && !failNextAllocation && liveAllocations == liveBefore);
    try {
        EncodeByteSnapshot::capture(large.data(), large.size(), [](auto &&snap) {
            auto pending = [owned = std::move(snap)] { assert(owned.data()); };
            pending();
            throw 17;
        });
        assert(false);
    } catch (int error) { assert(error == 17); }
    assert(liveAllocations == liveBefore);
}
