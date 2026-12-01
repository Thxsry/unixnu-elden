// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
#include <stddef.h>

// Cache references can be dropped only for the exact entry observed by a
// background sweep. A lookup/touch or replacement invalidates its snapshot.
namespace ImportSweepPolicy {
constexpr bool sameRevision(uint64_t observed, uint64_t live) { return observed == live; }
constexpr bool expired(uint64_t now, uint64_t idleSince, uint64_t ttl) {
    return idleSince && now >= idleSince && now - idleSince >= ttl;
}
struct Limits { size_t entries; uint64_t bytes, ttlUs; };
constexpr Limits limits(bool renderServer) {
    return renderServer ? Limits{192,384ull<<20,30000000ull} : Limits{12,16ull<<20,3000000ull};
}
constexpr bool overLimit(Limits l,size_t entries,uint64_t bytes) {
    return entries > l.entries || bytes > l.bytes;
}
}
