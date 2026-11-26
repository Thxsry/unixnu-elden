// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stdint.h>

// Stock 1 TB layout. LBAs are in 4096-byte units, and the upper bounds are exclusive.
constexpr uint64_t kEldenUserdataFirst = 5972392;
constexpr uint64_t kEldenUserdataEnd = 248838139;
constexpr uint64_t kEldenRootImageBytes = 16256073728ULL;
constexpr uint64_t kEldenDataFirst = 10017666;
constexpr uint64_t kEldenDataPages = 911ULL * 1024 * 1024 / 4;
constexpr uint64_t kEldenDataBitmapBlocks = (kEldenDataPages + 32767) / 32768;
constexpr uint64_t kEldenDataBlocks = kEldenDataPages + kEldenDataBitmapBlocks + 1;
static_assert(kEldenDataFirst + kEldenDataBlocks == kEldenUserdataEnd);
static_assert((kEldenDataFirst - kEldenUserdataFirst) * 4096 >= kEldenRootImageBytes + 4 * 1024 * 1024);

static inline bool eldenDataRegionMatches(uint64_t first, uint64_t blocks) {
  return first == kEldenDataFirst && blocks == kEldenDataBlocks;
}

static inline bool eldenDataWriteCommand(bool open, uint8_t lun, const uint8_t *cdb, unsigned length,
                                         unsigned direction, uint32_t bytes) {
  if (!open || lun || !cdb || length != 10) return false;
  if (cdb[0] == 0x35 && !direction && !bytes) {
    for (unsigned i = 1; i < length; ++i) if (cdb[i]) return false;
    return true;
  }
  if (cdb[0] != 0x2a || cdb[1] != 0x08 || cdb[6] || cdb[9] || direction != 1) return false;
  const uint64_t first = (uint64_t(cdb[2]) << 24) | (uint32_t(cdb[3]) << 16) | (uint32_t(cdb[4]) << 8) | cdb[5];
  const unsigned blocks = (unsigned(cdb[7]) << 8) | cdb[8];
  return blocks && bytes == blocks * 4096u && first >= kEldenDataFirst &&
         first < kEldenUserdataEnd && blocks <= kEldenUserdataEnd - first;
}
