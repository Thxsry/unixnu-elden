// SPDX-License-Identifier: MIT
#pragma once
#include <cstddef>
#include <cstdint>
#include <optional>

struct TextureTransferLayout {
    uint64_t imagePitch;
    uint64_t length;
};

// The Rust bridge borrows a slice ending at the last accessible byte. Block-compressed
// textures expose rows of whole blocks, even when a mip is smaller than a block.
inline std::optional<TextureTransferLayout>
textureTransferLayout(uint64_t width, uint64_t height, uint64_t depth,
                      uint64_t rowPitch, std::optional<uint64_t> imagePitch,
                      uint64_t blockBytes, uint64_t blockWidth, uint64_t blockHeight) {
    if (!width || !height || !depth)
        return TextureTransferLayout{imagePitch.value_or(0), 0};

    uint64_t rows = height;
    uint64_t lastRow = rowPitch;
    if (blockBytes) {
        rows = 1 + (height - 1) / blockHeight;
        const uint64_t across = 1 + (width - 1) / blockWidth;
        if (__builtin_mul_overflow(across, blockBytes, &lastRow))
            return std::nullopt;
        // A nonzero pitch shorter than a block row cannot describe that row.
        if (rowPitch && rowPitch < lastRow)
            return std::nullopt;
    }

    uint64_t image = imagePitch.value_or(0);
    if (!imagePitch && depth > 1 && __builtin_mul_overflow(rows, rowPitch, &image))
        return std::nullopt;

    uint64_t precedingImages, precedingRows, length;
    if (__builtin_mul_overflow(depth - 1, image, &precedingImages) ||
        __builtin_mul_overflow(rows - 1, rowPitch, &precedingRows) ||
        __builtin_add_overflow(precedingImages, precedingRows, &length) ||
        __builtin_add_overflow(length, lastRow, &length) || length > PTRDIFF_MAX)
        return std::nullopt;
    return TextureTransferLayout{image, length};
}
