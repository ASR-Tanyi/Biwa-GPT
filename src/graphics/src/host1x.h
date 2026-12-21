// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <bit>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace biwa::graphics {

// Check the VP9 uncompressed keyframe prefix. Profiles 0-2 put the
// 24-bit sync code on a byte boundary. Profile 3 has one extra reserved bit.
constexpr bool HasVp9KeyframePrefix(std::span<const std::uint8_t> data) {
    if (data.size() < 4 || (data[0] >> 6) != 2) return false;
    if ((data[0] & 0x30) == 0x30) {
        // Reserved bit, show_existing_frame and frame_type must all be zero.
        if (data.size() < 5 || (data[0] & 0x0e)) return false;
        const auto bits = (std::uint32_t{data[1]} << 24) | (std::uint32_t{data[2]} << 16) |
                          (std::uint32_t{data[3]} << 8) | data[4];
        return ((bits >> 7) & 0xffffff) == 0x498342;
    }
    return !(data[0] & 0x0c) && data[1] == 0x49 && data[2] == 0x83 && data[3] == 0x42;
}

// Walk inline host1x writes without executing them. Retain parser state across
// reads of one command buffer, and engine state across buffers in a submission.
struct Host1xInspection {
    std::uint32_t class_id = 0;
    std::uint32_t nvdec_methods = 0;
    std::uint32_t executes = 0;
    std::optional<std::uint32_t> codec;
    struct Picture {
        std::uint32_t setup;
        std::uint32_t input;
        std::optional<std::uint32_t> probabilities;
    };
    std::optional<Picture> first_vp9;
    std::uint32_t luma = 0, chroma = 0, status = 0;
    std::array<std::uint32_t, 3> ref_y{}, ref_uv{};
    std::optional<std::uint32_t> counters;
    std::optional<std::uint32_t> increment;
    struct Wait { std::uint32_t id, threshold; };
    std::vector<Wait> waits;
    bool CanSubmitVp9() const {
        return supported_ && control_ && executes == 1 && first_vp9 && increment && !pending_ && !wait_payload_;
    }

    std::string_view Feed(std::span<const std::uint32_t> words) {
        for (const auto word : words) {
            if (remaining_) {
                auto reg = offset_;
                if (mask_) {
                    reg += std::countr_zero(mask_);
                    mask_ &= mask_ - 1;
                } else if (increment_) {
                    ++offset_;
                }
                if (reg >= 0x1000) return "host1x register overflow";
                Write(reg, word);
                --remaining_;
                continue;
            }
            const auto opcode = word >> 28;
            offset_ = (word >> 16) & 0xfff;
            increment_ = opcode == 1;
            switch (opcode) {
                case 0:  // SETCLASS and up to six masked writes
                    class_id = (word >> 6) & 0x3ff;
                    mask_ = word & 0x3f;
                    remaining_ = std::popcount(mask_);
                    break;
                case 1:  // INCR
                case 2:  // NONINCR
                    remaining_ = word & 0xffff;
                    break;
                case 3:  // MASK
                    mask_ = word & 0xffff;
                    remaining_ = std::popcount(mask_);
                    break;
                case 4:  // IMM
                    Write(offset_, word & 0xffff);
                    break;
                default:
                    return "unsupported host1x packet opcode";
            }
        }
        return {};
    }

    std::string CodecLabel() const {
        if (!codec) return "unset";
        // NVIDIA video class C5B0, SET_APPLICATION_ID_ID_VP9.
        return *codec == 9 ? "9 (VP9)" : std::to_string(*codec);
    }

    bool Complete() const { return remaining_ == 0; }

private:
    void Write(std::uint32_t reg, std::uint32_t value) {
        // HOST1X LOAD_SYNCPT_PAYLOAD_32 then WAIT_SYNCPT_32. These
        // precede the engine execute, often in their own command buffer.
        if (class_id == 1 && !executes && !pending_) {
            if (reg == 0x4e && !wait_payload_) {
                wait_payload_ = value;
            } else if (reg == 0x50 && wait_payload_) {
                waits.push_back({value, *wait_payload_});
                wait_payload_.reset();
            } else {
                supported_ = false;
            }
            return;
        }
        if (class_id != 0xf0 || wait_payload_) {
            supported_ = false;
            return;
        }
        if (reg == 0) {  // INCR_SYNCPT after the execute
            if (increment || executes != 1 || pending_) supported_ = false;
            increment = value;
        } else if (reg == 0x10) {
            if (pending_ || executes) supported_ = false;
            method_ = value;
            pending_ = true;
        } else if (reg == 0x11 && method_) {
            if (!pending_ || executes) supported_ = false;
            pending_ = false;
            ++nvdec_methods;
            // THI method offsets are expressed in 32-bit words.
            switch (*method_) {
                case 0x200 / 4: codec = value; break;
                case 0x400 / 4: control_ = (value & ~0x2050u) == 9; break;
                case 0x404 / 4: setup_ = value; break;
                case 0x408 / 4: input_ = value; break;
                case 0x424 / 4: status = value; break;
                case 0x43c / 4: luma = value; break;    // VP9 current picture, index 3
                case 0x480 / 4: chroma = value; break;
                case 0x5c0 / 4: probabilities_ = value; break;
                case 0x300 / 4:
                    if (value & ~0x100u) supported_ = false;
                    if (executes == 0 && codec == 9) first_vp9 = Picture{setup_, input_, probabilities_};
                    ++executes;
                    break;
                case 0x430 / 4: case 0x434 / 4: case 0x438 / 4:
                    ref_y[*method_ - 0x430 / 4] = value;
                    break;
                case 0x474 / 4: case 0x478 / 4: case 0x47c / 4:
                    ref_uv[*method_ - 0x474 / 4] = value;
                    break;
                case 0x5c4 / 4: counters = value; break;
                // VP9 scratch buffers.
                case 0x5c8 / 4: case 0x5cc / 4:
                case 0x5d0 / 4: case 0x5d4 / 4: case 0x5d8 / 4: case 0x5dc / 4:
                    break;
                default: supported_ = false; break;
            }
        } else {
            supported_ = false;
        }
    }
    bool supported_ = true, pending_ = false, control_ = false;
    std::optional<std::uint32_t> wait_payload_;
    std::optional<std::uint32_t> method_;
    std::optional<std::uint32_t> probabilities_;
    std::uint32_t setup_ = 0, input_ = 0;
    std::uint32_t offset_ = 0, remaining_ = 0, mask_ = 0;
    bool increment_ = false;
};

}  // namespace biwa::graphics
