// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstdint>

#include "biwa/graphics/maxwell.h"

namespace biwa::test {

inline constexpr graphics::MaxwellComputeLayout kComputeLayout{{4, 2, 1}, 32};
inline constexpr auto kComputeCode = std::to_array<std::uint64_t>({
    0,                     // Schedule
    0xf0c8000002170000,    // S2R R0, SR_TID.X
    0xf0c8000002270001,    // S2R R1, SR_TID.Y
    0xf0c8000002570002,    // S2R R2, SR_CTAID.X
    0,
    0x5c18010000070203,    // ISCADD R3, R2, R0, 2
    0x5c98078000170004,    // MOV R4, R1
    0x5c18010000070105,    // ISCADD R5, R1, R0, 2
    0,
    0x3848000000270505,    // SHL R5, R5, 2
    0x4c98078804870008,    // MOV R8, c[2][0x120]
    0x4c98078804a70009,    // MOV R9, c[2][0x128]
    0,
    0xeb00040600f70310,    // SULD.P.2D.RGBA.IGN R16, [R3], R8
    0xef5c000000070510,    // STS [R5], R16
    0xf0a81b8000070000,    // BAR.SYNC 0
    0,
    0xef4c000000070510,    // LDS R16, [R5]
    0xdf4804a08047ff0c,    // TXQ dimensions of image slot 1, starting at R12
    0xeb20048600f70310,    // SUST.P.2D.RGBA.IGN [R3], R16, R9
    0,
    0x4c9807800807000a,    // MOV R10, c[0][0x200] (workgroup count)
    0xe30000000007000f,    // EXIT
    0,
});

}  // namespace biwa::test
