// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>

namespace biwa::runtime {

constexpr std::uint32_t HorizonResult(unsigned module, unsigned description) {
    return (description << 9) | module;
}

constexpr std::uint32_t KernelResult(unsigned description) {
    return HorizonResult(1, description);
}

inline constexpr auto kResultInvalidHandle = KernelResult(114);
inline constexpr auto kResultInvalidPointer = KernelResult(115);

}  // namespace biwa::runtime
