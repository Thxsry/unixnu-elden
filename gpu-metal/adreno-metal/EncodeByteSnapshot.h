// SPDX-License-Identifier: MIT
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>

// Metal set*Bytes copies the caller's data before returning. The render
// server's deferred encoding must own that snapshot, but need not allocate
// twice (first a vector, then a copy of the vector into an encoder closure).
// This helper does not change the GPU call, its ordering or resource leases.
namespace EncodeByteSnapshot {
constexpr std::size_t inlineCapacity = 128;

class Inline {
    std::array<std::uint8_t, inlineCapacity> bytes_{};
    bool present_ = false;
public:
    Inline(const void *bytes, std::size_t length) noexcept
        : present_(bytes && length && length <= inlineCapacity) {
        if (present_) std::memcpy(bytes_.data(), bytes, length);
    }
    Inline(const Inline &) = delete;
    Inline &operator=(const Inline &) = delete;
    Inline(Inline &&) noexcept = default;
    Inline &operator=(Inline &&) noexcept = default;

    const void *data() const noexcept { return present_ ? bytes_.data() : nullptr; }
};

class Heap {
    std::vector<std::uint8_t> bytes_;
public:
    Heap(const void *bytes, std::size_t length) {
        if (bytes && length) {
            auto first = static_cast<const std::uint8_t *>(bytes);
            bytes_.assign(first, first + length);
        }
    }
    Heap(const Heap &) = delete;
    Heap &operator=(const Heap &) = delete;
    Heap(Heap &&) noexcept = default;
    Heap &operator=(Heap &&) noexcept = default;

    const void *data() const noexcept { return bytes_.empty() ? nullptr : bytes_.data(); }
};

// Invoke a caller-supplied encoder closure builder with the owning snapshot.
// No std::function or additional heap allocation is needed. A move-only
// snapshot makes accidental deep copying of the deferred closure a compile
// error. For a null or empty input the old deferred vector supplied nullptr
// to the runtime, even for a non-null pointer with length zero.
template<class Sink> void capture(const void *bytes, std::size_t length, Sink &&sink) {
    if (length <= inlineCapacity)
        std::forward<Sink>(sink)(Inline(bytes, length));
    else
        std::forward<Sink>(sink)(Heap(bytes, length));
}

// The runtime copies the bytes synchronously. An already-on-encode-thread
// call can therefore skip the staging snapshot altogether while preserving
// the old deferred path's null/empty pointer behavior.
inline const void *immediateDeferredPointer(const void *bytes, std::size_t length) noexcept {
    return length ? bytes : nullptr;
}
} // namespace EncodeByteSnapshot
