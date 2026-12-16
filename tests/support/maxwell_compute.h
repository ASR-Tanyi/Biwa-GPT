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

inline constexpr graphics::MaxwellComputeLayout kResourcesLayout{{1, 1, 1}, 0};
// Two rows of four lanes reduce signed X - 2 into SSBO 1. The full-warp
// shuffle path is unreachable only when fewer than 32 lanes can participate.
inline constexpr auto kReductionCode = std::to_array<std::uint64_t>({
    0, 0x4c9807800c870000, 0x4c9807800c970001, 0xf0c8000002170004, // Base and thread X
    0, 0x1c0fffffffe70404, 0x50d8e38000070007, 0x376403fffff70707, // X-2, VOTE, full mask?
    0, 0xebf9000000980004, 0xebf9000041180004, 0xe30000000008000f, // @!P0 RED.S32 MIN, MAX, EXIT
    0, 0xef17007cf0170405, 0xe30000000007000f, 0,
});

inline constexpr auto kResourcesCode = std::to_array<std::uint64_t>({
    0,
    0x4c9807800c470000,    // MOV R0, c[0][0x310]
    0x4c9807800c570001,    // MOV R1, c[0][0x314]
    0x010000000017f00e,    // MOV32I R14, 1
    0,
    0x36f807000057ff0f,    // SHF.L R15, RZ, 5, R14
    0x5b007f8000e70f10,    // XMAD R16, R15, R14, RZ
    0x5c10000001070000,    // IADD R0, R0, R16 (32 bytes)
    0,
    0x0103f8000007f004,    // MOV32I R4, 1.0 (positive X face)
    0x5c9807800ff70005,    // MOV R5, RZ
    0x5c9807800ff70006,    // MOV R6, RZ
    0,
    0x0103f8000007f007,    // MOV32I R7, 1.0 (mip 1)
    0xd9b20080a0670408,    // TEXS.CUBE.LL RGBA R8:R9,R10:R11, R4:R5,R6:R7, c[2][0x20]
    0xeed420000007000c,    // LDG.E.B32 R12, [R0]
    0,
    0x5c58000000870c0d,    // FADD R13, R12, R8
    0x5b6403800ff7ff07,    // ISETP.EQ P0, PT, RZ, RZ, PT
    0x4c1880000c80ff02,    // @P0 ISCADD.CC R2, RZ, c[0][0x320], 0
    0,
    0x4c1008000c90ff03,    // @P0 IADD.X R3, RZ, c[0][0x324]
    0xeedc20000000020d,    // @P0 STG.E.B32 [R2], R13
    0xe30000000007000f,
});

}  // namespace biwa::test
