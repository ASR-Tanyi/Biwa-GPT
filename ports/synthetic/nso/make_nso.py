# SPDX-License-Identifier: GPL-3.0-or-later

"""Build a small synthetic NSO with a MOD0 header and direct and indirect call targets."""

import struct
import sys
from pathlib import Path


def build_nso():
    text = bytearray(0xA8)
    instructions = {
        0x00: 0x14000010,  # b 0x40
        0x40: 0x910003D3,  # add x19, x30, #0
        0x44: 0x9400000F,  # bl 0x80
        0x48: 0xB4000081,  # cbz x1, 0x58
        0x4C: 0x9100003E,  # add x30, x1, #0
        0x50: 0xD63F03C0,  # blr x30
        0x54: 0x14000002,  # b 0x5c
        0x58: 0x91000400,  # add x0, x0, #1
        0x5C: 0x9100027E,  # add x30, x19, #0
        0x60: 0xD65F03C0,  # ret
        0x80: 0xB1000800,  # adds x0, x0, #2
        0x84: 0xD65F03C0,  # ret
        0x90: 0xF1000C00,  # subs x0, x0, #3
        0x94: 0xD65F03C0,  # ret
        0xA0: 0xD2800C60,  # movz x0, #99
        0xA4: 0xD65F03C0,  # ret
    }
    for offset, word in instructions.items():
        struct.pack_into("<I", text, offset, word)

    # .dynamic describes a null symbol and its empty string. A SysV hash
    # supplies the symbol count. .bss and the unwind range are empty.
    data_base = 0x1000
    data = bytearray(0x90)
    dynamic = [(4, 0x1080), (5, 0x1078), (6, 0x1060), (10, 1), (11, 24), (0, 0)]
    for index, (tag, value) in enumerate(dynamic):
        struct.pack_into("<QQ", data, index * 16, tag, value)
    struct.pack_into("<4I", data, 0x80, 1, 1, 0, 0)
    data_end = data_base + len(data)
    mod0 = 8
    struct.pack_into("<I", text, 4, mod0)
    struct.pack_into(
        "<4s6i", text, mod0, b"MOD0", data_base - mod0, data_end - mod0,
        data_end - mod0, data_base - mod0, data_base - mod0, data_end - mod0
    )
    header = bytearray(0x100)
    header[:4] = b"NSO0"
    header[0x40:0x60] = bytes(range(32))
    segment_end = len(header) + len(text)
    struct.pack_into("<3I", header, 0x10, len(header), 0, len(text))
    struct.pack_into("<3I", header, 0x20, segment_end, data_base, 0)
    struct.pack_into("<3I", header, 0x30, segment_end, data_base, len(data))
    return header + text + data


if __name__ == "__main__":
    Path(sys.argv[1]).write_bytes(build_nso())
