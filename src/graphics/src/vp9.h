// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

namespace biwa::graphics::vp9 {

// Byte offsets follow NVIDIA's nvdec_vp9_pic_s and nvdec_vp9EntropyProbs_t.
// The driver leaves bytes before stream_len (0x30) zero.
using Picture = std::array<std::uint8_t, 0xec>;
using Probabilities = std::array<std::uint8_t, 45 * 32 + 4 * 576>;

struct Surface {
    std::uint64_t y, uv;
    unsigned width, height;
    bool operator==(const Surface&) const = default;
};

struct Frame {
    std::vector<std::uint8_t> pixels;
    std::array<std::uint32_t, 3316> counts{};
    bool display = false;
};

// One per open NVDEC channel. Only complete packets contain display and
// context-refresh syntax. For split submissions the SDK owns both decisions.
class Session {
public:
    Session();
    ~Session();
    std::expected<Frame, std::string_view> DecodePacket(
        std::span<const std::uint8_t> packet, unsigned width, unsigned height);
    std::expected<Frame, std::string_view> DecodeTiles(
        const Picture& p, const Probabilities& probs, std::span<const std::uint8_t> tiles,
        const Surface& output, const std::array<Surface, 3>& references);
    void Unmap(std::uint64_t base, std::uint64_t size);

private:
    struct State;
    std::unique_ptr<State> state_;
};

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
