// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstdint>

namespace biwa::test {

inline constexpr struct {
    std::array<std::uint32_t, 20> header;
    std::array<std::uint64_t, 8> code;
} kSampledFragment{
    {0x00065462, 0, 0, 0, 0x000ff000, 0xb0000000, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xf, 0},
    {
        0,
        0x0103f4000007f004,  // MOV32I R4, 0.75
        0x0103f4000007f005,  // MOV32I R5, 0.75
        0xc0b80087aff70400,  // TEX.LZ R0..R3, R4, RZ, c[2][0x20]
        0,
        0xe30000000007000f,  // EXIT
        0,
        0,
    },
};
static_assert(sizeof(kSampledFragment) == 0x90);

}  // namespace biwa::test
