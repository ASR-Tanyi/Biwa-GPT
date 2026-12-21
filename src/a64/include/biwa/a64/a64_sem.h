/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 Biwa contributors */

/* A64 instruction semantics: one source of truth for the interpreter and the generated C code
   (docs/design/04-cpu-recompiler.md, "Semantics"). Plain C17 with static inline functions; it also
   compiles as C++. Operands arrive decoded and already checked: reserved encodings never get here.
   Register number 31 is XZR unless a function says SP. Results of 32-bit forms (sf = false) are
   zero-extended into the 64-bit register. */

#ifndef BIWA_A64_SEM_H
#define BIWA_A64_SEM_H

#include <stdbool.h>
#include <stdint.h>

#include "biwa/a64/cpu.h"

#if defined(__x86_64__)
#include <xmmintrin.h>
#else
#include <fenv.h>
#endif

#ifdef __cplusplus
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wold-style-cast"
extern "C" {
#endif

#define SEM_FLAG_N 0x80000000u
#define SEM_FLAG_Z 0x40000000u
#define SEM_FLAG_C 0x20000000u
#define SEM_FLAG_V 0x10000000u

/* ---- Registers ---- */

static inline uint64_t sem_x(const BiwaCpu* cpu, unsigned r) { return r == 31 ? 0 : cpu->x[r]; }
static inline uint64_t sem_xsp(const BiwaCpu* cpu, unsigned r) { return r == 31 ? cpu->sp : cpu->x[r]; }
static inline void sem_set_x(BiwaCpu* cpu, unsigned r, uint64_t value) {
    if (r != 31) {
        cpu->x[r] = value;
    }
}
static inline void sem_set_xsp(BiwaCpu* cpu, unsigned r, uint64_t value) {
    if (r == 31) {
        cpu->sp = value;
    } else {
        cpu->x[r] = value;
    }
}
static inline uint64_t sem_width(bool sf, uint64_t value) { return sf ? value : (uint64_t)(uint32_t)value; }

/* ---- Helpers ---- */

/* AddWithCarry: a + b + carry_in at 64 or 32 bits; the flags it would set go to *nzcv. */
static inline uint64_t sem_add_with_carry(uint64_t a, uint64_t b, unsigned carry_in, bool sf, uint32_t* nzcv) {
    if (sf) {
        uint64_t sum = 0;
        const bool c1 = __builtin_add_overflow(a, b, &sum);
        const bool c2 = __builtin_add_overflow(sum, (uint64_t)carry_in, &sum);
        const uint32_t v = (uint32_t)((((a ^ sum) & (b ^ sum)) >> 63) & 1);
        *nzcv = (uint32_t)(sum >> 63) << 31 | (uint32_t)(sum == 0) << 30 | (uint32_t)(c1 || c2) << 29 | v << 28;
        return sum;
    }
    const uint32_t a32 = (uint32_t)a;
    const uint32_t b32 = (uint32_t)b;
    uint32_t sum32 = 0;
    const bool c1 = __builtin_add_overflow(a32, b32, &sum32);
    const bool c2 = __builtin_add_overflow(sum32, (uint32_t)carry_in, &sum32);
    const uint32_t v = (((a32 ^ sum32) & (b32 ^ sum32)) >> 31) & 1;
    *nzcv = (sum32 >> 31) << 31 | (uint32_t)(sum32 == 0) << 30 | (uint32_t)(c1 || c2) << 29 | v << 28;
    return sum32;
}

/* N and Z from a result, C and V clear (logical instructions). */
static inline uint32_t sem_nz(bool sf, uint64_t result) {
    const uint64_t sign = sf ? result >> 63 : (result >> 31) & 1;
    return (uint32_t)sign << 31 | (uint32_t)(sem_width(sf, result) == 0) << 30;
}

static inline uint64_t sem_ror(uint64_t value, unsigned amount, unsigned width) {
    const uint64_t mask = width == 64 ? ~(uint64_t)0 : ((uint64_t)1 << width) - 1;
    value &= mask;
    amount %= width;
    if (amount == 0) {
        return value;
    }
    return ((value >> amount) | (value << (width - amount))) & mask;
}

static inline uint64_t sem_replicate(uint64_t element, unsigned esize) {
    uint64_t out = 0;
    for (unsigned i = 0; i < 64; i += esize) {
        out |= element << i;
    }
    return out;
}

/* DecodeBitMasks from the A64 manual, for logical immediates (`immediate`) and bitfield moves.
   Returns false for a reserved encoding. */
static inline bool sem_decode_bit_masks(unsigned n, unsigned imms, unsigned immr, bool immediate, unsigned datasize,
                                        uint64_t* wmask, uint64_t* tmask) {
    const unsigned combined = (n << 6) | (~imms & 0x3F);
    if (combined == 0) {
        return false;
    }
    const unsigned len = 31u - (unsigned)__builtin_clz(combined);
    if (len < 1 || (1u << len) > datasize) {
        return false;
    }
    const unsigned levels = (1u << len) - 1;
    if (immediate && (imms & levels) == levels) {
        return false;
    }
    const unsigned s = imms & levels;
    const unsigned r = immr & levels;
    const unsigned diff = (s - r) & levels;
    const unsigned esize = 1u << len;
    const uint64_t emask = esize == 64 ? ~(uint64_t)0 : ((uint64_t)1 << esize) - 1;
    const uint64_t welem = s + 1 == 64 ? ~(uint64_t)0 : ((uint64_t)1 << (s + 1)) - 1;
    const uint64_t telem = diff + 1 == 64 ? ~(uint64_t)0 : ((uint64_t)1 << (diff + 1)) - 1;
    const uint64_t dmask = datasize == 64 ? ~(uint64_t)0 : ((uint64_t)1 << datasize) - 1;
    *wmask = sem_replicate(sem_ror(welem & emask, r, esize), esize) & dmask;
    *tmask = sem_replicate(telem & emask, esize) & dmask;
    return true;
}

/* ---- Data processing: immediate and register ----

   Value-level cores: values in, the result out; registers are read and written by the lowering's
   backend (biwa/a64/lowering.h). `sf` selects 64-bit operation; 32-bit results come back
   zero-extended, as a W register write leaves them. */

/* ADD (sub false) and SUB (sub true). */
static inline uint64_t sem_addsub(bool sf, bool sub, uint64_t a, uint64_t b) {
    return sem_width(sf, sub ? a - b : a + b);
}

/* The flags ADDS and SUBS (and CMN, CMP) set. */
static inline uint32_t sem_addsub_flags(bool sf, bool sub, uint64_t a, uint64_t b) {
    uint32_t nzcv = 0;
    (void)sem_add_with_carry(a, sub ? ~b : b, sub ? 1u : 0u, sf, &nzcv);
    return nzcv;
}

/* ADC (sub false) and SBC (sub true), with the carry from `nzcv`. */
static inline uint64_t sem_adc(bool sf, bool sub, uint64_t a, uint64_t b, uint32_t nzcv) {
    uint32_t flags = 0;
    return sem_add_with_carry(a, sub ? ~b : b, (nzcv & SEM_FLAG_C) != 0 ? 1u : 0u, sf, &flags);
}

/* The flags ADCS and SBCS set. */
static inline uint32_t sem_adc_flags(bool sf, bool sub, uint64_t a, uint64_t b, uint32_t nzcv) {
    uint32_t flags = 0;
    (void)sem_add_with_carry(a, sub ? ~b : b, (nzcv & SEM_FLAG_C) != 0 ? 1u : 0u, sf, &flags);
    return flags;
}

/* AND (opc 0), ORR (1), EOR (2), ANDS (3); `invert` gives BIC, ORN, EON, BICS. The flags of ANDS
   and BICS are sem_nz of the result. */
static inline uint64_t sem_logical(bool sf, unsigned opc, bool invert, uint64_t a, uint64_t b) {
    if (invert) {
        b = ~b;
    }
    switch (opc) {
        case 1:
            return sem_width(sf, a | b);
        case 2:
            return sem_width(sf, a ^ b);
        default:
            return sem_width(sf, a & b);
    }
}

/* MOVK: `imm16` placed at bit `shift` of the old value. (MOVZ and MOVN are constants.) */
static inline uint64_t sem_movk(bool sf, uint64_t old, unsigned shift, uint64_t imm16) {
    return sem_width(sf, (old & ~((uint64_t)0xFFFF << shift)) | (imm16 << shift));
}

/* SBFM, BFM and UBFM with the masks from sem_decode_bit_masks. BFM keeps `dst`'s other bits. */
static inline uint64_t sem_sbfm(bool sf, uint64_t src, unsigned immr, unsigned imms, uint64_t wmask, uint64_t tmask) {
    src = sem_width(sf, src);
    const uint64_t bot = sem_ror(src, immr, sf ? 64 : 32) & wmask;
    const uint64_t top = ((src >> imms) & 1) != 0 ? ~(uint64_t)0 : 0;
    return sem_width(sf, (top & ~tmask) | (bot & tmask));
}
static inline uint64_t sem_bfm(bool sf, uint64_t dst, uint64_t src, unsigned immr, uint64_t wmask, uint64_t tmask) {
    const uint64_t bot = (dst & ~wmask) | (sem_ror(sem_width(sf, src), immr, sf ? 64 : 32) & wmask);
    return sem_width(sf, (dst & ~tmask) | (bot & tmask));
}
static inline uint64_t sem_ubfm(bool sf, uint64_t src, unsigned immr, uint64_t wmask, uint64_t tmask) {
    return sem_ror(sem_width(sf, src), immr, sf ? 64 : 32) & wmask & tmask;
}

/* EXTR: the `datasize` bits starting at `lsb` of hi:lo. */
static inline uint64_t sem_extr(bool sf, uint64_t hi, uint64_t lo, unsigned lsb) {
    hi = sem_width(sf, hi);
    lo = sem_width(sf, lo);
    if (lsb == 0) {
        return lo;
    }
    return sem_width(sf, (lo >> lsb) | (hi << ((sf ? 64 : 32) - lsb)));
}

/* The condition codes of B.cond, CSEL, CCMP, ...: EQ NE CS CC MI PL VS VC HI LS GE LT GT LE AL NV. */
static inline bool sem_condition_holds(uint32_t nzcv, unsigned cond) {
    const bool n = (nzcv & SEM_FLAG_N) != 0;
    const bool z = (nzcv & SEM_FLAG_Z) != 0;
    const bool c = (nzcv & SEM_FLAG_C) != 0;
    const bool v = (nzcv & SEM_FLAG_V) != 0;
    bool result = false;
    switch (cond >> 1) {
        case 0:
            result = z;
            break;
        case 1:
            result = c;
            break;
        case 2:
            result = n;
            break;
        case 3:
            result = v;
            break;
        case 4:
            result = c && !z;
            break;
        case 5:
            result = n == v;
            break;
        case 6:
            result = n == v && !z;
            break;
        default:
            return true; /* AL and NV */
    }
    return (cond & 1) != 0 ? !result : result;
}

/* LSL (0), LSR (1), ASR (2), ROR (3) by `amount` (below the width). */
static inline uint64_t sem_shift(bool sf, uint64_t value, unsigned type, unsigned amount) {
    const unsigned width = sf ? 64 : 32;
    value = sem_width(sf, value);
    if (amount == 0) {
        return value;
    }
    switch (type) {
        case 0:
            return sem_width(sf, value << amount);
        case 1:
            return value >> amount;
        case 2:
            if (sf) {
                return (uint64_t)((int64_t)value >> amount);
            }
            return (uint64_t)(uint32_t)((int32_t)(uint32_t)value >> amount);
        default:
            return sem_ror(value, amount, width);
    }
}

/* A register extended by `option` (UXTB, UXTH, UXTW, UXTX, SXTB, SXTH, SXTW, SXTX) and shifted left
   by `shift` (0..4). */
static inline uint64_t sem_extend(uint64_t value, unsigned option, unsigned shift) {
    switch (option) {
        case 0:
            value = (uint8_t)value;
            break;
        case 1:
            value = (uint16_t)value;
            break;
        case 2:
            value = (uint32_t)value;
            break;
        case 4:
            value = (uint64_t)(int64_t)(int8_t)(uint8_t)value;
            break;
        case 5:
            value = (uint64_t)(int64_t)(int16_t)(uint16_t)value;
            break;
        case 6:
            value = (uint64_t)(int64_t)(int32_t)(uint32_t)value;
            break;
        default:
            break;
    }
    return value << shift;
}

/* CCMN (sub false) and CCMP (sub true): the flags of a + / - b if `cond` holds in `nzcv`, otherwise
   `flags` (nzcv in bits 3..0). */
static inline uint32_t sem_ccmp(bool sf, bool sub, uint64_t a, uint64_t b, uint32_t nzcv, unsigned cond,
                                unsigned flags) {
    if (sem_condition_holds(nzcv, cond)) {
        return sem_addsub_flags(sf, sub, a, b);
    }
    return (uint32_t)flags << 28;
}

/* CSEL (op 0), CSINC (1), CSINV (2), CSNEG (3): a if `cond` holds in `nzcv`, otherwise b, b + 1, ~b
   or -b. */
static inline uint64_t sem_csel(bool sf, unsigned op, uint64_t a, uint64_t b, uint32_t nzcv, unsigned cond) {
    if (sem_condition_holds(nzcv, cond)) {
        return sem_width(sf, a);
    }
    switch (op) {
        case 1:
            return sem_width(sf, b + 1);
        case 2:
            return sem_width(sf, ~b);
        case 3:
            return sem_width(sf, 0 - b);
        default:
            return sem_width(sf, b);
    }
}

/* CRC32B/H/W/X (castagnoli false) and CRC32CB/H/W/X: the 32-bit `crc` updated with the low `bytes`
   of `value`, bit-reflected, without the initial and final inversions. */
static inline uint64_t sem_crc32(bool castagnoli, unsigned bytes, uint64_t crc, uint64_t value) {
    const uint32_t poly = castagnoli ? 0x82F63B78u : 0xEDB88320u;
    uint32_t result = (uint32_t)crc;
#if defined(__x86_64__) && defined(__SSE4_2__)
    if (castagnoli) { /* x86's CRC32 instruction is CRC-32C */
        switch (bytes) {
            case 1:
                return __builtin_ia32_crc32qi(result, (uint8_t)value);
            case 2:
                return __builtin_ia32_crc32hi(result, (uint16_t)value);
            case 4:
                return __builtin_ia32_crc32si(result, (uint32_t)value);
            default:
                return (uint32_t)__builtin_ia32_crc32di(result, value);
        }
    }
#endif
    for (unsigned i = 0; i < 8 * bytes; ++i) {
        const uint32_t bit = (result ^ (uint32_t)(value >> i)) & 1;
        result = (result >> 1) ^ (bit != 0 ? poly : 0);
    }
    return result;
}

/* RBIT. */
static inline uint64_t sem_rbit(bool sf, uint64_t value) {
    return sf ? __builtin_bitreverse64(value) : __builtin_bitreverse32((uint32_t)value);
}

/* REV16 (container 2 bytes), REV32 (4) and REV (the whole register): bytes reversed in each
   container. */
static inline uint64_t sem_rev(bool sf, unsigned container, uint64_t value) {
    value = sem_width(sf, value);
    if (container == 2) {
        const uint64_t even = 0x00FF00FF00FF00FFull;
        return ((value >> 8) & even) | ((value & even) << 8);
    }
    if (container == 4) {
        return sf ? sem_ror(__builtin_bswap64(value), 32, 64) : __builtin_bswap32((uint32_t)value);
    }
    return __builtin_bswap64(value);
}

/* CLZ and CLS (count leading sign bits). */
static inline uint64_t sem_clz(bool sf, bool cls, uint64_t value) {
    value = sem_width(sf, value);
    const unsigned width = sf ? 64 : 32;
    if (cls) {
        /* The bits after the sign bit that equal it: CLZ of value ^ (value >> 1), less one. */
        value = sem_width(sf, value ^ (value >> 1)) & (sf ? ~(uint64_t)0 >> 1 : 0x7FFFFFFFu);
    }
    unsigned count = width;
    if (value != 0) {
        count = (unsigned)__builtin_clzll(value) - (64 - width);
    }
    return cls ? count - 1 : count;
}

/* UDIV and SDIV: division by zero gives 0; the signed overflow case wraps. */
static inline uint64_t sem_div(bool sf, bool is_signed, uint64_t a, uint64_t b) {
    if (sf) {
        if (b == 0) {
            return 0;
        }
        if (!is_signed) {
            return a / b;
        }
        if (a == (uint64_t)1 << 63 && b == ~(uint64_t)0) {
            return a;
        }
        return (uint64_t)((int64_t)a / (int64_t)b);
    }
    const uint32_t a32 = (uint32_t)a;
    const uint32_t b32 = (uint32_t)b;
    if (b32 == 0) {
        return 0;
    }
    if (!is_signed) {
        return a32 / b32;
    }
    if (a32 == 0x80000000u && b32 == 0xFFFFFFFFu) {
        return a32;
    }
    return (uint32_t)((int32_t)a32 / (int32_t)b32);
}

/* LSLV, LSRV, ASRV, RORV (type 0..3): shift by `amount` modulo the width. */
static inline uint64_t sem_shiftv(bool sf, unsigned type, uint64_t value, uint64_t amount) {
    return sem_shift(sf, value, type, (unsigned)(amount & (sf ? 63u : 31u)));
}

/* MADD and MSUB: a + / - n * m. */
static inline uint64_t sem_madd(bool sf, bool sub, uint64_t n, uint64_t m, uint64_t a) {
    const uint64_t product = n * m;
    return sem_width(sf, sub ? a - product : a + product);
}

/* SMADDL, SMSUBL, UMADDL, UMSUBL: a + / - Wn * Wm, the product 64-bit. */
static inline uint64_t sem_maddl(bool is_signed, bool sub, uint64_t n, uint64_t m, uint64_t a) {
    uint64_t product = 0;
    if (is_signed) {
        product = (uint64_t)((int64_t)(int32_t)(uint32_t)n * (int64_t)(int32_t)(uint32_t)m);
    } else {
        product = (uint64_t)(uint32_t)n * (uint64_t)(uint32_t)m;
    }
    return sub ? a - product : a + product;
}

/* SMULH and UMULH: the high 64 bits of the 128-bit product. */
static inline uint64_t sem_mulh(bool is_signed, uint64_t n, uint64_t m) {
    if (is_signed) {
        const __int128 product = (__int128)(int64_t)n * (__int128)(int64_t)m;
        return (uint64_t)(product >> 64);
    }
    const unsigned __int128 product = (unsigned __int128)n * (unsigned __int128)m;
    return (uint64_t)(product >> 64);
}

/* ---- Loads and stores ---- */

/* Guest addresses are host addresses (docs/design/05-runtime-os.md, "Guest address space"), so an
   access is a plain host access. Unaligned accesses are allowed, as for normal memory on the
   console. Addresses come from the caller: base register, offset and writeback are the
   addressing mode's business. */

/* The only places that turn a guest address into a host pointer. Any address may arrive, 0
   included: an unmapped one faults on the host, and the runtime reports it as a guest data abort
   (docs/design/04-cpu-recompiler.md, "Memory accesses"). */
/* NOLINTBEGIN(performance-no-int-to-ptr) */
/* NOLINTBEGIN(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) */
/* NOLINTBEGIN(clang-analyzer-unix.cstring.NullArg) */
static inline void* sem_host(uint64_t address) { return (void*)(uintptr_t)address; }

static inline void sem_copy_in(void* host, uint64_t address, unsigned bytes) {
    __builtin_memcpy(host, sem_host(address), bytes);
}

static inline void sem_copy_out(uint64_t address, const void* host, unsigned bytes) {
    __builtin_memcpy(sem_host(address), host, bytes);
}

/* Bit patterns and host floating-point values. */
static inline float sem_f32(uint32_t bits) {
    float value = 0;
    __builtin_memcpy(&value, &bits, sizeof(value));
    return value;
}

static inline double sem_f64(uint64_t bits) {
    double value = 0;
    __builtin_memcpy(&value, &bits, sizeof(value));
    return value;
}

static inline uint32_t sem_f32_bits(float value) {
    uint32_t bits = 0;
    __builtin_memcpy(&bits, &value, sizeof(bits));
    return bits;
}

static inline uint64_t sem_f64_bits(double value) {
    uint64_t bits = 0;
    __builtin_memcpy(&bits, &value, sizeof(bits));
    return bits;
}
/* NOLINTEND(clang-analyzer-unix.cstring.NullArg) */
/* NOLINTEND(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) */
/* NOLINTEND(performance-no-int-to-ptr) */

static inline uint64_t sem_read(uint64_t address, unsigned bytes) {
    uint64_t value = 0;
    sem_copy_in(&value, address, bytes);
    return value;
}

static inline void sem_write(uint64_t address, unsigned bytes, uint64_t value) { sem_copy_out(address, &value, bytes); }

static inline uint64_t sem_sign_extend(uint64_t value, unsigned bits) {
    const uint64_t sign = (uint64_t)1 << (bits - 1);
    return ((value & ((sign << 1) - 1)) ^ sign) - sign;
}

/* An address: base + offset (an immediate, or an extended and scaled index), modulo 2^64. */
static inline uint64_t sem_address(uint64_t base, uint64_t offset) { return base + offset; }
static inline uint64_t sem_align_down(uint64_t address, unsigned alignment) {
    return address & ~(uint64_t)(alignment - 1);
}

/* Extend a zero-filled scalar load. `size` is log2(bytes). `opc` is 1 for a zero-extended
   result, 2 for sign-extension to 64 bits, or 3 for sign-extension to 32 bits. */
static inline uint64_t sem_extend_loaded(uint64_t value, unsigned size, unsigned opc) {
    if (opc >= 2 && size < 3) {
        value = sem_sign_extend(value, 8u << size);
        if (opc == 3) {
            value = (uint32_t)value;
        }
    }
    return value;
}

/* LDR and its byte, halfword and signed forms on Xt / Wt. */
static inline uint64_t sem_load(uint64_t address, unsigned size, unsigned opc) {
    return sem_extend_loaded(sem_read(address, 1u << size), size, opc);
}

/* STR and its byte and halfword forms: the low 1 << size bytes of `value`. */
static inline void sem_store(uint64_t address, unsigned size, uint64_t value) { sem_write(address, 1u << size, value); }

/* STR and LDR (SIMD&FP) of Bt, Ht, St, Dt or Qt (`scale` 0..4); loads clear the rest of the
   register. */
static inline void sem_ldst_v(BiwaCpu* cpu, unsigned scale, bool load, unsigned t, uint64_t address) {
    const unsigned bytes = 1u << scale;
    if (load) {
        for (unsigned i = bytes; i < 16; ++i) {
            cpu->v[t][i] = 0;
        }
        sem_copy_in(cpu->v[t], address, bytes);
    } else {
        sem_copy_out(address, cpu->v[t], bytes);
    }
}

/* STP, LDP, STNP, LDNP (SIMD&FP) of St, Dt or Qt (`scale` 2..4). */
static inline void sem_ldst_pair_v(BiwaCpu* cpu, unsigned scale, bool load, unsigned t, unsigned t2, uint64_t address) {
    sem_ldst_v(cpu, scale, load, t, address);
    sem_ldst_v(cpu, scale, load, t2, address + (1u << scale));
}

/* LD1-LD4 and ST1-ST4 (multiple structures): `rpt` groups of `selem` registers from Vt (wrapping
   at 31), elements of 1 << size bytes interleaved across each group's registers. 64-bit loads (q
   false) clear the upper halves. Returns the bytes transferred. */
static inline uint64_t sem_ldst_multiple(BiwaCpu* cpu, bool load, bool q, unsigned size, unsigned rpt, unsigned selem,
                                         unsigned t, uint64_t address) {
    const unsigned ebytes = 1u << size;
    const unsigned elements = (q ? 16u : 8u) / ebytes;
    uint64_t offset = 0;
    if (load && !q) {
        for (unsigned r = 0; r < rpt * selem; ++r) {
            for (unsigned i = 8; i < 16; ++i) {
                cpu->v[(t + r) % 32][i] = 0;
            }
        }
    }
    for (unsigned r = 0; r < rpt; ++r) {
        for (unsigned e = 0; e < elements; ++e) {
            for (unsigned s = 0; s < selem; ++s) {
                uint8_t* lane = &cpu->v[(t + r + s) % 32][(uint64_t)e * ebytes];
                if (load) {
                    sem_copy_in(lane, address + offset, ebytes);
                } else {
                    sem_copy_out(address + offset, lane, ebytes);
                }
                offset += ebytes;
            }
        }
    }
    return offset;
}

/* LD1-LD4 and ST1-ST4 (single structure): element `index` (1 << scale bytes) of `selem`
   consecutive registers from Vt; the other elements stay. Returns the bytes transferred. */
static inline uint64_t sem_ldst_single(BiwaCpu* cpu, bool load, unsigned scale, unsigned selem, unsigned index,
                                       unsigned t, uint64_t address) {
    const unsigned ebytes = 1u << scale;
    for (unsigned s = 0; s < selem; ++s) {
        uint8_t* lane = &cpu->v[(t + s) % 32][(uint64_t)index * ebytes];
        if (load) {
            sem_copy_in(lane, address + (uint64_t)s * ebytes, ebytes);
        } else {
            sem_copy_out(address + (uint64_t)s * ebytes, lane, ebytes);
        }
    }
    return (uint64_t)selem * ebytes;
}

/* LD1R-LD4R: one element (1 << scale bytes) per register, copied to all of its elements (the low
   64 bits only when q is false; the rest is cleared). Returns the bytes transferred. */
static inline uint64_t sem_ld_replicate(BiwaCpu* cpu, bool q, unsigned scale, unsigned selem, unsigned t,
                                        uint64_t address) {
    const unsigned ebytes = 1u << scale;
    const unsigned bytes = q ? 16u : 8u;
    for (unsigned s = 0; s < selem; ++s) {
        uint8_t element[8] = {0};
        sem_copy_in(element, address + (uint64_t)s * ebytes, ebytes);
        uint8_t* reg = cpu->v[(t + s) % 32];
        for (unsigned i = 0; i < 16; ++i) {
            reg[i] = i < bytes ? element[i % ebytes] : 0;
        }
    }
    return (uint64_t)selem * ebytes;
}

/* ---- Branches and system ---- */

/* CBZ / CBNZ and TBZ / TBNZ conditions (the branch itself is the caller's: a goto in generated
   code, a pc update in the interpreter). */
static inline bool sem_is_zero(const BiwaCpu* cpu, bool sf, unsigned t) { return sem_width(sf, sem_x(cpu, t)) == 0; }

static inline bool sem_bit_is_zero(const BiwaCpu* cpu, unsigned t, unsigned bit) {
    return ((sem_x(cpu, t) >> bit) & 1) == 0;
}

/* CSDB constrains speculative use of data without changing architectural
   registers or flags. Use the stronger execution barrier on x64. */
static inline void sem_csdb(void) {
#if defined(__x86_64__)
    __builtin_ia32_lfence();
#elif defined(__aarch64__)
    __asm__ volatile("hint #20" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

/* DMB and DSB: a host fence as strong as CRm asks (loads, stores, or everything). ISB needs none. */
static inline void sem_barrier(unsigned crm) {
    switch (crm & 3) {
        case 1:
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            break;
        case 2:
            __atomic_thread_fence(__ATOMIC_RELEASE);
            break;
        default:
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            break;
    }
}

/* The console's Cortex-A57 values of the identification registers EL0 can read. */
#define SEM_CTR_EL0 0x8444C004u  /* 64-byte cache lines */
#define SEM_DCZID_EL0 4u         /* DC ZVA zeroes 64 bytes */
#define SEM_DC_ZVA_BYTES (4u << SEM_DCZID_EL0)
#define SEM_CNTFRQ_EL0 19200000u /* the system counter runs at 19.2 MHz */
/* FPCR keeps AHP, DN, FZ, RMode, Stride and Len; the A57 has no FP exception traps (RAZ/WI). */
#define SEM_FPCR_MASK 0x07F70000u
#define SEM_FPSR_MASK 0xF800009Fu

/* DC ZVA: zero the 64-byte block holding `address`. */
static inline void sem_dc_zva(uint64_t address) {
    const uint8_t zeros[SEM_DC_ZVA_BYTES] = {0};
    sem_copy_out(address & ~(uint64_t)(SEM_DC_ZVA_BYTES - 1), zeros, sizeof(zeros));
}

/* ---- Exclusives, load-acquire and store-release ---- */

/* These accesses need their natural alignment (the whole pair for LDXP / STXP); the caller checks
   it and raises an alignment fault otherwise, as the A57 does. */
static inline bool sem_is_aligned(uint64_t address, unsigned bytes) { return (address & (bytes - 1)) == 0; }

/* A single-copy atomic load of 1, 2, 4 or 8 bytes with acquire order. */
static inline uint64_t sem_read_acquire(uint64_t address, unsigned bytes) {
    void* p = sem_host(address);
    switch (bytes) {
        case 1:
            return __atomic_load_n((uint8_t*)p, __ATOMIC_ACQUIRE);
        case 2:
            return __atomic_load_n((uint16_t*)p, __ATOMIC_ACQUIRE);
        case 4:
            return __atomic_load_n((uint32_t*)p, __ATOMIC_ACQUIRE);
        default:
            return __atomic_load_n((uint64_t*)p, __ATOMIC_ACQUIRE);
    }
}

/* A store-release. Sequentially consistent, because ARM's STLR may not pass a later LDAR, which a
   C release store followed by an acquire load allows. */
static inline void sem_write_release(uint64_t address, unsigned bytes, uint64_t value) {
    void* p = sem_host(address);
    switch (bytes) {
        case 1:
            __atomic_store_n((uint8_t*)p, (uint8_t)value, __ATOMIC_SEQ_CST);
            break;
        case 2:
            __atomic_store_n((uint16_t*)p, (uint16_t)value, __ATOMIC_SEQ_CST);
            break;
        case 4:
            __atomic_store_n((uint32_t*)p, (uint32_t)value, __ATOMIC_SEQ_CST);
            break;
        default:
            __atomic_store_n((uint64_t*)p, value, __ATOMIC_SEQ_CST);
            break;
    }
}

/* Compare-and-swap of 1, 2, 4 or 8 bytes. */
static inline bool sem_cas(uint64_t address, unsigned bytes, uint64_t expected, uint64_t desired) {
    void* p = sem_host(address);
    switch (bytes) {
        case 1: {
            uint8_t e = (uint8_t)expected;
            return __atomic_compare_exchange_n((uint8_t*)p, &e, (uint8_t)desired, false, __ATOMIC_SEQ_CST,
                                               __ATOMIC_SEQ_CST);
        }
        case 2: {
            uint16_t e = (uint16_t)expected;
            return __atomic_compare_exchange_n((uint16_t*)p, &e, (uint16_t)desired, false, __ATOMIC_SEQ_CST,
                                               __ATOMIC_SEQ_CST);
        }
        case 4: {
            uint32_t e = (uint32_t)expected;
            return __atomic_compare_exchange_n((uint32_t*)p, &e, (uint32_t)desired, false, __ATOMIC_SEQ_CST,
                                               __ATOMIC_SEQ_CST);
        }
        default: {
            uint64_t e = expected;
            return __atomic_compare_exchange_n((uint64_t*)p, &e, desired, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
        }
    }
}

/* 16 bytes, low half first in memory, as two 8-byte acquire loads. The pair need not be read in
   one access: the store-exclusive compares both halves with one 16-byte compare-and-swap, so a
   pair torn by another thread's store makes it fail. (A 16-byte atomic load is a locked
   compare-and-swap on x86, a write that would fault on read-only memory.) */
static inline void sem_read16_acquire(uint64_t address, uint64_t* lo, uint64_t* hi) {
    *lo = __atomic_load_n((uint64_t*)sem_host(address), __ATOMIC_ACQUIRE);
    *hi = __atomic_load_n((uint64_t*)sem_host(address + 8), __ATOMIC_ACQUIRE);
}

static inline bool sem_cas16(uint64_t address, uint64_t expected_lo, uint64_t expected_hi, uint64_t lo, uint64_t hi) {
    unsigned __int128 expected = ((unsigned __int128)expected_hi << 64) | expected_lo;
    const unsigned __int128 desired = ((unsigned __int128)hi << 64) | lo;
    return __atomic_compare_exchange_n((unsigned __int128*)sem_host(address), &expected, desired, false,
                                       __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

static inline void sem_monitor_set(BiwaCpu* cpu, uint64_t address, unsigned bytes, uint64_t lo, uint64_t hi) {
    cpu->excl.addr = address;
    cpu->excl.lo = lo;
    cpu->excl.hi = hi;
    cpu->excl.size = (uint8_t)bytes;
    cpu->excl.valid = 1;
}

/* Whether the monitor still marks `bytes` at `address`; it is cleared either way, as every
   store-exclusive does. */
static inline bool sem_monitor_take(BiwaCpu* cpu, uint64_t address, unsigned bytes) {
    const bool marked = cpu->excl.valid != 0 && cpu->excl.addr == address && cpu->excl.size == bytes;
    cpu->excl.valid = 0;
    return marked;
}

/* LDXR / LDAXR: load 1 << size bytes into Rt and mark them exclusive. Both have acquire order
   (stronger than LDXR needs). */
static inline void sem_ldxr(BiwaCpu* cpu, unsigned size, unsigned t, uint64_t address) {
    const unsigned bytes = 1u << size;
    const uint64_t value = sem_read_acquire(address, bytes);
    sem_monitor_set(cpu, address, bytes, value, 0);
    sem_set_x(cpu, t, value);
}

/* LDXP / LDAXP: two W (size 2, one 8-byte access) or two X (size 3, two accesses; see
   sem_read16_acquire), marked as one exclusive pair. */
static inline void sem_ldxp(BiwaCpu* cpu, unsigned size, unsigned t, unsigned t2, uint64_t address) {
    uint64_t lo = 0;
    uint64_t hi = 0;
    if (size == 2) {
        const uint64_t value = sem_read_acquire(address, 8);
        sem_monitor_set(cpu, address, 8, value, 0);
        lo = (uint32_t)value;
        hi = value >> 32;
    } else {
        sem_read16_acquire(address, &lo, &hi);
        sem_monitor_set(cpu, address, 16, lo, hi);
    }
    sem_set_x(cpu, t, lo);
    sem_set_x(cpu, t2, hi);
}

/* STXR / STLXR: store Rt only if the monitor still marks this address and size and memory still
   holds what the load-exclusive read (a compare-and-swap, so another thread's store in between
   makes it fail). Ws = 0 when stored, 1 otherwise. */
static inline void sem_stxr(BiwaCpu* cpu, unsigned size, unsigned s, unsigned t, uint64_t address) {
    const unsigned bytes = 1u << size;
    const uint64_t expected = cpu->excl.lo;
    const bool stored = sem_monitor_take(cpu, address, bytes) && sem_cas(address, bytes, expected, sem_x(cpu, t));
    sem_set_x(cpu, s, stored ? 0 : 1);
}

/* STXP / STLXP: as STXR for the pair Rt (lower address), Rt2. */
static inline void sem_stxp(BiwaCpu* cpu, unsigned size, unsigned s, unsigned t, unsigned t2, uint64_t address) {
    const uint64_t expected_lo = cpu->excl.lo;
    const uint64_t expected_hi = cpu->excl.hi;
    bool stored = false;
    if (sem_monitor_take(cpu, address, 2u << size)) {
        if (size == 2) {
            const uint64_t pair = (sem_x(cpu, t2) << 32) | (uint32_t)sem_x(cpu, t);
            stored = sem_cas(address, 8, expected_lo, pair);
        } else {
            stored = sem_cas16(address, expected_lo, expected_hi, sem_x(cpu, t), sem_x(cpu, t2));
        }
    }
    sem_set_x(cpu, s, stored ? 0 : 1);
}

static inline void sem_clrex(BiwaCpu* cpu) { cpu->excl.valid = 0; }

/* LDAR and STLR of 1 << size bytes. */
static inline void sem_ldar(BiwaCpu* cpu, unsigned size, unsigned t, uint64_t address) {
    sem_set_x(cpu, t, sem_read_acquire(address, 1u << size));
}

static inline void sem_stlr(const BiwaCpu* cpu, unsigned size, unsigned t, uint64_t address) {
    sem_write_release(address, 1u << size, sem_x(cpu, t));
}

/* ---- Floating point: environment, moves and compares ---- */

/* FPCR and FPSR fields. */
#define SEM_FPCR_AHP (1u << 26)
#define SEM_FPCR_DN (1u << 25)
#define SEM_FPCR_FZ (1u << 24)
#define SEM_FPCR_RMODE_SHIFT 22
#define SEM_FPSR_IOC 0x01u
#define SEM_FPSR_DZC 0x02u
#define SEM_FPSR_OFC 0x04u
#define SEM_FPSR_UFC 0x08u
#define SEM_FPSR_IXC 0x10u
#define SEM_FPSR_IDC 0x80u

/* The guest's FP environment lives partly in the host's (docs/design/04-cpu-recompiler.md,
   "Floating point and SIMD"): the host rounding mode follows FPCR.RMode, and the exception flags
   host arithmetic raises gather in the host's flags until they are folded into FPSR. Flags that
   only the helpers know (input denormals, signalling NaNs they handle themselves) go straight to
   FPSR. Flush-to-zero and default NaN are done by the helpers, so the host's FTZ and DAZ stay off. */

#if defined(__x86_64__)
#define SEM_MXCSR_FLAGS 0x3Fu
#define SEM_MXCSR_MASKS 0x1F80u
#define SEM_MXCSR_RC 0x6000u

/* ARM RMode (nearest, +inf, -inf, zero) as MXCSR.RC (nearest, -inf, +inf, zero). */
static inline unsigned sem_mxcsr_rounding(uint32_t fpcr) {
    switch ((fpcr >> SEM_FPCR_RMODE_SHIFT) & 3) {
        case 1:
            return 0x4000u;
        case 2:
            return 0x2000u;
        case 3:
            return 0x6000u;
        default:
            return 0;
    }
}
#endif

/* The host's raised flags as FPSR bits. */
static inline uint32_t sem_host_flags(void) {
#if defined(__x86_64__)
    const unsigned csr = _mm_getcsr();
    return ((csr & 0x01u) != 0 ? SEM_FPSR_IOC : 0) | ((csr & 0x04u) != 0 ? SEM_FPSR_DZC : 0) |
           ((csr & 0x08u) != 0 ? SEM_FPSR_OFC : 0) | ((csr & 0x10u) != 0 ? SEM_FPSR_UFC : 0) |
           ((csr & 0x20u) != 0 ? SEM_FPSR_IXC : 0);
#else
    const int raised = fetestexcept(FE_ALL_EXCEPT);
    return ((raised & FE_INVALID) != 0 ? SEM_FPSR_IOC : 0) | ((raised & FE_DIVBYZERO) != 0 ? SEM_FPSR_DZC : 0) |
           ((raised & FE_OVERFLOW) != 0 ? SEM_FPSR_OFC : 0) | ((raised & FE_UNDERFLOW) != 0 ? SEM_FPSR_UFC : 0) |
           ((raised & FE_INEXACT) != 0 ? SEM_FPSR_IXC : 0);
#endif
}

static inline void sem_host_clear_flags(void) {
#if defined(__x86_64__)
    _mm_setcsr(_mm_getcsr() & ~SEM_MXCSR_FLAGS);
#else
    feclearexcept(FE_ALL_EXCEPT);
#endif
}

static inline void sem_host_set_rounding(uint32_t fpcr) {
#if defined(__x86_64__)
    _mm_setcsr((_mm_getcsr() & ~SEM_MXCSR_RC) | sem_mxcsr_rounding(fpcr));
#else
    static const int modes[4] = {FE_TONEAREST, FE_UPWARD, FE_DOWNWARD, FE_TOWARDZERO};
    fesetround(modes[(fpcr >> SEM_FPCR_RMODE_SHIFT) & 3]);
#endif
}

/* Before guest code runs on a host thread: FPCR's rounding mode, no flags raised. */
static inline void sem_fp_enter(const BiwaCpu* cpu) {
#if defined(__x86_64__)
    _mm_setcsr(SEM_MXCSR_MASKS | sem_mxcsr_rounding(cpu->fpcr));
#else
    feclearexcept(FE_ALL_EXCEPT);
    sem_host_set_rounding(cpu->fpcr);
#endif
}

/* Folds the host's raised flags into FPSR (when FPSR is read, and when guest code stops). */
static inline void sem_fp_fold(BiwaCpu* cpu) {
    cpu->fpsr |= sem_host_flags();
    sem_host_clear_flags();
}

/* FP registers: the low `bytes` of Vn; writes clear the rest of the register. */
static inline uint64_t sem_v_get(const BiwaCpu* cpu, unsigned n, unsigned bytes) {
    uint64_t bits = 0;
    for (unsigned i = 0; i < bytes; ++i) {
        bits |= (uint64_t)cpu->v[n][i] << (8 * i);
    }
    return bits;
}

static inline void sem_v_set(BiwaCpu* cpu, unsigned d, unsigned bytes, uint64_t bits) {
    for (unsigned i = 0; i < 16; ++i) {
        cpu->v[d][i] = i < bytes ? (uint8_t)(bits >> (8 * i)) : 0;
    }
}

/* Single (dbl false) and double precision as bit patterns. */
static inline uint64_t sem_fp_sign_bit(bool dbl) { return dbl ? (uint64_t)1 << 63 : (uint64_t)1 << 31; }
static inline uint64_t sem_fp_infinity(bool dbl) { return dbl ? 0x7FF0000000000000u : 0x7F800000u; }
static inline uint64_t sem_fp_quiet_bit(bool dbl) { return dbl ? (uint64_t)1 << 51 : (uint64_t)1 << 22; }
static inline uint64_t sem_fp_min_normal(bool dbl) { return dbl ? (uint64_t)1 << 52 : (uint64_t)1 << 23; }
static inline uint64_t sem_fp_magnitude(bool dbl, uint64_t x) { return x & ~sem_fp_sign_bit(dbl); }
static inline bool sem_fp_is_nan(bool dbl, uint64_t x) { return sem_fp_magnitude(dbl, x) > sem_fp_infinity(dbl); }

static inline bool sem_fp_is_snan(bool dbl, uint64_t x) {
    return sem_fp_is_nan(dbl, x) && (x & sem_fp_quiet_bit(dbl)) == 0;
}

static inline bool sem_fp_is_denormal(bool dbl, uint64_t x) {
    const uint64_t magnitude = sem_fp_magnitude(dbl, x);
    return magnitude != 0 && magnitude < sem_fp_min_normal(dbl);
}

/* An operand as the A57 reads it: with FPCR.FZ a denormal is a zero of the same sign, and FPSR.IDC
   records that. */
static inline uint64_t sem_fp_operand(BiwaCpu* cpu, bool dbl, uint64_t x) {
    if ((cpu->fpcr & SEM_FPCR_FZ) != 0 && sem_fp_is_denormal(dbl, x)) {
        cpu->fpsr |= SEM_FPSR_IDC;
        return x & sem_fp_sign_bit(dbl);
    }
    return x;
}

/* A non-NaN operand as a host double (exact for single precision too). */
static inline double sem_fp_value(bool dbl, uint64_t x) { return dbl ? sem_f64(x) : (double)sem_f32((uint32_t)x); }

/* FMOV (immediate): VFPExpandImm of imm8. */
static inline uint64_t sem_fp_expand_imm(bool dbl, uint32_t imm8) {
    const uint64_t sign = (imm8 >> 7) & 1;
    const uint64_t b6 = (imm8 >> 6) & 1;
    const uint64_t b54 = (imm8 >> 4) & 3;
    const uint64_t frac = imm8 & 15;
    if (dbl) {
        const uint64_t exponent = ((b6 ^ 1) << 10) | (b6 != 0 ? 0xFFu << 2 : 0) | b54;
        return (sign << 63) | (exponent << 52) | (frac << 48);
    }
    const uint64_t exponent = ((b6 ^ 1) << 7) | (b6 != 0 ? 0x1Fu << 2 : 0) | b54;
    return (sign << 31) | (exponent << 23) | (frac << 19);
}

/* FCMP, FCMPE and the compare of FCCMP / FCCMPE: NZCV for a compared with b (0110 equal, 1000 less,
   0010 greater, 0011 unordered). A signalling NaN raises IOC; with `signal` (the E forms) any NaN
   does. */
static inline uint32_t sem_fcmp(BiwaCpu* cpu, bool dbl, uint64_t a, uint64_t b, bool signal) {
    a = sem_fp_operand(cpu, dbl, a);
    b = sem_fp_operand(cpu, dbl, b);
    if (sem_fp_is_nan(dbl, a) || sem_fp_is_nan(dbl, b)) {
        if (signal || sem_fp_is_snan(dbl, a) || sem_fp_is_snan(dbl, b)) {
            cpu->fpsr |= SEM_FPSR_IOC;
        }
        return SEM_FLAG_C | SEM_FLAG_V;
    }
    const double x = sem_fp_value(dbl, a);
    const double y = sem_fp_value(dbl, b);
    if (x == y) {
        return SEM_FLAG_Z | SEM_FLAG_C;
    }
    return x < y ? SEM_FLAG_N : SEM_FLAG_C;
}

/* ---- Floating point: arithmetic ---- */

static inline uint64_t sem_fp_default_nan(bool dbl) { return dbl ? 0x7FF8000000000000u : 0x7FC00000u; }

static inline bool sem_fp_is_qnan(bool dbl, uint64_t x) {
    return sem_fp_is_nan(dbl, x) && (x & sem_fp_quiet_bit(dbl)) != 0;
}

static inline bool sem_fp_is_infinity(bool dbl, uint64_t x) { return sem_fp_magnitude(dbl, x) == sem_fp_infinity(dbl); }

static inline bool sem_fp_is_zero(bool dbl, uint64_t x) { return sem_fp_magnitude(dbl, x) == 0; }

/* A NaN operand's result: quieted (a signalling one raises IOC), or the default NaN with FPCR.DN. */
static inline uint64_t sem_fp_process_nan(BiwaCpu* cpu, bool dbl, uint64_t nan) {
    if (sem_fp_is_snan(dbl, nan)) {
        cpu->fpsr |= SEM_FPSR_IOC;
    }
    if ((cpu->fpcr & SEM_FPCR_DN) != 0) {
        return sem_fp_default_nan(dbl);
    }
    return nan | sem_fp_quiet_bit(dbl);
}

/* With NaN operands (at least one): the first signalling NaN, else the first quiet one. */
static inline uint64_t sem_fp_process_nans(BiwaCpu* cpu, bool dbl, uint64_t a, uint64_t b, uint64_t c, unsigned count) {
    const uint64_t operands[3] = {a, b, c};
    for (unsigned i = 0; i < count; ++i) {
        if (sem_fp_is_snan(dbl, operands[i])) {
            return sem_fp_process_nan(cpu, dbl, operands[i]);
        }
    }
    for (unsigned i = 0; i < count; ++i) {
        if (sem_fp_is_nan(dbl, operands[i])) {
            return sem_fp_process_nan(cpu, dbl, operands[i]);
        }
    }
    return sem_fp_default_nan(dbl);
}

enum { SEM_FP_ADD, SEM_FP_SUB, SEM_FP_MUL, SEM_FP_DIV, SEM_FP_SQRT, SEM_FP_MULADD, SEM_FP_NARROW };

/* The host operation (MULADD: a * b + c, fused; NARROW: double a to single), rounded in the
   host's rounding mode and raising the host's flags. FENV_ACCESS keeps the compiler from folding it
   or moving it past changes of the rounding mode or flags. `dbl` is the result's precision. */
static inline uint64_t sem_fp_host_op(bool dbl, unsigned op, uint64_t a, uint64_t b, uint64_t c) {
#pragma STDC FENV_ACCESS ON
#pragma clang fp contract(off)
    if (op == SEM_FP_NARROW) {
        return sem_f32_bits((float)sem_f64(a));
    }
    if (dbl) {
        const double x = sem_f64(a);
        const double y = sem_f64(b);
        double r = 0;
        switch (op) {
            case SEM_FP_ADD:
                r = x + y;
                break;
            case SEM_FP_SUB:
                r = x - y;
                break;
            case SEM_FP_MUL:
                r = x * y;
                break;
            case SEM_FP_DIV:
                r = x / y;
                break;
            case SEM_FP_SQRT:
                r = __builtin_sqrt(x);
                break;
            default:
                r = __builtin_fma(x, y, sem_f64(c));
                break;
        }
        return sem_f64_bits(r);
    }
    const float x = sem_f32((uint32_t)a);
    const float y = sem_f32((uint32_t)b);
    float r = 0;
    switch (op) {
        case SEM_FP_ADD:
            r = x + y;
            break;
        case SEM_FP_SUB:
            r = x - y;
            break;
        case SEM_FP_MUL:
            r = x * y;
            break;
        case SEM_FP_DIV:
            r = x / y;
            break;
        case SEM_FP_SQRT:
            r = __builtin_sqrtf(x);
            break;
        default:
            r = __builtin_fmaf(x, y, sem_f32((uint32_t)c));
            break;
    }
    return sem_f32_bits(r);
}

/* The host's raw flags, when one operation's own flags must be told apart from earlier ones. */
#if defined(__x86_64__)
#define SEM_HOST_UNDERFLOW 0x10u
#define SEM_HOST_INEXACT 0x20u
static inline uint32_t sem_host_raw_flags(void) { return _mm_getcsr() & SEM_MXCSR_FLAGS; }
static inline void sem_host_set_raw_flags(uint32_t flags) { _mm_setcsr((_mm_getcsr() & ~SEM_MXCSR_FLAGS) | flags); }
#else
#define SEM_HOST_UNDERFLOW ((uint32_t)FE_UNDERFLOW)
#define SEM_HOST_INEXACT ((uint32_t)FE_INEXACT)
static inline uint32_t sem_host_raw_flags(void) { return (uint32_t)fetestexcept(FE_ALL_EXCEPT); }
static inline void sem_host_set_raw_flags(uint32_t flags) {
    feclearexcept(FE_ALL_EXCEPT);
    feraiseexcept((int)flags);
}
#endif

/* Whether a result the host rounded to the smallest normal magnitude was below it before rounding:
   ARM detects tininess before rounding, x86 after. Rounded towards zero, such a result stays
   below. */
static inline bool sem_fp_tiny_before_rounding(bool dbl, unsigned op, uint64_t a, uint64_t b, uint64_t c) {
#if defined(__x86_64__)
    const unsigned csr = _mm_getcsr();
    _mm_setcsr(csr | SEM_MXCSR_RC);
    const uint64_t truncated = sem_fp_host_op(dbl, op, a, b, c);
    _mm_setcsr((_mm_getcsr() & ~SEM_MXCSR_RC) | (csr & SEM_MXCSR_RC));
#else
    const int rounding = fegetround();
    fesetround(FE_TOWARDZERO);
    const uint64_t truncated = sem_fp_host_op(dbl, op, a, b, c);
    fesetround(rounding);
#endif
    return sem_fp_magnitude(dbl, truncated) < sem_fp_min_normal(dbl);
}

/* An operation on operands that are not NaNs (already read with FZ): the host computes it; an
   invalid operation's NaN becomes ARM's default NaN (x86's is negative); a result tiny before
   rounding raises UFC, and with FZ becomes a zero of its sign raising UFC alone (not IXC). */
static inline uint64_t sem_fp_arith(BiwaCpu* cpu, bool dbl, unsigned op, uint64_t a, uint64_t b, uint64_t c) {
    const bool flush = (cpu->fpcr & SEM_FPCR_FZ) != 0;
    uint32_t earlier = 0;
    if (flush) {
        earlier = sem_host_raw_flags();
        sem_host_set_raw_flags(0);
    }
    uint64_t r = sem_fp_host_op(dbl, op, a, b, c);
    if (sem_fp_is_nan(dbl, r)) {
        r = sem_fp_default_nan(dbl);
    } else {
        const uint64_t magnitude = sem_fp_magnitude(dbl, r);
        const uint64_t min_normal = sem_fp_min_normal(dbl);
        bool tiny = magnitude != 0 && magnitude < min_normal;
        if (magnitude == min_normal && sem_fp_tiny_before_rounding(dbl, op, a, b, c)) {
            tiny = true;
            cpu->fpsr |= SEM_FPSR_UFC;
        }
        if (flush && (sem_host_raw_flags() & SEM_HOST_UNDERFLOW) != 0) {
            tiny = true;  // rounded to zero (only this operation's flags are raised here)
        }
        if (flush && tiny) {
            r &= sem_fp_sign_bit(dbl);
            cpu->fpsr |= SEM_FPSR_UFC;
            sem_host_set_raw_flags(sem_host_raw_flags() & ~(SEM_HOST_UNDERFLOW | SEM_HOST_INEXACT));
        }
    }
    if (flush) {
        sem_host_set_raw_flags(earlier | sem_host_raw_flags());
    }
    return r;
}

/* FADD, FSUB, FMUL, FDIV. */
static inline uint64_t sem_fp_binary(BiwaCpu* cpu, bool dbl, unsigned op, uint64_t a, uint64_t b) {
    a = sem_fp_operand(cpu, dbl, a);
    b = sem_fp_operand(cpu, dbl, b);
    if (sem_fp_is_nan(dbl, a) || sem_fp_is_nan(dbl, b)) {
        return sem_fp_process_nans(cpu, dbl, a, b, 0, 2);
    }
    return sem_fp_arith(cpu, dbl, op, a, b, 0);
}

/* FSQRT. */
static inline uint64_t sem_fp_sqrt(BiwaCpu* cpu, bool dbl, uint64_t a) {
    a = sem_fp_operand(cpu, dbl, a);
    if (sem_fp_is_nan(dbl, a)) {
        return sem_fp_process_nan(cpu, dbl, a);
    }
    return sem_fp_arith(cpu, dbl, SEM_FP_SQRT, a, 0, 0);
}

/* FMADD and, with operands negated by the caller, FMSUB, FNMADD, FNMSUB: addend + a * b, fused.
   NaNs: the addend first; a quiet NaN addend with infinity times zero gives the default NaN and
   IOC. */
static inline uint64_t sem_fp_muladd(BiwaCpu* cpu, bool dbl, uint64_t addend, uint64_t a, uint64_t b) {
    addend = sem_fp_operand(cpu, dbl, addend);
    a = sem_fp_operand(cpu, dbl, a);
    b = sem_fp_operand(cpu, dbl, b);
    if (sem_fp_is_nan(dbl, addend) || sem_fp_is_nan(dbl, a) || sem_fp_is_nan(dbl, b)) {
        const bool infinity_times_zero = (sem_fp_is_infinity(dbl, a) && sem_fp_is_zero(dbl, b)) ||
                                         (sem_fp_is_zero(dbl, a) && sem_fp_is_infinity(dbl, b));
        if (sem_fp_is_qnan(dbl, addend) && infinity_times_zero) {
            cpu->fpsr |= SEM_FPSR_IOC;
            return sem_fp_default_nan(dbl);
        }
        return sem_fp_process_nans(cpu, dbl, addend, a, b, 3);
    }
    return sem_fp_arith(cpu, dbl, SEM_FP_MULADD, a, b, addend);
}

/* FMAX, FMIN, and with `number` FMAXNM, FMINNM (a quiet NaN against a number gives the number).
   Exact: no host arithmetic. Of two zeros, max is +0 unless both are -0, min -0 unless both are +0. */
static inline uint64_t sem_fp_max(BiwaCpu* cpu, bool dbl, uint64_t a, uint64_t b, bool max, bool number) {
    a = sem_fp_operand(cpu, dbl, a);
    b = sem_fp_operand(cpu, dbl, b);
    if (number) {
        const uint64_t loser = sem_fp_infinity(dbl) | (max ? sem_fp_sign_bit(dbl) : 0);
        const bool quiet_a = sem_fp_is_qnan(dbl, a);
        const bool quiet_b = sem_fp_is_qnan(dbl, b);
        if (quiet_a && !quiet_b) {
            a = loser;
        } else if (!quiet_a && quiet_b) {
            b = loser;
        }
    }
    if (sem_fp_is_nan(dbl, a) || sem_fp_is_nan(dbl, b)) {
        return sem_fp_process_nans(cpu, dbl, a, b, 0, 2);
    }
    if (sem_fp_is_zero(dbl, a) && sem_fp_is_zero(dbl, b)) {
        return max ? (a & b) : (a | b);
    }
    const double x = sem_fp_value(dbl, a);
    const double y = sem_fp_value(dbl, b);
    if (max) {
        return x > y ? a : b;
    }
    return x < y ? a : b;
}

/* ---- Floating point: conversions ---- */

/* Rounding: ARM's RMode values, then ties away from zero (FRINTA, FCVTA*). */
enum { SEM_ROUND_NEAREST, SEM_ROUND_UP, SEM_ROUND_DOWN, SEM_ROUND_ZERO, SEM_ROUND_AWAY };

static inline unsigned sem_fp_rounding(const BiwaCpu* cpu) { return (cpu->fpcr >> SEM_FPCR_RMODE_SHIFT) & 3; }

/* Where the bits dropped by a right shift lie against half of the last kept bit. */
enum { SEM_DROPPED_NONE, SEM_DROPPED_BELOW_HALF, SEM_DROPPED_HALF, SEM_DROPPED_ABOVE_HALF };

/* m >> shift (0 when shift >= 64), and where the dropped bits lie. */
static inline uint64_t sem_shift_right_rounding(uint64_t m, unsigned shift, unsigned* dropped) {
    if (shift == 0) {
        *dropped = SEM_DROPPED_NONE;
        return m;
    }
    if (shift >= 64) {
        *dropped = m == 0 ? SEM_DROPPED_NONE : SEM_DROPPED_BELOW_HALF; /* m < 2^53 <= half */
        return 0;
    }
    const uint64_t rest = m & (((uint64_t)1 << shift) - 1);
    const uint64_t half = (uint64_t)1 << (shift - 1);
    *dropped = rest == 0      ? SEM_DROPPED_NONE
               : rest < half  ? SEM_DROPPED_BELOW_HALF
               : rest == half ? SEM_DROPPED_HALF
                              : SEM_DROPPED_ABOVE_HALF;
    return m >> shift;
}

/* Whether a magnitude rounds up by one, given its last kept bit and the dropped bits. */
static inline bool sem_round_up(unsigned rounding, bool negative, bool odd, unsigned dropped) {
    switch (rounding) {
        case SEM_ROUND_NEAREST:
            return dropped == SEM_DROPPED_ABOVE_HALF || (dropped == SEM_DROPPED_HALF && odd);
        case SEM_ROUND_AWAY:
            return dropped >= SEM_DROPPED_HALF;
        case SEM_ROUND_UP:
            return !negative && dropped != SEM_DROPPED_NONE;
        case SEM_ROUND_DOWN:
            return negative && dropped != SEM_DROPPED_NONE;
        default:
            return false;
    }
}

/* A finite nonzero value as m * 2^e, m an integer below 2^53 (2^24 for single precision). */
static inline void sem_fp_unpack(bool dbl, uint64_t x, uint64_t* m, int* e) {
    if (dbl) {
        const int exponent = (int)((x >> 52) & 0x7FF);
        const uint64_t frac = x & 0xFFFFFFFFFFFFFu;
        *m = exponent == 0 ? frac : frac | ((uint64_t)1 << 52);
        *e = (exponent == 0 ? 1 : exponent) - 1075;
    } else {
        const int exponent = (int)((x >> 23) & 0xFF);
        const uint64_t frac = x & 0x7FFFFFu;
        *m = exponent == 0 ? frac : frac | ((uint64_t)1 << 23);
        *e = (exponent == 0 ? 1 : exponent) - 150;
    }
}

/* FCVT{N,A,P,M,Z}{S,U} (scalar) and FCVTZS / FCVTZU (fixed-point): x * 2^fbits rounded, then
   saturated to `bits` (32 or 64) signed or unsigned. A NaN or an out-of-range value raises IOC
   (a NaN gives 0), an inexact one IXC. Exact arithmetic: no host flags. */
static inline uint64_t sem_fp_to_int(BiwaCpu* cpu, bool dbl, uint64_t x, unsigned fbits, unsigned rounding,
                                     unsigned bits, bool is_unsigned) {
    x = sem_fp_operand(cpu, dbl, x);
    if (sem_fp_is_nan(dbl, x)) {
        cpu->fpsr |= SEM_FPSR_IOC;
        return 0;
    }
    const bool negative = (x & sem_fp_sign_bit(dbl)) != 0;
    uint64_t magnitude = 0;
    bool overflow = sem_fp_is_infinity(dbl, x);
    bool inexact = false;
    if (!overflow && !sem_fp_is_zero(dbl, x)) {
        uint64_t m = 0;
        int e = 0;
        sem_fp_unpack(dbl, x, &m, &e);
        e += (int)fbits;
        if (e >= 0) {
            overflow = e >= 64 || (m >> (63 - e)) > 1; /* m * 2^e needs more than 64 bits */
            magnitude = overflow ? 0 : m << e;
        } else {
            unsigned dropped = SEM_DROPPED_NONE;
            magnitude = sem_shift_right_rounding(m, (unsigned)-e, &dropped);
            if (sem_round_up(rounding, negative, (magnitude & 1) != 0, dropped)) {
                ++magnitude;
            }
            inexact = dropped != SEM_DROPPED_NONE;
        }
    }
    const uint64_t top = (uint64_t)1 << (bits - 1);
    if (!overflow) {
        if (is_unsigned) {
            overflow = (negative && magnitude != 0) || (bits == 32 && magnitude > 0xFFFFFFFFu);
        } else {
            overflow = magnitude > (negative ? top : top - 1);
        }
    }
    const uint64_t mask = bits == 64 ? ~(uint64_t)0 : 0xFFFFFFFFu;
    if (overflow) {
        cpu->fpsr |= SEM_FPSR_IOC;
        if (is_unsigned) {
            return negative ? 0 : mask;
        }
        return (negative ? top : top - 1) & mask;
    }
    if (inexact) {
        cpu->fpsr |= SEM_FPSR_IXC;
    }
    return (negative ? (uint64_t)0 - magnitude : magnitude) & mask;
}

/* SCVTF / UCVTF (scalar, integer and fixed-point): the integer in the low `bits` of `value`,
   divided by 2^fbits, rounded once in the host's rounding mode (the scaling by a power of two is
   exact: the result is never tiny). */
static inline uint64_t sem_int_to_fp(bool dbl, uint64_t value, unsigned bits, bool is_unsigned, unsigned fbits) {
#pragma STDC FENV_ACCESS ON
#pragma clang fp contract(off)
    const uint64_t scale_bits = (uint64_t)(1023 - fbits) << 52;
    if (dbl) {
        double r = 0;
        if (is_unsigned) {
            r = bits == 32 ? (double)(uint32_t)value : (double)value;
        } else {
            r = bits == 32 ? (double)(int32_t)(uint32_t)value : (double)(int64_t)value;
        }
        return sem_f64_bits(r * sem_f64(scale_bits));
    }
    float r = 0;
    if (is_unsigned) {
        r = bits == 32 ? (float)(uint32_t)value : (float)value;
    } else {
        r = bits == 32 ? (float)(int32_t)(uint32_t)value : (float)(int64_t)value;
    }
    return sem_f32_bits(r * (float)sem_f64(scale_bits));
}

/* FRINTN, FRINTP, FRINTM, FRINTZ, FRINTA (`rounding`), FRINTI and FRINTX (FPCR's rounding;
   `exact` for FRINTX raises IXC when the value changes): the nearest integral value. A result of
   zero keeps the operand's sign. Exact arithmetic: no host flags. */
static inline uint64_t sem_fp_round_int(BiwaCpu* cpu, bool dbl, uint64_t x, unsigned rounding, bool exact) {
    x = sem_fp_operand(cpu, dbl, x);
    if (sem_fp_is_nan(dbl, x)) {
        return sem_fp_process_nan(cpu, dbl, x);
    }
    const uint64_t sign = x & sem_fp_sign_bit(dbl);
    if (sem_fp_is_infinity(dbl, x) || sem_fp_is_zero(dbl, x)) {
        return x;
    }
    uint64_t m = 0;
    int e = 0;
    sem_fp_unpack(dbl, x, &m, &e);
    if (e >= 0) {
        return x; /* already integral */
    }
    unsigned dropped = SEM_DROPPED_NONE;
    uint64_t n = sem_shift_right_rounding(m, (unsigned)-e, &dropped);
    if (sem_round_up(rounding, sign != 0, (n & 1) != 0, dropped)) {
        ++n;
    }
    if (exact && dropped != SEM_DROPPED_NONE) {
        cpu->fpsr |= SEM_FPSR_IXC;
    }
    if (n == 0) {
        return sign;
    }
    /* n < 2^53: exact as a double, and as a single when it came from one. */
    return (dbl ? sem_f64_bits((double)n) : sem_f32_bits((float)n)) | sign;
}

/* FCVT between single and double precision. Widening is exact; narrowing rounds like arithmetic.
   NaNs keep the top bits of their payload. */
static inline uint64_t sem_fp_convert(BiwaCpu* cpu, bool from_dbl, uint64_t x) {
    x = sem_fp_operand(cpu, from_dbl, x);
    const bool to_dbl = !from_dbl;
    if (sem_fp_is_nan(from_dbl, x)) {
        if (sem_fp_is_snan(from_dbl, x)) {
            cpu->fpsr |= SEM_FPSR_IOC;
        }
        if ((cpu->fpcr & SEM_FPCR_DN) != 0) {
            return sem_fp_default_nan(to_dbl);
        }
        const uint64_t sign = (x & sem_fp_sign_bit(from_dbl)) != 0 ? sem_fp_sign_bit(to_dbl) : 0;
        const uint64_t payload = from_dbl ? (x >> 29) & 0x3FFFFFu : (x & 0x3FFFFFu) << 29;
        return sign | sem_fp_infinity(to_dbl) | sem_fp_quiet_bit(to_dbl) | payload;
    }
    if (to_dbl) {
        return sem_f64_bits((double)sem_f32((uint32_t)x));
    }
    return sem_fp_arith(cpu, false, SEM_FP_NARROW, x, 0, 0);
}

/* FCVT to half precision: IEEE, or with FPCR.AHP the alternative format (no infinities or NaNs:
   those raise IOC and give the largest value or zero; out-of-range values saturate with IOC).
   Rounded in software; FZ does not apply to half precision on ARMv8.0. */
static inline uint64_t sem_fp_to_half(BiwaCpu* cpu, bool dbl, uint64_t x) {
    x = sem_fp_operand(cpu, dbl, x);
    const bool ahp = (cpu->fpcr & SEM_FPCR_AHP) != 0;
    const bool negative = (x & sem_fp_sign_bit(dbl)) != 0;
    const uint64_t sign = negative ? 0x8000u : 0;
    if (sem_fp_is_nan(dbl, x)) {
        if (ahp || sem_fp_is_snan(dbl, x)) {
            cpu->fpsr |= SEM_FPSR_IOC;
        }
        if (ahp) {
            return sign;
        }
        if ((cpu->fpcr & SEM_FPCR_DN) != 0) {
            return 0x7E00u;
        }
        return sign | 0x7E00u | (dbl ? (x >> 42) & 0x1FFu : (x >> 13) & 0x1FFu);
    }
    if (sem_fp_is_infinity(dbl, x)) {
        if (ahp) {
            cpu->fpsr |= SEM_FPSR_IOC;
            return sign | 0x7FFFu;
        }
        return sign | 0x7C00u;
    }
    if (sem_fp_is_zero(dbl, x)) {
        return sign;
    }
    uint64_t m = 0;
    int e = 0;
    sem_fp_unpack(dbl, x, &m, &e);
    const int top = 63 - __builtin_clzll(m) + e; /* the value lies in [2^top, 2^(top + 1)) */
    const bool tiny = top < -14;
    int quantum = tiny ? -24 : top - 10;
    unsigned dropped = SEM_DROPPED_NONE;
    uint64_t n = 0;
    if (quantum <= e) {
        n = m << (e - quantum);
    } else {
        n = sem_shift_right_rounding(m, (unsigned)(quantum - e), &dropped);
    }
    if (sem_round_up(sem_fp_rounding(cpu), negative, (n & 1) != 0, dropped)) {
        ++n;
    }
    const bool inexact = dropped != SEM_DROPPED_NONE;
    uint64_t bits = 0;
    if (tiny) {
        bits = n; /* a denormal, or the smallest normal when it rounded up to 2^10 */
    } else {
        if (n == (uint64_t)1 << 11) {
            n >>= 1;
            ++quantum;
        }
        const int biased = quantum + 25;
        if (biased > (ahp ? 31 : 30)) {
            if (ahp) {
                cpu->fpsr |= SEM_FPSR_IOC;
                return sign | 0x7FFFu;
            }
            cpu->fpsr |= SEM_FPSR_OFC | SEM_FPSR_IXC;
            const unsigned rounding = sem_fp_rounding(cpu);
            const bool to_infinity = rounding == SEM_ROUND_NEAREST || (rounding == SEM_ROUND_UP && !negative) ||
                                     (rounding == SEM_ROUND_DOWN && negative);
            return sign | (to_infinity ? 0x7C00u : 0x7BFFu);
        }
        bits = ((uint64_t)biased << 10) | (n & 0x3FFu);
    }
    if (inexact) {
        cpu->fpsr |= tiny ? SEM_FPSR_UFC | SEM_FPSR_IXC : SEM_FPSR_IXC;
    }
    return sign | bits;
}

/* FCVT from half precision (IEEE, or the alternative format with FPCR.AHP): exact. */
static inline uint64_t sem_fp_from_half(BiwaCpu* cpu, bool dbl, uint64_t h) {
    const bool negative = (h & 0x8000u) != 0;
    const uint64_t sign = negative ? sem_fp_sign_bit(dbl) : 0;
    const unsigned exponent = (unsigned)(h >> 10) & 31;
    const uint64_t frac = h & 0x3FFu;
    if (exponent == 31 && (cpu->fpcr & SEM_FPCR_AHP) == 0) {
        if (frac == 0) {
            return sign | sem_fp_infinity(dbl);
        }
        if ((frac & 0x200u) == 0) {
            cpu->fpsr |= SEM_FPSR_IOC;
        }
        if ((cpu->fpcr & SEM_FPCR_DN) != 0) {
            return sem_fp_default_nan(dbl);
        }
        const uint64_t payload = (frac & 0x1FFu) << (dbl ? 42 : 13);
        return sign | sem_fp_infinity(dbl) | sem_fp_quiet_bit(dbl) | payload;
    }
    if (exponent == 0 && frac == 0) {
        return sign;
    }
    /* m * 2^e with m < 2^11: build the double directly (always normal). */
    const uint64_t m = exponent == 0 ? frac : frac | 0x400u;
    const int e = (exponent == 0 ? 1 : (int)exponent) - 25;
    const int top = 63 - __builtin_clzll(m);
    const uint64_t mantissa = (m << (52 - top)) & 0xFFFFFFFFFFFFFu;
    const uint64_t as_double = ((uint64_t)(top + e + 1023) << 52) | mantissa;
    if (dbl) {
        return sign | as_double;
    }
    return (negative ? sem_fp_sign_bit(false) : 0) | sem_f32_bits((float)sem_f64(as_double));
}

/* ---- Advanced SIMD: registers and lanes ---- */

/* The value used by typed lowering. The CPU's byte representation and ABI stay unchanged.
   The supported hosts and guest data are little-endian. */
typedef uint64_t SemVector __attribute__((vector_size(16)));
typedef uint8_t SemVectorBytes __attribute__((ext_vector_type(16)));
typedef uint16_t SemVectorHalfwords __attribute__((ext_vector_type(8)));
typedef uint32_t SemVectorWords __attribute__((ext_vector_type(4)));

static inline SemVector sem_vector_from_bytes(const void* data, unsigned bytes) {
    SemVector value = {0, 0};
    __builtin_memcpy(&value, data, bytes);
    return value;
}

static inline SemVector sem_read_v(const BiwaCpu* cpu, unsigned reg) {
    return sem_vector_from_bytes(cpu->v[reg], 16);
}

static inline void sem_write_v(BiwaCpu* cpu, unsigned reg, SemVector value) {
    __builtin_memcpy(cpu->v[reg], &value, 16);
}

static inline SemVector sem_vector_halves(uint64_t low, uint64_t high) {
    const SemVector value = {low, high};
    return value;
}

static inline SemVector sem_vector_low64(SemVector value) {
    return sem_vector_halves(value[0], 0);
}

static inline SemVector sem_vector_cmge_zero_d(SemVector value) {
    return sem_vector_halves((value[0] >> 63) == 0 ? UINT64_MAX : 0, 0);
}

static inline SemVector sem_vector_dup(uint64_t value, unsigned size) {
    /* A scalar cast to a Clang lane vector broadcasts the lane. */
    switch (size) {
        case 0:
            return (SemVector)(SemVectorBytes)(uint8_t)value;
        case 1:
            return (SemVector)(SemVectorHalfwords)(uint16_t)value;
        case 2:
            return (SemVector)(SemVectorWords)(uint32_t)value;
        default:
            return sem_vector_halves(value, value);
    }
}

static inline SemVector sem_vector_add(SemVector left, SemVector right, unsigned size) {
    switch (size) {
        case 0:
            return (SemVector)((SemVectorBytes)left + (SemVectorBytes)right);
        case 1:
            return (SemVector)((SemVectorHalfwords)left + (SemVectorHalfwords)right);
        case 2:
            return (SemVector)((SemVectorWords)left + (SemVectorWords)right);
        default:
            return left + right;
    }
}

static inline SemVector sem_vector_cmeq(SemVector left, SemVector right, unsigned size) {
    switch (size) {
        case 0:
            return (SemVector)((SemVectorBytes)left == (SemVectorBytes)right);
        case 1:
            return (SemVector)((SemVectorHalfwords)left == (SemVectorHalfwords)right);
        case 2:
            return (SemVector)((SemVectorWords)left == (SemVectorWords)right);
        default:
            return (SemVector)(left == right);
    }
}

static inline SemVector sem_vector_cmhs(SemVector left, SemVector right, unsigned size) {
    switch (size) {
        case 0:
            return (SemVector)((SemVectorBytes)left >= (SemVectorBytes)right);
        case 1:
            return (SemVector)((SemVectorHalfwords)left >= (SemVectorHalfwords)right);
        case 2:
            return (SemVector)((SemVectorWords)left >= (SemVectorWords)right);
        default:
            return (SemVector)(left >= right);
    }
}

enum { SEM_ADDV, SEM_SMAXV, SEM_UMAXV, SEM_SMINV, SEM_UMINV, SEM_SADDLV, SEM_UADDLV };

typedef int8_t SemSignedVectorBytes __attribute__((ext_vector_type(16)));
typedef int16_t SemSignedVectorHalfwords __attribute__((ext_vector_type(8)));
typedef int32_t SemSignedVectorWords __attribute__((ext_vector_type(4)));

static inline SemVector sem_vector_reduce(SemVector value, unsigned op, unsigned size, bool q) {
    if (!q) {
        /* Duplicating the active half preserves both extrema, including signed minima and maxima.
           For the sum, zero the inactive lanes so they contribute nothing. */
        value = sem_vector_halves(value[0], op == SEM_ADDV ? 0 : value[0]);
    }
#define SEM_REDUCE(width, unsigned_vector, signed_vector) \
    switch (op) { \
        case SEM_ADDV: return sem_vector_halves((width)__builtin_reduce_add((unsigned_vector)value), 0); \
        case SEM_SMAXV: return sem_vector_halves((width)__builtin_reduce_max((signed_vector)value), 0); \
        case SEM_UMAXV: return sem_vector_halves(__builtin_reduce_max((unsigned_vector)value), 0); \
        case SEM_SMINV: return sem_vector_halves((width)__builtin_reduce_min((signed_vector)value), 0); \
        default: return sem_vector_halves(__builtin_reduce_min((unsigned_vector)value), 0); \
    }
    switch (size) {
        case 0: SEM_REDUCE(uint8_t, SemVectorBytes, SemSignedVectorBytes)
        case 1: SEM_REDUCE(uint16_t, SemVectorHalfwords, SemSignedVectorHalfwords)
        default: SEM_REDUCE(uint32_t, SemVectorWords, SemSignedVectorWords)
    }
#undef SEM_REDUCE
}

static inline SemVector sem_vector_pairwise(SemVector left, SemVector right, unsigned size, bool q, unsigned op) {
    if (!q) {
        /* The first eight bytes of result contain the pairwise results from both low halves. */
        left = sem_vector_halves(left[0], right[0]);
    }
    switch (size) {
        case 0: {
            const SemVectorBytes a = (SemVectorBytes)left;
            const SemVectorBytes b = (SemVectorBytes)right;
            const SemVectorBytes even = __builtin_shufflevector(a, b, 0, 2, 4, 6, 8, 10, 12, 14,
                                                               16, 18, 20, 22, 24, 26, 28, 30);
            const SemVectorBytes odd = __builtin_shufflevector(a, b, 1, 3, 5, 7, 9, 11, 13, 15,
                                                              17, 19, 21, 23, 25, 27, 29, 31);
            if (op == SEM_ADDV) return (SemVector)(even + odd);
            if (op == SEM_UMAXV) return (SemVector)__builtin_elementwise_max(even, odd);
            return (SemVector)__builtin_elementwise_min(even, odd);
        }
        case 1: {
            const SemVectorHalfwords a = (SemVectorHalfwords)left;
            const SemVectorHalfwords b = (SemVectorHalfwords)right;
            const SemVectorHalfwords even = __builtin_shufflevector(a, b, 0, 2, 4, 6, 8, 10, 12, 14);
            const SemVectorHalfwords odd = __builtin_shufflevector(a, b, 1, 3, 5, 7, 9, 11, 13, 15);
            if (op == SEM_ADDV) return (SemVector)(even + odd);
            if (op == SEM_UMAXV) return (SemVector)__builtin_elementwise_max(even, odd);
            return (SemVector)__builtin_elementwise_min(even, odd);
        }
        case 2: {
            const SemVectorWords a = (SemVectorWords)left;
            const SemVectorWords b = (SemVectorWords)right;
            const SemVectorWords even = __builtin_shufflevector(a, b, 0, 2, 4, 6);
            const SemVectorWords odd = __builtin_shufflevector(a, b, 1, 3, 5, 7);
            if (op == SEM_ADDV) return (SemVector)(even + odd);
            if (op == SEM_UMAXV) return (SemVector)__builtin_elementwise_max(even, odd);
            return (SemVector)__builtin_elementwise_min(even, odd);
        }
        default:  /* Only ADDP supports .2D. */
            return sem_vector_halves(left[0] + left[1], right[0] + right[1]);
    }
}

/* Widen the selected 64-bit half before shifting. Shift unsigned lanes even
   for SSHLL so negative inputs never involve a signed left shift. */
static inline SemVector sem_vector_shll(SemVector value, unsigned size, unsigned shift, bool upper, bool sign) {
    const uint64_t half = value[upper];
#define BIWA_WIDEN(T, S, Wide) do { \
        typedef S Signed __attribute__((vector_size(8))); \
        typedef T Unsigned __attribute__((vector_size(8))); \
        const Wide lanes = sign ? __builtin_convertvector((Signed)half, Wide) \
                                : __builtin_convertvector((Unsigned)half, Wide); \
        return (SemVector)(lanes << shift); \
    } while (0)
    switch (size) {
        case 0: BIWA_WIDEN(uint8_t, int8_t, SemVectorHalfwords);
        case 1: BIWA_WIDEN(uint16_t, int16_t, SemVectorWords);
        default: BIWA_WIDEN(uint32_t, int32_t, SemVector);
    }
#undef BIWA_WIDEN
}

enum { SEM_VSHL, SEM_VSSHR, SEM_VUSHR };

static inline SemVector sem_vector_shift(SemVector value, unsigned size, unsigned shift, unsigned kind) {
    const unsigned bits = 8u << size;
    /* A full-width right shift returns the sign fill or zero. */
    if (shift == bits) {
        if (kind == SEM_VUSHR) return sem_vector_halves(0, 0);
        --shift;
    }
#define BIWA_SHIFT(Unsigned, T) do { \
        typedef T Signed __attribute__((vector_size(16))); \
        if (kind == SEM_VSHL) return (SemVector)((Unsigned)value << shift); \
        if (kind == SEM_VSSHR) return (SemVector)((Signed)value >> shift); \
        return (SemVector)((Unsigned)value >> shift); \
    } while (0)
    switch (size) {
        case 0: BIWA_SHIFT(SemVectorBytes, int8_t);
        case 1: BIWA_SHIFT(SemVectorHalfwords, int16_t);
        case 2: BIWA_SHIFT(SemVectorWords, int32_t);
        default: BIWA_SHIFT(SemVector, int64_t);
    }
#undef BIWA_SHIFT
}

/* SHRN (or XTN with a zero shift) narrows a 128-bit source to a 64-bit destination half. */
static inline uint64_t sem_vector_shrn(SemVector value, unsigned size, unsigned shift) {
    uint64_t half;
    switch (size) {
        case 0: {
            typedef uint8_t NarrowBytes __attribute__((ext_vector_type(8)));
            const NarrowBytes lanes = __builtin_convertvector((SemVectorHalfwords)value >> shift, NarrowBytes);
            __builtin_memcpy(&half, &lanes, sizeof(half));
            break;
        }
        case 1: {
            typedef uint16_t NarrowHalfwords __attribute__((ext_vector_type(4)));
            const NarrowHalfwords lanes = __builtin_convertvector((SemVectorWords)value >> shift, NarrowHalfwords);
            __builtin_memcpy(&half, &lanes, sizeof(half));
            break;
        }
        default: {
            typedef uint32_t NarrowWords __attribute__((ext_vector_type(2)));
            const NarrowWords lanes = __builtin_convertvector(value >> shift, NarrowWords);
            __builtin_memcpy(&half, &lanes, sizeof(half));
            break;
        }
    }
    return half;
}

static inline uint64_t sem_vector_extract(SemVector value, unsigned size, unsigned lane) {
    const unsigned bits = 8u << size;
    const unsigned offset = lane * bits;
    return (value[offset >> 6] >> (offset & 63)) & (UINT64_MAX >> (64 - bits));
}

static inline SemVector sem_vector_insert(SemVector old, unsigned size, unsigned lane, uint64_t value) {
    const unsigned bits = 8u << size;
    const unsigned offset = lane * bits;
    const unsigned half = offset >> 6;
    const unsigned shift = offset & 63;
    const uint64_t mask = UINT64_MAX >> (64 - bits);
    old[half] = (old[half] & ~(mask << shift)) | ((value & mask) << shift);
    return old;
}

/* Reverse lanes within each power-of-two container (REV16, REV32, REV64). */
static inline SemVector sem_vector_reverse(SemVector value, unsigned size, unsigned lanes_per_container) {
    SemVector result = {0, 0};
    const unsigned mask = lanes_per_container - 1;
    for (unsigned lane = 0; lane < (16u >> size); ++lane) {
        result = sem_vector_insert(result, size, lane, sem_vector_extract(value, size, lane ^ mask));
    }
    return result;
}

/* A copy of a vector register: sources are copied first, so the destination may be one of them. */
typedef struct SemVec {
    uint8_t b[16];
} SemVec;

static inline SemVec sem_vread(const BiwaCpu* cpu, unsigned n) {
    SemVec v;
    for (unsigned i = 0; i < 16; ++i) {
        v.b[i] = cpu->v[n][i];
    }
    return v;
}

/* Writes Vd: all 128 bits, or with q false the low 64 and zeros above. */
static inline void sem_vwrite(BiwaCpu* cpu, unsigned d, const SemVec* v, bool q) {
    for (unsigned i = 0; i < 16; ++i) {
        cpu->v[d][i] = (q || i < 8) ? v->b[i] : 0;
    }
}

/* Lane i of `esize` bytes (1, 2, 4 or 8), zero-extended. */
static inline uint64_t sem_lane(const SemVec* v, unsigned i, unsigned esize) {
    uint64_t x = 0;
    for (unsigned k = 0; k < esize; ++k) {
        x |= (uint64_t)v->b[i * esize + k] << (8 * k);
    }
    return x;
}

static inline void sem_set_lane(SemVec* v, unsigned i, unsigned esize, uint64_t x) {
    for (unsigned k = 0; k < esize; ++k) {
        v->b[i * esize + k] = (uint8_t)(x >> (8 * k));
    }
}

/* ---- Advanced SIMD: copies, permutes, immediates, bitwise ---- */

/* DUP (element): lane `index` of Vn in every lane of Vd, or (scalar) in the low lane alone. */
static inline void sem_dup_element(BiwaCpu* cpu, bool q, bool scalar, unsigned esize, unsigned d, unsigned n,
                                   unsigned index) {
    const SemVec src = sem_vread(cpu, n);
    const uint64_t x = sem_lane(&src, index, esize);
    SemVec r = {{0}};
    const unsigned lanes = scalar ? 1 : (q ? 16 : 8) / esize;
    for (unsigned i = 0; i < lanes; ++i) {
        sem_set_lane(&r, i, esize, x);
    }
    sem_vwrite(cpu, d, &r, q && !scalar);
}

/* DUP (general): the low esize bytes of Rn in every lane. */
static inline void sem_dup_general(BiwaCpu* cpu, bool q, unsigned esize, unsigned d, unsigned n) {
    const uint64_t x = sem_x(cpu, n);
    SemVec r = {{0}};
    for (unsigned i = 0; i < (q ? 16 : 8) / esize; ++i) {
        sem_set_lane(&r, i, esize, x);
    }
    sem_vwrite(cpu, d, &r, q);
}

/* UMOV and SMOV (`sign`: sign-extended to 32 or 64 bits as `to_x` says). */
static inline void sem_mov_to_general(BiwaCpu* cpu, bool sign, bool to_x, unsigned esize, unsigned d, unsigned n,
                                      unsigned index) {
    const SemVec src = sem_vread(cpu, n);
    uint64_t x = sem_lane(&src, index, esize);
    if (sign) {
        x = sem_sign_extend(x, 8 * esize);
    }
    sem_set_x(cpu, d, to_x ? x : (uint32_t)x);
}

/* INS (general) and INS (element): one lane of Vd replaced, the rest kept. */
static inline void sem_ins(BiwaCpu* cpu, unsigned esize, unsigned d, unsigned index, uint64_t x) {
    SemVec r = sem_vread(cpu, d);
    sem_set_lane(&r, index, esize, x);
    sem_vwrite(cpu, d, &r, true);
}

/* EXT: bytes `index` onwards of Vm:Vn (Vn low), 8 or 16 of them. */
static inline SemVector sem_vector_ext(bool q, unsigned index, SemVector lo, SemVector hi) {
    const unsigned bytes = q ? 16 : 8;
    SemVector result = {0, 0};
    for (unsigned i = 0; i < bytes; ++i) {
        const unsigned k = index + i;
        const uint64_t value = k < bytes ? sem_vector_extract(lo, 0, k) : sem_vector_extract(hi, 0, k - bytes);
        result = sem_vector_insert(result, 0, i, value);
    }
    return result;
}

/* TBL and TBX use zero or the old destination for bytes outside the selected table. */
static inline SemVector sem_vector_table(bool q, unsigned regs, SemVector indices, SemVector fallback,
                                         SemVector a, SemVector b, SemVector c, SemVector d) {
    const SemVector table[] = {a, b, c, d};
    SemVector result = {0, 0};
    for (unsigned i = 0; i < (q ? 16u : 8u); ++i) {
        const unsigned k = (unsigned)sem_vector_extract(indices, 0, i);
        const uint64_t value = k < regs * 16 ? sem_vector_extract(table[k / 16], 0, k % 16)
                                             : sem_vector_extract(fallback, 0, i);
        result = sem_vector_insert(result, 0, i, value);
    }
    return result;
}

enum { SEM_UZP1, SEM_UZP2, SEM_TRN1, SEM_TRN2, SEM_ZIP1, SEM_ZIP2 };

/* UZP1/2, TRN1/2, ZIP1/2. */
static inline SemVector sem_vector_permute(unsigned op, bool q, unsigned size, SemVector a, SemVector b) {
    const unsigned lanes = (q ? 16u : 8u) >> size;
    const unsigned part = op == SEM_UZP2 || op == SEM_TRN2 || op == SEM_ZIP2 ? 1 : 0;
    SemVector r = {0, 0};
    for (unsigned i = 0; i < lanes; ++i) {
        uint64_t x = 0;
        switch (op) {
            case SEM_UZP1:
            case SEM_UZP2: {
                const unsigned k = 2 * i + part; /* of the concatenation Vm:Vn */
                x = k < lanes ? sem_vector_extract(a, size, k) : sem_vector_extract(b, size, k - lanes);
                break;
            }
            case SEM_TRN1:
            case SEM_TRN2:
                x = (i & 1) == 0 ? sem_vector_extract(a, size, (i & ~1u) + part) : sem_vector_extract(b, size, (i & ~1u) + part);
                break;
            default: {
                const unsigned k = part * lanes / 2 + i / 2;
                x = (i & 1) == 0 ? sem_vector_extract(a, size, k) : sem_vector_extract(b, size, k);
                break;
            }
        }
        r = sem_vector_insert(r, size, i, x);
    }
    return r;
}

/* The output register in an LD4 / ST4 transpose of four vectors. */
static inline SemVector sem_vector_structure4(bool load, bool q, unsigned size, unsigned output,
                                               SemVector a, SemVector b, SemVector c, SemVector d) {
    const SemVector input[] = {a, b, c, d};
    const unsigned lanes = (q ? 16u : 8u) >> size;
    SemVector value = {0, 0};
    for (unsigned lane = 0; lane < lanes; ++lane) {
        const unsigned index = load ? lane * 4 + output : output * lanes + lane;
        const unsigned source = load ? index / lanes : index % 4;
        const unsigned element = load ? index % lanes : index / 4;
        value = sem_vector_insert(value, size, lane, sem_vector_extract(input[source], size, element));
    }
    return value;
}

/* AdvSIMDExpandImm: the 64-bit pattern of MOVI, MVNI, ORR, BIC and FMOV (vector, immediate). */
static inline uint64_t sem_simd_expand_imm(unsigned op, unsigned cmode, unsigned imm8) {
    const uint64_t i = imm8;
    switch (cmode >> 1) {
        case 0:
            return sem_replicate(i, 32);
        case 1:
            return sem_replicate(i << 8, 32);
        case 2:
            return sem_replicate(i << 16, 32);
        case 3:
            return sem_replicate(i << 24, 32);
        case 4:
            return sem_replicate(i, 16);
        case 5:
            return sem_replicate(i << 8, 16);
        case 6:
            return sem_replicate((cmode & 1) == 0 ? (i << 8) | 0xFF : (i << 16) | 0xFFFF, 32);
        default:
            break;
    }
    if ((cmode & 1) == 0) {
        if (op == 0) {
            return sem_replicate(i, 8);
        }
        uint64_t bytes = 0;
        for (unsigned k = 0; k < 8; ++k) {
            bytes |= ((i >> k) & 1) != 0 ? (uint64_t)0xFF << (8 * k) : 0;
        }
        return bytes;
    }
    if (op == 0) {
        return sem_replicate(sem_fp_expand_imm(false, imm8), 32);
    }
    return sem_fp_expand_imm(true, imm8);
}

/* MOVI, MVNI, ORR and BIC (vector, immediate), FMOV (vector, immediate): by cmode and op. */
static inline void sem_movi(BiwaCpu* cpu, bool q, unsigned op, unsigned cmode, unsigned imm8, unsigned d) {
    const uint64_t imm = sem_simd_expand_imm(op, cmode, imm8);
    /* ORR / BIC for the shifted 32- and 16-bit forms with cmode<0> set; MVNI where op is set. */
    const bool logical = (cmode & 1) != 0 && cmode < 12;
    SemVec r = sem_vread(cpu, d);
    for (unsigned half = 0; half < 2; ++half) {
        uint64_t x = sem_lane(&r, half, 8);
        if (logical) {
            x = op == 0 ? x | imm : x & ~imm;
        } else if (op != 0 && cmode < 14) {
            x = ~imm;
        } else {
            x = imm;
        }
        sem_set_lane(&r, half, 8, x);
    }
    sem_vwrite(cpu, d, &r, q);
}

enum { SEM_VAND, SEM_VBIC, SEM_VORR, SEM_VORN, SEM_VEOR, SEM_VBSL, SEM_VBIT, SEM_VBIF };

static inline SemVector sem_vector_logic(unsigned op, SemVector a, SemVector b, SemVector old) {
    switch (op) {
        case SEM_VAND: return a & b;
        case SEM_VBIC: return a & ~b;
        case SEM_VORR: return a | b;
        case SEM_VORN: return a | ~b;
        case SEM_VEOR: return a ^ b;
        case SEM_VBSL: return (old & a) | (~old & b);
        case SEM_VBIT: return (b & a) | (~b & old);
        default:       return (~b & a) | (b & old);  /* BIF */
    }
}

static inline SemVector sem_vector_not(SemVector value) { return ~value; }

/* AND, BIC, ORR, ORN, EOR, BSL, BIT, BIF (vector, register). */
static inline void sem_vlogic(BiwaCpu* cpu, unsigned op, bool q, unsigned d, unsigned n, unsigned m) {
    const SemVec a = sem_vread(cpu, n);
    const SemVec b = sem_vread(cpu, m);
    SemVec r = sem_vread(cpu, d);
    for (unsigned half = 0; half < 2; ++half) {
        const uint64_t x = sem_lane(&a, half, 8);
        const uint64_t y = sem_lane(&b, half, 8);
        const uint64_t z = sem_lane(&r, half, 8);
        uint64_t out = 0;
        switch (op) {
            case SEM_VAND:
                out = x & y;
                break;
            case SEM_VBIC:
                out = x & ~y;
                break;
            case SEM_VORR:
                out = x | y;
                break;
            case SEM_VORN:
                out = x | ~y;
                break;
            case SEM_VEOR:
                out = x ^ y;
                break;
            case SEM_VBSL:
                out = (z & x) | (~z & y);
                break;
            case SEM_VBIT:
                out = (y & x) | (~y & z);
                break;
            default:
                out = (~y & x) | (y & z);
                break;
        }
        sem_set_lane(&r, half, 8, out);
    }
    sem_vwrite(cpu, d, &r, q);
}

enum { SEM_VNOT, SEM_VRBIT, SEM_VCNT, SEM_VCLS, SEM_VCLZ };

/* NOT, RBIT, CNT (on bytes), CLS and CLZ (on lanes of esize bytes). */
static inline void sem_vbits(BiwaCpu* cpu, unsigned op, bool q, unsigned esize, unsigned d, unsigned n) {
    const SemVec a = sem_vread(cpu, n);
    SemVec r = {{0}};
    const unsigned width = 8 * esize;
    for (unsigned i = 0; i < 16 / esize; ++i) {
        const uint64_t x = sem_lane(&a, i, esize);
        uint64_t out = 0;
        switch (op) {
            case SEM_VNOT:
                out = ~x;
                break;
            case SEM_VRBIT:
                for (unsigned k = 0; k < width; ++k) {
                    out |= ((x >> k) & 1) << (width - 1 - k);
                }
                break;
            case SEM_VCNT:
                out = (uint64_t)__builtin_popcountll(x);
                break;
            default: {
                /* CLZ of x (CLS: of x ^ (x >> 1) below the sign bit, less one). */
                uint64_t y = op == SEM_VCLS ? (x ^ (x >> 1)) & (((uint64_t)1 << (width - 1)) - 1) : x;
                unsigned count = width;
                if (y != 0) {
                    count = (unsigned)__builtin_clzll(y) - (64 - width);
                }
                out = op == SEM_VCLS ? count - 1 : count;
                break;
            }
        }
        sem_set_lane(&r, i, esize, out);
    }
    sem_vwrite(cpu, d, &r, q);
}

/* REV16, REV32, REV64 (vector): the esize-byte lanes reversed within each container. */
static inline void sem_vrev(BiwaCpu* cpu, bool q, unsigned esize, unsigned container, unsigned d, unsigned n) {
    const SemVec a = sem_vread(cpu, n);
    SemVec r = {{0}};
    const unsigned per = container / esize;
    for (unsigned i = 0; i < 16 / esize; ++i) {
        const unsigned base = i - i % per;
        sem_set_lane(&r, i, esize, sem_lane(&a, base + (per - 1 - i % per), esize));
    }
    sem_vwrite(cpu, d, &r, q);
}

/* ---- Advanced SIMD: integer arithmetic ---- */

#define SEM_FPSR_QC (1u << 27)

static inline uint64_t sem_lane_mask(unsigned bits) { return bits >= 64 ? ~(uint64_t)0 : ((uint64_t)1 << bits) - 1; }

/* A lane's value as a wide integer: zero-extended (`is_unsigned`) or sign-extended. */
static inline __int128 sem_lane_value(uint64_t x, unsigned bits, bool is_unsigned) {
    if (bits >= 64) {
        return is_unsigned ? (__int128)x : (__int128)(int64_t)x;
    }
    return is_unsigned ? (__int128)(x & sem_lane_mask(bits)) : (__int128)(int64_t)sem_sign_extend(x, bits);
}

/* `v` saturated to a lane of `bits`, signed or unsigned; FPSR.QC records a saturation. */
static inline uint64_t sem_saturate(BiwaCpu* cpu, __int128 v, unsigned bits, bool is_unsigned) {
    const __int128 hi = is_unsigned ? ((__int128)1 << bits) - 1 : ((__int128)1 << (bits - 1)) - 1;
    const __int128 lo = is_unsigned ? 0 : -((__int128)1 << (bits - 1));
    if (v > hi) {
        cpu->fpsr |= SEM_FPSR_QC;
        v = hi;
    } else if (v < lo) {
        cpu->fpsr |= SEM_FPSR_QC;
        v = lo;
    }
    return (uint64_t)v & sem_lane_mask(bits);
}

/* SSHL, USHL, SRSHL, URSHL, SQSHL, UQSHL, SQRSHL, UQRSHL (register): `a` shifted left by `shift`
   (the low byte of the other operand, signed: negative shifts right), with rounding and saturation
   as asked. */
static inline uint64_t sem_shift_lane(BiwaCpu* cpu, bool is_unsigned, bool rounding, bool saturating, unsigned bits,
                                      uint64_t a, int shift) {
    const __int128 x = sem_lane_value(a, bits, is_unsigned);
    const uint64_t mask = sem_lane_mask(bits);
    if (shift >= 0) {
        if (x == 0) {
            return 0;
        }
        if (!saturating) {
            return shift >= (int)bits ? 0 : (uint64_t)((unsigned __int128)x << shift) & mask;
        }
        if (shift >= (int)bits) {
            return sem_saturate(cpu, x < 0 ? -((__int128)1 << 100) : ((__int128)1 << 100), bits, is_unsigned);
        }
        return sem_saturate(cpu, x * ((__int128)1 << shift), bits, is_unsigned);
    }
    const int right = -shift > 100 ? 100 : -shift; /* past 65 the result no longer changes */
    const __int128 v = (x + (rounding ? (__int128)1 << (right - 1) : 0)) >> right;
    return saturating ? sem_saturate(cpu, v, bits, is_unsigned) : (uint64_t)v & mask;
}

/* PMUL: the low byte of the carry-less product of two bytes. */
static inline uint64_t sem_pmul8(uint64_t a, uint64_t b) {
    uint64_t r = 0;
    for (unsigned k = 0; k < 8; ++k) {
        if (((b >> k) & 1) != 0) {
            r ^= a << k;
        }
    }
    return r & 0xFF;
}

/* One lane of the integer three-same forms; `opcode` is the instruction's bits 15..11 and `u` its
   bit 29 (unsigned, or the second form of the pair). `acc` is Vd's lane (ABA, MLA, MLS). */
static inline uint64_t sem_int3_lane(BiwaCpu* cpu, bool u, unsigned opcode, unsigned bits, uint64_t a, uint64_t b,
                                     uint64_t acc) {
    const uint64_t mask = sem_lane_mask(bits);
    const __int128 x = sem_lane_value(a, bits, u);
    const __int128 y = sem_lane_value(b, bits, u);
    switch (opcode) {
        case 0x00: /* SHADD, UHADD */
            return (uint64_t)((x + y) >> 1) & mask;
        case 0x01: /* SQADD, UQADD */
            return sem_saturate(cpu, x + y, bits, u);
        case 0x02: /* SRHADD, URHADD */
            return (uint64_t)((x + y + 1) >> 1) & mask;
        case 0x04: /* SHSUB, UHSUB */
            return (uint64_t)((x - y) >> 1) & mask;
        case 0x05: /* SQSUB, UQSUB */
            return sem_saturate(cpu, x - y, bits, u);
        case 0x06: /* CMGT, CMHI */
            return x > y ? mask : 0;
        case 0x07: /* CMGE, CMHS */
            return x >= y ? mask : 0;
        case 0x08: /* SSHL, USHL */
        case 0x09: /* SQSHL, UQSHL */
        case 0x0A: /* SRSHL, URSHL */
        case 0x0B: /* SQRSHL, UQRSHL */
            return sem_shift_lane(cpu, u, (opcode & 2) != 0, (opcode & 1) != 0, bits, a, (int8_t)(uint8_t)b);
        case 0x0C: /* SMAX, UMAX */
            return (x > y ? a : b) & mask;
        case 0x0D: /* SMIN, UMIN */
            return (x < y ? a : b) & mask;
        case 0x0E: /* SABD, UABD */
            return (uint64_t)(x > y ? x - y : y - x) & mask;
        case 0x0F: /* SABA, UABA */
            return (acc + (uint64_t)(x > y ? x - y : y - x)) & mask;
        case 0x10: /* ADD, SUB */
            return (u ? a - b : a + b) & mask;
        case 0x11: /* CMTST, CMEQ */
            return (u ? (a & mask) == (b & mask) : (a & b & mask) != 0) ? mask : 0;
        case 0x12: /* MLA, MLS */
            return (u ? acc - a * b : acc + a * b) & mask;
        case 0x13: /* MUL, PMUL */
            return u ? sem_pmul8(a, b) : (a * b) & mask;
        default: { /* 0x16: SQDMULH, SQRDMULH */
            const __int128 sx = sem_lane_value(a, bits, false);
            const __int128 sy = sem_lane_value(b, bits, false);
            const __int128 product = 2 * sx * sy + (u ? (__int128)1 << (bits - 1) : 0);
            return sem_saturate(cpu, product >> bits, bits, false);
        }
    }
}

/* The integer three-same forms, vector or scalar (one lane, the rest of Vd cleared). The pairwise
   ones (SMAXP, SMINP, UMAXP, UMINP, ADDP: opcodes 0x14, 0x15, 0x17) take adjacent lanes of Vm:Vn. */
static inline void sem_simd_int3_v(BiwaCpu* cpu, bool u, unsigned opcode, bool q, bool scalar, unsigned esize,
                                   unsigned d, SemVec a, SemVec b) {
    const SemVec acc = sem_vread(cpu, d);
    const unsigned bits = 8 * esize;
    const unsigned lanes = scalar ? 1 : (q ? 16 : 8) / esize;
    SemVec r = {{0}};
    for (unsigned i = 0; i < lanes; ++i) {
        uint64_t out = 0;
        if (opcode == 0x14 || opcode == 0x15 || opcode == 0x17) {
            const SemVec* src = 2 * i < lanes ? &a : &b;
            const unsigned k = (2 * i) % lanes;
            const uint64_t x = sem_lane(src, k, esize);
            const uint64_t y = sem_lane(src, k + 1, esize);
            /* MAXP / MINP as MAX / MIN, ADDP as ADD */
            out = sem_int3_lane(cpu, opcode == 0x17 ? false : u,
                                opcode == 0x14   ? 0x0C
                                : opcode == 0x15 ? 0x0D
                                                 : 0x10,
                                bits, x, y, 0);
        } else {
            out = sem_int3_lane(cpu, u, opcode, bits, sem_lane(&a, i, esize), sem_lane(&b, i, esize),
                                sem_lane(&acc, i, esize));
        }
        sem_set_lane(&r, i, esize, out);
    }
    sem_vwrite(cpu, d, &r, q && !scalar);
}

static inline void sem_simd_int3(BiwaCpu* cpu, bool u, unsigned opcode, bool q, bool scalar, unsigned esize, unsigned d,
                                 unsigned n, unsigned m) {
    sem_simd_int3_v(cpu, u, opcode, q, scalar, esize, d, sem_vread(cpu, n), sem_vread(cpu, m));
}

/* The integer two-register forms on lanes of one size, vector or scalar; `opcode` is bits 16..12:
   SUQADD / USQADD (0x03), SQABS / SQNEG (0x07), CMGT / CMGE (0x08), CMEQ / CMLE (0x09), CMLT (0x0A)
   against zero, ABS / NEG (0x0B). */
static inline void sem_simd_int2(BiwaCpu* cpu, bool u, unsigned opcode, bool q, bool scalar, unsigned esize, unsigned d,
                                 unsigned n) {
    const SemVec a = sem_vread(cpu, n);
    const SemVec acc = sem_vread(cpu, d);
    const unsigned bits = 8 * esize;
    const uint64_t mask = sem_lane_mask(bits);
    const unsigned lanes = scalar ? 1 : (q ? 16 : 8) / esize;
    SemVec r = {{0}};
    for (unsigned i = 0; i < lanes; ++i) {
        const uint64_t raw = sem_lane(&a, i, esize);
        const __int128 x = sem_lane_value(raw, bits, false);
        uint64_t out = 0;
        switch (opcode) {
            case 0x03: {
                const uint64_t old = sem_lane(&acc, i, esize);
                out = u ? sem_saturate(cpu, sem_lane_value(old, bits, true) + x, bits, true)
                        : sem_saturate(cpu, sem_lane_value(old, bits, false) + sem_lane_value(raw, bits, true), bits,
                                       false);
                break;
            }
            case 0x07:
                out = sem_saturate(cpu, u ? -x : (x < 0 ? -x : x), bits, false);
                break;
            case 0x08:
                out = (u ? x >= 0 : x > 0) ? mask : 0;
                break;
            case 0x09:
                out = (u ? x <= 0 : x == 0) ? mask : 0;
                break;
            case 0x0A:
                out = x < 0 ? mask : 0;
                break;
            default:
                out = (uint64_t)(u ? -x : (x < 0 ? -x : x)) & mask;
                break;
        }
        sem_set_lane(&r, i, esize, out);
    }
    sem_vwrite(cpu, d, &r, q && !scalar);
}

/* SADDLP, UADDLP, SADALP, UADALP (`accumulate`): adjacent lanes added into lanes twice as wide. */
static inline void sem_simd_addlp(BiwaCpu* cpu, bool u, bool accumulate, bool q, unsigned esize, unsigned d,
                                  unsigned n) {
    const SemVec a = sem_vread(cpu, n);
    const SemVec acc = sem_vread(cpu, d);
    const unsigned bits = 8 * esize;
    SemVec r = {{0}};
    for (unsigned i = 0; i < (q ? 16 : 8) / (2 * esize); ++i) {
        const __int128 sum = sem_lane_value(sem_lane(&a, 2 * i, esize), bits, u) +
                             sem_lane_value(sem_lane(&a, 2 * i + 1, esize), bits, u);
        sem_set_lane(&r, i, 2 * esize, (uint64_t)sum + (accumulate ? sem_lane(&acc, i, 2 * esize) : 0));
    }
    sem_vwrite(cpu, d, &r, q);
}

enum { SEM_XTN, SEM_SQXTN, SEM_UQXTN, SEM_SQXTUN };

/* XTN, SQXTN, UQXTN, SQXTUN: lanes of 2 * esize narrowed to esize. The vector forms write the low
   half of Vd (clearing the upper) or, with q (the "2" forms), the upper half keeping the low one;
   the scalar forms write one lane. */
static inline void sem_simd_narrow(BiwaCpu* cpu, unsigned op, bool q, bool scalar, unsigned esize, unsigned d,
                                   unsigned n) {
    const SemVec a = sem_vread(cpu, n);
    SemVec r = {{0}};
    if (q && !scalar) {
        r = sem_vread(cpu, d);
    }
    const unsigned bits = 8 * esize;
    const unsigned lanes = scalar ? 1 : 8 / esize;
    const unsigned first = q && !scalar ? lanes : 0;
    for (unsigned i = 0; i < lanes; ++i) {
        const uint64_t wide = sem_lane(&a, i, 2 * esize);
        uint64_t out = 0;
        switch (op) {
            case SEM_XTN:
                out = wide & sem_lane_mask(bits);
                break;
            case SEM_SQXTN:
                out = sem_saturate(cpu, sem_lane_value(wide, 2 * bits, false), bits, false);
                break;
            case SEM_UQXTN:
                out = sem_saturate(cpu, sem_lane_value(wide, 2 * bits, true), bits, true);
                break;
            default:
                out = sem_saturate(cpu, sem_lane_value(wide, 2 * bits, false), bits, true);
                break;
        }
        sem_set_lane(&r, first + i, esize, out);
    }
    sem_vwrite(cpu, d, &r, true);
}

/* SHLL, SHLL2 (`upper`): lanes of the low or upper half widened and shifted left by their width. */
static inline void sem_simd_shll(BiwaCpu* cpu, bool upper, unsigned esize, unsigned d, unsigned n) {
    const SemVec a = sem_vread(cpu, n);
    SemVec r = {{0}};
    const unsigned lanes = 8 / esize;
    for (unsigned i = 0; i < lanes; ++i) {
        sem_set_lane(&r, i, 2 * esize, sem_lane(&a, (upper ? lanes : 0) + i, esize) << (8 * esize));
    }
    sem_vwrite(cpu, d, &r, true);
}

/* ADDV, SMAXV, UMAXV, SMINV, UMINV, SADDLV, UADDLV: all lanes into one, in the low lane of Vd (twice
   as wide for the long sums), the rest cleared. */
static inline void sem_simd_across(BiwaCpu* cpu, unsigned op, bool q, unsigned esize, unsigned d, unsigned n) {
    const SemVec a = sem_vread(cpu, n);
    const unsigned bits = 8 * esize;
    const bool is_unsigned = op == SEM_UMAXV || op == SEM_UMINV || op == SEM_UADDLV;
    __int128 acc = sem_lane_value(sem_lane(&a, 0, esize), bits, is_unsigned);
    for (unsigned i = 1; i < (q ? 16 : 8) / esize; ++i) {
        const __int128 x = sem_lane_value(sem_lane(&a, i, esize), bits, is_unsigned);
        switch (op) {
            case SEM_SMAXV:
            case SEM_UMAXV:
                acc = x > acc ? x : acc;
                break;
            case SEM_SMINV:
            case SEM_UMINV:
                acc = x < acc ? x : acc;
                break;
            default:
                acc += x;
                break;
        }
    }
    const unsigned out = op == SEM_SADDLV || op == SEM_UADDLV ? 2 * esize : esize;
    SemVec r = {{0}};
    sem_set_lane(&r, 0, out, (uint64_t)acc & sem_lane_mask(8 * out));
    sem_vwrite(cpu, d, &r, false);
}

/* ---- Advanced SIMD: long, wide, narrowing, by-element and shift-by-immediate integer forms ---- */

/* Lane `index` of Vm in every lane (the by-element forms). */
static inline SemVec sem_broadcast(const BiwaCpu* cpu, unsigned m, unsigned index, unsigned esize) {
    const SemVec v = sem_vread(cpu, m);
    const uint64_t x = sem_lane(&v, index, esize);
    SemVec r = {{0}};
    for (unsigned i = 0; i < 16 / esize; ++i) {
        sem_set_lane(&r, i, esize, x);
    }
    return r;
}

/* PMULL, PMULL2: carry-less products of bytes into halfwords, or (esize 8, the crypto extension) of
   one doubleword pair into 128 bits. */
static inline void sem_pmull(BiwaCpu* cpu, bool q, unsigned esize, unsigned d, SemVec a, SemVec b) {
    SemVec r = {{0}};
    const unsigned first = q ? 8 / esize : 0;
    if (esize == 8) {
        const uint64_t x = sem_lane(&a, first, 8);
        const uint64_t y = sem_lane(&b, first, 8);
        uint64_t lo = 0;
        uint64_t hi = 0;
        for (unsigned k = 0; k < 64; ++k) {
            if (((y >> k) & 1) != 0) {
                lo ^= x << k;
                hi ^= k == 0 ? 0 : x >> (64 - k);
            }
        }
        sem_set_lane(&r, 0, 8, lo);
        sem_set_lane(&r, 1, 8, hi);
    } else {
        for (unsigned i = 0; i < 8; ++i) {
            const uint64_t x = sem_lane(&a, first + i, 1);
            const uint64_t y = sem_lane(&b, first + i, 1);
            uint64_t p = 0;
            for (unsigned k = 0; k < 8; ++k) {
                if (((y >> k) & 1) != 0) {
                    p ^= x << k;
                }
            }
            sem_set_lane(&r, i, 2, p);
        }
    }
    sem_vwrite(cpu, d, &r, true);
}

/* The three-different forms (opcode: bits 15..12) and the long by-element ones, vector or scalar:
   SADDL / UADDL (0), SADDW / UADDW (1), SSUBL / USUBL (2), SSUBW / USUBW (3), ADDHN / RADDHN (4),
   SABAL / UABAL (5), SUBHN / RSUBHN (6), SABDL / UABDL (7), SMLAL / UMLAL (8), SQDMLAL (9),
   SMLSL / UMLSL (10), SQDMLSL (11), SMULL / UMULL (12), SQDMULL (13). Lanes of esize widen to
   2 * esize (the W forms take wide lanes from Vn); the "2" forms (q) read the upper halves; the
   HN forms narrow the high halves of wide sums into the low or (q) upper half of Vd. */
static inline void sem_simd_long(BiwaCpu* cpu, bool u, unsigned opcode, bool q, bool scalar, unsigned esize, unsigned d,
                                 SemVec a, SemVec b) {
    const SemVec acc = sem_vread(cpu, d);
    const unsigned bits = 8 * esize;
    const unsigned wide = 2 * esize;
    SemVec r = {{0}};
    if (opcode == 4 || opcode == 6) {
        if (q) {
            r = acc;
        }
        for (unsigned i = 0; i < 8 / esize; ++i) {
            const uint64_t x = sem_lane(&a, i, wide);
            const uint64_t y = sem_lane(&b, i, wide);
            uint64_t sum = opcode == 4 ? x + y : x - y;
            if (u) {
                sum += (uint64_t)1 << (bits - 1);
            }
            sem_set_lane(&r, (q ? 8 / esize : 0) + i, esize, (sum >> bits) & sem_lane_mask(bits));
        }
        sem_vwrite(cpu, d, &r, true);
        return;
    }
    const unsigned first = q && !scalar ? 8 / esize : 0;
    const unsigned lanes = scalar ? 1 : 8 / esize;
    for (unsigned i = 0; i < lanes; ++i) {
        const __int128 x = opcode == 1 || opcode == 3 ? sem_lane_value(sem_lane(&a, i, wide), 2 * bits, u)
                                                      : sem_lane_value(sem_lane(&a, first + i, esize), bits, u);
        const __int128 y = sem_lane_value(sem_lane(&b, first + i, esize), bits, u);
        const uint64_t old = sem_lane(&acc, i, wide);
        __int128 out = 0;
        switch (opcode) {
            case 0:
            case 1:
                out = x + y;
                break;
            case 2:
            case 3:
                out = x - y;
                break;
            case 5:
                out = (__int128)old + (x > y ? x - y : y - x);
                break;
            case 7:
                out = x > y ? x - y : y - x;
                break;
            case 8:
                out = (__int128)old + x * y;
                break;
            case 10:
                out = (__int128)old - x * y;
                break;
            case 12:
                out = x * y;
                break;
            default: { /* SQDMLAL, SQDMLSL, SQDMULL: the doubled product saturated, then the sum */
                const uint64_t product = sem_saturate(cpu, 2 * x * y, 2 * bits, false);
                if (opcode == 13) {
                    out = (__int128)product;
                    break;
                }
                const __int128 p = sem_lane_value(product, 2 * bits, false);
                const __int128 o = sem_lane_value(old, 2 * bits, false);
                out = (__int128)sem_saturate(cpu, opcode == 9 ? o + p : o - p, 2 * bits, false);
                break;
            }
        }
        sem_set_lane(&r, i, wide, (uint64_t)out & sem_lane_mask(2 * bits));
    }
    sem_vwrite(cpu, d, &r, !scalar);
}

/* The shift-by-immediate forms (opcode: bits 15..11), vector or scalar, lanes of esize:
   SSHR / USHR (0x00), SSRA / USRA (0x02), SRSHR / URSHR (0x04), SRSRA / URSRA (0x06), SRI (0x08),
   SHL / SLI (0x0A), SQSHLU (0x0C), SQSHL / UQSHL (0x0E) by `shift` (right shifts 1..bits, left
   0..bits - 1). */
static inline void sem_simd_shift_imm(BiwaCpu* cpu, bool u, unsigned opcode, bool q, bool scalar, unsigned esize,
                                      unsigned shift, unsigned d, unsigned n) {
    const SemVec a = sem_vread(cpu, n);
    const SemVec acc = sem_vread(cpu, d);
    const unsigned bits = 8 * esize;
    const uint64_t mask = sem_lane_mask(bits);
    const unsigned lanes = scalar ? 1 : (q ? 16 : 8) / esize;
    SemVec r = {{0}};
    for (unsigned i = 0; i < lanes; ++i) {
        const uint64_t raw = sem_lane(&a, i, esize);
        const uint64_t old = sem_lane(&acc, i, esize);
        const __int128 x = sem_lane_value(raw, bits, u);
        uint64_t out = 0;
        switch (opcode) {
            case 0x00:
            case 0x02:
            case 0x04:
            case 0x06: {
                const bool rounding = opcode == 0x04 || opcode == 0x06;
                const __int128 shifted = (x + (rounding ? (__int128)1 << (shift - 1) : 0)) >> shift;
                out = ((uint64_t)shifted + (opcode == 0x02 || opcode == 0x06 ? old : 0)) & mask;
                break;
            }
            case 0x08: { /* SRI: Vd keeps its top `shift` bits */
                const uint64_t keep = shift >= bits ? mask : ~(mask >> shift) & mask;
                out = (old & keep) | (shift >= bits ? 0 : raw >> shift);
                break;
            }
            case 0x0A: /* SHL; SLI keeps Vd's low `shift` bits */
                out = ((raw << shift) & mask) | (u ? old & (((uint64_t)1 << shift) - 1) : 0);
                break;
            case 0x0C: /* SQSHLU: signed in, unsigned saturation */
                out = sem_saturate(cpu, sem_lane_value(raw, bits, false) * ((__int128)1 << shift), bits, true);
                break;
            default:
                out = sem_saturate(cpu, x * ((__int128)1 << shift), bits, u);
                break;
        }
        sem_set_lane(&r, i, esize, out);
    }
    sem_vwrite(cpu, d, &r, q && !scalar);
}

/* The narrowing shifts (opcode: bits 15..11): SHRN / SQSHRUN (0x10), RSHRN / SQRSHRUN (0x11),
   SQSHRN / UQSHRN (0x12), SQRSHRN / UQRSHRN (0x13): lanes of 2 * esize shifted right by `shift`
   (1..8 * esize) into esize, in the low half of Vd or (q, the "2" forms) its upper half; scalar:
   one lane. */
static inline void sem_simd_shift_narrow(BiwaCpu* cpu, bool u, unsigned opcode, bool q, bool scalar, unsigned esize,
                                         unsigned shift, unsigned d, unsigned n) {
    const SemVec a = sem_vread(cpu, n);
    const unsigned bits = 8 * esize;
    const bool rounding = (opcode & 1) != 0;
    /* SHRN / RSHRN truncate; SQSHRUN / SQRSHRUN read signed and saturate unsigned; the others read
       and saturate as signed (S) or unsigned (U). */
    const bool plain = opcode <= 0x11 && !u;
    const bool source_unsigned = opcode >= 0x12 && u;
    SemVec r = {{0}};
    if (q && !scalar) {
        r = sem_vread(cpu, d);
    }
    const unsigned lanes = scalar ? 1 : 8 / esize;
    const unsigned first = q && !scalar ? lanes : 0;
    for (unsigned i = 0; i < lanes; ++i) {
        const __int128 x = sem_lane_value(sem_lane(&a, i, 2 * esize), 2 * bits, source_unsigned || plain);
        const __int128 shifted = (x + (rounding ? (__int128)1 << (shift - 1) : 0)) >> shift;
        const uint64_t out = plain ? (uint64_t)shifted & sem_lane_mask(bits) : sem_saturate(cpu, shifted, bits, u);
        sem_set_lane(&r, first + i, esize, out);
    }
    sem_vwrite(cpu, d, &r, true);
}

/* SSHLL, USHLL (and "2"): lanes of the low or upper half widened and shifted left by `shift`. */
static inline void sem_simd_shll_imm(BiwaCpu* cpu, bool u, bool q, unsigned esize, unsigned shift, unsigned d,
                                     unsigned n) {
    const SemVec a = sem_vread(cpu, n);
    SemVec r = {{0}};
    const unsigned lanes = 8 / esize;
    for (unsigned i = 0; i < lanes; ++i) {
        const __int128 x = sem_lane_value(sem_lane(&a, (q ? lanes : 0) + i, esize), 8 * esize, u);
        sem_set_lane(&r, i, 2 * esize, (uint64_t)(x * ((__int128)1 << shift)));
    }
    sem_vwrite(cpu, d, &r, true);
}

/* ---- Advanced SIMD: floating point ---- */

static inline uint64_t sem_fp_constant(bool dbl, double value) {
    return dbl ? sem_f64_bits(value) : sem_f32_bits((float)value);
}

/* FMULX: FMUL, except that infinity times zero is 2.0 (with the sign of the product). */
static inline uint64_t sem_fp_mulx(BiwaCpu* cpu, bool dbl, uint64_t a, uint64_t b) {
    const uint64_t fa = sem_fp_operand(cpu, dbl, a);
    const uint64_t fb = sem_fp_operand(cpu, dbl, b);
    if (!sem_fp_is_nan(dbl, fa) && !sem_fp_is_nan(dbl, fb) &&
        ((sem_fp_is_infinity(dbl, fa) && sem_fp_is_zero(dbl, fb)) ||
         (sem_fp_is_zero(dbl, fa) && sem_fp_is_infinity(dbl, fb)))) {
        return sem_fp_constant(dbl, 2.0) | ((fa ^ fb) & sem_fp_sign_bit(dbl));
    }
    return sem_fp_binary(cpu, dbl, SEM_FP_MUL, a, b);
}

/* FRECPS (2 - a * b) and FRSQRTS ((3 - a * b) / 2), fused: one rounding. Infinity times zero gives
   2.0 / 1.5. For FRSQRTS an operand that halves exactly is halved first, so 1.5 - (a / 2) * b
   cannot overflow where the true result does not. */
static inline uint64_t sem_fp_recip_step(BiwaCpu* cpu, bool dbl, uint64_t a, uint64_t b, bool sqrt_step) {
    const uint64_t sign = sem_fp_sign_bit(dbl);
    a = sem_fp_operand(cpu, dbl, a ^ sign);
    b = sem_fp_operand(cpu, dbl, b);
    if (sem_fp_is_nan(dbl, a) || sem_fp_is_nan(dbl, b)) {
        return sem_fp_process_nans(cpu, dbl, a, b, 0, 2);
    }
    if ((sem_fp_is_infinity(dbl, a) && sem_fp_is_zero(dbl, b)) ||
        (sem_fp_is_zero(dbl, a) && sem_fp_is_infinity(dbl, b))) {
        return sem_fp_constant(dbl, sqrt_step ? 1.5 : 2.0);
    }
    if (!sqrt_step) {
        return sem_fp_arith(cpu, dbl, SEM_FP_MULADD, a, b, sem_fp_constant(dbl, 2.0));
    }
    const unsigned exponent_shift = dbl ? 52 : 23;
    const uint64_t exponent_mask = dbl ? 0x7FFu : 0xFFu;
    const uint64_t one_exponent = (uint64_t)1 << exponent_shift;
    const bool halve_a = ((a >> exponent_shift) & exponent_mask) >= 2 && !sem_fp_is_infinity(dbl, a);
    const bool halve_b = !halve_a && ((b >> exponent_shift) & exponent_mask) >= 2 && !sem_fp_is_infinity(dbl, b);
    if (halve_a || halve_b || sem_fp_is_infinity(dbl, a) || sem_fp_is_infinity(dbl, b)) {
        if (halve_a) {
            a -= one_exponent;
        } else if (halve_b) {
            b -= one_exponent;
        }
        return sem_fp_arith(cpu, dbl, SEM_FP_MULADD, a, b, sem_fp_constant(dbl, 1.5));
    }
    /* Both operands tiny: the product cannot overflow, and halving a result near 1.5 is exact. */
    const uint64_t r = sem_fp_arith(cpu, dbl, SEM_FP_MULADD, a, b, sem_fp_constant(dbl, 3.0));
    return r - one_exponent;
}

/* RecipEstimate and RecipSqrtEstimate: 9-bit estimates of 1 / a and 1 / sqrt(a), a in units of
   1/512 (256..511, and 128..511 for the square root). */
static inline unsigned sem_recip_estimate(unsigned a) {
    a = a * 2 + 1;
    const unsigned b = (1u << 19) / a;
    return (b + 1) / 2;
}

static inline unsigned sem_recip_sqrt_estimate(unsigned a) {
    if (a < 256) {
        a = a * 2 + 1;
    } else {
        a = (a >> 1) << 1;
        a = (a + 1) * 2;
    }
    unsigned b = 512;
    while ((uint64_t)a * (b + 1) * (b + 1) < ((uint64_t)1 << 28)) {
        ++b;
    }
    return (b + 1) / 2;
}

/* FRECPE (FPRecipEstimate). */
static inline uint64_t sem_fp_recip_estimate(BiwaCpu* cpu, bool dbl, uint64_t x) {
    x = sem_fp_operand(cpu, dbl, x);
    const uint64_t sign = x & sem_fp_sign_bit(dbl);
    if (sem_fp_is_nan(dbl, x)) {
        return sem_fp_process_nan(cpu, dbl, x);
    }
    if (sem_fp_is_infinity(dbl, x)) {
        return sign;
    }
    if (sem_fp_is_zero(dbl, x)) {
        cpu->fpsr |= SEM_FPSR_DZC;
        return sign | sem_fp_infinity(dbl);
    }
    const uint64_t magnitude = sem_fp_magnitude(dbl, x);
    /* Below 2^-128 (2^-1024): the estimate overflows. */
    if (magnitude < (dbl ? (uint64_t)1 << 50 : (uint64_t)1 << 21)) {
        const unsigned rounding = sem_fp_rounding(cpu);
        const bool to_infinity = rounding == SEM_ROUND_NEAREST || (rounding == SEM_ROUND_UP && sign == 0) ||
                                 (rounding == SEM_ROUND_DOWN && sign != 0);
        cpu->fpsr |= SEM_FPSR_OFC | SEM_FPSR_IXC;
        return sign | (to_infinity ? sem_fp_infinity(dbl) : sem_fp_infinity(dbl) - 1);
    }
    /* With FZ, at or above 2^126 (2^1022): the estimate is tiny and flushes. */
    if ((cpu->fpcr & SEM_FPCR_FZ) != 0 && magnitude >= (dbl ? (uint64_t)0x7FD << 52 : (uint64_t)0xFD << 23)) {
        cpu->fpsr |= SEM_FPSR_UFC;
        return sign;
    }
    uint64_t fraction = dbl ? x & 0xFFFFFFFFFFFFFu : (x & 0x7FFFFFu) << 29;
    int exponent = (int)(dbl ? (x >> 52) & 0x7FF : (x >> 23) & 0xFF);
    if (exponent == 0) {
        if (((fraction >> 51) & 1) == 0) {
            exponent = -1;
            fraction = (fraction << 2) & 0xFFFFFFFFFFFFFu;
        } else {
            fraction = (fraction << 1) & 0xFFFFFFFFFFFFFu;
        }
    }
    const unsigned scaled = 256 + (unsigned)(fraction >> 44);
    int result_exponent = (dbl ? 2045 : 253) - exponent;
    const uint64_t estimate = sem_recip_estimate(scaled);
    uint64_t result_fraction = (estimate & 0xFF) << 44;
    if (result_exponent == 0) {
        result_fraction = ((uint64_t)1 << 51) | (result_fraction >> 1);
    } else if (result_exponent == -1) {
        result_fraction = ((uint64_t)1 << 50) | (result_fraction >> 2);
        result_exponent = 0;
    }
    if (dbl) {
        return sign | ((uint64_t)result_exponent << 52) | result_fraction;
    }
    return sign | ((uint64_t)result_exponent << 23) | (result_fraction >> 29);
}

/* FRSQRTE (FPRSqrtEstimate). */
static inline uint64_t sem_fp_rsqrt_estimate(BiwaCpu* cpu, bool dbl, uint64_t x) {
    x = sem_fp_operand(cpu, dbl, x);
    const uint64_t sign = x & sem_fp_sign_bit(dbl);
    if (sem_fp_is_nan(dbl, x)) {
        return sem_fp_process_nan(cpu, dbl, x);
    }
    if (sem_fp_is_zero(dbl, x)) {
        cpu->fpsr |= SEM_FPSR_DZC;
        return sign | sem_fp_infinity(dbl);
    }
    if (sign != 0) {
        cpu->fpsr |= SEM_FPSR_IOC;
        return sem_fp_default_nan(dbl);
    }
    if (sem_fp_is_infinity(dbl, x)) {
        return 0;
    }
    uint64_t fraction = dbl ? x & 0xFFFFFFFFFFFFFu : (x & 0x7FFFFFu) << 29;
    int exponent = (int)(dbl ? (x >> 52) & 0x7FF : (x >> 23) & 0xFF);
    if (exponent == 0) {
        while (((fraction >> 51) & 1) == 0) {
            fraction <<= 1;
            --exponent;
        }
        fraction = (fraction << 1) & 0xFFFFFFFFFFFFFu;
    }
    const unsigned scaled = (exponent & 1) == 0 ? 256 + (unsigned)(fraction >> 44) : 128 + (unsigned)(fraction >> 45);
    const int result_exponent = ((dbl ? 3068 : 380) - exponent) / 2;
    const uint64_t estimate = sem_recip_sqrt_estimate(scaled) & 0xFF;
    if (dbl) {
        return ((uint64_t)result_exponent << 52) | (estimate << 44);
    }
    return ((uint64_t)result_exponent << 23) | (estimate << 15);
}

/* FRECPX: the exponent inverted, the fraction cleared (zeros and denormals give the largest
   exponent but one). */
static inline uint64_t sem_fp_recpx(BiwaCpu* cpu, bool dbl, uint64_t x) {
    x = sem_fp_operand(cpu, dbl, x);
    if (sem_fp_is_nan(dbl, x)) {
        return sem_fp_process_nan(cpu, dbl, x);
    }
    const unsigned shift = dbl ? 52 : 23;
    const uint64_t mask = dbl ? 0x7FFu : 0xFFu;
    const uint64_t exponent = (x >> shift) & mask;
    const uint64_t result = exponent == 0 ? mask - 1 : ~exponent & mask;
    return (x & sem_fp_sign_bit(dbl)) | (result << shift);
}

/* URECPE and URSQRTE on 32-bit lanes. */
static inline uint64_t sem_urecpe(uint64_t x) {
    if (((x >> 31) & 1) == 0) {
        return 0xFFFFFFFFu;
    }
    return ((uint64_t)sem_recip_estimate((unsigned)(x >> 23) & 0x1FF) & 0x1FF) << 23;
}

static inline uint64_t sem_ursqrte(uint64_t x) {
    if (((x >> 30) & 3) == 0) {
        return 0xFFFFFFFFu;
    }
    return ((uint64_t)sem_recip_sqrt_estimate((unsigned)(x >> 23) & 0x1FF) & 0x1FF) << 23;
}

enum { SEM_FCM_EQ, SEM_FCM_GE, SEM_FCM_GT, SEM_FAC_GE, SEM_FAC_GT };

/* FCMEQ, FCMGE, FCMGT, FACGE, FACGT (register or zero): all ones when the comparison holds. FCMEQ
   is quiet (IOC for signalling NaNs only); the others signal on any NaN. */
static inline uint64_t sem_fp_compare_mask(BiwaCpu* cpu, bool dbl, unsigned cmp, uint64_t a, uint64_t b) {
    a = sem_fp_operand(cpu, dbl, a);
    b = sem_fp_operand(cpu, dbl, b);
    const uint64_t ones = dbl ? ~(uint64_t)0 : 0xFFFFFFFFu;
    if (sem_fp_is_nan(dbl, a) || sem_fp_is_nan(dbl, b)) {
        if (cmp != SEM_FCM_EQ || sem_fp_is_snan(dbl, a) || sem_fp_is_snan(dbl, b)) {
            cpu->fpsr |= SEM_FPSR_IOC;
        }
        return 0;
    }
    double x = sem_fp_value(dbl, a);
    double y = sem_fp_value(dbl, b);
    if (cmp == SEM_FAC_GE || cmp == SEM_FAC_GT) {
        x = __builtin_fabs(x);
        y = __builtin_fabs(y);
    }
    bool holds = false;
    switch (cmp) {
        case SEM_FCM_EQ:
            holds = x == y;
            break;
        case SEM_FCM_GE:
        case SEM_FAC_GE:
            holds = x >= y;
            break;
        default:
            holds = x > y;
            break;
    }
    return holds ? ones : 0;
}

/* FCVTXN: double to single rounding to odd (the low bit set when inexact). */
static inline uint64_t sem_fp_convert_odd(BiwaCpu* cpu, uint64_t x) {
    const uint64_t flushed = sem_fp_operand(cpu, true, x);
    if (sem_fp_is_nan(true, flushed) || sem_fp_is_infinity(true, flushed) || sem_fp_is_zero(true, flushed)) {
        return sem_fp_convert(cpu, true, x);
    }
    const uint32_t fpcr = cpu->fpcr;
    cpu->fpcr = (fpcr & ~(3u << SEM_FPCR_RMODE_SHIFT)) | (3u << SEM_FPCR_RMODE_SHIFT);
    sem_host_set_rounding(cpu->fpcr);
    uint64_t r = sem_fp_arith(cpu, false, SEM_FP_NARROW, flushed, 0, 0);
    cpu->fpcr = fpcr;
    sem_host_set_rounding(fpcr);
    /* Inexact: the low bit set, also on a result truncated to zero (but not on one flushed by FZ). */
    const bool flushed_to_zero = (fpcr & SEM_FPCR_FZ) != 0 && sem_fp_is_zero(false, r);
    if (!flushed_to_zero && sem_f64_bits((double)sem_f32((uint32_t)r)) != flushed) {
        r |= 1;
    }
    return r;
}

enum {
    SEM_VF_ADD,
    SEM_VF_SUB,
    SEM_VF_MUL,
    SEM_VF_DIV,
    SEM_VF_MAX,
    SEM_VF_MIN,
    SEM_VF_MAXNM,
    SEM_VF_MINNM,
    SEM_VF_MULX,
    SEM_VF_ABD,
    SEM_VF_RECPS,
    SEM_VF_RSQRTS,
    SEM_VF_CMEQ,
    SEM_VF_CMGE,
    SEM_VF_CMGT,
    SEM_VF_ACGE,
    SEM_VF_ACGT,
    SEM_VF_MLA,
    SEM_VF_MLS
};

/* One lane of the FP three-same forms (`acc`: Vd's lane for FMLA / FMLS). */
static inline uint64_t sem_fp3_lane(BiwaCpu* cpu, unsigned op, bool dbl, uint64_t a, uint64_t b, uint64_t acc) {
    switch (op) {
        case SEM_VF_ADD:
            return sem_fp_binary(cpu, dbl, SEM_FP_ADD, a, b);
        case SEM_VF_SUB:
            return sem_fp_binary(cpu, dbl, SEM_FP_SUB, a, b);
        case SEM_VF_MUL:
            return sem_fp_binary(cpu, dbl, SEM_FP_MUL, a, b);
        case SEM_VF_DIV:
            return sem_fp_binary(cpu, dbl, SEM_FP_DIV, a, b);
        case SEM_VF_MAX:
        case SEM_VF_MIN:
        case SEM_VF_MAXNM:
        case SEM_VF_MINNM:
            return sem_fp_max(cpu, dbl, a, b, op == SEM_VF_MAX || op == SEM_VF_MAXNM,
                              op == SEM_VF_MAXNM || op == SEM_VF_MINNM);
        case SEM_VF_MULX:
            return sem_fp_mulx(cpu, dbl, a, b);
        case SEM_VF_ABD:
            return sem_fp_binary(cpu, dbl, SEM_FP_SUB, a, b) & ~sem_fp_sign_bit(dbl);
        case SEM_VF_RECPS:
        case SEM_VF_RSQRTS:
            return sem_fp_recip_step(cpu, dbl, a, b, op == SEM_VF_RSQRTS);
        case SEM_VF_CMEQ:
            return sem_fp_compare_mask(cpu, dbl, SEM_FCM_EQ, a, b);
        case SEM_VF_CMGE:
            return sem_fp_compare_mask(cpu, dbl, SEM_FCM_GE, a, b);
        case SEM_VF_CMGT:
            return sem_fp_compare_mask(cpu, dbl, SEM_FCM_GT, a, b);
        case SEM_VF_ACGE:
            return sem_fp_compare_mask(cpu, dbl, SEM_FAC_GE, a, b);
        case SEM_VF_ACGT:
            return sem_fp_compare_mask(cpu, dbl, SEM_FAC_GT, a, b);
        case SEM_VF_MLA:
            return sem_fp_muladd(cpu, dbl, acc, a, b);
        default:
            return sem_fp_muladd(cpu, dbl, acc, a ^ sem_fp_sign_bit(dbl), b);
    }
}

/* The FP three-same forms, vector or scalar; `pairwise` (FADDP, FMAXP, ...) takes adjacent lanes
   of Vm:Vn. */
static inline void sem_simd_fp3_v(BiwaCpu* cpu, unsigned op, bool q, bool scalar, bool pairwise, bool dbl, unsigned d,
                                  SemVec a, SemVec b) {
    const SemVec acc = sem_vread(cpu, d);
    const unsigned esize = dbl ? 8 : 4;
    const unsigned lanes = scalar ? 1 : (q ? 16 : 8) / esize;
    SemVec r = {{0}};
    for (unsigned i = 0; i < lanes; ++i) {
        uint64_t out = 0;
        if (pairwise) {
            const SemVec* src = 2 * i < lanes ? &a : &b;
            const unsigned k = (2 * i) % lanes;
            out = sem_fp3_lane(cpu, op, dbl, sem_lane(src, k, esize), sem_lane(src, k + 1, esize), 0);
        } else {
            out = sem_fp3_lane(cpu, op, dbl, sem_lane(&a, i, esize), sem_lane(&b, i, esize), sem_lane(&acc, i, esize));
        }
        sem_set_lane(&r, i, esize, out);
    }
    sem_vwrite(cpu, d, &r, q && !scalar);
}

/* FADDP, FMAXP, FMINP, FMAXNMP, FMINNMP (scalar): the two lanes of Vn. FMAXV, FMINV, FMAXNMV,
   FMINNMV: the four single lanes of Vn, reduced as a tree ((0, 1), (2, 3)). */
static inline void sem_simd_fp_reduce(BiwaCpu* cpu, unsigned op, bool dbl, unsigned lanes, unsigned d, unsigned n) {
    const SemVec a = sem_vread(cpu, n);
    const unsigned esize = dbl ? 8 : 4;
    uint64_t out = sem_fp3_lane(cpu, op, dbl, sem_lane(&a, 0, esize), sem_lane(&a, 1, esize), 0);
    if (lanes == 4) {
        const uint64_t upper = sem_fp3_lane(cpu, op, dbl, sem_lane(&a, 2, esize), sem_lane(&a, 3, esize), 0);
        out = sem_fp3_lane(cpu, op, dbl, out, upper, 0);
    }
    SemVec r = {{0}};
    sem_set_lane(&r, 0, esize, out);
    sem_vwrite(cpu, d, &r, false);
}

enum {
    SEM_VF1_ABS,
    SEM_VF1_NEG,
    SEM_VF1_SQRT,
    SEM_VF1_RECPE,
    SEM_VF1_RSQRTE,
    SEM_VF1_RECPX,
    SEM_VF1_ROUND,
    SEM_VF1_TO_INT,
    SEM_VF1_FROM_INT,
    SEM_VF1_CMGT0,
    SEM_VF1_CMGE0,
    SEM_VF1_CMEQ0,
    SEM_VF1_CMLE0,
    SEM_VF1_CMLT0,
    SEM_VF1_URECPE,
    SEM_VF1_URSQRTE
};

/* One lane of the FP two-register forms. ROUND: `rounding` (exact: FRINTX); TO_INT: `rounding`,
   `is_unsigned`, `fbits`; FROM_INT: `is_unsigned`, `fbits`. */
static inline uint64_t sem_fp1_lane(BiwaCpu* cpu, unsigned op, bool dbl, uint64_t x, unsigned rounding,
                                    bool is_unsigned, unsigned fbits, bool exact) {
    const uint64_t sign = sem_fp_sign_bit(dbl);
    switch (op) {
        case SEM_VF1_ABS:
            return x & ~sign;
        case SEM_VF1_NEG:
            return x ^ sign;
        case SEM_VF1_SQRT:
            return sem_fp_sqrt(cpu, dbl, x);
        case SEM_VF1_RECPE:
            return sem_fp_recip_estimate(cpu, dbl, x);
        case SEM_VF1_RSQRTE:
            return sem_fp_rsqrt_estimate(cpu, dbl, x);
        case SEM_VF1_RECPX:
            return sem_fp_recpx(cpu, dbl, x);
        case SEM_VF1_ROUND:
            return sem_fp_round_int(cpu, dbl, x, rounding, exact);
        case SEM_VF1_TO_INT:
            return sem_fp_to_int(cpu, dbl, x, fbits, rounding, dbl ? 64 : 32, is_unsigned);
        case SEM_VF1_FROM_INT:
            return sem_int_to_fp(dbl, x, dbl ? 64 : 32, is_unsigned, fbits);
        case SEM_VF1_CMGT0:
            return sem_fp_compare_mask(cpu, dbl, SEM_FCM_GT, x, 0);
        case SEM_VF1_CMGE0:
            return sem_fp_compare_mask(cpu, dbl, SEM_FCM_GE, x, 0);
        case SEM_VF1_CMEQ0:
            return sem_fp_compare_mask(cpu, dbl, SEM_FCM_EQ, x, 0);
        case SEM_VF1_CMLE0:
            return sem_fp_compare_mask(cpu, dbl, SEM_FCM_GE, 0, x);
        case SEM_VF1_CMLT0:
            return sem_fp_compare_mask(cpu, dbl, SEM_FCM_GT, 0, x);
        case SEM_VF1_URECPE:
            return sem_urecpe(x);
        default:
            return sem_ursqrte(x);
    }
}

static inline void sem_simd_fp1(BiwaCpu* cpu, unsigned op, bool q, bool scalar, bool dbl, unsigned d, unsigned n,
                                unsigned rounding, bool is_unsigned, unsigned fbits, bool exact) {
    const SemVec a = sem_vread(cpu, n);
    const unsigned esize = dbl ? 8 : 4;
    const unsigned lanes = scalar ? 1 : (q ? 16 : 8) / esize;
    SemVec r = {{0}};
    for (unsigned i = 0; i < lanes; ++i) {
        sem_set_lane(&r, i, esize,
                     sem_fp1_lane(cpu, op, dbl, sem_lane(&a, i, esize), rounding, is_unsigned, fbits, exact));
    }
    sem_vwrite(cpu, d, &r, q && !scalar);
}

/* FCVTL / FCVTL2: half to single (dbl false) or single to double, from the low or (q) upper half. */
static inline void sem_simd_fcvtl(BiwaCpu* cpu, bool q, bool dbl, unsigned d, unsigned n) {
    const SemVec a = sem_vread(cpu, n);
    const unsigned from = dbl ? 4 : 2;
    const unsigned lanes = 8 / from;
    SemVec r = {{0}};
    for (unsigned i = 0; i < lanes; ++i) {
        const uint64_t x = sem_lane(&a, (q ? lanes : 0) + i, from);
        sem_set_lane(&r, i, 2 * from, dbl ? sem_fp_convert(cpu, false, x) : sem_fp_from_half(cpu, false, x));
    }
    sem_vwrite(cpu, d, &r, true);
}

/* FCVTN / FCVTN2 (single to half, double to single) and FCVTXN / FCVTXN2 (`odd`: double to single
   rounding to odd), into the low half of Vd or (q) its upper half; scalar FCVTXN: one lane. */
static inline void sem_simd_fcvtn(BiwaCpu* cpu, bool q, bool scalar, bool dbl, bool odd, unsigned d, unsigned n) {
    const SemVec a = sem_vread(cpu, n);
    const unsigned to = dbl ? 4 : 2;
    const unsigned lanes = scalar ? 1 : 8 / to;
    SemVec r = {{0}};
    if (q && !scalar) {
        r = sem_vread(cpu, d);
    }
    for (unsigned i = 0; i < lanes; ++i) {
        const uint64_t x = sem_lane(&a, i, 2 * to);
        uint64_t out = 0;
        if (odd) {
            out = sem_fp_convert_odd(cpu, x);
        } else {
            out = dbl ? sem_fp_convert(cpu, true, x) : sem_fp_to_half(cpu, false, x);
        }
        sem_set_lane(&r, (q && !scalar ? lanes : 0) + i, to, out);
    }
    sem_vwrite(cpu, d, &r, true);
}

/* ---- Crypto extension: AES, SHA-1, SHA-256 ---- */

/* Portable versions; AES-NI and SHA-NI fast paths can come later (docs/design/04). */

static const uint8_t sem_aes_sbox[256] = {
    0x63, 0x7C, 0x77, 0x7B, 0xF2, 0x6B, 0x6F, 0xC5, 0x30, 0x01, 0x67, 0x2B, 0xFE, 0xD7, 0xAB, 0x76, 0xCA, 0x82, 0xC9,
    0x7D, 0xFA, 0x59, 0x47, 0xF0, 0xAD, 0xD4, 0xA2, 0xAF, 0x9C, 0xA4, 0x72, 0xC0, 0xB7, 0xFD, 0x93, 0x26, 0x36, 0x3F,
    0xF7, 0xCC, 0x34, 0xA5, 0xE5, 0xF1, 0x71, 0xD8, 0x31, 0x15, 0x04, 0xC7, 0x23, 0xC3, 0x18, 0x96, 0x05, 0x9A, 0x07,
    0x12, 0x80, 0xE2, 0xEB, 0x27, 0xB2, 0x75, 0x09, 0x83, 0x2C, 0x1A, 0x1B, 0x6E, 0x5A, 0xA0, 0x52, 0x3B, 0xD6, 0xB3,
    0x29, 0xE3, 0x2F, 0x84, 0x53, 0xD1, 0x00, 0xED, 0x20, 0xFC, 0xB1, 0x5B, 0x6A, 0xCB, 0xBE, 0x39, 0x4A, 0x4C, 0x58,
    0xCF, 0xD0, 0xEF, 0xAA, 0xFB, 0x43, 0x4D, 0x33, 0x85, 0x45, 0xF9, 0x02, 0x7F, 0x50, 0x3C, 0x9F, 0xA8, 0x51, 0xA3,
    0x40, 0x8F, 0x92, 0x9D, 0x38, 0xF5, 0xBC, 0xB6, 0xDA, 0x21, 0x10, 0xFF, 0xF3, 0xD2, 0xCD, 0x0C, 0x13, 0xEC, 0x5F,
    0x97, 0x44, 0x17, 0xC4, 0xA7, 0x7E, 0x3D, 0x64, 0x5D, 0x19, 0x73, 0x60, 0x81, 0x4F, 0xDC, 0x22, 0x2A, 0x90, 0x88,
    0x46, 0xEE, 0xB8, 0x14, 0xDE, 0x5E, 0x0B, 0xDB, 0xE0, 0x32, 0x3A, 0x0A, 0x49, 0x06, 0x24, 0x5C, 0xC2, 0xD3, 0xAC,
    0x62, 0x91, 0x95, 0xE4, 0x79, 0xE7, 0xC8, 0x37, 0x6D, 0x8D, 0xD5, 0x4E, 0xA9, 0x6C, 0x56, 0xF4, 0xEA, 0x65, 0x7A,
    0xAE, 0x08, 0xBA, 0x78, 0x25, 0x2E, 0x1C, 0xA6, 0xB4, 0xC6, 0xE8, 0xDD, 0x74, 0x1F, 0x4B, 0xBD, 0x8B, 0x8A, 0x70,
    0x3E, 0xB5, 0x66, 0x48, 0x03, 0xF6, 0x0E, 0x61, 0x35, 0x57, 0xB9, 0x86, 0xC1, 0x1D, 0x9E, 0xE1, 0xF8, 0x98, 0x11,
    0x69, 0xD9, 0x8E, 0x94, 0x9B, 0x1E, 0x87, 0xE9, 0xCE, 0x55, 0x28, 0xDF, 0x8C, 0xA1, 0x89, 0x0D, 0xBF, 0xE6, 0x42,
    0x68, 0x41, 0x99, 0x2D, 0x0F, 0xB0, 0x54, 0xBB, 0x16,
};

static const uint8_t sem_aes_inv_sbox[256] = {
    0x52, 0x09, 0x6A, 0xD5, 0x30, 0x36, 0xA5, 0x38, 0xBF, 0x40, 0xA3, 0x9E, 0x81, 0xF3, 0xD7, 0xFB, 0x7C, 0xE3, 0x39,
    0x82, 0x9B, 0x2F, 0xFF, 0x87, 0x34, 0x8E, 0x43, 0x44, 0xC4, 0xDE, 0xE9, 0xCB, 0x54, 0x7B, 0x94, 0x32, 0xA6, 0xC2,
    0x23, 0x3D, 0xEE, 0x4C, 0x95, 0x0B, 0x42, 0xFA, 0xC3, 0x4E, 0x08, 0x2E, 0xA1, 0x66, 0x28, 0xD9, 0x24, 0xB2, 0x76,
    0x5B, 0xA2, 0x49, 0x6D, 0x8B, 0xD1, 0x25, 0x72, 0xF8, 0xF6, 0x64, 0x86, 0x68, 0x98, 0x16, 0xD4, 0xA4, 0x5C, 0xCC,
    0x5D, 0x65, 0xB6, 0x92, 0x6C, 0x70, 0x48, 0x50, 0xFD, 0xED, 0xB9, 0xDA, 0x5E, 0x15, 0x46, 0x57, 0xA7, 0x8D, 0x9D,
    0x84, 0x90, 0xD8, 0xAB, 0x00, 0x8C, 0xBC, 0xD3, 0x0A, 0xF7, 0xE4, 0x58, 0x05, 0xB8, 0xB3, 0x45, 0x06, 0xD0, 0x2C,
    0x1E, 0x8F, 0xCA, 0x3F, 0x0F, 0x02, 0xC1, 0xAF, 0xBD, 0x03, 0x01, 0x13, 0x8A, 0x6B, 0x3A, 0x91, 0x11, 0x41, 0x4F,
    0x67, 0xDC, 0xEA, 0x97, 0xF2, 0xCF, 0xCE, 0xF0, 0xB4, 0xE6, 0x73, 0x96, 0xAC, 0x74, 0x22, 0xE7, 0xAD, 0x35, 0x85,
    0xE2, 0xF9, 0x37, 0xE8, 0x1C, 0x75, 0xDF, 0x6E, 0x47, 0xF1, 0x1A, 0x71, 0x1D, 0x29, 0xC5, 0x89, 0x6F, 0xB7, 0x62,
    0x0E, 0xAA, 0x18, 0xBE, 0x1B, 0xFC, 0x56, 0x3E, 0x4B, 0xC6, 0xD2, 0x79, 0x20, 0x9A, 0xDB, 0xC0, 0xFE, 0x78, 0xCD,
    0x5A, 0xF4, 0x1F, 0xDD, 0xA8, 0x33, 0x88, 0x07, 0xC7, 0x31, 0xB1, 0x12, 0x10, 0x59, 0x27, 0x80, 0xEC, 0x5F, 0x60,
    0x51, 0x7F, 0xA9, 0x19, 0xB5, 0x4A, 0x0D, 0x2D, 0xE5, 0x7A, 0x9F, 0x93, 0xC9, 0x9C, 0xEF, 0xA0, 0xE0, 0x3B, 0x4D,
    0xAE, 0x2A, 0xF5, 0xB0, 0xC8, 0xEB, 0xBB, 0x3C, 0x83, 0x53, 0x99, 0x61, 0x17, 0x2B, 0x04, 0x7E, 0xBA, 0x77, 0xD6,
    0x26, 0xE1, 0x69, 0x14, 0x63, 0x55, 0x21, 0x0C, 0x7D,
};

/* GF(2^8) multiplication by 2. */
static inline uint8_t sem_aes_xtime(uint8_t x) { return (uint8_t)((x << 1) ^ ((x & 0x80) != 0 ? 0x1B : 0)); }

static inline uint8_t sem_aes_mul(uint8_t x, uint8_t y) {
    uint8_t r = 0;
    while (y != 0) {
        if ((y & 1) != 0) {
            r ^= x;
        }
        x = sem_aes_xtime(x);
        y >>= 1;
    }
    return r;
}

/* AESE (Vd = SubBytes(ShiftRows(Vd ^ Vn))) and AESD (the inverses). The state is column-major:
   byte r + 4c is row r of column c. */
static inline void sem_aes_round(BiwaCpu* cpu, bool decrypt, unsigned d, unsigned n) {
    static const uint8_t shift[16] = {0, 5, 10, 15, 4, 9, 14, 3, 8, 13, 2, 7, 12, 1, 6, 11};
    static const uint8_t inv_shift[16] = {0, 13, 10, 7, 4, 1, 14, 11, 8, 5, 2, 15, 12, 9, 6, 3};
    const SemVec a = sem_vread(cpu, d);
    const SemVec b = sem_vread(cpu, n);
    uint8_t x[16];
    for (unsigned i = 0; i < 16; ++i) {
        x[i] = (uint8_t)(a.b[i] ^ b.b[i]);
    }
    SemVec r;
    for (unsigned i = 0; i < 16; ++i) {
        r.b[i] = decrypt ? sem_aes_inv_sbox[x[inv_shift[i]]] : sem_aes_sbox[x[shift[i]]];
    }
    sem_vwrite(cpu, d, &r, true);
}

/* AESMC (MixColumns) and AESIMC (InvMixColumns) of Vn. */
static inline void sem_aes_mix(BiwaCpu* cpu, bool inverse, unsigned d, unsigned n) {
    const SemVec a = sem_vread(cpu, n);
    const uint8_t m[4] = {2, 3, 1, 1};
    const uint8_t im[4] = {14, 11, 13, 9};
    SemVec r;
    for (unsigned c = 0; c < 4; ++c) {
        for (unsigned row = 0; row < 4; ++row) {
            uint8_t v = 0;
            for (unsigned k = 0; k < 4; ++k) {
                const uint8_t coefficient = inverse ? im[(k - row) & 3] : m[(k - row) & 3];
                v ^= sem_aes_mul(a.b[4 * c + k], coefficient);
            }
            r.b[4 * c + row] = v;
        }
    }
    sem_vwrite(cpu, d, &r, true);
}

static inline uint32_t sem_rol32(uint32_t x, unsigned k) { return (x << k) | (x >> ((32 - k) & 31)); }
static inline uint32_t sem_ror32(uint32_t x, unsigned k) { return (x >> k) | (x << ((32 - k) & 31)); }

/* 128-bit values as four 32-bit words, word 0 lowest. */
typedef struct SemWords {
    uint32_t w[4];
} SemWords;

static inline SemWords sem_words(const BiwaCpu* cpu, unsigned n) {
    const SemVec v = sem_vread(cpu, n);
    SemWords r;
    for (unsigned i = 0; i < 4; ++i) {
        r.w[i] = (uint32_t)sem_lane(&v, i, 4);
    }
    return r;
}

static inline void sem_set_words(BiwaCpu* cpu, unsigned d, const SemWords* x, unsigned count) {
    SemVec v = {{0}};
    for (unsigned i = 0; i < count; ++i) {
        sem_set_lane(&v, i, 4, x->w[i]);
    }
    sem_vwrite(cpu, d, &v, count > 2);
}

enum { SEM_SHA1C, SEM_SHA1P, SEM_SHA1M };

/* SHA1C, SHA1P, SHA1M: four rounds on abcd (Qd) and e (Sn) with W + K (Vm). */
static inline void sem_sha1_hash(BiwaCpu* cpu, unsigned op, unsigned d, unsigned n, unsigned m) {
    SemWords x = sem_words(cpu, d);
    uint32_t y = (uint32_t)sem_v_get(cpu, n, 4);
    const SemWords w = sem_words(cpu, m);
    for (unsigned e = 0; e < 4; ++e) {
        const uint32_t b = x.w[1];
        const uint32_t c = x.w[2];
        const uint32_t dd = x.w[3];
        uint32_t t = 0;
        switch (op) {
            case SEM_SHA1C:
                t = ((c ^ dd) & b) ^ dd;
                break;
            case SEM_SHA1P:
                t = b ^ c ^ dd;
                break;
            default:
                t = (b & c) | ((b | c) & dd);
                break;
        }
        y = y + sem_rol32(x.w[0], 5) + t + w.w[e];
        x.w[1] = sem_rol32(x.w[1], 30);
        /* (Y : X) rotated left by 32 bits */
        const uint32_t top = x.w[3];
        x.w[3] = x.w[2];
        x.w[2] = x.w[1];
        x.w[1] = x.w[0];
        x.w[0] = y;
        y = top;
    }
    sem_set_words(cpu, d, &x, 4);
}

/* SHA1H: Sn rotated left by 30. */
static inline void sem_sha1h(BiwaCpu* cpu, unsigned d, unsigned n) {
    const SemWords x = {{sem_rol32((uint32_t)sem_v_get(cpu, n, 4), 30), 0, 0, 0}};
    sem_set_words(cpu, d, &x, 1);
}

/* SHA1SU0 and SHA1SU1: the message schedule. */
static inline void sem_sha1su0(BiwaCpu* cpu, unsigned d, unsigned n, unsigned m) {
    const SemWords a = sem_words(cpu, d);
    const SemWords b = sem_words(cpu, n);
    const SemWords c = sem_words(cpu, m);
    const SemWords t = {{a.w[2], a.w[3], b.w[0], b.w[1]}};
    SemWords r;
    for (unsigned i = 0; i < 4; ++i) {
        r.w[i] = t.w[i] ^ a.w[i] ^ c.w[i];
    }
    sem_set_words(cpu, d, &r, 4);
}

static inline void sem_sha1su1(BiwaCpu* cpu, unsigned d, unsigned n) {
    const SemWords x = sem_words(cpu, d);
    const SemWords y = sem_words(cpu, n);
    const SemWords t = {{x.w[0] ^ y.w[1], x.w[1] ^ y.w[2], x.w[2] ^ y.w[3], x.w[3]}};
    const SemWords r = {{sem_rol32(t.w[0], 1), sem_rol32(t.w[1], 1), sem_rol32(t.w[2], 1),
                         sem_rol32(t.w[3], 1) ^ sem_rol32(t.w[0], 2)}};
    sem_set_words(cpu, d, &r, 4);
}

/* SHA256H (`part1`: X = Qd, Y = Qn, result X) and SHA256H2 (X = Qn, Y = Qd, result Y). */
static inline void sem_sha256_hash(BiwaCpu* cpu, bool part1, unsigned d, unsigned n, unsigned m) {
    SemWords x = sem_words(cpu, part1 ? d : n);
    SemWords y = sem_words(cpu, part1 ? n : d);
    const SemWords w = sem_words(cpu, m);
    for (unsigned e = 0; e < 4; ++e) {
        const uint32_t chs = ((y.w[1] ^ y.w[2]) & y.w[0]) ^ y.w[2];
        const uint32_t maj = (x.w[0] & x.w[1]) | ((x.w[0] | x.w[1]) & x.w[2]);
        const uint32_t sigma1 = sem_ror32(y.w[0], 6) ^ sem_ror32(y.w[0], 11) ^ sem_ror32(y.w[0], 25);
        const uint32_t sigma0 = sem_ror32(x.w[0], 2) ^ sem_ror32(x.w[0], 13) ^ sem_ror32(x.w[0], 22);
        const uint32_t t = y.w[3] + sigma1 + chs + w.w[e];
        x.w[3] = t + x.w[3];
        y.w[3] = t + sigma0 + maj;
        /* (Y : X) rotated left by 32 bits */
        const uint32_t x_top = x.w[3];
        const uint32_t y_top = y.w[3];
        for (unsigned k = 3; k > 0; --k) {
            x.w[k] = x.w[k - 1];
            y.w[k] = y.w[k - 1];
        }
        x.w[0] = y_top;
        y.w[0] = x_top;
    }
    sem_set_words(cpu, d, part1 ? &x : &y, 4);
}

/* SHA256SU0 and SHA256SU1: the message schedule. */
static inline void sem_sha256su0(BiwaCpu* cpu, unsigned d, unsigned n) {
    const SemWords a = sem_words(cpu, d);
    const SemWords b = sem_words(cpu, n);
    const SemWords t = {{a.w[1], a.w[2], a.w[3], b.w[0]}};
    SemWords r;
    for (unsigned i = 0; i < 4; ++i) {
        r.w[i] = (sem_ror32(t.w[i], 7) ^ sem_ror32(t.w[i], 18) ^ (t.w[i] >> 3)) + a.w[i];
    }
    sem_set_words(cpu, d, &r, 4);
}

static inline void sem_sha256su1(BiwaCpu* cpu, unsigned d, unsigned n, unsigned m) {
    const SemWords a = sem_words(cpu, d);
    const SemWords b = sem_words(cpu, n);
    const SemWords c = sem_words(cpu, m);
    const SemWords t0 = {{b.w[1], b.w[2], b.w[3], c.w[0]}};
    SemWords r;
    for (unsigned i = 0; i < 4; ++i) {
        const uint32_t elt = i < 2 ? c.w[2 + i] : r.w[i - 2];
        r.w[i] = (sem_ror32(elt, 17) ^ sem_ror32(elt, 19) ^ (elt >> 10)) + a.w[i] + t0.w[i];
    }
    sem_set_words(cpu, d, &r, 4);
}

#ifdef __cplusplus
}
#pragma clang diagnostic pop
#endif

#endif /* BIWA_A64_SEM_H */
