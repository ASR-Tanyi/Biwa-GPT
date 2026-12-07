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


def shaders():
    # The vertex stage is based on fixtures/maxwell_driver.vert compiled with devkitPro UAM.
    # The SPHs follow the DKSH code area's 0x30-byte prefix. Padding after EXIT is omitted.
    # Store position.xyz and exercise the default W of 1.0.
    vertex = shader(
        [0x00060461, 0, 0, 0, 0x000ff000, 0, 3, 0, 0, 0, 0, 0, 0, 0x00007000, 0, 0, 0, 0, 0, 0],
        [0x001fb800e4200701, 0xefd8ff800807ff00, driver_operand(0x4cb8000000172a02), 0x0103f8000007f003,
         # FMUL R2, R2, -1 gives negative clip Z for a nonzero base instance.
         0x001ffc3ffde018e1, 0x3968003f80070202, 0xeff17f800707ff00, 0xe30000000007000f],
    )
    # The fragment stage uses original instructions for the same pixel test.
    # Y and the embedded constant exercise the driver and shader-local buffers.
    fragment = shader(
        [0x00065462, 0, 0, 0, 0x000ff000, 0xb0000000, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xf, 0],
        [
            0x001ffc00ffe007ff,
            0x0103f8000007f001,                       # MOV32I R1, 1.0
            driver_operand(0x4cb8000800072a00),        # I2F R0, BaseInstance
            0x7a8508040007ff02,                        # HADD2.MRG_H0 R2, -RZ.H0, c[1][0]
            0x001ffc00ffe007ff,
            0xe003ff874ff7ff04,                        # IPA.PASS R4, a[0x74]
            0x1e20000000070404,                        # FMUL32I.FTZ R4, R4, 0.0
            0x702280b80e070401,                        # HFMA2.F32 R1, R4.F32, 0.5, 0.5, R1.F32
            0x001ffc00ffe007ff,
            0x5d0b000010170202,                        # HMUL2.F32 R2, R2.H0, R1.F32
            0x7a0280340d070401,                        # HADD2.F32 R1, R4.F32, 0.25, 0.25
            0x5080000000870101,                        # MUFU.SQRT R1, R1
            0x001ffc00ffe007ff,
            0x4c68100c00170000,                        # FMUL.FTZ R0, R0, c[3][4]
            0x0103f8000007f003,                        # MOV32I R3, 1.0
            0xe30000000007000f,                        # EXIT
        ],
    )
    return vertex, fragment


def main():
    nso, profile, vertex, fragment = map(Path, sys.argv[1:])
    code = shaders()
    image = build_frame_nso(code, (b"", struct.pack("<f", 0.75)))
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
