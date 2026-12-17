// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstdint>

#include "biwa/runtime/module.h"

namespace biwa::runtime {

// QueueBuffer sends a slot and a flattened 0x54-byte BqBufferInput with
// no file descriptors. Its rectangle stores exclusive right/bottom edges.
struct ProducerCrops {
    using Arguments = std::array<std::uint32_t, 24>;
    std::array<BiwaWindowCrop, 64> slots{};

    bool Queue(const Arguments& in) {
        if (in[0] >= slots.size() || in[1] != 0x54 || in[2] || in[11] || in[12] || in[15]) {
            return false;  // Transforms and outstanding NV fences need separate handling.
        }
        const auto left = in[6], top = in[7], right = in[8], bottom = in[9];
        if (left || top || right || bottom) {
            if (left >= right || top >= bottom || right > INT32_MAX || bottom > INT32_MAX) return false;
        }
        slots[in[0]] = {static_cast<std::int32_t>(left), static_cast<std::int32_t>(top), right - left, bottom - top};
        return true;
    }
};

}  // namespace biwa::runtime
