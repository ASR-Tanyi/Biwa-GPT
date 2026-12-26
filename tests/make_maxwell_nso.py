#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later

"""Wrap two original UAM shaders in NVN metadata and embed them in a guest NSO."""

import hashlib
import json
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "ports" / "synthetic" / "nso"))
from make_nso import build_frame_nso


def shader(header, instructions):
    wrapper = struct.pack("<I", 0x12345678).ljust(0x30, b"\0")
    return wrapper + struct.pack("<20I", *header) + struct.pack(f"<{len(instructions)}Q", *instructions)


def driver_operand(instruction):
    # Replace UAM's deko3d constant reference with the NVN driver word for BaseInstance.
    return (instruction & ~(0x7ffff << 20)) | ((0x644 // 4) << 20)


def bundle(instructions):
    result = []
    for start in range(0, len(instructions), 3):
        result.extend((0, *instructions[start:start + 3]))
    return result


def pc(instruction):
    return (instruction // 3) * 32 + (instruction % 3 + 1) * 8


def branch(opcode, source, target):
    return opcode | (((target - pc(source) - 8) & 0xffffff) << 20)


def shaders():
    # The vertex stage is based on fixtures/maxwell_driver.vert compiled with devkitPro UAM.
    # The SPHs follow the DKSH code area's 0x30-byte prefix. Padding after EXIT is omitted.
    # Load attribute zero as XYZW, replace Z from the driver and store position.xyz.
    # Exercise the default W of 1.0. A bounded BRX selects
    # two alpha values; both cases reconverge via SYNC before writing a[0x80].
    case_zero, case_one, merge = 14, 16, 18
    table = struct.pack("<2I", pc(case_zero), pc(case_one))
    vertex = shader(
        [0x00060461, 0, 0, 0, 0x000ff000, 0, 3, 0, 0, 0, 0, 0, 0, 0x00007000, 0, 0, 0, 0, 0, 0],
        bundle([
            0xefd9ff800807ff00, driver_operand(0x4cb8000000172a02), 0x0103f8000007f003,
            0x3968003f80070202,                      # FMUL R2, R2, -1
            0xeff17f800707ff00,                      # AST a[0x70], R0..R2
            driver_operand(0x4c98078000070008),       # MOV R8, BaseInstance
            0x5b6503800ff70807,                      # ISETP.EQ.AND P0, PT, R8, RZ, PT
            branch(0xe290000000000000, 7, pc(merge)),  # SSY
            0x3820038000170808,                      # IMNMX.U32 R8, R8, 1, PT
            0x5c68100000370303,                      # Independent FMUL.FTZ R3, R3, R3
            0x5c1801000ff70808,                      # ISCADD R8, R8, RZ, 2
            0xef94001000070808,                      # LDC.B32 R8, c[1][R8]
            0x5c68100000370303,                      # Independent FMUL.FTZ R3, R3, R3
            branch(0xe25000000007080f, 13, 0),         # BRX R8 using absolute table entries
            0x0103f8000000f006,                      # @P0 MOV32I R6, 1.0
            0xf0f800000007000f,                      # SYNC
            0x0103f0000008f006,                      # @!P0 MOV32I R6, 0.5
            0xf0f800000007000f,                      # SYNC
            0xeff07f800807ff06,                      # AST a[0x80], R6
            0x0103f8000007f007,                      # MOV32I R7, 1.0
            0xeff07f800907ff07,                      # AST a[0x90], R7
            0xeff07f800a07ff07,                      # AST a[0xa0], R7
            0xe30000000007000f,
        ]),
    )
    # The fragment stage uses original instructions for the same pixel test.
    # Y reads the fragment position directly. The embedded constant exercises shader-local storage.
    fragment = shader(
        [0x00065462, 0, 0, 0, 0x000ff000, 0xb0000000, 0x00010302, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xf, 0],
        bundle([
            0x0103f8000007f001,                       # MOV32I R1, 1.0
            driver_operand(0x4cb8000800072a00),        # I2F R0, BaseInstance
            0x7a8508040007ff02,                        # HADD2.MRG_H0 R2, -RZ.H0, c[1][0]
            0xe003ff874ff7ff04,                        # IPA.PASS R4, a[0x74]
            0x1e20000000070404,                        # FMUL32I.FTZ R4, R4, 0.0
            0x702280b80e070401,                        # HFMA2.F32 R1, R4.F32, 0.5, 0.5, R1.F32
            0x5d0b000010170202,                        # HMUL2.F32 R2, R2.H0, R1.F32
            0x7a0280340d070401,                        # HADD2.F32 R1, R4.F32, 0.25, 0.25
            0x5080000000870101,                        # MUFU.SQRT R1, R1
            0x4c68100c00170000,                        # FMUL.FTZ R0, R0, c[3][4]
            0xe003ff87cff7ff04,                        # IPA.PASS R4, a[0x7c]
            0x5080000000470404,                        # MUFU.RCP R4, R4
            0xe043ff880047ff03,                        # IPA R3, a[0x80], R4
            driver_operand(0x4c98078000070004),        # MOV R4, BaseInstance
            0x3848000000270404,                        # SHL R4, R4, 2
            0xef94003000470404,                        # LDC.B32 R4, c[3][R4+4]
            0x5c68100000470303,                        # FMUL.FTZ R3, R3, R4
            0xe003ff890ff7ff04,                        # IPA.PASS R4, a[0x90] (screen-linear)
            0xe003ff8a0ff7ff05,                        # IPA.PASS R5, a[0xa0] (flat)
            0x5c68100000470303,                        # FMUL.FTZ R3, R3, R4
            0x5c68100000570303,                        # FMUL.FTZ R3, R3, R5
            0x0103f8000017f004,                        # MOV32I R4, bits(0x3f800001)
            0x0103fd555557f005,                        # MOV32I R5, bits(0x3fd55555)
            0x0103fd555567f006,                        # MOV32I R6, expected RZ bits (RN gives 0x3fd55557)
            0x5c68118000570404,                        # FMUL.FTZ.RZ R4, R4, R5
            0x5b65038000670407,                        # ISETP.EQ.AND P0, PT, R4, R6, PT
            0x010000000008f003,                        # @!P0 MOV32I R3, 0.0
            0xe30000000007000f,                        # EXIT
        ]),
    )
    return (vertex, fragment), (table, struct.pack("<f", 0.75))


def main():
    nso, profile, vertex, fragment = map(Path, sys.argv[1:])
    code, constants = shaders()
    image = build_frame_nso(code, constants)
    nso.write_bytes(image)
    vertex.write_bytes(code[0][0x30:])
    fragment.write_bytes(code[1][0x30:])
    port = {
        "schema_version": 1,
        "title_id": "0000000000000000",
        "revisions": [{
            "version": "maxwell-probe",
            "modules": {"main": {"build_id": image[0x40:0x60].hex(), "sha256": hashlib.sha256(image).hexdigest()}},
            "takeovers": [{
                "module": "main",
                "offset": "0xf00",
                "callback": "biwa_port_nvn_bootstrap",
                "with_context": True,
            }],
        }],
    }
    profile.write_text(json.dumps(port, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
