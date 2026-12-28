# SPDX-License-Identifier: GPL-3.0-or-later

"""Encode a reproducible set of SIMD test cases for the NSO lifter."""

import hashlib
import json
import random
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "ports" / "synthetic" / "nso"))
from make_nso import build_nso


RETURN = 0xD65F0360  # RET X27, leaving X30 available as a test operand.
BASE_REGISTERS = (0, 1, 3, 31)


def vector_words(rng):
    copy_forms = (
        (0x0E000C00, ((0, 1, 2), (0, 1, 2, 3))),  # DUP general
        (0x0E000400, ((0, 1, 2), (0, 1, 2, 3))),  # DUP element
        (0x5E000400, ((0, 1, 2, 3), ())),         # DUP scalar
        (0x0E002C00, ((0, 1), (0, 1, 2))),        # SMOV
        (0x0E003C00, ((0, 1, 2), (3,))),          # UMOV
        (0x4E001C00, ((0, 1, 2, 3), ())),         # INS general
        (0x6E000400, ((0, 1, 2, 3), ())),         # INS element
    )
    for form, arrangements in copy_forms:
        for q, sizes in enumerate(arrangements):
            for size in sizes:
                for sample in range(5):
                    d, n = code_registers(rng, sample)
                    index = rng.randrange(16 >> size)
                    imm5 = (2 * index + 1) << size
                    word = form | (q << 30) | (imm5 << 16) | (n << 5) | d
                    if form == 0x6E000400:
                        word |= rng.randrange(16) << 11
                    yield word

    for form in (0x1E260000, 0x1E270000, 0x9E660000, 0x9E670000, 0x9EAE0000, 0x9EAF0000, 0x7EE08800):
        for sample in range(8):
            d, n = code_registers(rng, sample)
            yield form | (n << 5) | d

    for q in range(2):
        for size in range(3 + q):
            for sample in range(8):
                d, n = code_registers(rng, sample)
                m = d if sample in (0, 2) else rng.randrange(32)
                yield 0x0E208400 | (q << 30) | (size << 22) | (m << 16) | (n << 5) | d
                # CMEQ, CMLT, CMGE, CMLE and CMGT against zero across all lane widths.
                for form in (0x0E209800, 0x0E20A800, 0x2E208800, 0x2E209800, 0x0E208800):
                    yield form | (q << 30) | (size << 22) | (n << 5) | d
                compare = n if sample in (1, 3) else m
                # Equal operands, distinct inputs, and aliased destinations in all arrangements.
                for form in (0x2E208C00, 0x2E203400, 0x2E203C00, 0x0E203400, 0x0E203C00):
                    yield form | (q << 30) | (size << 22) | (compare << 16) | (n << 5) | d
                if size < 3:
                    yield 0x2E20AC00 | (q << 30) | (size << 22) | (m << 16) | (n << 5) | d
                    bits = 8 << size
                    shift = (1, bits)[sample] if sample < 2 else rng.randrange(1, bits + 1)
                    yield 0x0F008400 | (q << 30) | ((2 * bits - shift) << 16) | (n << 5) | d
        for kind in range(8):
            form = 0x0E201C00 | (q << 30) | ((kind & 4) << 27) | ((kind & 3) << 22)
            for sample in range(6):
                d, n = code_registers(rng, sample)
                m = d if sample in (2, 3) else rng.randrange(32)
                yield form | (m << 16) | (n << 5) | d
        for sample in range(8):
            d, n = code_registers(rng, sample)
            yield 0x2E205800 | (q << 30) | (n << 5) | d  # NOT

        for op in range(2):
            for cmode in range(16):
                if cmode == 15 and op and not q:
                    continue
                imm = rng.randrange(256)
                yield (0x0F000400 | (q << 30) | (op << 29) | ((imm >> 5) << 16)
                       | (cmode << 12) | ((imm & 31) << 5) | rng.randrange(32))


    for q in range(2):
        for index in range(8 << q):
            yield 0x2E000000 | (q << 30) | (4 << 16) | (index << 11) | (4 << 5) | 4
        for last in range(4):
            for extend in range(2):
                yield (0x0E000000 | (q << 30) | (31 << 16) | (last << 13)
                       | (extend << 12) | (31 << 5) | 31)

    # Immediate shifts including full-width right shifts and both source halves of widening shifts.
    for q in range(2):
        for size in range(3 + q):
            bits = 8 << size
            for sample in range(6):
                d, n = code_registers(rng, sample)
                regs = (q << 30) | (n << 5) | d
                left = (0, bits - 1)[sample] if sample < 2 else rng.randrange(bits)
                right = (bits, 1)[sample] if sample < 2 else rng.randrange(1, bits + 1)
                for form in (0, 0x10000000) if size == 3 else (0,):
                    yield 0x0F005400 | form | ((bits + left) << 16) | regs
                    for signedness in (0, 1 << 29):
                        yield 0x0F000400 | signedness | form | ((2 * bits - right) << 16) | regs
                if size < 3:
                    yield 0x2E213800 | (size << 22) | regs
                    for signedness in (0, 1 << 29):
                        yield 0x0F00A400 | signedness | ((bits + left) << 16) | regs
    yield 0x2F10A401  # USHLL V1.4S, V0.4H, #0
    yield 0x4F3F5421  # SHL V1.4S, V1.4S, #31
    yield 0x4F210421  # SSHR V1.4S, V1.4S, #31

    # CMHS, ADDP, UMAXP and UMINP, including the in-place forms in libnx string scans.
    for form in (0x2E203C00, 0x0E20BC00, 0x2E20A400, 0x2E20AC00):
        for q in range(2):
            for size in range(3 + (q if form in (0x2E203C00, 0x0E20BC00) else 0)):
                for sample in range(5):
                    d, n = code_registers(rng, sample)
                    m = d if sample in (1, 2) else rng.randrange(32)
                    yield form | (q << 30) | (size << 22) | (m << 16) | (n << 5) | d

    # Across-vector ADDV, SMAXV, UMAXV, SMINV, UMINV.
    for form in (0x0E31B800, 0x0E30A800, 0x2E30A800, 0x0E31A800, 0x2E31A800):
        for q, sizes in enumerate(((0, 1), (0, 1, 2))):
            for size in sizes:
                for sample in range(8):
                    d, n = code_registers(rng, sample)
                    yield form | (q << 30) | (size << 22) | (n << 5) | d
    yield 0x6EB1A863  # UMINV S3, V3.4S from the SDK's memchr path.

    yield 0x0E612BBD  # XTN V29.4H, V29.4S.
    for q in range(2):
        for size in range(3):
            for sample in range(5):
                d, n = code_registers(rng, sample)
                yield 0x0E212800 | (q << 30) | (size << 22) | (n << 5) | d

    yield 0x0EA00A32  # REV64 V18.2S, V17.2S.
    for form, container in ((0x0E201800, 1), (0x2E200800, 2), (0x0E200800, 3)):
        for q in range(2):
            for size in range(container):
                for sample in range(5):
                    d, n = code_registers(rng, sample)
                    yield form | (q << 30) | (size << 22) | (n << 5) | d


def code_registers(rng, sample):
    d = rng.choice([reg for reg in range(32) if reg != 27])
    n = rng.randrange(32)
    if sample == 0:
        return d, d
    if sample == 1:
        return 31, 31
    if sample == 2:
        return 30, n
    return d, n


def pair(load, size, mode, first, second, base, offset):
    return (0x2C000000 | ((size - 2) << 30) | (mode << 23) | (load << 22)
            | ((offset & 127) << 15) | (second << 10) | (base << 5) | first)


def memory_words(rng):
    for size in range(5):
        scale = ((size & 3) << 30) | ((size & 4) << 21)
        for load in range(2):
            form = scale | (load << 22)
            for base in BASE_REGISTERS:
                t = rng.randrange(32)
                registers = (base << 5) | t
                yield 0x3D000000 | form | (rng.randrange(8) << 10) | registers
                for mode in (0, 1, 3):
                    yield 0x3C000000 | form | ((rng.randrange(-64, 64) & 511) << 12) | (mode << 10) | registers
                for option, index in ((2, 6), (3, 5), (6, 7), (7, 5)):
                    yield (0x3C200800 | form | (index << 16) | (option << 13)
                           | (rng.randrange(2) << 12) | registers)
        if size >= 2:
            for load in range(2):
                for mode in range(4):
                    for base in BASE_REGISTERS:
                        first = rng.randrange(32)
                        second = first if base == 31 else rng.randrange(32)
                        yield pair(load, size, mode, first, second, base, rng.randrange(-8, 8))
            for offset in (-13, 1, 23):
                yield 0x1C000000 | ((size - 2) << 30) | ((offset & 0x7FFFF) << 5) | rng.randrange(32)
    for reg in BASE_REGISTERS[:-1]:
        yield 0xD50B7420 | reg  # DC ZVA
    yield 0xD53B00E7            # MRS X7, DCZID_EL0
    for reg in (9, 31):
        yield 0xD53B0020 | reg  # MRS Xt, CTR_EL0
        yield 0xD50B7A20 | reg  # DC CVAC
        yield 0xD50B7B20 | reg  # DC CVAU
        yield 0xD50B7E20 | reg  # DC CIVAC
        yield 0xD50B7520 | reg  # IC IVAU

    for size in range(4):
        for lane in range(16 >> size):
            index = lane << size
            form = 0x0D000000 | ((index & 8) << 27) | ((index & 7) << 10)
            form |= (min(size, 2) << 14) | ((size == 3) << 10)
            for load in range(2):
                yield form | (load << 22) | rng.choice((0, 0x9f0000, 0x850000)) | (1 << 5) | 31

    for q in range(2):
        for size in range(3 + q):
            for load in range(2):
                for post in (0, 0x9f0000, 0x850000):
                    for opcode in (0, 8):
                        yield (0x0C000000 | (q << 30) | (load << 22) | post | (opcode << 12)
                               | (size << 10) | (1 << 5) | 31)
            for form in (0x0e001800, 0x0e005800, 0x0e002800, 0x0e006800, 0x0e003800, 0x0e007800):
                yield form | (q << 30) | (size << 22) | (4 << 16) | (3 << 5) | 4
    # LD1/ST1 with 1-4 consecutive registers, including lists wrapping V31.
    for q in range(2):
        for size in range(4):
            for load in range(2):
                for post in (0, 0x9f0000, 0x850000):
                    for opcode in (7, 10, 6, 2):
                        yield (0x0C000000 | (q << 30) | (load << 22) | post | (opcode << 12)
                               | (size << 10) | (1 << 5) | 31)
    yield 0x4D40C900  # LD1R {V0.4S}, [X8] as used by the retail startup path.
    for q in range(2):
        for size in range(4):
            for regs in range(4):
                form = 0x0D40C000 | (q << 30) | ((regs & 1) << 21) | ((regs & 2) << 12) | (size << 10)
                yield form | (1 << 5) | 31
                yield form | 0x9F0000 | (31 << 5) | 31
                yield form | 0x850000 | (1 << 5) | 31


def fp_words(rng):
    for dbl in range(2):
        for sample in range(8):
            d, n = code_registers(rng, sample)
            yield 0x1E204000 | (dbl << 22) | (n << 5) | d  # FMOV (register)
            yield 0x1E201000 | (dbl << 22) | (rng.randrange(256) << 13) | d  # FMOV (immediate)
    for form in (0x1F000000, 0x1F008000, 0x1F200000, 0x1F208000):  # FMADD, FMSUB, FNMADD, FNMSUB
        for dbl in range(2):
            for sample in range(8):
                d, n = code_registers(rng, sample)
                m = d if sample % 2 == 0 else rng.randrange(32)
                a = n if sample % 2 else rng.randrange(32)
                yield form | (dbl << 22) | (m << 16) | (a << 10) | (n << 5) | d
    # Scalar integer conversions, including XZR/WZR destinations on FP-to-integer forms.
    for opc in (0, 1, 2, 3, 4, 5, 8, 9, 16, 17, 24, 25):
        for sf in range(2):
            for dbl in range(2):
                for sample in range(4):
                    d, n = code_registers(rng, sample)
                    yield 0x1E200000 | (opc << 16) | (sf << 31) | (dbl << 22) | (n << 5) | d
    for sf in range(2):
        for dbl in range(2):
            for unsigned_conv in range(2):
                for sample, fractional_bits in enumerate((1, 16, 32 << sf)):
                    d, n = code_registers(rng, sample)
                    yield (0x1E180000 | (sf << 31) | (dbl << 22) | (unsigned_conv << 16)
                           | ((64 - fractional_bits) << 10) | (n << 5) | d)
    for dbl in range(2):
        for unsigned_conv in range(2):
            for sample in range(8):
                d, n = code_registers(rng, sample)
                yield 0x5EA1B800 | (unsigned_conv << 29) | (dbl << 22) | (n << 5) | d
    # Arithmetic, then register compares.
    scalar = (0x1E202800, 0x1E203800, 0x1E200800, 0x1E201800,
              0x1E204800, 0x1E205800, 0x1E206800, 0x1E207800,
              0x1E208800, 0x7EA0D400, 0x5E20E400, 0x7E20E400, 0x7EA0E400)
    packed = (0x0E20D400, 0x0EA0D400, 0x2E20DC00, 0x2E20FC00,
              0x0E20F400, 0x0EA0F400, 0x0E20C400, 0x0EA0C400,
              0x2EA0D400, 0x0E20E400, 0x2E20E400, 0x2EA0E400)
    for forms, arrangements in ((scalar, ((0, 0), (0, 1))), (packed, ((0, 0), (1, 0), (1, 1)))):
        for form in forms:
            for q, dbl in arrangements:
                for sample in range(5):
                    d, n = code_registers(rng, sample)
                    m = d if sample == 2 else n if sample == 3 else rng.randrange(32)
                    yield form | (q << 30) | (dbl << 22) | (m << 16) | (n << 5) | d

    zero_comparisons = (0x0EA0D800, 0x2EA0C800, 0x0EA0C800, 0x2EA0D800, 0x0EA0E800)
    for form in zero_comparisons:
        for arrangement in (0, 0x40000000, 0x40400000, 0x50000000, 0x50400000):
            d, n = code_registers(rng, rng.randrange(6))
            yield form | arrangement | (n << 5) | d
    for dbl in range(2):
        for signal in range(2):
            for zero in range(2):
                m = 0 if zero else rng.randrange(32)
                yield 0x1E202000 | (dbl << 22) | (m << 16) | (rng.randrange(32) << 5) | (signal << 4) | (zero << 3)
            for condition in (0, 1, 8, 14):
                for sample in range(2):
                    n = rng.randrange(32)
                    m = n if sample else rng.randrange(32)
                    yield (0x1E200400 | (dbl << 22) | (m << 16) | (condition << 12) | (n << 5)
                           | (signal << 4) | rng.randrange(16))
    for source, dest in ((0, 1), (1, 0), (0, 3), (3, 0), (1, 3), (3, 1)):
        for sample in range(4):
            d, n = code_registers(rng, sample)
            yield 0x1E224000 | (source << 22) | (dest << 15) | (n << 5) | d
    for q in range(2):
        for dbl in range(2):
            for sample in range(4):
                d, n = code_registers(rng, sample)
                yield 0x0E216800 | (q << 30) | (dbl << 22) | (n << 5) | d
    for form in (0x5E21D800, 0x7E21D800):  # Scalar SIMD SCVTF/UCVTF.
        for dbl in range(2):
            for sample in range(5):
                d, n = code_registers(rng, sample)
                yield form | (dbl << 22) | (n << 5) | d
    for dbl in range(2):
        for sample, predicate in enumerate((0, 1, 10, 12, 14)):
            d, n = code_registers(rng, sample)
            m = d if sample % 2 else n
            yield 0x1E21C000 | (dbl << 22) | (n << 5) | d
            yield 0x1E214000 | (dbl << 22) | (n << 5) | d
            yield 0x1E20C000 | (dbl << 22) | (n << 5) | d
            yield 0x1E200C00 | (dbl << 22) | (m << 16) | (predicate << 12) | (n << 5) | d
    for dbl in range(2):
        for mode in (0, 1, 2, 3, 4, 6, 7):
            for sample in range(3):
                d, n = code_registers(rng, sample)
                yield 0x1E244000 | (dbl << 22) | (mode << 15) | (n << 5) | d
    for q, dbl in ((0, 0), (1, 0), (1, 1)):
        for sample in range(5):
            d, n = code_registers(rng, sample)
            m = d if sample % 2 else n
            for form in (0x0E20CC00, 0x0EA0CC00, 0x2E20D400, 0x0EA0FC00,
                         0x2E20F400, 0x2EA0F400, 0x2E20C400, 0x2EA0C400):
                yield form | (q << 30) | (dbl << 22) | (m << 16) | (n << 5) | d
            yield 0x2EA1D800 | (q << 30) | (dbl << 22) | (n << 5) | d
    yield from (0xD53B4402, 0xD53B4422, 0xD51B4402, 0xD51B4422)  # MRS/MSR FPCR and FPSR.

    yield 0x6EA03420  # CMHI V0.4S, V1.4S, V0.4S in guard combat
    yield 0x4EA0A800  # CMLT V0.4S, V0.4S, #0 with an aliased source
    yield 0x2EA1F400  # FMINP V0.2S, V0.2S, V1.2S

    # Indexed FP multiply and accumulate. The selected element may be in the upper half
    # even for 2S, and the destination can alias either vector or the indexed source.
    yield 0x0FA892E6  # FMUL V6.2S, V23.2S, V8.S[1]
    for form in (0x0F801000, 0x0F805000, 0x0F809000, 0x2F809000):
        for arrangement, dbl in ((0, 0), (0x40000000, 0), (0x40400000, 1), (0x50000000, 0), (0x50400000, 1)):
            for index in range(4 >> dbl):
                h, l = (index, 0) if dbl else divmod(index, 2)
                for sample in range(4):
                    d, n = code_registers(rng, sample)
                    m = d if sample in (0, 2) else n if sample == 3 else rng.randrange(32)
                    yield form | arrangement | (h << 11) | (l << 21) | (m << 16) | (n << 5) | d

    yield 0x6EA0F9C5  # FNEG V5.4S, V14.4S
    for form in (0x2EA0F800, 0x0EA0F800):  # FNEG/FABS
        for q, dbl in ((0, 0), (1, 0), (1, 1)):
            for sample in range(5):
                d, n = code_registers(rng, sample)
                yield form | (q << 30) | (dbl << 22) | (n << 5) | d

    yield 0x4E218821  # Retail FRINTN V1.4S, V1.4S.
    for form in (0x0E218800, 0x0EA18800, 0x0E219800, 0x0EA19800, 0x2E218800, 0x2E219800, 0x2EA19800):
        for q, dbl in ((0, 0), (1, 0), (1, 1)):
            for sample in range(5):
                d, n = code_registers(rng, sample)
                yield form | (q << 30) | (dbl << 22) | (n << 5) | d

    yield from (0x4EA1D8D1, 0x4E26FE32, 0x6EA1F801)  # Retail FRECPE, FRECPS, FSQRT.
    for arrangement in (0, 0x40000000, 0x40400000, 0x50000000, 0x50400000):
        for sample in range(5):
            d, n = code_registers(rng, sample)
            m = d if sample & 1 else rng.randrange(32)
            yield 0x0EA1D800 | arrangement | (n << 5) | d  # FRECPE
            yield 0x0E20FC00 | arrangement | (m << 16) | (n << 5) | d  # FRECPS
            if not arrangement & 0x10000000:
                yield 0x2EA1F800 | arrangement | (n << 5) | d  # FSQRT (vector)


def main(nso_path, profile_path):
    rng = random.Random(0xB17A)
    words = list(vector_words(rng)) + list(memory_words(rng)) + list(fp_words(rng))
    # Faulting pre-index load, both post-index pairs, ZVA, a discarded load, and LD3R.
    words += [
        0x3CC10FFF,  # LDR Q31, [SP, #16]!
        pair(1, 4, 1, 30, 31, 31, 2),
        pair(0, 4, 1, 1, 2, 31, 2),
        0xD50B7420,
        0xF9400C1F,  # LDR XZR, [X0, #24]
        0x4DDFEC1F,  # LD3R {V31.2D, V0.2D, V1.2D}, [X0], #24
    ]
    entries = [0x40 + 8 * i for i in range(len(words))]
    instructions = {0: RETURN}
    for entry, word in zip(entries, words):
        instructions[entry] = word
        instructions[entry + 4] = RETURN
    entries.append(entries[-1] + 8)
    mode_probe = (
        0xD51B440A,  # MSR FPCR, X10
        0xD51B442B,  # MSR FPSR, X11
        0x2E22FC20,  # FDIV V0.2S, V1.2S, V2.2S
        0xD53B442C,  # MRS X12, FPSR
        0x2E25DC83,  # FMUL V3.2S, V4.2S, V5.2S
        0xD53B442D,  # MRS X13, FPSR
        0x1E6240E6,  # FCVT S6, D7
        0xD53B442E,  # MRS X14, FPSR
        0x1E332A50,  # FADD S16, S18, S19, with ties to even.
        0xD51B440F,  # MSR FPCR, X15, changing rounding and FZ in the same block.
        0x1E332A51,  # FADD S17, S18, S19, rounding upward.
        0x2E25DC94,  # FMUL V20.2S, V4.2S, V5.2S, with the opposite FZ setting.
        RETURN,
    )
    instructions.update({entries[-1] + 4 * i: word for i, word in enumerate(mode_probe)})
    text_size = entries[-1] + 4 * len(mode_probe)
    image = build_nso(instructions, text_size=text_size, data_base=(text_size + 0xFFF) & ~0xFFF)
    Path(nso_path).write_bytes(image)
    profile = {
        "schema_version": 1,
        "title_id": "0000000000000042",
        "revisions": [{
            "version": "vectors",
            "modules": {"main": {"build_id": image[0x40:0x60].hex(), "sha256": hashlib.sha256(image).hexdigest()}},
            "entries": [{"module": "main", "offset": hex(entry)} for entry in entries],
        }],
    }
    Path(profile_path).write_text(json.dumps(profile, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main(*sys.argv[1:])
