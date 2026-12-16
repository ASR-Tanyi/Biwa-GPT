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

// Compare references 0.75 and 0.25 against 0.5 with LESS. Only the green channel passes.
inline constexpr auto kShadowCode = std::to_array<std::uint64_t>({
    0, 0x5c9807800ff70004, 0x0103f0000007f005, 0x0103f0000007f006,
    0, 0x0103f4000007f007, 0xc03e0080b0770400, 0x0103e8000007f007,
    0, 0xc03e0080b0770401, 0xf0c8000000070008, 0x50d9e38000070009,
    // Select the current lane from the active mask and shuffle its green result.
    0, 0x010000000017f00b, 0x5bfc05800087ff0a, 0x5c47000000a70909,
    0, 0x5c30000000970009, 0xef17007c20970101, 0x5c9807800ff70002,
    0, 0x0103f8000007f003, 0xe30000000007000f, 0,
});

}  // namespace biwa::test
