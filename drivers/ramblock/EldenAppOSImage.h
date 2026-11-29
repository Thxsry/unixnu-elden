// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef ELDEN_APPOS_IMAGE_H
#define ELDEN_APPOS_IMAGE_H

#include <stdint.h>

namespace elden_appos {

constexpr uint64_t imageBytes = 16 * 1024 * 1024;
constexpr uint64_t blockBytes = 4096;
constexpr uint64_t blockCount = imageBytes / blockBytes;
constexpr char volumeUUID[] = "3A8063C9-676F-44A3-B140-FE3C61DD90AE";

// Cryptex1,AppOS in the 24B156 restore BuildManifest.plist.
constexpr uint8_t imageSHA384[] = {
    0x41, 0x6d, 0xa4, 0x7d, 0x3b, 0xb0, 0x31, 0xf6,
    0x3c, 0x72, 0x70, 0x2a, 0x03, 0x8f, 0xb6, 0x6e,
    0xaf, 0x32, 0xaa, 0xad, 0x82, 0x56, 0x87, 0x66,
    0x27, 0x09, 0xb7, 0x73, 0x06, 0xf9, 0xe1, 0xeb,
    0xe3, 0xc4, 0x52, 0x3d, 0xe7, 0x0b, 0x27, 0x1c,
    0x2a, 0x8b, 0x65, 0x9b, 0x02, 0x84, 0x25, 0x99,
};

inline bool validImageRange(uint64_t base, uint64_t bytes, uint64_t start, uint64_t end)
{
    return bytes == imageBytes && !(base & (blockBytes - 1)) &&
        base >= start && base <= end && bytes <= end - base;
}

inline bool overlaps(uint64_t first, uint64_t firstBytes, uint64_t second, uint64_t secondBytes)
{
    if (!firstBytes || !secondBytes) {
        return false;
    }
    return first <= second ? second - first < firstBytes : first - second < secondBytes;
}

inline bool validRead(uint64_t block, uint64_t count, uint64_t bufferBytes)
{
    return count && block < blockCount && count <= blockCount - block &&
        count <= bufferBytes / blockBytes;
}

inline bool matchesImageDigest(const uint8_t (&digest)[sizeof(imageSHA384)])
{
    for (unsigned i = 0; i < sizeof(imageSHA384); ++i) {
        if (digest[i] != imageSHA384[i]) {
            return false;
        }
    }
    return true;
}

} // namespace elden_appos

#endif
