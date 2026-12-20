// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <span>
#include <string_view>
#include <vector>

namespace biwa::graphics::vp9 {

// Byte offsets follow NVIDIA's nvdec_vp9_pic_s and nvdec_vp9EntropyProbs_t.
// The driver leaves bytes before stream_len (0x30) zero.
using Picture = std::array<std::uint8_t, 0xec>;
using Probabilities = std::array<std::uint8_t, 45 * 32 + 4 * 576>;

struct Keyframe {
    std::vector<std::uint8_t> packet;
    std::size_t uncompressed_size;
    std::size_t compressed_size;
};

// Reconstruct a displayed 8-bit 4:2:0 keyframe from NVDEC's separate headers
// and tile data. No interframe state or guest memory is modified.
std::expected<Keyframe, std::string_view> AssembleKeyframe(
    const Picture& p, const Probabilities& table, std::span<const std::uint8_t> tiles);

// Return the visible rectangle in tightly packed NV12 (Y, then interleaved UV).
std::expected<std::vector<std::uint8_t>, std::string_view> DecodeKeyframe(
    std::span<const std::uint8_t> packet, unsigned width, unsigned height);

}  // namespace biwa::graphics::vp9
