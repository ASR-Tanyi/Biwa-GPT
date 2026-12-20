// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <bit>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace biwa::graphics {

// Walk inline host1x writes without executing them. Retain parser state across
// reads of one command buffer, and engine state across buffers in a submission.
struct Host1xInspection {
    std::uint32_t class_id = 0;
    std::uint32_t nvdec_methods = 0;
    std::uint32_t executes = 0;
    std::optional<std::uint32_t> codec;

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
        if (class_id != 0xf0) return;  // NVDEC
        if (reg == 0x10) {
            method_ = value;
        } else if (reg == 0x11 && method_) {
            ++nvdec_methods;
            // THI method offsets are expressed in 32-bit words.
            if (*method_ == 0x200 / 4) codec = value;
            if (*method_ == 0x300 / 4) ++executes;
        }
    }
    std::optional<std::uint32_t> method_;
    std::uint32_t offset_ = 0, remaining_ = 0, mask_ = 0;
    bool increment_ = false;
};

}  // namespace biwa::graphics
