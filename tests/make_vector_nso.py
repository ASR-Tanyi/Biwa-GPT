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
                yield 0x0E209800 | (q << 30) | (size << 22) | (n << 5) | d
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


def main(nso_path, profile_path):
    rng = random.Random(0xB17A)
    words = list(vector_words(rng)) + list(memory_words(rng))
    # In order, a faulting load with pre-index, both pair directions with post-index, and ZVA.
    words += [
        0x3CC10FFF,  # LDR Q31, [SP, #16]!
        pair(1, 4, 1, 30, 31, 31, 2),
        pair(0, 4, 1, 1, 2, 31, 2),
        0xD50B7420,
    ]
    entries = [0x40 + 8 * i for i in range(len(words))]
    instructions = {0: RETURN}
    for entry, word in zip(entries, words):
        instructions[entry] = word
        instructions[entry + 4] = RETURN
    text_size = entries[-1] + 8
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
