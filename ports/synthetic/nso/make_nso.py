# SPDX-License-Identifier: GPL-3.0-or-later

"""Build a small synthetic NSO with a MOD0 header and direct and indirect call targets."""

import struct
import sys
from pathlib import Path


def build_nso(instructions=None):
    text = bytearray(0xA8)
    if instructions is None:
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
    return pack_nso(text, b"", data, data_base, data_base, 0)


def pack_nso(text, rodata, data, rodata_base, data_base, bss_size):
    header = bytearray(0x100)
    header[:4] = b"NSO0"
    header[0x40:0x60] = bytes(range(32))
    text_end = len(header) + len(text)
    struct.pack_into("<3I", header, 0x10, len(header), 0, len(text))
    struct.pack_into("<3I", header, 0x20, text_end, rodata_base, len(rodata))
    struct.pack_into("<3I", header, 0x30, text_end + len(rodata), data_base, len(data))
    struct.pack_into("<I", header, 0x3C, bss_size)
    return header + text + rodata + data


def build_boot_nso():
    text = bytearray(0xB0)
    instructions = {
        0x00: 0x14000010,  # b 0x40
        0x40: 0x10007E02,  # adr x2, 0x1000
        0x44: 0xF9400043,  # ldr x3, [x2]
        0x48: 0xF9400060,  # ldr x0, [x3]
        0x4C: 0xF9400443,  # ldr x3, [x2, #8]
        0x50: 0xF9400064,  # ldr x4, [x3]
        0x54: 0xB50001A4,  # cbnz x4, 0x88
        0x58: 0xF940C044,  # ldr x4, [x2, #0x180]
        0x5C: 0xB5000164,  # cbnz x4, 0x88
        0x60: 0xD10043FF,  # sub sp, sp, #16
        0x64: 0xF90003E0,  # str x0, [sp]
        0x68: 0xF94003E0,  # ldr x0, [sp]
        0x6C: 0x910043FF,  # add sp, sp, #16
        0x70: 0xD13D8041,  # sub x1, x2, #0xf60
        0x74: 0xD63F0020,  # blr x1
        0x78: 0xD40000E1,  # svc #7
        0x7C: 0xD65F03C0,  # ret
        0x88: 0xD4000021,  # svc #1 (reported if a BSS or relocated load differs)
        0x8C: 0xD65F03C0,  # ret
        0xA0: 0xF940C044,  # ldr x4, [x2, #0x180]
        0xA4: 0xB1000800,  # adds x0, x0, #2
        0xA8: 0xD65F03C0,  # ret
    }
    for offset, word in instructions.items():
        struct.pack_into("<I", text, offset, word)

    mod0 = 8
    struct.pack_into("<I", text, 4, mod0)
    struct.pack_into(
        "<4s6i", text, mod0, b"MOD0", 0x1020 - mod0, 0x1180 - mod0,
        0x1190 - mod0, 0x1100 - mod0, 0x1100 - mod0, 0x1180 - mod0
    )

    data = bytearray(0x180)
    # RELA names its addend. RELR uses the initial word at the relocation target.
    struct.pack_into("<Q", data, 0x08, 0x808)
    struct.pack_into("<QQq", data, 0x110, 0x1000, 1027, 0x800)
    struct.pack_into("<Q", data, 0x128, 0x1008)
    dynamic = [
        (4, 0x1100), (5, 0x10F8), (6, 0x10E0), (10, 1), (11, 24),
        (7, 0x1110), (8, 24), (9, 24), (36, 0x1128), (35, 8), (37, 8), (0, 0),
    ]
    for index, (tag, value) in enumerate(dynamic):
        struct.pack_into("<QQ", data, 0x20 + index * 16, tag, value)
    struct.pack_into("<4I", data, 0x100, 1, 1, 0, 0)
    return pack_nso(text, struct.pack("<QQ", 40, 0), data, 0x800, 0x1000, 0x10)


def build_frame_nso():
    return build_nso({
        0x00: 0x14000010,  # b 0x40
        0x40: 0x52900400,  # movz w0, #0x8020
        0x44: 0x72BFF800,  # movk w0, #0xffc0, lsl #16
        0x48: 0x94000006,  # bl 0x60
        0x4C: 0xD40000E1,  # svc #7
        0x50: 0xD65F03C0,  # ret
        0x60: 0xD65F03C0,  # fixture graphics function replaced by its port
    })


if __name__ == "__main__":
    builders = {"--boot": build_boot_nso, "--frame": build_frame_nso}
    builder = builders[sys.argv[1]] if len(sys.argv) == 3 else build_nso
    Path(sys.argv[-1]).write_bytes(builder())
