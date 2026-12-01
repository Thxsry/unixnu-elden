// SPDX-License-Identifier: MIT
#include "TextureTransferLayout.h"
#include <cassert>

int main() {
    // The last row of ASTC blocks can end at the caller's allocation boundary.
    auto packed = textureTransferLayout(7, 9, 1, 32, 0, 16, 4, 4);
    auto padded = textureTransferLayout(7, 9, 1, 64, 0, 16, 4, 4);
    assert(packed && packed->length == 96);
    assert(padded && padded->length == 160);

    // bytesPerRow may be zero for a single block row.
    auto mip = textureTransferLayout(1, 1, 1, 0, std::nullopt, 16, 12, 10);
    assert(mip && mip->length == 16);

    // The convenience selector implies three padded block rows per image.
    auto volume = textureTransferLayout(7, 9, 3, 64, std::nullopt, 16, 4, 4);
    assert(volume && volume->imagePitch == 192 && volume->length == 544);
    auto strided = textureTransferLayout(7, 9, 3, 64, 256, 16, 4, 4);
    assert(strided && strided->imagePitch == 256 && strided->length == 672);

    // Overlapping explicitly pitched images still end at the last image's last block.
    auto overlapping = textureTransferLayout(7, 9, 3, 64, 64, 16, 4, 4);
    assert(overlapping && overlapping->length == 288);
    assert(!textureTransferLayout(7, 9, 1, 16, 0, 16, 4, 4));

    // BC1 has an eight-byte block. ASTC block width and height can differ.
    assert(textureTransferLayout(5, 5, 1, 16, 0, 8, 4, 4)->length == 32);
    assert(textureTransferLayout(11, 9, 1, 40, 0, 16, 10, 8)->length == 72);
    assert(textureTransferLayout(10, 2, 1, 64, 0, 0, 1, 1)->length == 128);
    assert(textureTransferLayout(0, 2, 1, UINT64_MAX, 0, 16, 4, 4)->length == 0);
    assert(!textureTransferLayout(UINT64_MAX, 1, 1, 1, 0, 16, 4, 4));
    assert(!textureTransferLayout(1, 9, 2, UINT64_MAX, std::nullopt, 16, 4, 4));
    assert(!textureTransferLayout(1, 4, 2, 16, UINT64_MAX, 16, 4, 4));
    assert(!textureTransferLayout(1, 4, 2, 16, PTRDIFF_MAX, 16, 4, 4));
}
