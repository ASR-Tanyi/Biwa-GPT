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
    # Compiled from fixtures/maxwell_driver.{vert,frag} with devkitPro UAM.
    # The SPHs follow the DKSH code area's 0x30-byte prefix. Padding after EXIT is omitted.
    vertex = shader(
        [0x00060461, 0, 0, 0, 0x000ff000, 0, 3, 0, 0, 0, 0, 0, 0, 0x0000f000, 0, 0, 0, 0, 0, 0],
        [0x001fb800e4200701, 0xefd8ff800807ff00, driver_operand(0x4cb8000000172a02), 0x0103f8000007f003,
         # FMUL R2, R2, -1 gives negative clip Z for a nonzero base instance.
         0x001ffc3ffde018e1, 0x3968003f80070202, 0xeff1ff800707ff00, 0xe30000000007000f],
    )
    fragment = shader(
        [0x00065462, 0, 0, 0, 0x000ff000, 0x80000000, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xf, 0],
        [0x001f8400e02007f0, 0x0103f0000007f001, driver_operand(0x4cb8000800072a00), 0x0103f4000007f002,
         0x07ffbc01fe0007ed, 0x0103f8000007f003, 0x3868103e80070000, 0xe30000000007000f],
    )
    return vertex, fragment


def main():
    nso, profile, vertex, fragment = map(Path, sys.argv[1:])
    code = shaders()
    image = build_frame_nso(code)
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
