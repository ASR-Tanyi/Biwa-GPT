// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <cstdint>
#include <span>

namespace biwa::graphics {

constexpr std::uint64_t BlockLinearOffset(std::uint64_t byte, std::uint64_t row,
                                           std::uint64_t row_bytes, std::uint64_t gob_height) {
    const auto block_rows = gob_height * 8;
    const auto columns = (row_bytes + 63) / 64;
    const auto block_row = row / block_rows * columns * gob_height * 512;
    const auto gob_row = row % block_rows / 8 * 512;
    const auto in_gob = (byte % 64 / 32) * 256 + (row % 8 / 2) * 64 +
                        (byte % 32 / 16) * 32 + (row % 2) * 16 + byte % 16;
    return block_row + byte / 64 * gob_height * 512 + gob_row + in_gob;
}

// Tegra NVDEC TBL with two GOBs per block. Y and interleaved UV
// use independent strides in bytes. Keep padding outside the visible
// rectangle intact, including the unused rows of the final block.
constexpr std::uint32_t NvdecPlaneBytes(unsigned stride, unsigned rows) {
    if (!rows || rows > 4096 || !stride || stride > 65536 || stride % 64) return 0;
    return stride * ((rows + 15) & ~15u);
}

inline bool TileNvdecPlane(std::span<std::uint8_t> output, unsigned stride,
                           std::span<const std::uint8_t> input, unsigned width, unsigned rows) {
    const auto size = NvdecPlaneBytes(stride, rows);
    if (!size || output.size() < size || !width || width > stride || input.size() != width * rows) return false;
    // Each 16-byte sector is contiguous within a GOB.
    for (unsigned y = 0; y < rows; ++y) {
        for (unsigned x = 0; x < width; x += 16) {
            std::copy_n(input.data() + y * width + x, std::min(16u, width - x),
                        output.data() + BlockLinearOffset(x, y, stride, 2));
        }
    }
    return true;
}

}  // namespace biwa::graphics
