// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/a64/interpreter.h"

#include <cfenv>
#include <optional>

#include "biwa/a64/a64_sem.h"
#include "biwa/a64/decoder.h"
#include "biwa/a64/lowering.h"

namespace biwa::a64 {
namespace {

std::int64_t SignExtend(std::uint64_t value, unsigned bits) {
    const std::uint64_t sign = std::uint64_t{1} << (bits - 1);
    return static_cast<std::int64_t>((value ^ sign) - sign);
}

// The decoded fields of `word`, read with the positions of `form` (alias forms such as ASR or
// SXTB share them with their general form).
struct Fields {
    Op form;
    std::uint32_t word;
    [[nodiscard]] std::uint32_t operator()(char letter) const { return Field(form, word, letter); }
};

// ---- Loads and stores ----

// SIMD&FP loads and stores; the general-register forms are lowered (biwa/a64/lowering.h).

// The base register (SP for 31), then the access at base + offset (or at base when post-indexed),
// then the writeback. With writeback and Rt == Rn the result is CONSTRAINED UNPREDICTABLE; doing
// the access first and the writeback last matches Unicorn.
template <typename Access>
StepResult Indexed(BiwaCpu& cpu, std::uint32_t n, std::int64_t offset, bool writeback, bool postindex, Access access) {
    const std::uint64_t base = sem_xsp(&cpu, n);
    const std::uint64_t address = postindex ? base : base + static_cast<std::uint64_t>(offset);
    const StepResult result = access(address);
    if (result == StepResult::kOk && writeback) {
        sem_set_xsp(&cpu, n, base + static_cast<std::uint64_t>(offset));
    }
    return result;
}

// LDR (literal, SIMD&FP).
StepResult LoadLiteral(BiwaCpu& cpu, Op op, std::uint32_t word) {
    const Fields f{op, word};
    const std::uint64_t address = cpu.pc + static_cast<std::uint64_t>(SignExtend(f('i'), 19) * 4);
    const std::uint32_t opc = word >> 30;
    if (opc == 3) {
        return StepResult::kUndefined;
    }
    sem_ldst_v(&cpu, opc + 2, true, f('t'), address);
    return StepResult::kOk;
}

// STP, LDP, STNP, LDNP on SIMD&FP registers.
StepResult LoadStorePair(BiwaCpu& cpu, Op op, std::uint32_t word) {
    const Fields f{op, word};
    const bool no_allocate = op == Op::STNP_LDNP_fpsimd;
    const std::uint32_t opc = word >> 30;
    const bool load = ((word >> 22) & 1) != 0;
    // Index mode in bits 24..23: 1 post-index, 2 signed offset, 3 pre-index (0 is no-allocate).
    const std::uint32_t mode = (word >> 23) & 3;
    if (opc == 3) {
        return StepResult::kUndefined;
    }
    const std::uint32_t t = f('t');
    const std::uint32_t t2 = f('u');
    const std::uint32_t scale = opc + 2;
    const std::int64_t offset = SignExtend(f('i'), 7) * (std::int64_t{1} << scale);
    const bool writeback = !no_allocate && mode != 2;
    const bool postindex = !no_allocate && mode == 1;
    return Indexed(cpu, f('n'), offset, writeback, postindex, [&](std::uint64_t address) {
        sem_ldst_pair_v(&cpu, scale, load, t, t2, address);
        return StepResult::kOk;
    });
}

// The SIMD&FP register size: opc bit 1 joined to size, 0 (B) to 4 (Q).
std::uint32_t VectorScale(std::uint32_t word) { return (((word >> 23) & 1) << 2) | (word >> 30); }

// STR / LDR (and STUR / LDUR) on one SIMD&FP register with an immediate: `scaled` for the unsigned
// 12-bit offset, otherwise a signed 9-bit one, pre- or post-indexed when `writeback`.
StepResult LoadStoreImmediate(BiwaCpu& cpu, Op op, std::uint32_t word, bool scaled, bool writeback) {
    const Fields f{op, word};
    const std::uint32_t size = VectorScale(word);
    if (size > 4) {
        return StepResult::kUndefined;
    }
    const std::int64_t offset =
        scaled ? static_cast<std::int64_t>(std::uint64_t{f('i')} << size) : SignExtend(f('i'), 9);
    const bool postindex = writeback && ((word >> 11) & 1) == 0;
    const std::uint32_t t = f('t');
    return Indexed(cpu, f('n'), offset, writeback, postindex, [&](std::uint64_t address) {
        sem_ldst_v(&cpu, size, ((word >> 22) & 1) != 0, t, address);
        return StepResult::kOk;
    });
}

// STR / LDR (register offset, SIMD&FP): Rm extended by option (UXTW, LSL, SXTW, SXTX) and scaled
// when S is set.
StepResult LoadStoreRegisterOffset(BiwaCpu& cpu, Op op, std::uint32_t word) {
    const Fields f{op, word};
    const std::uint32_t size = VectorScale(word);
    const std::uint32_t option = f('x');
    if ((option & 2) == 0 || size > 4) {
        return StepResult::kUndefined;
    }
    const std::uint64_t index = sem_extend(sem_x(&cpu, f('m')), option, f('S') != 0 ? size : 0);
    const std::uint64_t address = sem_xsp(&cpu, f('n')) + index;
    sem_ldst_v(&cpu, size, ((word >> 22) & 1) != 0, f('t'), address);
    return StepResult::kOk;
}

// The post-index writeback of the structure forms: Xm, or the bytes transferred when Rm is 31.
void StructureWriteback(BiwaCpu& cpu, std::uint32_t word, std::uint64_t base, std::uint64_t bytes) {
    if (((word >> 23) & 1) == 0) {
        return;
    }
    const std::uint32_t m = (word >> 16) & 31;
    sem_set_xsp(&cpu, word >> 5 & 31, base + (m == 31 ? bytes : sem_x(&cpu, m)));
}

// LD1-LD4 / ST1-ST4 (multiple structures).
StepResult LoadStoreMultiple(BiwaCpu& cpu, std::uint32_t word) {
    const bool q = ((word >> 30) & 1) != 0;
    const bool load = ((word >> 22) & 1) != 0;
    const std::uint32_t size = (word >> 10) & 3;
    unsigned rpt = 1;
    unsigned selem = 1;
    switch ((word >> 12) & 15) {
        case 0:  // LD4 / ST4
            selem = 4;
            break;
        case 2:  // LD1 / ST1, four registers
            rpt = 4;
            break;
        case 4:  // LD3 / ST3
            selem = 3;
            break;
        case 6:  // LD1 / ST1, three registers
            rpt = 3;
            break;
        case 7:  // LD1 / ST1, one register
            break;
        case 8:  // LD2 / ST2
            selem = 2;
            break;
        case 10:  // LD1 / ST1, two registers
            rpt = 2;
            break;
        default:
            return StepResult::kUndefined;
    }
    if (size == 3 && !q && selem != 1) {
        return StepResult::kUndefined;  // 1D arrangements only for LD1 / ST1
    }
    const std::uint64_t base = sem_xsp(&cpu, (word >> 5) & 31);
    const std::uint64_t bytes = sem_ldst_multiple(&cpu, load, q, size, rpt, selem, word & 31, base);
    StructureWriteback(cpu, word, base, bytes);
    return StepResult::kOk;
}

// LD1-LD4 / ST1-ST4 (single structure) and LD1R-LD4R.
StepResult LoadStoreSingle(BiwaCpu& cpu, std::uint32_t word) {
    const std::uint32_t q = (word >> 30) & 1;
    const bool load = ((word >> 22) & 1) != 0;
    const std::uint32_t r = (word >> 21) & 1;
    const std::uint32_t opcode = (word >> 13) & 7;
    const std::uint32_t s = (word >> 12) & 1;
    const std::uint32_t size = (word >> 10) & 3;
    const unsigned selem = (((opcode & 1) << 1) | r) + 1;
    std::uint32_t scale = opcode >> 1;
    std::uint32_t index = 0;
    const std::uint64_t base = sem_xsp(&cpu, (word >> 5) & 31);
    switch (scale) {
        case 3: {
            if (!load || s != 0) {
                return StepResult::kUndefined;
            }
            const std::uint64_t bytes = sem_ld_replicate(&cpu, q != 0, size, selem, word & 31, base);
            StructureWriteback(cpu, word, base, bytes);
            return StepResult::kOk;
        }
        case 0:
            index = (q << 3) | (s << 2) | size;
            break;
        case 1:
            if ((size & 1) != 0) {
                return StepResult::kUndefined;
            }
            index = (q << 2) | (s << 1) | (size >> 1);
            break;
        default:
            if ((size & 2) != 0 || (size == 1 && s != 0)) {
                return StepResult::kUndefined;
            }
            if (size == 0) {
                index = (q << 1) | s;
            } else {
                index = q;
                scale = 3;
            }
            break;
    }
    const std::uint64_t bytes = sem_ldst_single(&cpu, load, scale, selem, index, word & 31, base);
    StructureWriteback(cpu, word, base, bytes);
    return StepResult::kOk;
}

StepResult LoadStore(BiwaCpu& cpu, Op op, std::uint32_t word) {
    switch (op) {
        case Op::LDR_lit_fpsimd:
            return LoadLiteral(cpu, op, word);
        case Op::STNP_LDNP_fpsimd:
        case Op::STP_LDP_fpsimd:
            return LoadStorePair(cpu, op, word);
        case Op::STUR_fpsimd:
        case Op::LDUR_fpsimd:
            return LoadStoreImmediate(cpu, op, word, false, false);
        case Op::STR_imm_fpsimd_1:
        case Op::LDR_imm_fpsimd_1:
            return LoadStoreImmediate(cpu, op, word, false, true);
        case Op::STR_imm_fpsimd_2:
        case Op::LDR_imm_fpsimd_2:
            return LoadStoreImmediate(cpu, op, word, true, false);
        case Op::STR_reg_fpsimd:
        case Op::LDR_reg_fpsimd:
            return LoadStoreRegisterOffset(cpu, op, word);
        case Op::STx_mult_1:
        case Op::STx_mult_2:
        case Op::LDx_mult_1:
        case Op::LDx_mult_2:
            return LoadStoreMultiple(cpu, word);
        case Op::ST1_sngl_1:
        case Op::ST1_sngl_2:
        case Op::ST2_sngl_1:
        case Op::ST2_sngl_2:
        case Op::ST3_sngl_1:
        case Op::ST3_sngl_2:
        case Op::ST4_sngl_1:
        case Op::ST4_sngl_2:
        case Op::LD1_sngl_1:
        case Op::LD1_sngl_2:
        case Op::LD2_sngl_1:
        case Op::LD2_sngl_2:
        case Op::LD3_sngl_1:
        case Op::LD3_sngl_2:
        case Op::LD4_sngl_1:
        case Op::LD4_sngl_2:
        case Op::LD1R_1:
        case Op::LD1R_2:
        case Op::LD2R_1:
        case Op::LD2R_2:
        case Op::LD3R_1:
        case Op::LD3R_2:
        case Op::LD4R_1:
        case Op::LD4R_2:
            return LoadStoreSingle(cpu, word);
        default:
            return StepResult::kNotImplemented;
    }
}

// ---- Branches and system ----

// B, BL, B.cond, CBZ, CBNZ, TBZ, TBNZ, BR, BLR, RET: sets pc and `branched` when the branch is
// taken; a branch not taken leaves pc to Step.
StepResult Branch(BiwaCpu& cpu, Op op, std::uint32_t word, bool& branched) {
    const Fields f{op, word};
    std::uint64_t target = 0;
    bool taken = true;
    switch (op) {
        case Op::B_uncond:
        case Op::BL:
            target = cpu.pc + static_cast<std::uint64_t>(SignExtend(f('i'), 26) * 4);
            if (op == Op::BL) {
                cpu.x[30] = cpu.pc + 4;
            }
            break;
        case Op::B_cond:
            target = cpu.pc + static_cast<std::uint64_t>(SignExtend(f('i'), 19) * 4);
            taken = sem_condition_holds(cpu.nzcv, f('c'));
            break;
        case Op::CBZ:
        case Op::CBNZ:
            target = cpu.pc + static_cast<std::uint64_t>(SignExtend(f('i'), 19) * 4);
            taken = sem_is_zero(&cpu, f('z') != 0, f('t')) == (op == Op::CBZ);
            break;
        case Op::TBZ:
        case Op::TBNZ:
            target = cpu.pc + static_cast<std::uint64_t>(SignExtend(f('i'), 14) * 4);
            taken = sem_bit_is_zero(&cpu, f('t'), f('b')) == (op == Op::TBZ);
            break;
        default:  // BR, BLR, RET: Rn is read before BLR writes the link register
            target = sem_x(&cpu, f('n'));
            if (op == Op::BLR) {
                cpu.x[30] = cpu.pc + 4;
            }
            break;
    }
    if (taken) {
        cpu.pc = target;
        branched = true;
    }
    return StepResult::kOk;
}

// The system register an MRS or MSR names: op0 (2 or 3), op1, CRn, CRm, op2 packed as in the
// instruction (bits 19..5).
constexpr std::uint32_t SystemRegister(std::uint32_t op0, std::uint32_t op1, std::uint32_t crn, std::uint32_t crm,
                                       std::uint32_t op2) {
    return ((op0 & 1) << 14) | (op1 << 11) | (crn << 7) | (crm << 3) | op2;
}

constexpr std::uint32_t kCtrEl0 = SystemRegister(3, 3, 0, 0, 1);
constexpr std::uint32_t kDczidEl0 = SystemRegister(3, 3, 0, 0, 7);
constexpr std::uint32_t kNzcv = SystemRegister(3, 3, 4, 2, 0);
constexpr std::uint32_t kFpcr = SystemRegister(3, 3, 4, 4, 0);
constexpr std::uint32_t kFpsr = SystemRegister(3, 3, 4, 4, 1);
constexpr std::uint32_t kPmuserenrEl0 = SystemRegister(3, 3, 9, 14, 0);
constexpr std::uint32_t kTpidrEl0 = SystemRegister(3, 3, 13, 0, 2);
constexpr std::uint32_t kTpidrroEl0 = SystemRegister(3, 3, 13, 0, 3);
constexpr std::uint32_t kCntfrqEl0 = SystemRegister(3, 3, 14, 0, 0);
constexpr std::uint32_t kCntpctEl0 = SystemRegister(3, 3, 14, 0, 1);
constexpr std::uint32_t kCntvctEl0 = SystemRegister(3, 3, 14, 0, 2);

// MRS and MSR (register) on the registers EL0 may use; anything else is undefined at EL0.
StepResult SystemRegisterAccess(BiwaCpu& cpu, std::uint32_t word, bool read) {
    const std::uint32_t reg = (word >> 5) & 0x7FFF;
    const std::uint32_t t = word & 31;
    if (read) {
        std::uint64_t value = 0;
        switch (reg) {
            case kCtrEl0:
                value = SEM_CTR_EL0;
                break;
            case kDczidEl0:
                value = SEM_DCZID_EL0;
                break;
            case kNzcv:
                value = cpu.nzcv;
                break;
            case kFpcr:
                value = cpu.fpcr;
                break;
            case kFpsr:
                sem_fp_fold(&cpu);
                value = cpu.fpsr;
                break;
            case kPmuserenrEl0:
                value = 0;  // no performance monitor access from EL0
                break;
            case kTpidrEl0:
                value = cpu.tpidr_el0;
                break;
            case kTpidrroEl0:
                value = cpu.tpidrro_el0;
                break;
            case kCntfrqEl0:
                value = SEM_CNTFRQ_EL0;
                break;
            case kCntpctEl0:
            case kCntvctEl0:
                return StepResult::kNotImplemented;  // the counter comes from the runtime
            default:
                return StepResult::kUndefined;
        }
        sem_set_x(&cpu, t, value);
        return StepResult::kOk;
    }
    const std::uint64_t value = sem_x(&cpu, t);
    switch (reg) {
        case kNzcv:
            cpu.nzcv = static_cast<std::uint32_t>(value) & 0xF0000000;
            break;
        case kFpcr:
            cpu.fpcr = static_cast<std::uint32_t>(value) & SEM_FPCR_MASK;
            sem_host_set_rounding(cpu.fpcr);
            break;
        case kFpsr:
            cpu.fpsr = static_cast<std::uint32_t>(value) & SEM_FPSR_MASK;
            sem_host_clear_flags();
            break;
        case kTpidrEl0:
            cpu.tpidr_el0 = value;
            break;
        default:
            return StepResult::kUndefined;
    }
    return StepResult::kOk;
}

// ---- Exclusives, load-acquire and store-release ----

StepResult Exclusive(BiwaCpu& cpu, Op op, std::uint32_t word) {
    const std::uint32_t size = word >> 30;  // pairs: 2 + sz
    const std::uint32_t s = (word >> 16) & 31;
    const std::uint32_t t2 = (word >> 10) & 31;
    const std::uint32_t t = word & 31;
    const std::uint64_t address = sem_xsp(&cpu, (word >> 5) & 31);
    const bool pair = op == Op::LDXP || op == Op::LDAXP || op == Op::STXP || op == Op::STLXP;
    if (!sem_is_aligned(address, pair ? 2u << size : 1u << size)) {
        return StepResult::kAlignmentFault;
    }
    switch (op) {
        case Op::LDXR:
        case Op::LDAXR:
            sem_ldxr(&cpu, size, t, address);
            break;
        case Op::LDXP:
        case Op::LDAXP:
            sem_ldxp(&cpu, size, t, t2, address);
            break;
        case Op::STXR:
        case Op::STLXR:
            sem_stxr(&cpu, size, s, t, address);
            break;
        case Op::STXP:
        case Op::STLXP:
            sem_stxp(&cpu, size, s, t, t2, address);
            break;
        case Op::LDAR:
            sem_ldar(&cpu, size, t, address);
            break;
        default:  // STLR
            sem_stlr(&cpu, size, t, address);
            break;
    }
    return StepResult::kOk;
}

// ---- Floating point ----

// The precision in bits 23..22: single (0) and double (1). Half precision (3) is ARMv8.2 and 2 is
// not allocated: both undefined on the A57.
std::optional<bool> FpDouble(std::uint32_t word) {
    switch ((word >> 22) & 3) {
        case 0:
            return false;
        case 1:
            return true;
        default:
            return std::nullopt;
    }
}

unsigned FpBytes(bool dbl) { return dbl ? 8 : 4; }

// FMOV (general): between a general register and S, D or the upper half of V (type 2, rmode 1).
StepResult FpMoveGeneral(BiwaCpu& cpu, std::uint32_t word) {
    const bool sf = (word >> 31) != 0;
    const std::uint32_t type = (word >> 22) & 3;
    const std::uint32_t rmode = (word >> 19) & 3;
    const bool to_vector = ((word >> 16) & 1) != 0;
    const std::uint32_t n = (word >> 5) & 31;
    const std::uint32_t d = word & 31;
    const bool single = !sf && type == 0 && rmode == 0;
    const bool dbl = sf && type == 1 && rmode == 0;
    const bool upper = sf && type == 2 && rmode == 1;
    if (!single && !dbl && !upper) {
        return StepResult::kUndefined;  // the half-precision forms are ARMv8.2
    }
    const unsigned bytes = single ? 4 : 8;
    if (!upper) {
        if (to_vector) {
            sem_v_set(&cpu, d, bytes, sem_x(&cpu, n));
        } else {
            sem_set_x(&cpu, d, sem_v_get(&cpu, n, bytes));
        }
        return StepResult::kOk;
    }
    if (to_vector) {
        const std::uint64_t value = sem_x(&cpu, n);
        for (unsigned i = 0; i < 8; ++i) {
            cpu.v[d][8 + i] = static_cast<std::uint8_t>(value >> (8 * i));
        }
    } else {
        std::uint64_t value = 0;
        for (unsigned i = 0; i < 8; ++i) {
            value |= std::uint64_t{cpu.v[n][8 + i]} << (8 * i);
        }
        sem_set_x(&cpu, d, value);
    }
    return StepResult::kOk;
}

// FCVT between single, double and half precision: source type in bits 23..22, destination in
// bits 16..15 (0 single, 1 double, 3 half).
StepResult FpConvertPrecision(BiwaCpu& cpu, std::uint32_t word) {
    const std::uint32_t from = (word >> 22) & 3;
    const std::uint32_t to = (word >> 15) & 3;
    if (from == to || from == 2 || to == 2) {
        return StepResult::kUndefined;
    }
    const std::uint32_t n = (word >> 5) & 31;
    const std::uint32_t d = word & 31;
    const unsigned from_bytes = from == 3 ? 2 : FpBytes(from == 1);
    const unsigned to_bytes = to == 3 ? 2 : FpBytes(to == 1);
    const std::uint64_t x = sem_v_get(&cpu, n, from_bytes);
    std::uint64_t result = 0;
    if (from == 3) {
        result = sem_fp_from_half(&cpu, to == 1, x);
    } else if (to == 3) {
        result = sem_fp_to_half(&cpu, from == 1, x);
    } else {
        result = sem_fp_convert(&cpu, from == 1, x);
    }
    sem_v_set(&cpu, d, to_bytes, result);
    return StepResult::kOk;
}

// Conversions between FP and integer or fixed point (sf in bit 31; for the fixed-point forms the
// scale in bits 15..10, fbits = 64 - scale, at most 32 for W).
StepResult FpConvertInteger(BiwaCpu& cpu, Op op, std::uint32_t word) {
    const std::optional<bool> precision = FpDouble(word);
    if (!precision) {
        return StepResult::kUndefined;  // half precision is ARMv8.2
    }
    const bool dbl = *precision;
    const bool sf = (word >> 31) != 0;
    const unsigned bits = sf ? 64 : 32;
    const bool fixed = op == Op::SCVTF_float_fix || op == Op::UCVTF_float_fix || op == Op::FCVTZS_float_fix ||
                       op == Op::FCVTZU_float_fix;
    const std::uint32_t scale = (word >> 10) & 63;
    if (fixed && !sf && scale < 32) {
        return StepResult::kUndefined;
    }
    const unsigned fbits = fixed ? 64 - scale : 0;
    const std::uint32_t n = (word >> 5) & 31;
    const std::uint32_t d = word & 31;
    if (op == Op::SCVTF_float_int || op == Op::UCVTF_float_int || op == Op::SCVTF_float_fix ||
        op == Op::UCVTF_float_fix) {
        const bool is_unsigned = op == Op::UCVTF_float_int || op == Op::UCVTF_float_fix;
        sem_v_set(&cpu, d, FpBytes(dbl), sem_int_to_fp(dbl, sem_x(&cpu, n), bits, is_unsigned, fbits));
        return StepResult::kOk;
    }
    unsigned rounding = SEM_ROUND_ZERO;
    bool is_unsigned = false;
    switch (op) {
        case Op::FCVTNS_float:
        case Op::FCVTNU_float:
            rounding = SEM_ROUND_NEAREST;
            is_unsigned = op == Op::FCVTNU_float;
            break;
        case Op::FCVTAS_float:
        case Op::FCVTAU_float:
            rounding = SEM_ROUND_AWAY;
            is_unsigned = op == Op::FCVTAU_float;
            break;
        case Op::FCVTPS_float:
        case Op::FCVTPU_float:
            rounding = SEM_ROUND_UP;
            is_unsigned = op == Op::FCVTPU_float;
            break;
        case Op::FCVTMS_float:
        case Op::FCVTMU_float:
            rounding = SEM_ROUND_DOWN;
            is_unsigned = op == Op::FCVTMU_float;
            break;
        default:  // FCVTZS, FCVTZU (integer and fixed-point)
            is_unsigned = op == Op::FCVTZU_float_int || op == Op::FCVTZU_float_fix;
            break;
    }
    const std::uint64_t x = sem_v_get(&cpu, n, FpBytes(dbl));
    sem_set_x(&cpu, d, sem_fp_to_int(&cpu, dbl, x, fbits, rounding, bits, is_unsigned));
    return StepResult::kOk;
}

StepResult FloatingPoint(BiwaCpu& cpu, Op op, std::uint32_t word) {
    switch (op) {
        case Op::FMOV_float_gen:
            return FpMoveGeneral(cpu, word);
        case Op::FCVT_float:
            return FpConvertPrecision(cpu, word);
        case Op::SCVTF_float_fix:
        case Op::UCVTF_float_fix:
        case Op::FCVTZS_float_fix:
        case Op::FCVTZU_float_fix:
        case Op::FCVTNS_float:
        case Op::FCVTNU_float:
        case Op::SCVTF_float_int:
        case Op::UCVTF_float_int:
        case Op::FCVTAS_float:
        case Op::FCVTAU_float:
        case Op::FCVTPS_float:
        case Op::FCVTPU_float:
        case Op::FCVTMS_float:
        case Op::FCVTMU_float:
        case Op::FCVTZS_float_int:
        case Op::FCVTZU_float_int:
            return FpConvertInteger(cpu, op, word);
        default:
            break;
    }
    const std::optional<bool> precision = FpDouble(word);
    if (!precision) {
        return StepResult::kUndefined;
    }
    const bool dbl = *precision;
    const unsigned bytes = FpBytes(dbl);
    const std::uint32_t d = word & 31;
    const std::uint32_t n = (word >> 5) & 31;
    const std::uint32_t m = (word >> 16) & 31;
    const std::uint64_t sign = sem_fp_sign_bit(dbl);
    switch (op) {
        case Op::FMOV_float:
            sem_v_set(&cpu, d, bytes, sem_v_get(&cpu, n, bytes));
            break;
        case Op::FABS_float:
            sem_v_set(&cpu, d, bytes, sem_v_get(&cpu, n, bytes) & ~sign);
            break;
        case Op::FNEG_float:
            sem_v_set(&cpu, d, bytes, sem_v_get(&cpu, n, bytes) ^ sign);
            break;
        case Op::FMOV_float_imm:
            sem_v_set(&cpu, d, bytes, sem_fp_expand_imm(dbl, (word >> 13) & 0xFF));
            break;
        case Op::FCSEL_float: {
            const bool holds = sem_condition_holds(cpu.nzcv, (word >> 12) & 15);
            sem_v_set(&cpu, d, bytes, sem_v_get(&cpu, holds ? n : m, bytes));
            break;
        }
        case Op::FCMP_float:
        case Op::FCMPE_float: {
            const std::uint64_t b = ((word >> 3) & 1) != 0 ? 0 : sem_v_get(&cpu, m, bytes);  // #0.0 form
            cpu.nzcv = sem_fcmp(&cpu, dbl, sem_v_get(&cpu, n, bytes), b, op == Op::FCMPE_float);
            break;
        }
        case Op::FADD_float:
        case Op::FSUB_float:
        case Op::FMUL_float:
        case Op::FDIV_float:
        case Op::FNMUL_float: {
            const unsigned kind = op == Op::FADD_float   ? SEM_FP_ADD
                                  : op == Op::FSUB_float ? SEM_FP_SUB
                                  : op == Op::FDIV_float ? SEM_FP_DIV
                                                         : SEM_FP_MUL;
            std::uint64_t result = sem_fp_binary(&cpu, dbl, kind, sem_v_get(&cpu, n, bytes), sem_v_get(&cpu, m, bytes));
            if (op == Op::FNMUL_float) {
                result ^= sign;  // negated after the multiply, default NaN included
            }
            sem_v_set(&cpu, d, bytes, result);
            break;
        }
        case Op::FSQRT_float:
            sem_v_set(&cpu, d, bytes, sem_fp_sqrt(&cpu, dbl, sem_v_get(&cpu, n, bytes)));
            break;
        case Op::FRINTN_float:
        case Op::FRINTP_float:
        case Op::FRINTM_float:
        case Op::FRINTZ_float:
        case Op::FRINTA_float:
        case Op::FRINTX_float:
        case Op::FRINTI_float: {
            const unsigned rounding = op == Op::FRINTN_float   ? SEM_ROUND_NEAREST
                                      : op == Op::FRINTP_float ? SEM_ROUND_UP
                                      : op == Op::FRINTM_float ? SEM_ROUND_DOWN
                                      : op == Op::FRINTZ_float ? SEM_ROUND_ZERO
                                      : op == Op::FRINTA_float ? SEM_ROUND_AWAY
                                                               : sem_fp_rounding(&cpu);
            sem_v_set(&cpu, d, bytes,
                      sem_fp_round_int(&cpu, dbl, sem_v_get(&cpu, n, bytes), rounding, op == Op::FRINTX_float));
            break;
        }
        case Op::FMAX_float:
        case Op::FMIN_float:
        case Op::FMAXNM_float:
        case Op::FMINNM_float: {
            const bool max = op == Op::FMAX_float || op == Op::FMAXNM_float;
            const bool number = op == Op::FMAXNM_float || op == Op::FMINNM_float;
            sem_v_set(&cpu, d, bytes,
                      sem_fp_max(&cpu, dbl, sem_v_get(&cpu, n, bytes), sem_v_get(&cpu, m, bytes), max, number));
            break;
        }
        case Op::FMADD_float:
        case Op::FMSUB_float:
        case Op::FNMADD_float:
        case Op::FNMSUB_float: {
            // FMSUB: a - n * m; FNMADD: -a - n * m; FNMSUB: -a + n * m. The negations come before
            // the operation, so a NaN operand keeps its flipped sign.
            const bool negate_product = op == Op::FMSUB_float || op == Op::FNMADD_float;
            const bool negate_addend = op == Op::FNMADD_float || op == Op::FNMSUB_float;
            const std::uint64_t addend = sem_v_get(&cpu, (word >> 10) & 31, bytes) ^ (negate_addend ? sign : 0);
            const std::uint64_t a = sem_v_get(&cpu, n, bytes) ^ (negate_product ? sign : 0);
            sem_v_set(&cpu, d, bytes, sem_fp_muladd(&cpu, dbl, addend, a, sem_v_get(&cpu, m, bytes)));
            break;
        }
        case Op::FCCMP_float:
        case Op::FCCMPE_float:
            if (sem_condition_holds(cpu.nzcv, (word >> 12) & 15)) {
                cpu.nzcv =
                    sem_fcmp(&cpu, dbl, sem_v_get(&cpu, n, bytes), sem_v_get(&cpu, m, bytes), op == Op::FCCMPE_float);
            } else {
                cpu.nzcv = (word & 15) << 28;
            }
            break;
        default:
            return StepResult::kNotImplemented;
    }
    return StepResult::kOk;
}

// ---- Advanced SIMD ----

// The element size (log2 of bytes) and index an imm5 field names: its lowest set bit gives the
// size; none in the low four bits is reserved.
struct Imm5 {
    unsigned size;
    unsigned index;
};

std::optional<Imm5> DecodeImm5(std::uint32_t imm5) {
    if ((imm5 & 15) == 0) {
        return std::nullopt;
    }
    const auto size = static_cast<unsigned>(__builtin_ctz(imm5));
    return Imm5{size, imm5 >> (size + 1)};
}

// DUP, SMOV, UMOV, INS.
StepResult SimdCopy(BiwaCpu& cpu, Op op, std::uint32_t word) {
    const bool q = ((word >> 30) & 1) != 0;
    const std::uint32_t n = (word >> 5) & 31;
    const std::uint32_t d = word & 31;
    const std::optional<Imm5> imm5 = DecodeImm5((word >> 16) & 31);
    if (!imm5) {
        return StepResult::kUndefined;
    }
    const unsigned size = imm5->size;
    const unsigned esize = 1u << size;
    switch (op) {
        case Op::DUP_elt_1:
            sem_dup_element(&cpu, false, true, esize, d, n, imm5->index);
            break;
        case Op::DUP_elt_2:
        case Op::DUP_gen:
            if (size == 3 && !q) {
                return StepResult::kUndefined;
            }
            if (op == Op::DUP_gen) {
                sem_dup_general(&cpu, q, esize, d, n);
            } else {
                sem_dup_element(&cpu, q, false, esize, d, n, imm5->index);
            }
            break;
        case Op::SMOV:
            if (size > (q ? 2u : 1u)) {
                return StepResult::kUndefined;
            }
            sem_mov_to_general(&cpu, true, q, esize, d, n, imm5->index);
            break;
        case Op::UMOV:
            if (q ? size != 3 : size > 2) {
                return StepResult::kUndefined;
            }
            sem_mov_to_general(&cpu, false, q, esize, d, n, imm5->index);
            break;
        case Op::INS_gen:
            sem_ins(&cpu, esize, d, imm5->index, sem_x(&cpu, n));
            break;
        default: {  // INS (element): the source index in imm4
            const SemVec src = sem_vread(&cpu, n);
            const unsigned from = ((word >> 11) & 15) >> size;
            sem_ins(&cpu, esize, d, imm5->index, sem_lane(&src, from, esize));
            break;
        }
    }
    return StepResult::kOk;
}

StepResult SimdPermute(BiwaCpu& cpu, Op op, std::uint32_t word) {
    const bool q = ((word >> 30) & 1) != 0;
    const std::uint32_t size = (word >> 22) & 3;
    const std::uint32_t m = (word >> 16) & 31;
    const std::uint32_t n = (word >> 5) & 31;
    const std::uint32_t d = word & 31;
    switch (op) {
        case Op::EXT: {
            const std::uint32_t index = (word >> 11) & 15;
            if (!q && index > 7) {
                return StepResult::kUndefined;
            }
            sem_ext(&cpu, q, d, n, m, index);
            return StepResult::kOk;
        }
        case Op::TBL:
        case Op::TBX:
            sem_tbl(&cpu, q, op == Op::TBX, d, n, ((word >> 13) & 3) + 1, m);
            return StepResult::kOk;
        default:
            break;
    }
    if (size == 3 && !q) {
        return StepResult::kUndefined;
    }
    const unsigned kind = op == Op::UZP1   ? SEM_UZP1
                          : op == Op::UZP2 ? SEM_UZP2
                          : op == Op::TRN1 ? SEM_TRN1
                          : op == Op::TRN2 ? SEM_TRN2
                          : op == Op::ZIP1 ? SEM_ZIP1
                                           : SEM_ZIP2;
    sem_permute(&cpu, kind, q, 1u << size, d, n, m);
    return StepResult::kOk;
}

// MOVI, MVNI, ORR / BIC (immediate), FMOV (vector, immediate); the bitwise forms; REV, CNT, CLS,
// CLZ, NOT, RBIT.
StepResult SimdBitwise(BiwaCpu& cpu, Op op, std::uint32_t word) {
    const bool q = ((word >> 30) & 1) != 0;
    const std::uint32_t size = (word >> 22) & 3;
    const std::uint32_t m = (word >> 16) & 31;
    const std::uint32_t n = (word >> 5) & 31;
    const std::uint32_t d = word & 31;
    switch (op) {
        case Op::MOVI:
        case Op::FMOV_2: {
            // MOVI's pattern also covers FMOV (vector, immediate): cmode 1111 (the decoder tries
            // MOVI first, as dynarmic does).
            const std::uint32_t o = (word >> 29) & 1;
            const std::uint32_t cmode = (word >> 12) & 15;
            if (cmode == 15 && o != 0 && !q) {
                return StepResult::kUndefined;  // FMOV (vector, double) needs Q
            }
            const std::uint32_t imm8 = (((word >> 16) & 7) << 5) | ((word >> 5) & 31);
            sem_movi(&cpu, q, o, cmode, imm8, d);
            return StepResult::kOk;
        }
        case Op::AND_asimd:
        case Op::BIC_asimd_reg:
        case Op::ORR_asimd_reg:
        case Op::ORN_asimd:
        case Op::EOR_asimd:
        case Op::BSL:
        case Op::BIT:
        case Op::BIF: {
            const unsigned kind = op == Op::AND_asimd       ? SEM_VAND
                                  : op == Op::BIC_asimd_reg ? SEM_VBIC
                                  : op == Op::ORR_asimd_reg ? SEM_VORR
                                  : op == Op::ORN_asimd     ? SEM_VORN
                                  : op == Op::EOR_asimd     ? SEM_VEOR
                                  : op == Op::BSL           ? SEM_VBSL
                                  : op == Op::BIT           ? SEM_VBIT
                                                            : SEM_VBIF;
            sem_vlogic(&cpu, kind, q, d, n, m);
            return StepResult::kOk;
        }
        case Op::NOT:
            sem_vbits(&cpu, SEM_VNOT, q, 1, d, n);
            return StepResult::kOk;
        case Op::RBIT_asimd:
            sem_vbits(&cpu, SEM_VRBIT, q, 1, d, n);
            return StepResult::kOk;
        case Op::CNT:
            if (size != 0) {
                return StepResult::kUndefined;
            }
            sem_vbits(&cpu, SEM_VCNT, q, 1, d, n);
            return StepResult::kOk;
        case Op::CLS_asimd:
        case Op::CLZ_asimd:
            if (size == 3) {
                return StepResult::kUndefined;
            }
            sem_vbits(&cpu, op == Op::CLS_asimd ? SEM_VCLS : SEM_VCLZ, q, 1u << size, d, n);
            return StepResult::kOk;
        default: {  // REV16, REV32, REV64: the container must be wider than the lanes
            const unsigned container = op == Op::REV16_asimd ? 2 : op == Op::REV32_asimd ? 4 : 8;
            if ((1u << size) >= container) {
                return StepResult::kUndefined;
            }
            sem_vrev(&cpu, q, 1u << size, container, d, n);
            return StepResult::kOk;
        }
    }
}

// Integer three-same, vector (scalar false) and scalar: u is bit 29, the opcode bits 15..11.
StepResult SimdIntThreeSame(BiwaCpu& cpu, std::uint32_t word, bool scalar) {
    const bool q = ((word >> 30) & 1) != 0;
    const bool u = ((word >> 29) & 1) != 0;
    const std::uint32_t size = (word >> 22) & 3;
    const std::uint32_t opcode = (word >> 11) & 31;
    bool allowed = true;
    if (scalar) {
        switch (opcode) {
            case 0x01:  // SQADD, UQADD
            case 0x05:  // SQSUB, UQSUB
            case 0x09:  // SQSHL, UQSHL
            case 0x0B:  // SQRSHL, UQRSHL
                break;
            case 0x16:  // SQDMULH, SQRDMULH
                allowed = size == 1 || size == 2;
                break;
            default:  // CMGT, CMGE, SSHL, SRSHL, ADD, SUB, CMTST, CMEQ: doublewords only
                allowed = size == 3;
                break;
        }
    } else {
        switch (opcode) {
            case 0x00:  // halving adds and subtracts
            case 0x02:
            case 0x04:
            case 0x0C:  // MAX, MIN, ABD, ABA
            case 0x0D:
            case 0x0E:
            case 0x0F:
            case 0x12:  // MLA, MLS
            case 0x14:  // MAXP, MINP
            case 0x15:
                allowed = size != 3;
                break;
            case 0x13:  // MUL; PMUL on bytes only
                allowed = u ? size == 0 : size != 3;
                break;
            case 0x16:
                allowed = size == 1 || size == 2;
                break;
            default:
                break;
        }
        allowed = allowed && (q || size != 3);
    }
    if (!allowed) {
        return StepResult::kUndefined;
    }
    sem_simd_int3(&cpu, u, opcode, q, scalar, 1u << size, word & 31, (word >> 5) & 31, (word >> 16) & 31);
    return StepResult::kOk;
}

// Integer two-register forms, vector and scalar: u is bit 29, the opcode bits 16..12.
StepResult SimdIntTwoReg(BiwaCpu& cpu, std::uint32_t word, bool scalar) {
    const bool q = ((word >> 30) & 1) != 0;
    const bool u = ((word >> 29) & 1) != 0;
    const std::uint32_t size = (word >> 22) & 3;
    const std::uint32_t opcode = (word >> 12) & 31;
    const std::uint32_t n = (word >> 5) & 31;
    const std::uint32_t d = word & 31;
    const unsigned esize = 1u << size;
    switch (opcode) {
        case 0x02:  // SADDLP, UADDLP
        case 0x06:  // SADALP, UADALP
            if (size == 3) {
                return StepResult::kUndefined;
            }
            sem_simd_addlp(&cpu, u, opcode == 0x06, q, esize, d, n);
            return StepResult::kOk;
        case 0x12:  // XTN, SQXTUN
        case 0x14:  // SQXTN, UQXTN
            if (size == 3 || (scalar && opcode == 0x12 && !u)) {
                return StepResult::kUndefined;
            }
            sem_simd_narrow(&cpu, opcode == 0x12 ? (u ? SEM_SQXTUN : SEM_XTN) : (u ? SEM_UQXTN : SEM_SQXTN), q, scalar,
                            esize, d, n);
            return StepResult::kOk;
        case 0x13:  // SHLL
            if (size == 3) {
                return StepResult::kUndefined;
            }
            sem_simd_shll(&cpu, q, esize, d, n);
            return StepResult::kOk;
        default:
            break;
    }
    // SUQADD / USQADD and SQABS / SQNEG: any size; the compares with zero, ABS and NEG: doublewords
    // only as scalars.
    const bool any_size = opcode == 0x03 || opcode == 0x07;
    if (scalar ? !any_size && size != 3 : size == 3 && !q) {
        return StepResult::kUndefined;
    }
    sem_simd_int2(&cpu, u, opcode, q, scalar, esize, d, n);
    return StepResult::kOk;
}

// ADDV, SMAXV, UMAXV, SMINV, UMINV, SADDLV, UADDLV; ADDP (scalar).
StepResult SimdAcross(BiwaCpu& cpu, Op op, std::uint32_t word) {
    const bool q = ((word >> 30) & 1) != 0;
    const std::uint32_t size = (word >> 22) & 3;
    const std::uint32_t n = (word >> 5) & 31;
    const std::uint32_t d = word & 31;
    if (op == Op::ADDP_pair) {
        if (size != 3) {
            return StepResult::kUndefined;
        }
        sem_simd_across(&cpu, SEM_ADDV, true, 8, d, n);
        return StepResult::kOk;
    }
    if (size == 3 || (size == 2 && !q)) {
        return StepResult::kUndefined;
    }
    const unsigned kind = op == Op::ADDV     ? SEM_ADDV
                          : op == Op::SMAXV  ? SEM_SMAXV
                          : op == Op::UMAXV  ? SEM_UMAXV
                          : op == Op::SMINV  ? SEM_SMINV
                          : op == Op::UMINV  ? SEM_UMINV
                          : op == Op::SADDLV ? SEM_SADDLV
                                             : SEM_UADDLV;
    sem_simd_across(&cpu, kind, q, 1u << size, d, n);
    return StepResult::kOk;
}

StepResult SimdFloatFixed(BiwaCpu& cpu, std::uint32_t word, bool scalar);

// Shifts by immediate, vector and scalar: the lane size from the highest set bit of immh
// (bits 22..19; none is reserved), the shift from immh:immb (bits 22..16), the opcode bits 15..11.
StepResult SimdShiftImmediate(BiwaCpu& cpu, std::uint32_t word, bool scalar) {
    const bool q = !scalar && ((word >> 30) & 1) != 0;
    const bool u = ((word >> 29) & 1) != 0;
    const std::uint32_t immh = (word >> 19) & 15;
    const std::uint32_t immhb = (word >> 16) & 127;
    const std::uint32_t opcode = (word >> 11) & 31;
    const std::uint32_t n = (word >> 5) & 31;
    const std::uint32_t d = word & 31;
    if (immh == 0) {
        return StepResult::kUndefined;
    }
    const unsigned size = 31u - static_cast<unsigned>(__builtin_clz(immh));
    const unsigned esize = 1u << size;
    const unsigned bits = 8 * esize;
    const unsigned right = 2 * bits - immhb;  // right shifts: 1..bits
    const unsigned left = immhb - bits;       // left shifts: 0..bits - 1
    switch (opcode) {
        case 0x10:  // SHRN / SQSHRUN
        case 0x11:  // RSHRN / SQRSHRUN
        case 0x12:  // SQSHRN / UQSHRN
        case 0x13:  // SQRSHRN / UQRSHRN
            if (size == 3 || (scalar && opcode <= 0x11 && !u)) {
                return StepResult::kUndefined;
            }
            sem_simd_shift_narrow(&cpu, u, opcode, q, scalar, esize, right, d, n);
            return StepResult::kOk;
        case 0x14:  // SSHLL, USHLL
            if (size == 3 || scalar) {
                return StepResult::kUndefined;
            }
            sem_simd_shll_imm(&cpu, u, q, esize, left, d, n);
            return StepResult::kOk;
        case 0x1C:  // SCVTF, UCVTF (fixed-point)
        case 0x1F:  // FCVTZS, FCVTZU (fixed-point)
            return SimdFloatFixed(cpu, word, scalar);
        default:
            break;
    }
    // Same-size shifts: as scalars, only SQSHL / UQSHL / SQSHLU take sizes below 64 bits.
    const bool saturating_left = opcode == 0x0C || opcode == 0x0E;
    if (scalar ? !saturating_left && size != 3 : size == 3 && !q) {
        return StepResult::kUndefined;
    }
    if (opcode == 0x0C && !u) {
        return StepResult::kUndefined;
    }
    const bool left_shift = opcode == 0x0A || saturating_left;
    sem_simd_shift_imm(&cpu, u, opcode, q, scalar, esize, left_shift ? left : right, d, n);
    return StepResult::kOk;
}

// The element index and Vm of the by-element forms: halfwords take H:L:M and a 4-bit Rm, words
// H:L and M:Rm; other sizes are reserved for the integer forms.
struct ByElement {
    unsigned index;
    unsigned m;
};

std::optional<ByElement> DecodeByElement(std::uint32_t word) {
    const std::uint32_t size = (word >> 22) & 3;
    const std::uint32_t h = (word >> 11) & 1;
    const std::uint32_t l = (word >> 21) & 1;
    const std::uint32_t m_bit = (word >> 20) & 1;
    const std::uint32_t rm = (word >> 16) & 15;
    switch (size) {
        case 1:
            return ByElement{(h << 2) | (l << 1) | m_bit, rm};
        case 2:
            return ByElement{(h << 1) | l, (m_bit << 4) | rm};
        default:
            return std::nullopt;
    }
}

// Three-different (long, wide, narrowing) and the integer by-element forms.
StepResult SimdLong(BiwaCpu& cpu, Op op, std::uint32_t word) {
    const bool scalar = op == Op::SQDMLAL_vec_1 || op == Op::SQDMLSL_vec_1 || op == Op::SQDMULL_vec_1 ||
                        op == Op::SQDMLAL_elt_1 || op == Op::SQDMLSL_elt_1 || op == Op::SQDMULL_elt_1 ||
                        op == Op::SQDMULH_elt_1 || op == Op::SQRDMULH_elt_1;
    const bool q = !scalar && ((word >> 30) & 1) != 0;
    const bool u = ((word >> 29) & 1) != 0;
    const std::uint32_t size = (word >> 22) & 3;
    const std::uint32_t n = (word >> 5) & 31;
    const std::uint32_t d = word & 31;
    const unsigned esize = 1u << size;
    const bool by_element = ((word >> 24) & 1) != 0;
    if (by_element) {
        const std::optional<ByElement> element = DecodeByElement(word);
        if (!element) {
            return StepResult::kUndefined;
        }
        const SemVec a = sem_vread(&cpu, n);
        const SemVec b = sem_broadcast(&cpu, element->m, element->index, esize);
        const std::uint32_t opcode = (word >> 12) & 15;
        switch (opcode) {
            case 0x0:  // MLA (U = 1)
            case 0x4:  // MLS (U = 1)
                sem_simd_int3_v(&cpu, opcode == 0x4, 0x12, q, false, esize, d, a, b);
                return StepResult::kOk;
            case 0x8:  // MUL
                sem_simd_int3_v(&cpu, false, 0x13, q, false, esize, d, a, b);
                return StepResult::kOk;
            case 0xC:  // SQDMULH
            case 0xD:  // SQRDMULH
                sem_simd_int3_v(&cpu, opcode == 0xD, 0x16, q, scalar, esize, d, a, b);
                return StepResult::kOk;
            default:  // SMLAL / UMLAL (2), SQDMLAL (3), SMLSL / UMLSL (6), SQDMLSL (7), SMULL / UMULL (A), SQDMULL (B)
                sem_simd_long(&cpu, u,
                              opcode == 0x2   ? 8
                              : opcode == 0x3 ? 9
                              : opcode == 0x6 ? 10
                              : opcode == 0x7 ? 11
                              : opcode == 0xA ? 12
                                              : 13,
                              q, scalar, esize, d, a, b);
                return StepResult::kOk;
        }
    }
    const std::uint32_t opcode = (word >> 12) & 15;
    const SemVec a = sem_vread(&cpu, n);
    const SemVec b = sem_vread(&cpu, (word >> 16) & 31);
    if (opcode == 0xE) {  // PMULL: bytes, or doublewords with the crypto extension
        if (size == 1 || size == 2) {
            return StepResult::kUndefined;
        }
        sem_pmull(&cpu, q, esize, d, a, b);
        return StepResult::kOk;
    }
    const bool doubling = opcode == 0x9 || opcode == 0xB || opcode == 0xD;
    if (size == 3 || (doubling && size == 0)) {
        return StepResult::kUndefined;
    }
    sem_simd_long(&cpu, u, opcode, q, scalar, esize, d, a, b);
    return StepResult::kOk;
}

// ---- Advanced SIMD: floating point ----

// The three-same and pairwise FP forms: which operation, and whether it is pairwise.
struct FpThree {
    unsigned op;
    bool pairwise;
};

std::optional<FpThree> FpThreeOf(Op op) {
    switch (op) {
        case Op::FADD_2:
            return FpThree{SEM_VF_ADD, false};
        case Op::FSUB_2:
            return FpThree{SEM_VF_SUB, false};
        case Op::FMUL_vec_2:
            return FpThree{SEM_VF_MUL, false};
        case Op::FDIV_2:
            return FpThree{SEM_VF_DIV, false};
        case Op::FMAX_2:
            return FpThree{SEM_VF_MAX, false};
        case Op::FMIN_2:
            return FpThree{SEM_VF_MIN, false};
        case Op::FMAXNM_2:
            return FpThree{SEM_VF_MAXNM, false};
        case Op::FMINNM_2:
            return FpThree{SEM_VF_MINNM, false};
        case Op::FMULX_vec_2:
        case Op::FMULX_vec_4:
            return FpThree{SEM_VF_MULX, false};
        case Op::FABD_2:
        case Op::FABD_4:
            return FpThree{SEM_VF_ABD, false};
        case Op::FRECPS_2:
        case Op::FRECPS_4:
            return FpThree{SEM_VF_RECPS, false};
        case Op::FRSQRTS_2:
        case Op::FRSQRTS_4:
            return FpThree{SEM_VF_RSQRTS, false};
        case Op::FCMEQ_reg_2:
        case Op::FCMEQ_reg_4:
            return FpThree{SEM_VF_CMEQ, false};
        case Op::FCMGE_reg_2:
        case Op::FCMGE_reg_4:
            return FpThree{SEM_VF_CMGE, false};
        case Op::FCMGT_reg_2:
        case Op::FCMGT_reg_4:
            return FpThree{SEM_VF_CMGT, false};
        case Op::FACGE_2:
        case Op::FACGE_4:
            return FpThree{SEM_VF_ACGE, false};
        case Op::FACGT_2:
        case Op::FACGT_4:
            return FpThree{SEM_VF_ACGT, false};
        case Op::FMLA_vec_2:
            return FpThree{SEM_VF_MLA, false};
        case Op::FMLS_vec_2:
            return FpThree{SEM_VF_MLS, false};
        case Op::FADDP_vec_2:
        case Op::FADDP_pair_2:
            return FpThree{SEM_VF_ADD, true};
        case Op::FMAXP_vec_2:
        case Op::FMAXP_pair_2:
        case Op::FMAXV_2:
            return FpThree{SEM_VF_MAX, true};
        case Op::FMINP_vec_2:
        case Op::FMINP_pair_2:
        case Op::FMINV_2:
            return FpThree{SEM_VF_MIN, true};
        case Op::FMAXNMP_vec_2:
        case Op::FMAXNMP_pair_2:
        case Op::FMAXNMV_2:
            return FpThree{SEM_VF_MAXNM, true};
        case Op::FMINNMP_vec_2:
        case Op::FMINNMP_pair_2:
        case Op::FMINNMV_2:
            return FpThree{SEM_VF_MINNM, true};
        default:
            return std::nullopt;
    }
}

// The FP two-register forms: operation and its parameters.
struct FpTwo {
    unsigned op;
    unsigned rounding = SEM_ROUND_NEAREST;
    bool is_unsigned = false;
    bool exact = false;
    bool current_rounding = false;
};

std::optional<FpTwo> FpTwoOf(Op op) {
    switch (op) {
        case Op::FABS_2:
            return FpTwo{SEM_VF1_ABS};
        case Op::FNEG_2:
            return FpTwo{SEM_VF1_NEG};
        case Op::FSQRT_2:
            return FpTwo{SEM_VF1_SQRT};
        case Op::FRECPE_2:
        case Op::FRECPE_4:
            return FpTwo{SEM_VF1_RECPE};
        case Op::FRSQRTE_2:
        case Op::FRSQRTE_4:
            return FpTwo{SEM_VF1_RSQRTE};
        case Op::FRECPX_2:
            return FpTwo{SEM_VF1_RECPX};
        case Op::FRINTN_2:
            return FpTwo{SEM_VF1_ROUND, SEM_ROUND_NEAREST};
        case Op::FRINTM_2:
            return FpTwo{SEM_VF1_ROUND, SEM_ROUND_DOWN};
        case Op::FRINTP_2:
            return FpTwo{SEM_VF1_ROUND, SEM_ROUND_UP};
        case Op::FRINTZ_2:
            return FpTwo{SEM_VF1_ROUND, SEM_ROUND_ZERO};
        case Op::FRINTA_2:
            return FpTwo{SEM_VF1_ROUND, SEM_ROUND_AWAY};
        case Op::FRINTX_2:
            return FpTwo{SEM_VF1_ROUND, SEM_ROUND_NEAREST, false, true, true};
        case Op::FRINTI_2:
            return FpTwo{SEM_VF1_ROUND, SEM_ROUND_NEAREST, false, false, true};
        case Op::FCVTNS_2:
        case Op::FCVTNS_4:
            return FpTwo{SEM_VF1_TO_INT, SEM_ROUND_NEAREST};
        case Op::FCVTNU_2:
        case Op::FCVTNU_4:
            return FpTwo{SEM_VF1_TO_INT, SEM_ROUND_NEAREST, true};
        case Op::FCVTMS_2:
        case Op::FCVTMS_4:
            return FpTwo{SEM_VF1_TO_INT, SEM_ROUND_DOWN};
        case Op::FCVTMU_2:
        case Op::FCVTMU_4:
            return FpTwo{SEM_VF1_TO_INT, SEM_ROUND_DOWN, true};
        case Op::FCVTAS_2:
        case Op::FCVTAS_4:
            return FpTwo{SEM_VF1_TO_INT, SEM_ROUND_AWAY};
        case Op::FCVTAU_2:
        case Op::FCVTAU_4:
            return FpTwo{SEM_VF1_TO_INT, SEM_ROUND_AWAY, true};
        case Op::FCVTPS_2:
        case Op::FCVTPS_4:
            return FpTwo{SEM_VF1_TO_INT, SEM_ROUND_UP};
        case Op::FCVTPU_2:
        case Op::FCVTPU_4:
            return FpTwo{SEM_VF1_TO_INT, SEM_ROUND_UP, true};
        case Op::FCVTZS_int_2:
        case Op::FCVTZS_int_4:
            return FpTwo{SEM_VF1_TO_INT, SEM_ROUND_ZERO};
        case Op::FCVTZU_int_2:
        case Op::FCVTZU_int_4:
            return FpTwo{SEM_VF1_TO_INT, SEM_ROUND_ZERO, true};
        case Op::SCVTF_int_2:
        case Op::SCVTF_int_4:
            return FpTwo{SEM_VF1_FROM_INT};
        case Op::UCVTF_int_2:
        case Op::UCVTF_int_4:
            return FpTwo{SEM_VF1_FROM_INT, SEM_ROUND_NEAREST, true};
        case Op::FCMGT_zero_2:
        case Op::FCMGT_zero_4:
            return FpTwo{SEM_VF1_CMGT0};
        case Op::FCMGE_zero_2:
        case Op::FCMGE_zero_4:
            return FpTwo{SEM_VF1_CMGE0};
        case Op::FCMEQ_zero_2:
        case Op::FCMEQ_zero_4:
            return FpTwo{SEM_VF1_CMEQ0};
        case Op::FCMLE_2:
        case Op::FCMLE_4:
            return FpTwo{SEM_VF1_CMLE0};
        case Op::FCMLT_2:
        case Op::FCMLT_4:
            return FpTwo{SEM_VF1_CMLT0};
        case Op::URECPE:
            return FpTwo{SEM_VF1_URECPE};
        case Op::URSQRTE:
            return FpTwo{SEM_VF1_URSQRTE};
        default:
            return std::nullopt;
    }
}

bool IsScalarSimd(std::uint32_t word) { return (word >> 28) == 5 || (word >> 28) == 7; }  // 01x1 1110 / 1111

StepResult SimdFloat(BiwaCpu& cpu, Op op, std::uint32_t word) {
    const bool scalar = IsScalarSimd(word);
    const bool q = !scalar && ((word >> 30) & 1) != 0;
    const bool dbl = ((word >> 22) & 1) != 0;
    const std::uint32_t n = (word >> 5) & 31;
    const std::uint32_t d = word & 31;
    const bool narrowing = op == Op::FCVTL || op == Op::FCVTN || op == Op::FCVTXN_2;
    if (!scalar && !narrowing && dbl && !q) {
        return StepResult::kUndefined;  // 1D is not an FP arrangement
    }
    switch (op) {
        case Op::FMAXV_2:
        case Op::FMINV_2:
        case Op::FMAXNMV_2:
        case Op::FMINNMV_2:
            if (dbl || !q) {
                return StepResult::kUndefined;  // 4S only
            }
            sem_simd_fp_reduce(&cpu, FpThreeOf(op).value_or(FpThree{SEM_VF_MAX, true}).op, false, 4, d, n);
            return StepResult::kOk;
        case Op::FADDP_pair_2:
        case Op::FMAXP_pair_2:
        case Op::FMINP_pair_2:
        case Op::FMAXNMP_pair_2:
        case Op::FMINNMP_pair_2:
            sem_simd_fp_reduce(&cpu, FpThreeOf(op).value_or(FpThree{SEM_VF_ADD, true}).op, dbl, 2, d, n);
            return StepResult::kOk;
        case Op::FCVTL:
            sem_simd_fcvtl(&cpu, q, dbl, d, n);
            return StepResult::kOk;
        case Op::FCVTN:
            sem_simd_fcvtn(&cpu, q, false, dbl, false, d, n);
            return StepResult::kOk;
        case Op::FCVTXN_1:
        case Op::FCVTXN_2:
            if (!dbl) {
                return StepResult::kUndefined;
            }
            sem_simd_fcvtn(&cpu, q, scalar, true, true, d, n);
            return StepResult::kOk;
        case Op::FMLA_elt_2:
        case Op::FMLA_elt_4:
        case Op::FMLS_elt_2:
        case Op::FMLS_elt_4:
        case Op::FMUL_elt_2:
        case Op::FMUL_elt_4:
        case Op::FMULX_elt_2:
        case Op::FMULX_elt_4: {
            const std::uint32_t h = (word >> 11) & 1;
            const std::uint32_t l = (word >> 21) & 1;
            if (dbl && l != 0) {
                return StepResult::kUndefined;
            }
            const unsigned index = dbl ? h : (h << 1) | l;
            const std::uint32_t m = (word >> 16) & 31;
            const unsigned kind = op == Op::FMLA_elt_2 || op == Op::FMLA_elt_4   ? SEM_VF_MLA
                                  : op == Op::FMLS_elt_2 || op == Op::FMLS_elt_4 ? SEM_VF_MLS
                                  : op == Op::FMUL_elt_2 || op == Op::FMUL_elt_4 ? SEM_VF_MUL
                                                                                 : SEM_VF_MULX;
            sem_simd_fp3_v(&cpu, kind, q, scalar, false, dbl, d, sem_vread(&cpu, n),
                           sem_broadcast(&cpu, m, index, dbl ? 8 : 4));
            return StepResult::kOk;
        }
        default:
            break;
    }
    if (const std::optional<FpThree> three = FpThreeOf(op)) {
        sem_simd_fp3_v(&cpu, three->op, q, scalar, three->pairwise, dbl, d, sem_vread(&cpu, n),
                       sem_vread(&cpu, (word >> 16) & 31));
        return StepResult::kOk;
    }
    if (const std::optional<FpTwo> two = FpTwoOf(op)) {
        if ((two->op == SEM_VF1_URECPE || two->op == SEM_VF1_URSQRTE) && dbl) {
            return StepResult::kUndefined;
        }
        const unsigned rounding = two->current_rounding ? sem_fp_rounding(&cpu) : two->rounding;
        sem_simd_fp1(&cpu, two->op, q, scalar, dbl, d, n, rounding, two->is_unsigned, 0, two->exact);
        return StepResult::kOk;
    }
    return StepResult::kNotImplemented;
}

// SCVTF, UCVTF, FCVTZS, FCVTZU (vector and scalar, fixed-point): immh 01xx for single precision,
// 1xxx for double; the rest is half precision (ARMv8.2) or reserved.
StepResult SimdFloatFixed(BiwaCpu& cpu, std::uint32_t word, bool scalar) {
    const bool q = !scalar && ((word >> 30) & 1) != 0;
    const bool u = ((word >> 29) & 1) != 0;
    const std::uint32_t immh = (word >> 19) & 15;
    const std::uint32_t immhb = (word >> 16) & 127;
    const bool to_fp = ((word >> 11) & 31) == 0x1C;
    if (immh < 4) {
        return StepResult::kUndefined;
    }
    const bool dbl = immh >= 8;
    if (!scalar && dbl && !q) {
        return StepResult::kUndefined;
    }
    const unsigned fbits = (dbl ? 128 : 64) - immhb;
    sem_simd_fp1(&cpu, to_fp ? SEM_VF1_FROM_INT : SEM_VF1_TO_INT, q, scalar, dbl, word & 31, (word >> 5) & 31,
                 SEM_ROUND_ZERO, u, fbits, false);
    return StepResult::kOk;
}

// AES, SHA-1, SHA-256 (the A57 has the crypto extension).
StepResult Crypto(BiwaCpu& cpu, Op op, std::uint32_t word) {
    const std::uint32_t m = (word >> 16) & 31;
    const std::uint32_t n = (word >> 5) & 31;
    const std::uint32_t d = word & 31;
    switch (op) {
        case Op::AESE:
        case Op::AESD:
            sem_aes_round(&cpu, op == Op::AESD, d, n);
            break;
        case Op::AESMC:
        case Op::AESIMC:
            sem_aes_mix(&cpu, op == Op::AESIMC, d, n);
            break;
        case Op::SHA1C:
            sem_sha1_hash(&cpu, SEM_SHA1C, d, n, m);
            break;
        case Op::SHA1P:
            sem_sha1_hash(&cpu, SEM_SHA1P, d, n, m);
            break;
        case Op::SHA1M:
            sem_sha1_hash(&cpu, SEM_SHA1M, d, n, m);
            break;
        case Op::SHA1H:
            sem_sha1h(&cpu, d, n);
            break;
        case Op::SHA1SU0:
            sem_sha1su0(&cpu, d, n, m);
            break;
        case Op::SHA1SU1:
            sem_sha1su1(&cpu, d, n);
            break;
        case Op::SHA256H:
        case Op::SHA256H2:
            sem_sha256_hash(&cpu, op == Op::SHA256H, d, n, m);
            break;
        case Op::SHA256SU0:
            sem_sha256su0(&cpu, d, n);
            break;
        default:  // SHA256SU1
            sem_sha256su1(&cpu, d, n, m);
            break;
    }
    return StepResult::kOk;
}

StepResult Simd(BiwaCpu& cpu, Op op, std::uint32_t word) {
    switch (op) {
        case Op::DUP_elt_1:
        case Op::DUP_elt_2:
        case Op::DUP_gen:
        case Op::SMOV:
        case Op::UMOV:
        case Op::INS_gen:
        case Op::INS_elt:
            return SimdCopy(cpu, op, word);
        case Op::EXT:
        case Op::TBL:
        case Op::TBX:
        case Op::UZP1:
        case Op::UZP2:
        case Op::TRN1:
        case Op::TRN2:
        case Op::ZIP1:
        case Op::ZIP2:
            return SimdPermute(cpu, op, word);
        case Op::MOVI:
        case Op::FMOV_2:
        case Op::AND_asimd:
        case Op::BIC_asimd_reg:
        case Op::ORR_asimd_reg:
        case Op::ORN_asimd:
        case Op::EOR_asimd:
        case Op::BSL:
        case Op::BIT:
        case Op::BIF:
        case Op::NOT:
        case Op::RBIT_asimd:
        case Op::CNT:
        case Op::CLS_asimd:
        case Op::CLZ_asimd:
        case Op::REV16_asimd:
        case Op::REV32_asimd:
        case Op::REV64_asimd:
            return SimdBitwise(cpu, op, word);
        case Op::SHADD:
        case Op::UHADD:
        case Op::SQADD_2:
        case Op::UQADD_2:
        case Op::SRHADD:
        case Op::URHADD:
        case Op::SHSUB:
        case Op::UHSUB:
        case Op::SQSUB_2:
        case Op::UQSUB_2:
        case Op::CMGT_reg_2:
        case Op::CMHI_2:
        case Op::CMGE_reg_2:
        case Op::CMHS_2:
        case Op::SSHL_2:
        case Op::USHL_2:
        case Op::SQSHL_reg_2:
        case Op::UQSHL_reg_2:
        case Op::SRSHL_2:
        case Op::URSHL_2:
        case Op::SQRSHL_2:
        case Op::UQRSHL_2:
        case Op::SMAX:
        case Op::UMAX:
        case Op::SMIN:
        case Op::UMIN:
        case Op::SABD:
        case Op::UABD:
        case Op::SABA:
        case Op::UABA:
        case Op::ADD_vector:
        case Op::SUB_2:
        case Op::CMTST_2:
        case Op::CMEQ_reg_2:
        case Op::MLA_vec:
        case Op::MLS_vec:
        case Op::MUL_vec:
        case Op::PMUL:
        case Op::SMAXP:
        case Op::UMAXP:
        case Op::SMINP:
        case Op::UMINP:
        case Op::SQDMULH_vec_2:
        case Op::SQRDMULH_vec_2:
        case Op::ADDP_vec:
            return SimdIntThreeSame(cpu, word, false);
        case Op::SQADD_1:
        case Op::UQADD_1:
        case Op::SQSUB_1:
        case Op::UQSUB_1:
        case Op::CMGT_reg_1:
        case Op::CMHI_1:
        case Op::CMGE_reg_1:
        case Op::CMHS_1:
        case Op::SSHL_1:
        case Op::USHL_1:
        case Op::SQSHL_reg_1:
        case Op::UQSHL_reg_1:
        case Op::SRSHL_1:
        case Op::URSHL_1:
        case Op::SQRSHL_1:
        case Op::UQRSHL_1:
        case Op::ADD_1:
        case Op::SUB_1:
        case Op::CMTST_1:
        case Op::CMEQ_reg_1:
        case Op::SQDMULH_vec_1:
        case Op::SQRDMULH_vec_1:
            return SimdIntThreeSame(cpu, word, true);
        case Op::SADDLP:
        case Op::UADDLP:
        case Op::SADALP:
        case Op::UADALP:
        case Op::SUQADD_2:
        case Op::USQADD_2:
        case Op::SQABS_2:
        case Op::SQNEG_2:
        case Op::CMGT_zero_2:
        case Op::CMGE_zero_2:
        case Op::CMEQ_zero_2:
        case Op::CMLE_2:
        case Op::CMLT_2:
        case Op::ABS_2:
        case Op::NEG_2:
        case Op::XTN:
        case Op::SQXTUN_2:
        case Op::SQXTN_2:
        case Op::UQXTN_2:
        case Op::SHLL:
            return SimdIntTwoReg(cpu, word, false);
        case Op::SUQADD_1:
        case Op::USQADD_1:
        case Op::SQABS_1:
        case Op::SQNEG_1:
        case Op::CMGT_zero_1:
        case Op::CMGE_zero_1:
        case Op::CMEQ_zero_1:
        case Op::CMLE_1:
        case Op::CMLT_1:
        case Op::ABS_1:
        case Op::NEG_1:
        case Op::SQXTUN_1:
        case Op::SQXTN_1:
        case Op::UQXTN_1:
            return SimdIntTwoReg(cpu, word, true);
        case Op::ADDV:
        case Op::SMAXV:
        case Op::UMAXV:
        case Op::SMINV:
        case Op::UMINV:
        case Op::SADDLV:
        case Op::UADDLV:
        case Op::ADDP_pair:
            return SimdAcross(cpu, op, word);
        case Op::SSHR_2:
        case Op::SSRA_2:
        case Op::SRSHR_2:
        case Op::SRSRA_2:
        case Op::SHL_2:
        case Op::SQSHL_imm_2:
        case Op::SHRN:
        case Op::RSHRN:
        case Op::SQSHRN_2:
        case Op::SQRSHRN_2:
        case Op::SSHLL:
        case Op::USHR_2:
        case Op::USRA_2:
        case Op::URSHR_2:
        case Op::URSRA_2:
        case Op::SRI_2:
        case Op::SLI_2:
        case Op::SQSHLU_2:
        case Op::UQSHL_imm_2:
        case Op::SQSHRUN_2:
        case Op::SQRSHRUN_2:
        case Op::UQSHRN_2:
        case Op::UQRSHRN_2:
        case Op::USHLL:
            return SimdShiftImmediate(cpu, word, false);
        case Op::SSHR_1:
        case Op::SSRA_1:
        case Op::SRSHR_1:
        case Op::SRSRA_1:
        case Op::SHL_1:
        case Op::SQSHL_imm_1:
        case Op::SQSHRN_1:
        case Op::SQRSHRN_1:
        case Op::USHR_1:
        case Op::USRA_1:
        case Op::URSHR_1:
        case Op::URSRA_1:
        case Op::SRI_1:
        case Op::SLI_1:
        case Op::SQSHLU_1:
        case Op::UQSHL_imm_1:
        case Op::SQSHRUN_1:
        case Op::SQRSHRUN_1:
        case Op::UQSHRN_1:
        case Op::UQRSHRN_1:
            return SimdShiftImmediate(cpu, word, true);
        case Op::SADDL:
        case Op::SADDW:
        case Op::SSUBL:
        case Op::SSUBW:
        case Op::ADDHN:
        case Op::SABAL:
        case Op::SUBHN:
        case Op::SABDL:
        case Op::SMLAL_vec:
        case Op::SMLSL_vec:
        case Op::SMULL_vec:
        case Op::PMULL:
        case Op::UADDL:
        case Op::UADDW:
        case Op::USUBL:
        case Op::USUBW:
        case Op::RADDHN:
        case Op::UABAL:
        case Op::RSUBHN:
        case Op::UABDL:
        case Op::UMLAL_vec:
        case Op::UMLSL_vec:
        case Op::UMULL_vec:
        case Op::SQDMULL_vec_2:
        case Op::SQDMLAL_vec_2:
        case Op::SQDMLSL_vec_2:
        case Op::SQDMULL_vec_1:
        case Op::SQDMLAL_vec_1:
        case Op::SQDMLSL_vec_1:
        case Op::SMLAL_elt:
        case Op::SMLSL_elt:
        case Op::MUL_elt:
        case Op::SMULL_elt:
        case Op::SQDMULL_elt_2:
        case Op::SQDMULH_elt_2:
        case Op::SQRDMULH_elt_2:
        case Op::MLA_elt:
        case Op::UMLAL_elt:
        case Op::MLS_elt:
        case Op::UMLSL_elt:
        case Op::UMULL_elt:
        case Op::SQDMLAL_elt_2:
        case Op::SQDMLSL_elt_2:
        case Op::SQDMLAL_elt_1:
        case Op::SQDMLSL_elt_1:
        case Op::SQDMULL_elt_1:
        case Op::SQDMULH_elt_1:
        case Op::SQRDMULH_elt_1:
            return SimdLong(cpu, op, word);
        case Op::FADD_2:
        case Op::FSUB_2:
        case Op::FMUL_vec_2:
        case Op::FDIV_2:
        case Op::FMAX_2:
        case Op::FMIN_2:
        case Op::FMAXNM_2:
        case Op::FMINNM_2:
        case Op::FMULX_vec_2:
        case Op::FMULX_vec_4:
        case Op::FABD_2:
        case Op::FABD_4:
        case Op::FRECPS_2:
        case Op::FRECPS_4:
        case Op::FRSQRTS_2:
        case Op::FRSQRTS_4:
        case Op::FCMEQ_reg_2:
        case Op::FCMEQ_reg_4:
        case Op::FCMGE_reg_2:
        case Op::FCMGE_reg_4:
        case Op::FCMGT_reg_2:
        case Op::FCMGT_reg_4:
        case Op::FACGE_2:
        case Op::FACGE_4:
        case Op::FACGT_2:
        case Op::FACGT_4:
        case Op::FMLA_vec_2:
        case Op::FMLS_vec_2:
        case Op::FADDP_vec_2:
        case Op::FADDP_pair_2:
        case Op::FMAXP_vec_2:
        case Op::FMAXP_pair_2:
        case Op::FMAXV_2:
        case Op::FMINP_vec_2:
        case Op::FMINP_pair_2:
        case Op::FMINV_2:
        case Op::FMAXNMP_vec_2:
        case Op::FMAXNMP_pair_2:
        case Op::FMAXNMV_2:
        case Op::FMINNMP_vec_2:
        case Op::FMINNMP_pair_2:
        case Op::FMINNMV_2:
        case Op::FABS_2:
        case Op::FNEG_2:
        case Op::FSQRT_2:
        case Op::FRECPE_2:
        case Op::FRECPE_4:
        case Op::FRSQRTE_2:
        case Op::FRSQRTE_4:
        case Op::FRECPX_2:
        case Op::FRINTN_2:
        case Op::FRINTM_2:
        case Op::FRINTP_2:
        case Op::FRINTZ_2:
        case Op::FRINTA_2:
        case Op::FRINTX_2:
        case Op::FRINTI_2:
        case Op::FCVTNS_2:
        case Op::FCVTNS_4:
        case Op::FCVTNU_2:
        case Op::FCVTNU_4:
        case Op::FCVTMS_2:
        case Op::FCVTMS_4:
        case Op::FCVTMU_2:
        case Op::FCVTMU_4:
        case Op::FCVTAS_2:
        case Op::FCVTAS_4:
        case Op::FCVTAU_2:
        case Op::FCVTAU_4:
        case Op::FCVTPS_2:
        case Op::FCVTPS_4:
        case Op::FCVTPU_2:
        case Op::FCVTPU_4:
        case Op::FCVTZS_int_2:
        case Op::FCVTZS_int_4:
        case Op::FCVTZU_int_2:
        case Op::FCVTZU_int_4:
        case Op::SCVTF_int_2:
        case Op::SCVTF_int_4:
        case Op::UCVTF_int_2:
        case Op::UCVTF_int_4:
        case Op::FCMGT_zero_2:
        case Op::FCMGT_zero_4:
        case Op::FCMGE_zero_2:
        case Op::FCMGE_zero_4:
        case Op::FCMEQ_zero_2:
        case Op::FCMEQ_zero_4:
        case Op::FCMLE_2:
        case Op::FCMLE_4:
        case Op::FCMLT_2:
        case Op::FCMLT_4:
        case Op::URECPE:
        case Op::URSQRTE:
        case Op::FCVTL:
        case Op::FCVTN:
        case Op::FCVTXN_1:
        case Op::FCVTXN_2:
        case Op::FMLA_elt_2:
        case Op::FMLA_elt_4:
        case Op::FMLS_elt_2:
        case Op::FMLS_elt_4:
        case Op::FMUL_elt_2:
        case Op::FMUL_elt_4:
        case Op::FMULX_elt_2:
        case Op::FMULX_elt_4:
            return SimdFloat(cpu, op, word);
        case Op::SCVTF_fix_2:
        case Op::UCVTF_fix_2:
        case Op::FCVTZS_fix_2:
        case Op::FCVTZU_fix_2:
            return SimdFloatFixed(cpu, word, false);
        case Op::SCVTF_fix_1:
        case Op::UCVTF_fix_1:
        case Op::FCVTZS_fix_1:
        case Op::FCVTZU_fix_1:
            return SimdFloatFixed(cpu, word, true);
        case Op::AESE:
        case Op::AESD:
        case Op::AESMC:
        case Op::AESIMC:
        case Op::SHA1C:
        case Op::SHA1P:
        case Op::SHA1M:
        case Op::SHA1H:
        case Op::SHA1SU0:
        case Op::SHA1SU1:
        case Op::SHA256H:
        case Op::SHA256H2:
        case Op::SHA256SU0:
        case Op::SHA256SU1:
            return Crypto(cpu, op, word);
        case Op::FCMEQ_reg_1:
        case Op::FRECPS_1:
        case Op::FRSQRTS_1:
        case Op::FCMEQ_zero_1:
        case Op::FRECPE_1:
        case Op::FRECPX_1:
        case Op::FRSQRTE_1:
        case Op::FMLA_elt_1:
        case Op::FMLS_elt_1:
        case Op::FCMEQ_reg_3:
        case Op::FRECPS_3:
        case Op::FRSQRTS_3:
        case Op::FMLA_vec_1:
        case Op::FMLS_vec_1:
        case Op::FRINTN_1:
        case Op::FRINTM_1:
        case Op::FCMEQ_zero_3:
        case Op::FABS_1:
        case Op::FRINTP_1:
        case Op::FRINTZ_1:
        case Op::FRECPE_3:
        case Op::FRINTA_1:
        case Op::FRINTX_1:
        case Op::FNEG_1:
        case Op::FRINTI_1:
        case Op::FRSQRTE_3:
        case Op::FMLA_elt_3:
        case Op::FMLS_elt_3:
        case Op::FMOV_3:    // half precision (ARMv8.2), as the FP16 forms above
        case Op::SDOT_vec:  // ARMv8.2 and later: dot products, complex numbers, SHA-3, SHA-512, SM3, SM4
        case Op::UDOT_vec:
        case Op::SDOT_elt:
        case Op::UDOT_elt:
        case Op::FCMLA_vec:
        case Op::FCADD_vec:
        case Op::FCMLA_elt:
        case Op::EOR3:
        case Op::BCAX:
        case Op::RAX1:
        case Op::XAR:
        case Op::SHA512H:
        case Op::SHA512H2:
        case Op::SHA512SU0:
        case Op::SHA512SU1:
        case Op::SM3SS1:
        case Op::SM3TT1A:
        case Op::SM3TT1B:
        case Op::SM3TT2A:
        case Op::SM3TT2B:
        case Op::SM3PARTW1:
        case Op::SM3PARTW2:
        case Op::SM4E:
        case Op::SM4EKEY:
            return StepResult::kUndefined;
        default:
            return StepResult::kNotImplemented;
    }
}

StepResult System(BiwaCpu& cpu, Op op, std::uint32_t word) {
    switch (op) {
        case Op::SVC:
            sem_clrex(&cpu);  // the kernel's return clears the exclusive monitor
            cpu.pc += 4;
            return StepResult::kSupervisorCall;
        case Op::BRK:
            return StepResult::kBreakpoint;
        case Op::HINT:  // every hint Biwa does not name is a NOP on ARMv8.0 (PAC, BTI, ESB, ...)
        case Op::NOP:
        case Op::YIELD:
        case Op::WFE:
        case Op::WFI:
        case Op::SEV:
        case Op::SEVL:
            return StepResult::kOk;
        case Op::DSB:
        case Op::DMB:
            sem_barrier((word >> 8) & 15);
            return StepResult::kOk;
        case Op::ISB:
            return StepResult::kOk;
        case Op::CLREX:
            sem_clrex(&cpu);
            return StepResult::kOk;
        case Op::LDXR:
        case Op::LDAXR:
        case Op::LDXP:
        case Op::LDAXP:
        case Op::STXR:
        case Op::STLXR:
        case Op::STXP:
        case Op::STLXP:
        case Op::LDAR:
        case Op::STLR:
            return Exclusive(cpu, op, word);
        case Op::LDLAR:  // ARMv8.1 (limited ordering regions)
        case Op::STLLR:
            return StepResult::kUndefined;
        case Op::MRS:
            return SystemRegisterAccess(cpu, word, true);
        case Op::MSR_reg:
            return SystemRegisterAccess(cpu, word, false);
        case Op::DC_ZVA:
            sem_dc_zva(sem_x(&cpu, word & 31));
            return StepResult::kOk;
        case Op::DC_CVAC:  // cache maintenance by address: nothing to do on the host
        case Op::DC_CVAU:
        case Op::DC_CIVAC:
        case Op::IC_IVAU:
            return StepResult::kOk;
        case Op::DC_IVAC:  // EL1 only
        case Op::DC_ISW:
        case Op::DC_CSW:
        case Op::DC_CISW:
        case Op::IC_IALLU:
        case Op::IC_IALLUIS:
        case Op::DC_CVAP:  // ARMv8.2
        case Op::CFINV:    // ARMv8.4 and later
        case Op::RMIF:
        case Op::XAFlag:
        case Op::AXFlag:
            return StepResult::kUndefined;
        case Op::FMOV_float:
        case Op::FABS_float:
        case Op::FNEG_float:
        case Op::FMOV_float_imm:
        case Op::FMOV_float_gen:
        case Op::FCSEL_float:
        case Op::FCMP_float:
        case Op::FCMPE_float:
        case Op::FCCMP_float:
        case Op::FCCMPE_float:
        case Op::FADD_float:
        case Op::FSUB_float:
        case Op::FMUL_float:
        case Op::FDIV_float:
        case Op::FNMUL_float:
        case Op::FSQRT_float:
        case Op::FMAX_float:
        case Op::FMIN_float:
        case Op::FMAXNM_float:
        case Op::FMINNM_float:
        case Op::FMADD_float:
        case Op::FMSUB_float:
        case Op::FNMADD_float:
        case Op::FNMSUB_float:
        case Op::FRINTN_float:
        case Op::FRINTP_float:
        case Op::FRINTM_float:
        case Op::FRINTZ_float:
        case Op::FRINTA_float:
        case Op::FRINTX_float:
        case Op::FRINTI_float:
        case Op::FCVT_float:
        case Op::SCVTF_float_fix:
        case Op::UCVTF_float_fix:
        case Op::FCVTZS_float_fix:
        case Op::FCVTZU_float_fix:
        case Op::FCVTNS_float:
        case Op::FCVTNU_float:
        case Op::SCVTF_float_int:
        case Op::UCVTF_float_int:
        case Op::FCVTAS_float:
        case Op::FCVTAU_float:
        case Op::FCVTPS_float:
        case Op::FCVTPU_float:
        case Op::FCVTMS_float:
        case Op::FCVTMU_float:
        case Op::FCVTZS_float_int:
        case Op::FCVTZU_float_int:
            return FloatingPoint(cpu, op, word);
        default: {
            const StepResult result = LoadStore(cpu, op, word);
            return result == StepResult::kNotImplemented ? Simd(cpu, op, word) : result;
        }
    }
}

StepResult Execute(BiwaCpu& cpu, Op op, std::uint32_t word, bool& branched) {
    CpuBackend backend{{&cpu}};
    const auto memory = LowerMemory(backend, op, word, cpu.pc);
    switch (memory == Lowered::kOther ? LowerRegisters(backend, op, word, cpu.pc) : memory) {
        case Lowered::kDone:
            return StepResult::kOk;
        case Lowered::kUndefined:
            return StepResult::kUndefined;
        case Lowered::kOther:
            break;
    }
    switch (op) {
        case Op::B_uncond:
        case Op::BL:
        case Op::B_cond:
        case Op::CBZ:
        case Op::CBNZ:
        case Op::TBZ:
        case Op::TBNZ:
        case Op::BR:
        case Op::BLR:
        case Op::RET:
            return Branch(cpu, op, word, branched);
        default:
            return System(cpu, op, word);
    }
}

// The host's FP environment, saved while guest code runs on this thread and restored after.
class HostFpEnvironment {
   public:
    HostFpEnvironment() { std::fegetenv(&saved_); }
    ~HostFpEnvironment() { std::fesetenv(&saved_); }
    HostFpEnvironment(const HostFpEnvironment&) = delete;
    HostFpEnvironment& operator=(const HostFpEnvironment&) = delete;

   private:
    std::fenv_t saved_{};
};

}  // namespace

StepResult Step(BiwaCpu& cpu, std::uint32_t word) {
    const std::optional<Op> op = Decode(word);
    if (!op) {
        return StepResult::kUndefined;
    }
    bool branched = false;
    const StepResult result = Execute(cpu, *op, word, branched);
    if (result == StepResult::kOk && !branched) {
        cpu.pc += 4;
    }
    return result;
}

RunResult Run(BiwaCpu& cpu, const RunOptions& options) {
    const HostFpEnvironment host;
    sem_fp_enter(&cpu);
    RunResult result;
    for (;;) {
        if ((cpu.pc & 3) != 0) {
            result.reason = StopReason::kPcAlignment;
            break;
        }
        if (cpu.pc == options.stop_address) {
            result.reason = StopReason::kStopAddress;
            break;
        }
        if (result.steps == options.max_steps) {
            result.reason = StopReason::kStepLimit;
            break;
        }
        result.step = Step(cpu, static_cast<std::uint32_t>(sem_read(cpu.pc, 4)));
        if (result.step == StepResult::kOk || result.step == StepResult::kSupervisorCall) {
            ++result.steps;
        }
        if (result.step != StepResult::kOk) {
            result.reason = StopReason::kStep;
            break;
        }
    }
    sem_fp_fold(&cpu);
    return result;
}

}  // namespace biwa::a64
