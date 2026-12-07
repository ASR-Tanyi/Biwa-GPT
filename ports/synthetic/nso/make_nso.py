# SPDX-License-Identifier: GPL-3.0-or-later

"""Build a small synthetic NSO with a MOD0 header and direct and indirect call targets."""

import struct
import sys
from pathlib import Path


def build_nso(instructions=None, text_size=0xA8, rodata=b"", extra_data=b"", rodata_base=0x800, data_base=0x1000,
              build_id=bytes(range(32))):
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
    data = bytearray(0x90)
    dynamic = [(4, data_base + 0x80), (5, data_base + 0x78), (6, data_base + 0x60), (10, 1), (11, 24), (0, 0)]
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
    return pack_nso(text, rodata, data, rodata_base if rodata else data_base, data_base, 0, build_id)


def pack_nso(text, rodata, data, rodata_base, data_base, bss_size, build_id=bytes(range(32))):
    header = bytearray(0x100)
    header[:4] = b"NSO0"
    header[0x40:0x60] = build_id
    text_end = len(header) + len(text)
    struct.pack_into("<3I", header, 0x10, len(header), 0, len(text))
    struct.pack_into("<3I", header, 0x20, text_end, rodata_base, len(rodata))
    struct.pack_into("<3I", header, 0x30, text_end + len(rodata), data_base, len(data))
    struct.pack_into("<I", header, 0x3C, bss_size)
    return header + text + rodata + data


def build_boot_nso():
    text = bytearray(0x164)
    instructions = {
        0x00: 0x14000031,  # b 0xc4
        0x40: 0x10007E02,  # adr x2, 0x1000
        0x44: 0xF9400043,  # ldr x3, [x2]
        0x48: 0xF9400060,  # ldr x0, [x3]
        0x4C: 0xF9400443,  # ldr x3, [x2, #8]
        0x50: 0xF9400064,  # ldr x4, [x3]
        0x54: 0xB50001E4,  # cbnz x4, 0x90
        0x58: 0xF9414044,  # ldr x4, [x2, #0x280]
        0x5C: 0xB50001A4,  # cbnz x4, 0x90
        0x60: 0xA9BF0FE0,  # stp x0, x3, [sp, #-16]!
        0x64: 0xA8C11FE0,  # ldp x0, x7, [sp], #16
        0x68: 0x98003D45,  # ldrsw x5, 0x810
        0x6C: 0x9345FCA5,  # asr x5, x5, #5
        0x70: 0xD13D8041,  # sub x1, x2, #0xf60
        0x74: 0xD63F0020,  # blr x1
        0x78: 0xF9400841,  # ldr x1, [x2, #0x10] (import slot)
        0x7C: 0xB4000041,  # cbz x1, 0x84
        0x80: 0xD63F0020,  # blr x1
        0x84: 0xD40000E1,  # svc #7
        0x88: 0xD65F03C0,  # ret
        0x90: 0xD41FFFE1,  # svc #0xffff (fixture failure)
        0x94: 0xD65F03C0,  # ret
        0xA0: 0xF8657864,  # ldr x4, [x3, x5, lsl #3]
        0xA4: 0x9109C04B,  # add x11, x2, #0x270 (counter)
        0xA8: 0xC85FFD6A,  # ldaxr x10, [x11]
        0xAC: 0x9100054A,  # add x10, x10, #1
        0xB0: 0xC80CFD6A,  # stlxr w12, x10, [x11]
        0xB4: 0x35FFFFAC,  # cbnz w12, 0xa8
        0xB8: 0xC8DFFD6A,  # ldar x10, [x11]
        0xBC: 0xB1000800,  # adds x0, x0, #2
        0xC0: 0xD65F03C0,  # ret
        0xC4: 0x10008D2F,  # adr x15, 0x1268 (initializer result)
        0xC8: 0xF94001F1,  # ldr x17, [x15]
        0xCC: 0x14000011,  # b 0x110

        0xD0: 0x10008CCF,  # adr x15, 0x1268 (DT_INIT)
        0xD4: 0xF94001F0,  # ldr x16, [x15]
        0xD8: 0x91008210,  # add x16, x16, #32
        0xDC: 0xF90001F0,  # str x16, [x15]
        0xE0: 0xD2800C68,  # mov x8, #99 (caller's scratch register)
        0xE4: 0xD53BD072,  # mrs x18, tpidrro_el0
        0xE8: 0x91060252,  # add x18, x18, #0x180
        0xEC: 0xD51BD052,  # msr tpidr_el0, x18
        0xF0: 0xD2800B50,  # mov x16, #0x5a
        0xF4: 0xF9000250,  # str x16, [x18]
        0xF8: 0xD65F03C0,  # ret

        0x110: 0xD53BD052,  # mrs x18, tpidr_el0
        0x114: 0xB4000052,  # cbz x18, 0x11c (initializer may be delegated)
        0x118: 0xF9400252,  # ldr x18, [x18]
        0x11C: 0xAA0103F9,  # mov x25, x1 (bootstrap thread handle)
        0x120: 0x128FFFC1,  # mov w1, #0xffff8001 (current process)
        0x124: 0xF100033F,  # cmp x25, #0
        0x128: 0x1A811321,  # csel w1, w25, w1, ne (use thread handle if supplied)
        0x12C: 0xD4000481,  # svc #0x24 (GetProcessId)
        0x130: 0x35FFFB00,  # cbnz w0, 0x90
        0x134: 0xAA0103F4,  # mov x20, x1
        0x138: 0xD2A00401,  # mov x1, #0x200000
        0x13C: 0xD4000021,  # svc #1 (SetHeapSize)
        0x140: 0x35FFFA80,  # cbnz w0, 0x90
        0x144: 0xAA0103FB,  # mov x27, x1
        0x148: 0x528000A1,  # mov w1, #5 (heap region capacity)
        0x14C: 0x128FFFC2,  # mov w2, #0xffff8001 (current process)
        0x150: 0xAA1F03E3,  # mov x3, xzr (subtype 0)
        0x154: 0xD4000521,  # svc #0x29 (GetInfo)
        0x158: 0x35FFF9C0,  # cbnz w0, 0x90
        0x15C: 0xAA0103F7,  # mov x23, x1
        0x160: 0x17FFFFB8,  # b 0x40
    }
    for offset, word in instructions.items():
        struct.pack_into("<I", text, offset, word)

    mod0 = 8
    struct.pack_into("<I", text, 4, mod0)
    struct.pack_into(
        "<4s6i", text, mod0, b"MOD0", 0x1020 - mod0, 0x1290 - mod0,
        0x12A0 - mod0, 0x1100 - mod0, 0x1100 - mod0, 0x1280 - mod0
    )

    data = bytearray(0x280)
    names = b"\0biwa_fixture_tick\0fixture_data\0fixture_absolute\0fixture_startup\0"
    rodata = struct.pack("<QQi", 40, 0, -32).ljust(0x20, b"\0") + names
    # Symbol 1 is a weak function import. The rest are defined data symbols.
    struct.pack_into("<IBBHQQ", data, 0x138, names.index(b"biwa_fixture_tick"), 0x22, 0, 0, 0, 0)
    struct.pack_into("<IBBHQQ", data, 0x150, names.index(b"fixture_data"), 0x11, 0, 1, 0x800, 8)
    struct.pack_into("<IBBHQQ", data, 0x168, names.index(b"fixture_absolute"), 0x11, 0, 0xFFF1, 0x40, 0)

    struct.pack_into("<IBBHQQ", data, 0x180, names.index(b"fixture_startup"), 0x11, 0, 2, 0x1268, 8)

    # RELA names its addend. RELR uses the initial word at the relocation target.
    struct.pack_into("<Q", data, 0x08, 0x808)
    struct.pack_into("<QQq", data, 0x1E0, 0x1000, 1027, 0x800)
    struct.pack_into("<QQq", data, 0x1F8, 0x1018, (2 << 32) | 1025, 8)
    struct.pack_into("<QQq", data, 0x210, 0x1278, (3 << 32) | 257, -8)
    struct.pack_into("<Q", data, 0x230, 0x1008)
    struct.pack_into("<QQq", data, 0x240, 0x1010, (1 << 32) | 1026, 0)
    dynamic = [
        (4, 0x11C0), (5, 0x820), (6, 0x1120), (10, len(names)), (11, 24),
        (7, 0x11E0), (8, 72), (9, 24), (36, 0x1230), (35, 8), (37, 8),
        (23, 0x1240), (2, 24), (20, 7), (12, 0xD0), (0, 0),
    ]
    for index, (tag, value) in enumerate(dynamic):
        struct.pack_into("<QQ", data, 0x20 + index * 16, tag, value)
    struct.pack_into("<2I", data, 0x1C0, 1, 5)  # DT_HASH supplies the dynamic symbol count.
    return pack_nso(text, rodata, data, 0x800, 0x1000, 0x40)


def add_peer_ipc(instructions, rodata_base):
    """Return a RomFS word in X2, a list language in X4, and the configured language in X19."""
    cursor, failure = 0x12C, 0x124
    rodata = bytearray(b"sm:\0".ljust(16, b"\0"))

    def emit(word):
        nonlocal cursor
        instructions[cursor] = word
        cursor += 4

    def adr(register, address):
        immediate = (address - cursor) & 0x1FFFFF
        emit(0x10000000 | ((immediate & 3) << 29) | ((immediate >> 2) << 5) | register)

    def check_result():
        immediate = ((failure - cursor) // 4) & 0x7FFFF
        emit(0x35000000 | (immediate << 5))  # cbnz w0, failure

    def svc(number):
        emit(0xD4000001 | (number << 5))
        check_result()

    def send(handle, packet, result_offset=None, *, domain=False, receive=False):
        adr(11, rodata_base + len(rodata))
        raw = struct.pack(f"<{len(packet)}I", *packet)
        raw = raw.ljust((len(raw) + 15) & ~15, b"\0")
        rodata.extend(raw)
        for offset in range(0, len(raw), 16):
            scaled = (offset // 8) << 15
            emit(0xA9401965 | scaled)  # ldp x5, x6, [x11, #offset]
            emit(0xA9001B45 | scaled)  # stp x5, x6, [x26, #offset]
        descriptor_start = 5 if packet[1] & 0x80000000 else 2
        if receive:
            emit(0xB9000344 | ((descriptor_start + 1) << 10))  # store receive address low
            emit(0xD360FC85)  # lsr x5, x4, #32
            emit(0x53040CA6)  # lsl w6, w5, #28 (address bits 32–35)
            emit(0x53047CA5)  # lsr w5, w5, #4 (address bits 36+)
            emit(0x2A0508C6)  # orr w6, w6, w5, lsl #2
            if packet[descriptor_start + 2] & 3:
                emit(0x110004C6)  # add w6, w6, #1 (NonSecure mode)
            emit(0xB9000346 | ((descriptor_start + 2) << 10))  # store receive address high and mode
        if domain:
            raw_start = descriptor_start + (3 if receive else 0)
            object_word = ((raw_start + 3) & ~3) + 1
            emit(0xB9000343 | (object_word << 10))  # store domain object ID after alignment
        emit(0x2A0003E0 | (handle << 16))  # mov w0, whandle
        svc(0x21)
        if result_offset is not None:
            emit(0xB9400340 | ((result_offset // 4) << 10))  # ldr w0, [x26, #result_offset]
            check_result()

    def close(handle):
        emit(0x2A0003E0 | (handle << 16))
        svc(0x16)

    sfci = 0x49434653
    adr(1, rodata_base)
    svc(0x1F)
    emit(0x2A0103F3)  # mov w19, w1 (sm: handle)
    send(19, (5, 8, 0, 0, sfci, 0, 3, 0, 0, 0), 0x18)  # CMIF QueryPointerBufferSize
    send(19, (0x10, 0x80000000, 1, 0, 0), 0x8)  # TIPC RegisterClient
    send(19, (0x11, 2, 0x00746573, 0), 0x10)  # TIPC GetServiceHandle("set")
    emit(0xB9400F47)  # ldr w7, [x26, #0xc] (moved handle)
    send(19, (0x11, 2, 0x2D707366, 0x00767273), 0x10)  # TIPC GetServiceHandle("fsp-srv")
    emit(0xB9400F48)  # ldr w8, [x26, #0xc] (moved handle)
    send(19, (0x14, 0x80000000, 1, 0, 0), 0x8)  # TIPC DetachClient
    close(19)

    send(8, (5, 8, 0, 0, sfci, 0, 0, 0, 0, 0), 0x18)  # ConvertCurrentObjectToDomain
    emit(0xB9402343)  # ldr w3, [x26, #0x20] (root object ID)
    initialize = (4, 0x8000000E, 1, 0, 0, 0, 0, 0, 0x00180001, 0, 0, 0, sfci, 0, 1, 0, 0, 0, 0)
    send(8, initialize, 0x28, domain=True)  # SetCurrentProcess
    send(8, (4, 12, 0, 0, 0x00100001, 0, 0, 0, sfci, 0, 200, 0, 0, 0), 0x28, domain=True)
    emit(0xB9403343)  # ldr w3, [x26, #0x30] (IStorage object from OpenDataStorageByCurrentProcess)
    send(8, (4, 12, 0, 0, 0x00100001, 0, 0, 0, sfci, 0, 4, 0, 0, 0), 0x28, domain=True)  # GetSize
    emit(0xB9403340)  # ldr w0, [x26, #0x30] (image size)
    emit(0x51000000 | (len(build_boot_nso()) << 10))  # sub w0, w0, #main NSO size
    check_result()
    emit(0xD10043FF)  # sub sp, sp, #16 (output buffer)
    emit(0x910003E4)  # mov x4, sp
    read = (0x01000004, 16, 4, 0, 1, 0, 0, 0, 0x00200001, 0, 0, 0, sfci, 0, 0, 0, 0x44, 0, 4, 0, 0)
    send(8, read, 0x28, domain=True, receive=True)  # IStorage::Read
    emit(0xB9400082)  # ldr w2, [x4] (main NSO build ID bytes at 0x44)
    emit(0x910043FF)  # add sp, sp, #16
    send(8, (4, 8, 0, 0, 2, 0, 0, 0, 0, 0), domain=True)  # Close storage object
    close(8)
    emit(0x2A1F03E8)  # mov w8, wzr

    send(7, (5, 8, 0, 0, sfci, 0, 0, 0, 0, 0), 0x18)  # CMIF ConvertCurrentObjectToDomain
    emit(0xB9402343)  # ldr w3, [x26, #0x20] (root object ID)
    send(7, (4, 12, 0, 0, 0x00100001, 0, 0, 0, sfci, 0, 0, 0, 0, 0), 0x28, domain=True)  # GetLanguageCode
    emit(0xF9401B53)  # ldr x19, [x26, #0x30] (LanguageCode)
    emit(0xD10043FF)  # sub sp, sp, #16 (two output LanguageCodes)
    emit(0x910003E4)  # mov x4, sp
    language_list = (0x01000004, 12, 16, 0, 0, 0, 0, 0, 0x00100001, 0, 0, 0, sfci, 0, 5, 0, 0)
    send(7, language_list, 0x28, domain=True, receive=True)  # GetAvailableLanguageCodes2
    emit(0xB9403340)  # ldr w0, [x26, #0x30] (written entry count)
    emit(0x51000800)  # sub w0, w0, #2
    check_result()
    emit(0xF9400484)  # ldr x4, [x4, #8] (en-US)
    emit(0x910043FF)  # add sp, sp, #16
    send(7, (4, 8, 0, 0, 2, 0, 0, 0, 0, 0), domain=True)  # Close domain object
    close(7)
    emit(0xAA0F03E0)  # mov x0, x15
    emit(0xAA1003E1)  # mov x1, x16
    emit(0xD65F03C0)  # ret
    return rodata


def build_peer_nso():
    instructions = {
        0x00: 0x14000010,  # b 0x40
        0x40: 0x10007E0D,  # adr x13, 0x1000
        0x44: 0xF94001AE,  # ldr x14, [x13] (main's exported data)
        0x48: 0xF94001C9,  # ldr x9, [x14]
        0x4C: 0xD1009D29,  # sub x9, x9, #39
        0x50: 0x1400001C,  # b 0xc0

        0x60: 0x10007D4F,  # adr x15, 0x1008 (DT_INIT)
        0x64: 0xF94001EF,  # ldr x15, [x15]
        0x68: 0xD2800050,  # mov x16, #2
        0x6C: 0xF90001F0,  # str x16, [x15]
        0x70: 0xD65F03C0,  # ret

        0x80: 0x10007C4F,  # adr x15, 0x1008 (DT_INIT_ARRAY[0])
        0x84: 0xF94001EF,  # ldr x15, [x15]
        0x88: 0xF94001F0,  # ldr x16, [x15]
        0x8C: 0x91000E10,  # add x16, x16, #3
        0x90: 0xF90001F0,  # str x16, [x15]
        0x94: 0xD65F03C0,  # ret

        0xA0: 0x10007B4F,  # adr x15, 0x1008 (DT_INIT_ARRAY[1])
        0xA4: 0xF94001EF,  # ldr x15, [x15]
        0xA8: 0xF94001F0,  # ldr x16, [x15]
        0xAC: 0x8B100210,  # add x16, x16, x16
        0xB0: 0xF90001F0,  # str x16, [x15]
        0xB4: 0xD65F03C0,  # ret

        0xC0: 0xAA0003EF,  # mov x15, x0
        0xC4: 0xAA0103F0,  # mov x16, x1
        0xC8: 0x2A1F03E1,  # mov w1, wzr (an invalid handle)
        0xCC: 0xD40004A1,  # svc #0x25 (GetThreadId)
        0xD0: 0x2A0003F8,  # mov w24, w0 (kernel result)
        0xD4: 0x128FFFE1,  # mov w1, #0xffff8000 (current thread)
        0xD8: 0xF100033F,  # cmp x25, #0
        0xDC: 0x1A811321,  # csel w1, w25, w1, ne (use thread handle if supplied)
        0xE0: 0xD40004A1,  # svc #0x25 (GetThreadId)
        0xE4: 0x35000200,  # cbnz w0, 0x124
        0xE8: 0xAA0103F5,  # mov x21, x1
        0xEC: 0xAA1003E1,  # mov x1, x16
        0xF0: 0xAA0F03E0,  # mov x0, x15
        0xF4: 0xD53BD076,  # mrs x22, tpidrro_el0
        0xF8: 0xF940C2D6,  # ldr x22, [x22, #0x180]
        0xFC: 0xAA1B03E2,  # mov x2, x27
        0x100: 0xD53BD07A,  # mrs x26, tpidrro_el0
        0x104: 0xAA1A03E0,  # mov x0, x26
        0x108: 0xD40000C1,  # svc #6 (QueryMemory)
        0x10C: 0x350000C0,  # cbnz w0, 0x124
        0x110: 0xF940075C,  # ldr x28, [x26, #8] (heap size)
        0x114: 0xB940135D,  # ldr w29, [x26, #16] (memory type)
        0x118: 0x14000005,  # b 0x12c (service IPC)

        0x124: 0xD41FFFE1,  # svc #0xffff (fixture failure)
        0x128: 0xD65F03C0,  # ret
    }
    rodata_base = 0x800
    rodata = add_peer_ipc(instructions, rodata_base)
    text = bytearray(max(instructions) + 4)
    for offset, word in instructions.items():
        struct.pack_into("<I", text, offset, word)

    base = 0x1000
    data = bytearray(0x200)
    mod0 = 8
    end = base + len(data)
    struct.pack_into("<I", text, 4, mod0)
    struct.pack_into("<4s6i", text, mod0, b"MOD0", base + 0x10 - mod0, end - mod0,
                     end - mod0, base - mod0, base - mod0, end - mod0)

    names = b"\0biwa_fixture_tick\0fixture_data\0fixture_startup\0"
    data[0xD0:0xD0 + len(names)] = names
    struct.pack_into("<IBBHQQ", data, 0x128, names.index(b"biwa_fixture_tick"), 0x12, 0, 1, 0x40, 0x14)
    struct.pack_into("<IBBHQQ", data, 0x140, names.index(b"fixture_data"), 0x11, 0, 0, 0, 0)
    struct.pack_into("<IBBHQQ", data, 0x158, names.index(b"fixture_startup"), 0x11, 0, 0, 0, 0)
    struct.pack_into("<2I", data, 0x170, 1, 4)

    # Import slots come first. The initializer array is populated by RELA.
    relocations = [(0x1000, (2 << 32) | 1025, 0), (0x1008, (3 << 32) | 1025, 0),
                   (0x11F0, 1027, 0x80), (0x11F8, 1027, 0xA0)]
    for index, item in enumerate(relocations):
        struct.pack_into("<QQq", data, 0x190 + index * 24, *item)
    dynamic = [
        (4, base + 0x170), (5, base + 0xD0), (6, base + 0x110), (10, len(names)), (11, 24),
        (7, base + 0x190), (8, len(relocations) * 24), (9, 24),
        (12, 0x60), (25, base + 0x1F0), (27, 16), (0, 0),
    ]
    for index, (tag, value) in enumerate(dynamic):
        struct.pack_into("<QQ", data, 0x10 + index * 16, tag, value)
    return pack_nso(text, rodata, data, rodata_base, base, 0, bytes(reversed(range(32))))


def build_frame_nso(shaders=None, shader_constants=None):
    rodata_base, data_base = 0x1000, 0x2000
    device_builder, queue_builder, pool_builder = 0x2100, 0x2140, 0x2180
    texture_builder, window_builder = 0x21C0, 0x2240
    targets, index, handles = 0x2280, 0x2288, 0x2290
    first_color, second_color, buffer_builder = 0x22A0, 0x22B0, 0x2300
    device, queue, window, command, texture, pool = 0x3000, 0x6000, 0x8000, 0x8180, 0x8220, 0x8300
    buffer = 0x8400
    pool_storage, pool_bytes = 0x9000, 0x4000
    vertex_offset = 0x3000
    uniform_offset, uniform_values = 0x100, 0x22C0
    positions = [(-0.75, -0.75), (0.75, -0.75), (0, 0.75)]
    if shaders:
        positions.extend([(-1, 1), (-0.5, 1), (-1, 0.5)])
    stride = struct.calcsize('<ff4B')
    vertex_bytes = len(positions) * stride
    bootstrap, fail = 0xF00, 0xEF0
    shader_pool, program, shader_storage = 0x8440, 0x8540, 0xD000
    shader_data, shader_data_ext, control_base = 0x2340, 0x2380, 0xE000
    attrib, attrib_copy, stream, stream_copy = 0x2360, 0x2364, 0x2368, 0x2370

    code = {0: 0x14000010, bootstrap: 0xD65F03C0, fail: 0xD41FFFE1, fail + 4: 0xD65F03C0}
    rodata = bytearray()
    names = {}
    cursor = 0x40
    device_ready = False

    def emit(word):
        nonlocal cursor
        code[cursor] = word
        cursor += 4

    def adr(rd, address):
        immediate = (address - cursor) & 0x1FFFFF
        emit(0x10000000 | ((immediate & 3) << 29) | ((immediate >> 2) << 5) | rd)

    def name(rd, text):
        if text not in names:
            names[text] = rodata_base + len(rodata)
            rodata.extend(text.encode("ascii") + b"\0")
        adr(rd, names[text])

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
        if device_ready:
            adr(0, device)
        else:
            immediate(0, 0)
        name(1, procedure)
        blr(19)
        cbz(0, fail)
        move(17, 0)

    def call(procedure, addresses=(), values=(), registers=()):
        lookup(procedure)
        for reg, address in addresses:
            adr(reg, address)
        for reg, value in values:
            immediate(reg, value)
        for reg, source in registers:
            move(reg, source)
        blr(17)

    def configure(prefix, builder, device_first=False):
        steps = (
            (f"nvn{prefix}BuilderSetDefaults", ((0, builder),)),
            (f"nvn{prefix}BuilderSetDevice", ((0, builder), (1, device))),
        )
        for name, addresses in (reversed(steps) if device_first else steps):
            call(name, addresses)

    def initialize(prefix, obj, source):
        call(f"nvn{prefix}Initialize", ((0, obj), (1, source)))
        cbz(0, fail)

    name(0, "nvnDeviceGetProcAddress")
    emit(0x94000000 | (((bootstrap - cursor) // 4) & 0x3FFFFFF))
    cbz(0, fail)
    move(19, 0)

    immediate(0, 0)
    name(1, "nvnBiwaUnsupported")
    blr(19)
    cbz(0, fail)  # Lookup returns a diagnostic thunk. The frame does not call it.

    call("nvnDeviceBuilderSetDefaults", ((0, device_builder),))
    initialize("Device", device, device_builder)
    device_ready = True

    configure("Queue", queue_builder)
    initialize("Queue", queue, queue_builder)

    configure("MemoryPool", pool_builder)
    call("nvnMemoryPoolBuilderSetStorage", ((0, pool_builder), (1, pool_storage)), ((2, pool_bytes),))
    call("nvnMemoryPoolBuilderSetFlags", ((0, pool_builder),), ((1, 0x24),))
    initialize("MemoryPool", pool, pool_builder)
    call("nvnMemoryPoolMap", ((0, pool),))
    cbz(0, fail)
    emit(0xF900001F)  # str xzr, [x0]

    if shaders:
        call("nvnMemoryPoolBuilderSetStorage", ((0, pool_builder), (1, shader_storage)), ((2, 0x1000),))
        call("nvnMemoryPoolBuilderSetFlags", ((0, pool_builder),), ((1, 0x64),))
        initialize("MemoryPool", shader_pool, pool_builder)
        call("nvnMemoryPoolGetBufferAddress", ((0, shader_pool),))
        cbz(0, fail)
        for i in range(len(shaders)):
            if i:
                emit(0x91080000)  # add x0, x0, #0x200
            adr(2, shader_data + 16 * i)
            adr(3, control_base + 0x880 * i)
            emit(0xA9000C40)  # stp x0, x3, [x2]
            adr(2, shader_data_ext + 24 * i)
            emit(0xA9000C40)  # stp x0, x3, [x2]
        initialize("Program", program, device)
        call("nvnProgramSetShaders", ((0, program), (2, shader_data)), ((1, len(shaders)),))
        cbz(0, fail)

        call("nvnProgramSetShadersExt", ((0, program), (2, shader_data_ext)), ((1, len(shaders)),))
        cbz(0, fail)

        # The renderer retains the code and control data after SetShaders returns.
        for address in (shader_storage, shader_storage + 0x200, control_base, control_base + 0x880, shader_data, shader_data_ext):
            adr(2, address)
            emit(0xF900005F)  # str xzr, [x2]
        call("nvnMemoryPoolFinalize", ((0, shader_pool),))

        call("nvnVertexAttribStateSetDefaults", ((0, attrib),))
        call("nvnVertexAttribStateSetFormat", ((0, attrib),), ((1, 0x16), (2, 0)))
        call("nvnVertexAttribStateSetStreamIndex", ((0, attrib),), ((1, 0),))
        call("nvnVertexStreamStateSetDefaults", ((0, stream),))
        call("nvnVertexStreamStateSetStride", ((0, stream),), ((1, stride),))
        for source, copy, load, store, zero in ((attrib, attrib_copy, 0xB9400043, 0xB9000083, 0xB900005F),
                                                (stream, stream_copy, 0xF9400043, 0xF9000083, 0xF900005F)):
            adr(2, source)
            adr(4, copy)
            emit(load)
            emit(store)
            emit(zero)

    configure("Buffer", buffer_builder)
    buffer_bytes = uniform_offset + 12 if shaders else vertex_bytes
    call("nvnBufferBuilderSetStorage", ((0, buffer_builder), (1, pool)), ((2, vertex_offset), (3, buffer_bytes)))
    initialize("Buffer", buffer, buffer_builder)
    call("nvnBufferGetAddress", ((0, buffer),))
    cbz(0, fail)
    move(24, 0)
    if shaders:
        emit(0x91040319)  # add x25, x24, #0x100

    configure("Texture", texture_builder, device_first=True)
    call("nvnTextureBuilderSetTarget", ((0, texture_builder),), ((1, 1),))
    call("nvnTextureBuilderSetFormat", ((0, texture_builder),), ((1, 0x25),))
    call("nvnTextureBuilderSetSize2D", ((0, texture_builder),), ((1, 48), (2, 32)))
    call("nvnTextureBuilderSetStorage", ((0, texture_builder), (1, pool)), ((2, 0x1000),))
    initialize("Texture", texture, texture_builder)

    adr(3, texture)
    adr(2, targets)
    emit(0xF9000043)  # str x3, [x2]
    configure("Window", window_builder)
    call("nvnWindowBuilderSetTextures", ((0, window_builder), (2, targets)), ((1, 1),))
    initialize("Window", window, window_builder)

    initialize("CommandBuffer", command, device)
    call("nvnQueueAcquireTexture", ((0, queue), (1, window), (2, index)))
    cbz(0, fail, nonzero=True)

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
        emit(0x321F03E3 if mask == 2 else 0x32000FE3)  # orr w3, wzr, #mask
        blr(17)

        # The snapshot must survive changing guest memory before the queue submits.
        adr(2, color + (4 if mask == 2 else 0))
        emit(0xB900005F)  # str wzr, [x2]

        if mask == 2:
            lookup("nvnCommandBufferBindVertexBuffer")
            adr(0, command)
            immediate(1, 0)
            move(2, 24)
            immediate(3, vertex_bytes)
            blr(17)
            if shaders:
                call("nvnCommandBufferBindVertexAttribState", ((0, command), (2, attrib_copy)), ((1, 1),))
                call("nvnCommandBufferBindVertexStreamState", ((0, command), (2, stream_copy)), ((1, 1),))
                call("nvnCommandBufferBindProgram", ((0, command), (1, program)), ((2, 0x1F),))
                call("nvnCommandBufferBindUniformBuffer", ((0, command),), ((1, 1), (2, 0), (4, 12)), ((3, 25),))
                # Instances 0 and 1 shade disjoint pixels. Instance 2 must clip before overwriting the center.
                for first, base_instance in ((0, 0), (3, 1), (0, 2)):
                    # Recorded writes before and after the corner draw must stay in order at submission.
                    if base_instance:
                        call("nvnCommandBufferUpdateUniformBuffer",
                             ((0, command), (5, uniform_values + 4 * (base_instance - 1))),
                             ((2, 8), (3, 4), (4, 4)), ((1, 25),))
                    call("nvnCommandBufferDrawArraysInstanced", ((0, command),),
                         ((1, 4), (2, first), (3, 3), (4, base_instance), (5, 1)))
                call("nvnCommandBufferBindUniformBuffer", ((0, command),), ((1, 1), (2, 0), (3, 0), (4, 0)))
                # Instance 1 is visible in the default depth range, but must clip after switching modes.
                call("nvnDeviceSetDepthMode", ((0, device),), ((1, 1),))
                call("nvnCommandBufferDrawArraysInstanced", ((0, command),),
                     ((1, 4), (2, 0), (3, 3), (4, 1), (5, 1)))
            else:
                call("nvnCommandBufferDrawArrays", ((0, command),), ((1, 4), (2, 0), (3, len(positions))))

        lookup("nvnCommandBufferEndRecording")
        adr(0, command)
        blr(17)
        adr(2, handle)
        emit(0xF9000040)  # str x0, [x2]

    if shaders:
        call("nvnProgramFinalize", ((0, program),))

    # Supply the final vertex values after recording. DrawArrays should read them at submission.
    for i, (x, _) in enumerate(positions):
        adr(2, pool_storage + vertex_offset + i * stride)
        bits = struct.unpack("<I", struct.pack("<f", x))[0]
        emit(0x52A00003 | ((bits >> 16) << 5))  # movz w3, #high16, lsl #16
        emit(0xB9000043)  # str w3, [x2]
    lookup("nvnQueueSubmitCommands")
    adr(0, queue)
    immediate(1, 2)
    adr(2, handles)
    blr(17)
    for i in range(len(positions)):
        adr(2, pool_storage + vertex_offset + i * stride)
        emit(0xB900005F)  # These writes occur after the submitted draw has consumed the vertices.

    lookup("nvnQueuePresentTexture")
    adr(0, queue)
    adr(1, window)
    adr(2, index)
    emit(0xB9400042)  # ldr w2, [x2]
    blr(17)

    for handle in (handles, handles + 8):
        lookup("nvnDeviceFinalizeCommandHandle")
        adr(0, device)
        adr(1, handle)
        emit(0xF9400021)  # ldr x1, [x1]
        blr(17)
    for prefix, obj in (("CommandBuffer", command), ("Window", window), ("Texture", texture),
                        ("Buffer", buffer), ("MemoryPool", pool), ("Queue", queue), ("Device", device)):
        call(f"nvn{prefix}Finalize", ((0, obj),))

    emit(0xD40000E1)  # svc #7
    emit(0xD65F03C0)  # ret

    if cursor > fail or rodata_base + len(rodata) > data_base:
        raise ValueError("NVN fixture sections overlap")
    extra_base = data_base + 0x90
    data_end = control_base + 0x880 * len(shaders) if shaders else pool_storage + pool_bytes
    extra_data = bytearray(data_end - extra_base)
    struct.pack_into("<i", extra_data, index - extra_base, -1)
    struct.pack_into("<4f", extra_data, first_color - extra_base, 32 / 255, 0, 192 / 255, 1)
    struct.pack_into("<4f", extra_data, second_color - extra_base, 0, 128 / 255, 0, 0)
    for i, (_, y) in enumerate(positions):
        struct.pack_into("<ff4B", extra_data, pool_storage + vertex_offset - extra_base + i * stride,
                         0, y, 224, 48, 16, 255)
    if shaders:
        struct.pack_into("<2f", extra_data, uniform_values - extra_base, 0.25, 0.75)
        struct.pack_into("<2f", extra_data, pool_storage + vertex_offset + uniform_offset + 4 - extra_base, 1.0, 1.0)
        for i, shader in enumerate(shaders):
            code_start = shader_storage - extra_base + 0x200 * i
            constants = shader_constants[i] if shader_constants else b""
            image = shader + constants
            assert len(image) <= 0x200
            extra_data[code_start:code_start + len(image)] = image
            control = control_base - extra_base + 0x880 * i
            struct.pack_into("<I", extra_data, control, 0x98761234)
            struct.pack_into("<I", extra_data, control + 0x20, 0x880)
            if constants:
                struct.pack_into("<I", extra_data, control + 0x700, len(shader))
            struct.pack_into("<I", extra_data, control + 0x704, len(image))
    build_id = bytes([7 if shaders else 6]) + bytes(range(1, 32))
    return build_nso(code, bootstrap + 4, rodata, extra_data, rodata_base, data_base, build_id)


if __name__ == "__main__":
    builders = {"--boot": build_boot_nso, "--peer": build_peer_nso, "--frame": build_frame_nso}
    builder = builders[sys.argv[1]] if len(sys.argv) == 3 else build_nso
    Path(sys.argv[-1]).write_bytes(builder())
