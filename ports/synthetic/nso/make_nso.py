# SPDX-License-Identifier: GPL-3.0-or-later

"""Build a small synthetic NSO with a MOD0 header and direct and indirect call targets."""

import struct
import sys
from pathlib import Path


def build_nso(instructions=None, text_size=0xA8, rodata=b"", extra_data=b""):
    text = bytearray(text_size)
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
    data.extend(extra_data)
    data_end = data_base + len(data)
    mod0 = 8
    struct.pack_into("<I", text, 4, mod0)
    struct.pack_into(
        "<4s6i", text, mod0, b"MOD0", data_base - mod0, data_end - mod0,
        data_end - mod0, data_base - mod0, data_base - mod0, data_end - mod0
    )
    return pack_nso(text, rodata, data, 0x800 if rodata else data_base, data_base, 0)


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
    # The launcher binds one opaque device, queue, window, command buffer, and texture.
    device, queue, window, command, texture = 0x1100, 0x1108, 0x1110, 0x1118, 0x1120
    targets, index, handles = 0x1128, 0x1130, 0x1138
    first_color, second_color = 0x1150, 0x1160
    bootstrap, fail = 0x600, 0x5F0

    code = {0: 0x14000010, bootstrap: 0xD65F03C0, fail: 0xD4000021, fail + 4: 0xD65F03C0}
    rodata = bytearray()
    cursor = 0x40

    def emit(word):
        nonlocal cursor
        code[cursor] = word
        cursor += 4

    def adr(rd, address):
        immediate = (address - cursor) & 0x1FFFFF
        emit(0x10000000 | ((immediate & 3) << 29) | ((immediate >> 2) << 5) | rd)

    def name(rd, text):
        adr(rd, 0x800 + len(rodata))
        rodata.extend(text.encode("ascii") + b"\0")

    def move(rd, rn):
        emit(0x91000000 | (rn << 5) | rd)  # add xd, xn, #0

    def immediate(rd, value):
        emit(0xD2800000 | (value << 5) | rd)

    def cbz(rd, target, nonzero=False):
        imm19 = ((target - cursor) // 4) & 0x7FFFF
        emit((0xB5000000 if nonzero else 0xB4000000) | (imm19 << 5) | rd)

    def blr(rn):
        emit(0xD63F0000 | (rn << 5))

    def lookup(procedure):
        adr(0, device)
        name(1, procedure)
        blr(19)
        cbz(0, fail)
        move(17, 0)

    name(0, "nvnDeviceGetProcAddress")
    emit(0x94000000 | (((bootstrap - cursor) // 4) & 0x3FFFFFF))
    cbz(0, fail)
    move(19, 0)

    adr(0, device)
    name(1, "nvnBiwaUnsupported")
    blr(19)
    cbz(0, fail, nonzero=True)

    lookup("nvnQueueAcquireTexture")
    adr(0, queue)
    adr(1, window)
    adr(2, index)
    blr(17)
    cbz(0, fail, nonzero=True)

    adr(3, texture)
    adr(2, targets)
    emit(0xF9000043)  # str x3, [x2]

    for color, mask, handle in ((first_color, 15, handles), (second_color, 2, handles + 8)):
        lookup("nvnCommandBufferBeginRecording")
        adr(0, command)
        blr(17)

        lookup("nvnCommandBufferSetRenderTargets")
        adr(0, command)
        immediate(1, 1)
        adr(2, targets)
        for reg in (3, 4, 5):
            immediate(reg, 0)
        blr(17)

        lookup("nvnCommandBufferClearColor")
        adr(0, command)
        immediate(1, 0)
        adr(2, color)
        immediate(3, mask)
        blr(17)

        # The snapshot must survive changing guest memory before the queue submits.
        adr(2, color + (4 if mask == 2 else 0))
        emit(0xB900005F)  # str wzr, [x2]

        lookup("nvnCommandBufferEndRecording")
        adr(0, command)
        blr(17)
        adr(2, handle)
        emit(0xF9000040)  # str x0, [x2]

    lookup("nvnQueueSubmitCommands")
    adr(0, queue)
    immediate(1, 2)
    adr(2, handles)
    blr(17)

    lookup("nvnQueuePresentTexture")
    adr(0, queue)
    adr(1, window)
    adr(2, index)
    emit(0xB9400042)  # ldr w2, [x2]
    blr(17)
    emit(0xD40000E1)  # svc #7
    emit(0xD65F03C0)  # ret

    extra_data = bytearray(0x180 - 0x90)
    struct.pack_into("<i", extra_data, index - 0x1090, -1)
    struct.pack_into("<4f", extra_data, first_color - 0x1090, 32 / 255, 0, 192 / 255, 1)
    struct.pack_into("<4f", extra_data, second_color - 0x1090, 0, 128 / 255, 0, 0)
    return build_nso(code, 0x604, rodata, extra_data)


if __name__ == "__main__":
    builders = {"--boot": build_boot_nso, "--frame": build_frame_nso}
    builder = builders[sys.argv[1]] if len(sys.argv) == 3 else build_nso
    Path(sys.argv[-1]).write_bytes(builder())
