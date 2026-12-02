// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <format>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "biwa/a64/a64_sem.h"
#include "biwa/a64/decoder.h"

// Lowering: each instruction form's operand fields read once, reserved values rejected, and its
// semantics described as typed operations (docs/design/04-cpu-recompiler.md, "Lowering"):
// register reads, calls of value-level cores from a64_sem.h, register writes. A backend decides
// what they mean: CpuBackend carries them out on a BiwaCpu (the interpreter); CallWriter writes
// them as C, the way lifted code does them.
//
// A backend provides a `Value` type and
//     Value Const(std::uint64_t value);
//     Value PcAddress(std::uint64_t value);  // address calculated relative to PC
//     Value ReadX(unsigned n);      // XZR for 31
//     Value ReadXsp(unsigned n);    // SP for 31
//     Value ReadFlags();            // NZCV in bits 31..28
//     Value ReadThreadPointer(bool read_only);
//     template <class R, class... P, class... A> Value Call(Semantic<R (*)(P...)>, A... args);
//     void WriteX(unsigned d, Value value);    // discarded for 31
//     void WriteXsp(unsigned d, Value value);  // SP for 31
//     void WriteFlags(Value value);
//     void WriteThreadPointer(Value value);
//     void Commit();                // the end of the instruction
// A call's arguments are Values or decode-time constants. Calls compute values without side
// effects. Memory backends also provide Load, Store, LoadPair and StorePair. Memory operations
// run before the register writes so a checked backend can suppress writeback after a fault.

namespace biwa::a64 {

// A semantic function of a64_sem.h and its name.
template <class Fn>
struct Semantic {
    Fn fn;
    std::string_view name;
};

#define BIWA_SEM(f) (::biwa::a64::Semantic<decltype(&(f))>{&(f), #f})

enum class Lowered : std::uint8_t {
    kDone,       // the backend got the instruction's operations
    kUndefined,  // reserved field values: an undefined instruction (nothing given to the backend)
    kOther,      // a form this layer does not lower (yet): control flow, system, exclusives, SIMD&FP
};

// Evaluates register operations on a BiwaCpu.
struct RegisterBackend {
    struct Value {
        std::uint64_t bits;
    };

    BiwaCpu* cpu;

    static Value Const(std::uint64_t value) { return Value{value}; }
    static Value PcAddress(std::uint64_t value) { return Const(value); }
    [[nodiscard]] Value ReadX(unsigned n) const { return Value{sem_x(cpu, n)}; }
    [[nodiscard]] Value ReadXsp(unsigned n) const { return Value{sem_xsp(cpu, n)}; }
    [[nodiscard]] Value ReadFlags() const { return Value{cpu->nzcv}; }
    [[nodiscard]] Value ReadThreadPointer(bool read_only) const {
        return {read_only ? cpu->tpidrro_el0 : cpu->tpidr_el0};
    }

    template <class R, class... Params, class... Args>
    Value Call(Semantic<R (*)(Params...)> semantic, Args... args) {
        return Value{static_cast<std::uint64_t>(semantic.fn(static_cast<Params>(Unwrap(args))...))};
    }

    void WriteX(unsigned d, Value value) const { sem_set_x(cpu, d, value.bits); }
    void WriteXsp(unsigned d, Value value) const { sem_set_xsp(cpu, d, value.bits); }
    void WriteFlags(Value value) const { cpu->nzcv = static_cast<std::uint32_t>(value.bits); }
    void WriteThreadPointer(Value value) const { cpu->tpidr_el0 = value.bits; }
    void Commit() const {}

   private:
    static std::uint64_t Unwrap(Value value) { return value.bits; }
    template <class T>
    static T Unwrap(T constant) {
        return constant;
    }
};

// The original interpreter operates on an identity-mapped guest address space.
struct CpuBackend : RegisterBackend {
    Value Load(Value address, unsigned size, unsigned opc) const {
        return {sem_load(address.bits, size, opc)};
    }

    void Store(Value address, unsigned size, Value value) const {
        sem_store(address.bits, size, value.bits);
    }

    std::array<Value, 2> LoadPair(Value address, unsigned size, unsigned opc) const {
        return {Load(address, size, opc), Load({address.bits + (1u << size)}, size, opc)};
    }

    void StorePair(Value address, unsigned size, Value low, Value high) const {
        Store(address, size, low);
        Store({address.bits + (1u << size)}, size, high);
    }
};

// A backend that writes each instruction as phase 1's C: registers are `c->x[n]`, `c->sp` and
// `c->nzcv`, and each write an assignment, `c->x[0] = sem_addsub(true, false, c->x[1], 16);`.
// When a later write's value reads a register an earlier write of the same instruction changes,
// the values go to temporaries first.
struct CallWriter {
    struct Value {
        std::string text;
        std::string_view type;    // its C type
        std::uint64_t reads = 0;  // bits identify the registers it reads
    };

    std::string text;
    std::string_view pc_base;  // C expression for the base of a relocated module, if any

    static Value Const(std::uint64_t value) { return Value{Literal(value), "uint64_t"}; }
    Value PcAddress(std::uint64_t value) const {
        if (pc_base.empty()) {
            return Const(value);
        }
        return Value{std::format("({} + UINT64_C({:#x}))", pc_base, value), "uint64_t"};
    }
    Value ReadX(unsigned n) {
        if (n == 31) {
            return Value{"0", "uint64_t"};
        }
        return Read(std::format("c->x[{}]", n), "uint64_t", n);
    }
    Value ReadXsp(unsigned n) { return n == 31 ? Read("c->sp", "uint64_t", kSp) : ReadX(n); }
    Value ReadFlags() { return Read("c->nzcv", "uint32_t", kFlags); }
    Value ReadThreadPointer(bool read_only) {
        return read_only ? Read("c->tpidrro_el0", "uint64_t", kTpidrro) : Read("c->tpidr_el0", "uint64_t", kTpidr);
    }

    template <class R, class... Params, class... Args>
    Value Call(Semantic<R (*)(Params...)> semantic, const Args&... args) {
        static_assert(sizeof...(Params) == sizeof...(Args));
        Value call{std::string(semantic.name) + "(", CType<R>()};
        std::string_view separator;
        ((call.text += separator, call.text += Argument(args, call.reads), separator = ", "), ...);
        call.text += ')';
        return call;
    }

    void WriteX(unsigned d, Value value) {
        if (d != 31) {
            Write(std::format("c->x[{}]", d), d, std::move(value));
        }
    }
    void WriteXsp(unsigned d, Value value) {
        if (d == 31) {
            Write("c->sp", kSp, std::move(value));
        } else {
            WriteX(d, std::move(value));
        }
    }
    void WriteFlags(Value value) { Write("c->nzcv", kFlags, std::move(value)); }
    void WriteThreadPointer(Value value) { Write("c->tpidr_el0", kTpidr, std::move(value)); }

    void Commit() {
        bool overlap = false;
        std::uint64_t written = 0;
        for (const Pending& write : pending_) {
            overlap = overlap || (write.value.reads & written) != 0;
            written |= Bit(write.reg);
        }
        if (!overlap) {
            for (const Pending& write : pending_) {
                text += std::format("{} = {};\n", write.target, write.value.text);
            }
        } else {
            text += "{\n";
            for (std::size_t i = 0; i < pending_.size(); ++i) {
                text += std::format("    const {} t{} = {};\n", pending_[i].value.type, i, pending_[i].value.text);
            }
            for (std::size_t i = 0; i < pending_.size(); ++i) {
                text += std::format("    {} = t{};\n", pending_[i].target, i);
            }
            text += "}\n";
        }
        pending_.clear();
        written_ = 0;
    }

    // A constant as C: true / false, small values in decimal, others in hex; negative offsets
    // with a minus sign.
    template <class T>
    static std::string Literal(T value) {
        if constexpr (std::is_same_v<T, bool>) {
            return value ? "true" : "false";
        } else if (std::is_signed_v<T> && value < 0) {
            return "-" + Literal(std::uint64_t{0} - static_cast<std::uint64_t>(value));
        } else if (static_cast<std::uint64_t>(value) <= 0xFFFF) {
            return std::to_string(static_cast<std::uint64_t>(value));
        } else {
            return std::format("{:#x}ull", static_cast<std::uint64_t>(value));
        }
    }

   private:
    static constexpr unsigned kSp = 31;
    static constexpr unsigned kFlags = 32;
    static constexpr unsigned kTpidr = 33;
    static constexpr unsigned kTpidrro = 34;

    struct Pending {
        std::string target;
        unsigned reg;
        Value value;
    };

    std::vector<Pending> pending_;
    std::uint64_t written_ = 0;

    static constexpr std::uint64_t Bit(unsigned reg) { return std::uint64_t{1} << reg; }

    Value Read(std::string expression, std::string_view type, unsigned reg) {
        if ((written_ & Bit(reg)) != 0) {
            throw std::logic_error("lowering reads a register after writing it: " + expression);
        }
        return Value{std::move(expression), type, Bit(reg)};
    }
    void Write(std::string target, unsigned reg, Value value) {
        written_ |= Bit(reg);
        pending_.push_back(Pending{std::move(target), reg, std::move(value)});
    }

    static std::string Argument(const Value& value, std::uint64_t& reads) {
        reads |= value.reads;
        return value.text;
    }
    template <class T>
    static std::string Argument(const T& constant, std::uint64_t& /*reads*/) {
        return Literal(constant);
    }

    template <class T>
    static constexpr std::string_view CType() {
        if constexpr (std::is_same_v<T, bool>) {
            return "bool";
        } else if constexpr (std::is_same_v<T, std::uint32_t>) {
            return "uint32_t";
        } else {
            static_assert(std::is_same_v<T, std::uint64_t>);
            return "uint64_t";
        }
    }
};

namespace lowering_detail {

// The decoded fields of `word`, read with the positions of `form` (alias forms such as ASR or
// SXTB share them with their general form).
struct Fields {
    Op form;
    std::uint32_t word;
    [[nodiscard]] std::uint32_t operator()(char letter) const { return Field(form, word, letter); }
};

inline std::uint64_t SignExtend(std::uint64_t value, unsigned bits) {
    const std::uint64_t sign = std::uint64_t{1} << (bits - 1);
    return (value ^ sign) - sign;
}

// ADR, ADRP: a constant, from the instruction's address.
template <class B>
Lowered PcRelative(B& b, Op op, std::uint32_t word, std::uint64_t pc) {
    const Fields f{op, word};
    const std::uint32_t raw = f('i');  // immlo (2 bits) then immhi (19 bits)
    const std::uint64_t imm = SignExtend(((raw & 0x7FFFF) << 2) | (raw >> 19), 21);
    const std::uint64_t value = op == Op::ADR ? pc + imm : (pc & ~std::uint64_t{0xFFF}) + (imm << 12);
    b.WriteX(f('d'), b.PcAddress(value));
    return Lowered::kDone;
}

// ADD, ADDS, SUB, SUBS (immediate). Rn is SP for 31; Rd too unless flags are set.
template <class B>
Lowered AddSubImmediate(B& b, Op op, std::uint32_t word) {
    const Fields f{op, word};
    const std::uint32_t shift = f('s');
    if (shift > 1) {
        return Lowered::kUndefined;
    }
    const bool sf = f('z') != 0;
    const bool sub = op == Op::SUB_imm || op == Op::SUBS_imm;
    const std::uint64_t imm = std::uint64_t{f('i')} << (12 * shift);
    const auto a = b.ReadXsp(f('n'));
    const auto result = b.Call(BIWA_SEM(sem_addsub), sf, sub, a, imm);
    if (op == Op::ADDS_imm || op == Op::SUBS_imm) {
        b.WriteX(f('d'), result);
        b.WriteFlags(b.Call(BIWA_SEM(sem_addsub_flags), sf, sub, a, imm));
    } else {
        b.WriteXsp(f('d'), result);
    }
    return Lowered::kDone;
}

// AND, ORR, EOR, ANDS (immediate). Rd is SP for 31 except for ANDS.
template <class B>
Lowered LogicalImmediate(B& b, Op op, std::uint32_t word) {
    const Fields f{op, word};
    const bool sf = f('z') != 0;
    if (!sf && f('N') != 0) {
        return Lowered::kUndefined;
    }
    std::uint64_t wmask = 0;
    std::uint64_t tmask = 0;
    if (!sem_decode_bit_masks(f('N'), f('s'), f('r'), true, sf ? 64 : 32, &wmask, &tmask)) {
        return Lowered::kUndefined;
    }
    const unsigned opc = op == Op::AND_imm ? 0 : op == Op::ORR_imm ? 1 : op == Op::EOR_imm ? 2 : 3;
    const auto result = b.Call(BIWA_SEM(sem_logical), sf, opc, false, b.ReadX(f('n')), wmask);
    if (opc == 3) {
        b.WriteX(f('d'), result);
        b.WriteFlags(b.Call(BIWA_SEM(sem_nz), sf, result));
    } else {
        b.WriteXsp(f('d'), result);
    }
    return Lowered::kDone;
}

// MOVN, MOVZ (constants) and MOVK.
template <class B>
Lowered MoveWide(B& b, Op op, std::uint32_t word) {
    const Fields f{op, word};
    const bool sf = f('z') != 0;
    const std::uint32_t hw = f('s');
    if (!sf && hw > 1) {
        return Lowered::kUndefined;
    }
    const unsigned shift = hw * 16;
    const std::uint64_t imm = std::uint64_t{f('i')} << shift;
    switch (op) {
        case Op::MOVN:
            b.WriteX(f('d'), b.Const(sem_width(sf, ~imm)));
            break;
        case Op::MOVZ:
            b.WriteX(f('d'), b.Const(imm));
            break;
        default:
            b.WriteX(f('d'), b.Call(BIWA_SEM(sem_movk), sf, b.ReadX(f('d')), shift, std::uint64_t{f('i')}));
            break;
    }
    return Lowered::kDone;
}

// SBFM, BFM, UBFM and the aliases decoded on their own (ASR, SXTB, ...).
template <class B>
Lowered Bitfield(B& b, Op op, std::uint32_t word) {
    // The alias forms are SBFM encodings: read them as SBFM.
    const Op form = op == Op::BFM ? Op::BFM : op == Op::UBFM ? Op::UBFM : Op::SBFM;
    const Fields f{form, word};
    const bool sf = f('z') != 0;
    const std::uint32_t n = f('N');
    const std::uint32_t immr = f('r');
    const std::uint32_t imms = f('s');
    if (n != static_cast<std::uint32_t>(sf) || (!sf && (immr > 31 || imms > 31))) {
        return Lowered::kUndefined;
    }
    std::uint64_t wmask = 0;
    std::uint64_t tmask = 0;
    if (!sem_decode_bit_masks(n, imms, immr, false, sf ? 64 : 32, &wmask, &tmask)) {
        return Lowered::kUndefined;
    }
    const std::uint32_t d = f('d');
    switch (form) {
        case Op::SBFM:
            b.WriteX(d, b.Call(BIWA_SEM(sem_sbfm), sf, b.ReadX(f('n')), immr, imms, wmask, tmask));
            break;
        case Op::BFM: {
            const auto dst = b.ReadX(d);
            b.WriteX(d, b.Call(BIWA_SEM(sem_bfm), sf, dst, b.ReadX(f('n')), immr, wmask, tmask));
            break;
        }
        default:
            b.WriteX(d, b.Call(BIWA_SEM(sem_ubfm), sf, b.ReadX(f('n')), immr, wmask, tmask));
            break;
    }
    return Lowered::kDone;
}

template <class B>
Lowered Extract(B& b, std::uint32_t word) {
    const Fields f{Op::EXTR, word};
    const bool sf = f('z') != 0;
    const std::uint32_t lsb = f('s');
    if (f('N') != static_cast<std::uint32_t>(sf) || (!sf && lsb > 31)) {
        return Lowered::kUndefined;
    }
    b.WriteX(f('d'), b.Call(BIWA_SEM(sem_extr), sf, b.ReadX(f('n')), b.ReadX(f('m')), lsb));
    return Lowered::kDone;
}

// Rm shifted by an immediate. With no shift it is Rm itself: the operations that take it work on
// the low 32 bits alone at 32 bits, and their results are cut to the width.
template <class B>
auto ShiftedRegister(B& b, bool sf, unsigned m, unsigned type, unsigned amount) {
    if (amount == 0) {
        return b.ReadX(m);
    }
    return b.Call(BIWA_SEM(sem_shift), sf, b.ReadX(m), type, amount);
}

// AND, BIC, ORR, ORN, EOR, EON, ANDS, BICS (shifted register).
template <class B>
Lowered LogicalShifted(B& b, Op op, std::uint32_t word) {
    const Fields f{op, word};
    const bool sf = f('z') != 0;
    const std::uint32_t amount = f('i');
    if (!sf && amount > 31) {
        return Lowered::kUndefined;
    }
    unsigned opc = 0;
    bool invert = false;
    switch (op) {
        case Op::BIC_shift:
            invert = true;
            break;
        case Op::ORR_shift:
            opc = 1;
            break;
        case Op::ORN_shift:
            opc = 1;
            invert = true;
            break;
        case Op::EOR_shift:
            opc = 2;
            break;
        case Op::EON:
            opc = 2;
            invert = true;
            break;
        case Op::ANDS_shift:
            opc = 3;
            break;
        case Op::BICS:
            opc = 3;
            invert = true;
            break;
        default:
            break;
    }
    const auto a = b.ReadX(f('n'));
    const auto operand = ShiftedRegister(b, sf, f('m'), f('s'), amount);
    const auto result = b.Call(BIWA_SEM(sem_logical), sf, opc, invert, a, operand);
    b.WriteX(f('d'), result);
    if (opc == 3) {
        b.WriteFlags(b.Call(BIWA_SEM(sem_nz), sf, result));
    }
    return Lowered::kDone;
}

// ADD, ADDS, SUB, SUBS (shifted register: LSL, LSR or ASR).
template <class B>
Lowered AddSubShifted(B& b, Op op, std::uint32_t word) {
    const Fields f{op, word};
    const bool sf = f('z') != 0;
    const std::uint32_t type = f('s');
    const std::uint32_t amount = f('i');
    if (type == 3 || (!sf && amount > 31)) {
        return Lowered::kUndefined;
    }
    const bool sub = op == Op::SUB_shift || op == Op::SUBS_shift;
    const auto a = b.ReadX(f('n'));
    const auto operand = ShiftedRegister(b, sf, f('m'), type, amount);
    b.WriteX(f('d'), b.Call(BIWA_SEM(sem_addsub), sf, sub, a, operand));
    if (op == Op::ADDS_shift || op == Op::SUBS_shift) {
        b.WriteFlags(b.Call(BIWA_SEM(sem_addsub_flags), sf, sub, a, operand));
    }
    return Lowered::kDone;
}

// ADD, ADDS, SUB, SUBS (extended register). Rn is SP for 31; Rd too unless flags are set.
template <class B>
Lowered AddSubExtended(B& b, Op op, std::uint32_t word) {
    const Fields f{op, word};
    const std::uint32_t shift = f('i');
    if (shift > 4) {
        return Lowered::kUndefined;
    }
    const bool sf = f('z') != 0;
    const bool sub = op == Op::SUB_ext || op == Op::SUBS_ext;
    const auto a = b.ReadXsp(f('n'));
    const auto operand = b.Call(BIWA_SEM(sem_extend), b.ReadX(f('m')), f('x'), shift);
    const auto result = b.Call(BIWA_SEM(sem_addsub), sf, sub, a, operand);
    if (op == Op::ADDS_ext || op == Op::SUBS_ext) {
        b.WriteX(f('d'), result);
        b.WriteFlags(b.Call(BIWA_SEM(sem_addsub_flags), sf, sub, a, operand));
    } else {
        b.WriteXsp(f('d'), result);
    }
    return Lowered::kDone;
}

template <class B>
Lowered OneSource(B& b, Op op, std::uint32_t word) {
    const Fields f{op, word};
    const bool sf = f('z') != 0;
    // opc 10 is REV (32-bit) and opc 11 is REV (64-bit); 64-bit opc 10 is REV32, decoded on its
    // own, and 32-bit opc 11 is unallocated.
    if (op == Op::REV && f('o') != static_cast<std::uint32_t>(sf)) {
        return Lowered::kUndefined;
    }
    const auto value = b.ReadX(f('n'));
    const std::uint32_t d = f('d');
    switch (op) {
        case Op::RBIT_int:
            b.WriteX(d, b.Call(BIWA_SEM(sem_rbit), sf, value));
            break;
        case Op::REV16_int:
            b.WriteX(d, b.Call(BIWA_SEM(sem_rev), sf, 2u, value));
            break;
        case Op::REV32_int:
            b.WriteX(d, b.Call(BIWA_SEM(sem_rev), true, 4u, value));
            break;
        case Op::REV:
            b.WriteX(d, b.Call(BIWA_SEM(sem_rev), sf, sf ? 8u : 4u, value));
            break;
        default:
            b.WriteX(d, b.Call(BIWA_SEM(sem_clz), sf, op == Op::CLS_int, value));
            break;
    }
    return Lowered::kDone;
}

// UDIV, SDIV, LSLV, LSRV, ASRV, RORV.
template <class B>
Lowered TwoSource(B& b, Op op, std::uint32_t word) {
    const Fields f{op, word};
    const bool sf = f('z') != 0;
    const auto n = b.ReadX(f('n'));
    const auto m = b.ReadX(f('m'));
    const std::uint32_t d = f('d');
    if (op == Op::UDIV || op == Op::SDIV) {
        b.WriteX(d, b.Call(BIWA_SEM(sem_div), sf, op == Op::SDIV, n, m));
        return Lowered::kDone;
    }
    const unsigned type = op == Op::LSLV ? 0 : op == Op::LSRV ? 1 : op == Op::ASRV ? 2 : 3;
    b.WriteX(d, b.Call(BIWA_SEM(sem_shiftv), sf, type, n, m));
    return Lowered::kDone;
}

template <class B>
Lowered Crc32(B& b, Op op, std::uint32_t word) {
    const Fields f{op, word};
    // The pattern names sf and sz both 'z': the field reads sf:sz.
    const std::uint32_t sf_sz = f('z');
    const std::uint32_t sz = sf_sz & 3;
    if ((sf_sz >> 2) != static_cast<std::uint32_t>(sz == 3)) {
        return Lowered::kUndefined;  // CRC32X needs a 64-bit Rm; the others a 32-bit one
    }
    b.WriteX(f('d'), b.Call(BIWA_SEM(sem_crc32), op == Op::CRC32C, 1u << sz, b.ReadX(f('n')), b.ReadX(f('m'))));
    return Lowered::kDone;
}

// ADC, ADCS, SBC, SBCS.
template <class B>
Lowered WithCarry(B& b, Op op, std::uint32_t word) {
    const Fields f{op, word};
    const bool sf = f('z') != 0;
    const bool sub = op == Op::SBC || op == Op::SBCS;
    const auto n = b.ReadX(f('n'));
    const auto m = b.ReadX(f('m'));
    const auto flags = b.ReadFlags();
    b.WriteX(f('d'), b.Call(BIWA_SEM(sem_adc), sf, sub, n, m, flags));
    if (op == Op::ADCS || op == Op::SBCS) {
        b.WriteFlags(b.Call(BIWA_SEM(sem_adc_flags), sf, sub, n, m, flags));
    }
    return Lowered::kDone;
}

// CCMN, CCMP (register and immediate).
template <class B>
Lowered ConditionalCompare(B& b, Op op, std::uint32_t word) {
    const Fields f{op, word};
    const bool sf = f('z') != 0;
    const bool sub = op == Op::CCMP_reg || op == Op::CCMP_imm;
    const auto n = b.ReadX(f('n'));
    const auto flags = b.ReadFlags();
    if (op == Op::CCMN_imm || op == Op::CCMP_imm) {
        b.WriteFlags(b.Call(BIWA_SEM(sem_ccmp), sf, sub, n, std::uint64_t{f('i')}, flags, f('c'), f('f')));
    } else {
        b.WriteFlags(b.Call(BIWA_SEM(sem_ccmp), sf, sub, n, b.ReadX(f('m')), flags, f('c'), f('f')));
    }
    return Lowered::kDone;
}

// CSEL, CSINC, CSINV, CSNEG.
template <class B>
Lowered ConditionalSelect(B& b, Op op, std::uint32_t word) {
    const Fields f{op, word};
    const unsigned kind = op == Op::CSEL ? 0 : op == Op::CSINC ? 1 : op == Op::CSINV ? 2 : 3;
    const auto n = b.ReadX(f('n'));
    const auto m = b.ReadX(f('m'));
    b.WriteX(f('d'), b.Call(BIWA_SEM(sem_csel), f('z') != 0, kind, n, m, b.ReadFlags(), f('c')));
    return Lowered::kDone;
}

// MADD, MSUB, SMADDL, SMSUBL, UMADDL, UMSUBL, SMULH, UMULH.
template <class B>
Lowered ThreeSource(B& b, Op op, std::uint32_t word) {
    const Fields f{op, word};
    const auto n = b.ReadX(f('n'));
    const auto m = b.ReadX(f('m'));
    const std::uint32_t d = f('d');
    switch (op) {
        case Op::MADD:
        case Op::MSUB:
            b.WriteX(d, b.Call(BIWA_SEM(sem_madd), f('z') != 0, op == Op::MSUB, n, m, b.ReadX(f('a'))));
            break;
        case Op::SMADDL:
        case Op::SMSUBL:
        case Op::UMADDL:
        case Op::UMSUBL: {
            const bool is_signed = op == Op::SMADDL || op == Op::SMSUBL;
            const bool sub = op == Op::SMSUBL || op == Op::UMSUBL;
            b.WriteX(d, b.Call(BIWA_SEM(sem_maddl), is_signed, sub, n, m, b.ReadX(f('a'))));
            break;
        }
        default:
            b.WriteX(d, b.Call(BIWA_SEM(sem_mulh), op == Op::SMULH, n, m));
            break;
    }
    return Lowered::kDone;
}

// ---- Loads and stores on general registers ----

// base + offset, or base itself when the offset is 0.
template <class B>
typename B::Value Offset(B& b, const typename B::Value& base, std::int64_t offset) {
    if (offset == 0) {
        return base;
    }
    return b.Call(BIWA_SEM(sem_address), base, offset);
}

// A load or store of Rt at `address`: `size` is log2 of its bytes, `opc` as encoded (0 store, 1
// load, 2 and 3 loads sign-extended to 64 and 32 bits).
template <class B>
void GeneralAccess(B& b, unsigned size, unsigned opc, unsigned t, const typename B::Value& address) {
    if (opc == 0) {
        b.Store(address, size, b.ReadX(t));
    } else {
        b.WriteX(t, b.Load(address, size, opc));
    }
}

// The size and opc combinations a general-register class leaves unallocated: none for X and W
// with opc 3, and the prefetch slot (size 3, opc 2) outside the classes that have PRFM.
inline bool GeneralUnallocated(unsigned size, unsigned opc, bool has_prefetch) {
    return (size >= 2 && opc == 3) || (size == 3 && opc == 2 && !has_prefetch);
}

// LDR and LDRSW (literal), from the instruction's address.
template <class B>
Lowered LoadLiteral(B& b, Op op, std::uint32_t word, std::uint64_t pc) {
    const Fields f{op, word};
    const auto address = b.PcAddress(pc + (SignExtend(f('i'), 19) << 2));
    const unsigned size = (word >> 30) == 1 ? 3 : 2;
    b.WriteX(f('t'), b.Load(address, size, op == Op::LDRSW_lit ? 2u : 1u));
    return Lowered::kDone;
}

// STR / LDR (immediate) on a general register: the unsigned offset (`scaled`), unscaled,
// unprivileged (ordinary accesses at EL0), and pre- or post-indexed (`writeback`). The access
// comes first and the writeback last: with Rt == Rn the result is CONSTRAINED UNPREDICTABLE, and
// this matches Unicorn.
template <class B>
Lowered GeneralImmediate(B& b, Op op, std::uint32_t word) {
    const Fields f{op, word};
    const unsigned size = word >> 30;
    const unsigned opc = (word >> 22) & 3;
    const bool scaled = op == Op::STRx_LDRx_imm_2;
    const bool writeback = op == Op::STRx_LDRx_imm_1;
    if (GeneralUnallocated(size, opc, scaled || op == Op::STURx_LDURx)) {
        return Lowered::kUndefined;
    }
    if (size == 3 && opc == 2) {
        return Lowered::kDone;  // PRFM / PRFUM: a hint, nothing to do
    }
    const std::int64_t offset = scaled ? static_cast<std::int64_t>(std::uint64_t{f('i')} << size)
                                       : static_cast<std::int64_t>(SignExtend(f('i'), 9));
    const bool postindex = writeback && ((word >> 11) & 1) == 0;
    const auto base = b.ReadXsp(f('n'));
    GeneralAccess(b, size, opc, f('t'), Offset(b, base, postindex ? 0 : offset));
    if (writeback) {
        b.WriteXsp(f('n'), Offset(b, base, offset));
    }
    return Lowered::kDone;
}

// STR / LDR (register offset) on a general register: Rm extended by option (UXTW, LSL, SXTW,
// SXTX), scaled when S is set.
template <class B>
Lowered GeneralRegisterOffset(B& b, Op op, std::uint32_t word) {
    const Fields f{op, word};
    const unsigned size = word >> 30;
    const unsigned opc = (word >> 22) & 3;
    const std::uint32_t option = f('x');
    if ((option & 2) == 0 || GeneralUnallocated(size, opc, true)) {
        return Lowered::kUndefined;
    }
    if (size == 3 && opc == 2) {
        return Lowered::kDone;  // PRFM (register): a hint, nothing to do
    }
    const auto base = b.ReadXsp(f('n'));
    const auto index = b.Call(BIWA_SEM(sem_extend), b.ReadX(f('m')), option, f('S') != 0 ? size : 0u);
    GeneralAccess(b, size, opc, f('t'), b.Call(BIWA_SEM(sem_address), base, index));
    return Lowered::kDone;
}

// STP, LDP, LDPSW, STNP, LDNP on general registers.
template <class B>
Lowered GeneralPair(B& b, Op op, std::uint32_t word) {
    const Fields f{op, word};
    const bool no_allocate = op == Op::STNP_LDNP_gen;
    const unsigned opc = word >> 30;
    const bool load = ((word >> 22) & 1) != 0;
    if (opc == 3 || (opc == 1 && (!load || no_allocate))) {
        return Lowered::kUndefined;  // STGP and the 64-bit LDPSW slots are not ARMv8.0
    }
    // Index mode in bits 24..23: 1 post-index, 2 signed offset, 3 pre-index (0 is no-allocate).
    const unsigned mode = (word >> 23) & 3;
    const bool writeback = !no_allocate && mode != 2;
    const bool postindex = !no_allocate && mode == 1;
    const unsigned size = opc == 2 ? 3 : 2;
    const auto offset = static_cast<std::int64_t>(SignExtend(f('i'), 7) << size);
    const auto base = b.ReadXsp(f('n'));
    const auto address = Offset(b, base, postindex ? 0 : offset);
    if (load) {
        const auto [low, high] = b.LoadPair(address, size, opc == 1 ? 2u : 1u);
        // Match the original interpreter's order for constrained-unpredictable register overlap.
        b.WriteX(f('u'), high);
        b.WriteX(f('t'), low);
    } else {
        b.StorePair(address, size, b.ReadX(f('t')), b.ReadX(f('u')));
    }
    if (writeback) {
        b.WriteXsp(f('n'), Offset(b, base, offset));
    }
    return Lowered::kDone;
}

template <class B>
Lowered LowerMemoryForm(B& b, Op op, std::uint32_t word, std::uint64_t pc) {
    switch (ClassifyGeneralMemory(op)) {
        case GeneralMemoryForm::kHint:
            return Lowered::kDone;
        case GeneralMemoryForm::kLiteral:
            return LoadLiteral(b, op, word, pc);
        case GeneralMemoryForm::kImmediate:
            return GeneralImmediate(b, op, word);
        case GeneralMemoryForm::kRegisterOffset:
            return GeneralRegisterOffset(b, op, word);
        case GeneralMemoryForm::kPair:
            return GeneralPair(b, op, word);
        case GeneralMemoryForm::kOther:
            return Lowered::kOther;
    }
    return Lowered::kOther;
}

template <class B>
Lowered ThreadRegister(B& b, Op op, std::uint32_t word) {
    constexpr auto writable = SystemRegisterEncoding(3, 3, 13, 0, 2);
    constexpr auto read_only = SystemRegisterEncoding(3, 3, 13, 0, 3);
    const auto system_reg = (word >> 5) & 0x7fff;
    if (system_reg != writable && system_reg != read_only) {
        return Lowered::kOther;
    }

    const auto general_reg = word & 31;
    if (op == Op::MRS) {
        b.WriteX(general_reg, b.ReadThreadPointer(system_reg == read_only));
    } else if (system_reg == writable) {
        b.WriteThreadPointer(b.ReadX(general_reg));
    } else {
        return Lowered::kUndefined;
    }
    return Lowered::kDone;
}

template <class B>
Lowered LowerRegisterForm(B& b, Op op, std::uint32_t word, std::uint64_t pc) {
    switch (op) {
        case Op::HINT:
            // BTI, BTI c, BTI j and BTI jc are hints in Biwa's unguarded guest code mappings.
            return (word & UINT32_C(0xffffff3f)) == UINT32_C(0xd503241f) ? Lowered::kDone : Lowered::kOther;
        case Op::MRS:
        case Op::MSR_reg:
            return ThreadRegister(b, op, word);
        case Op::ADR:
        case Op::ADRP:
            return PcRelative(b, op, word, pc);
        case Op::ADD_imm:
        case Op::ADDS_imm:
        case Op::SUB_imm:
        case Op::SUBS_imm:
            return AddSubImmediate(b, op, word);
        case Op::AND_imm:
        case Op::ORR_imm:
        case Op::EOR_imm:
        case Op::ANDS_imm:
            return LogicalImmediate(b, op, word);
        case Op::MOVN:
        case Op::MOVZ:
        case Op::MOVK:
            return MoveWide(b, op, word);
        case Op::SBFM:
        case Op::BFM:
        case Op::UBFM:
        case Op::ASR_1:
        case Op::ASR_2:
        case Op::SXTB_1:
        case Op::SXTB_2:
        case Op::SXTH_1:
        case Op::SXTH_2:
        case Op::SXTW:
            return Bitfield(b, op, word);
        case Op::EXTR:
            return Extract(b, word);
        case Op::AND_shift:
        case Op::BIC_shift:
        case Op::ORR_shift:
        case Op::ORN_shift:
        case Op::EOR_shift:
        case Op::EON:
        case Op::ANDS_shift:
        case Op::BICS:
            return LogicalShifted(b, op, word);
        case Op::ADD_shift:
        case Op::ADDS_shift:
        case Op::SUB_shift:
        case Op::SUBS_shift:
            return AddSubShifted(b, op, word);
        case Op::ADD_ext:
        case Op::ADDS_ext:
        case Op::SUB_ext:
        case Op::SUBS_ext:
            return AddSubExtended(b, op, word);
        case Op::RBIT_int:
        case Op::REV16_int:
        case Op::REV:
        case Op::REV32_int:
        case Op::CLZ_int:
        case Op::CLS_int:
            return OneSource(b, op, word);
        case Op::UDIV:
        case Op::SDIV:
        case Op::LSLV:
        case Op::LSRV:
        case Op::ASRV:
        case Op::RORV:
            return TwoSource(b, op, word);
        case Op::CRC32:
        case Op::CRC32C:
            return Crc32(b, op, word);
        case Op::ADC:
        case Op::ADCS:
        case Op::SBC:
        case Op::SBCS:
            return WithCarry(b, op, word);
        case Op::CCMN_reg:
        case Op::CCMP_reg:
        case Op::CCMN_imm:
        case Op::CCMP_imm:
            return ConditionalCompare(b, op, word);
        case Op::CSEL:
        case Op::CSINC:
        case Op::CSINV:
        case Op::CSNEG:
            return ConditionalSelect(b, op, word);
        case Op::MADD:
        case Op::MSUB:
        case Op::SMADDL:
        case Op::SMSUBL:
        case Op::SMULH:
        case Op::UMADDL:
        case Op::UMSUBL:
        case Op::UMULH:
            return ThreeSource(b, op, word);
        default:
            return Lowered::kOther;
    }
}

}  // namespace lowering_detail

// Lowers register forms without instantiating any memory operations.
template <class B>
Lowered LowerRegisters(B& b, Op op, std::uint32_t word, std::uint64_t pc) {
    const auto lowered = lowering_detail::LowerRegisterForm(b, op, word, pc);
    if (lowered == Lowered::kDone) {
        b.Commit();
    }
    return lowered;
}

template <class B>
Lowered LowerMemory(B& b, Op op, std::uint32_t word, std::uint64_t pc) {
    const auto lowered = lowering_detail::LowerMemoryForm(b, op, word, pc);
    if (lowered == Lowered::kDone) {
        b.Commit();
    }
    return lowered;
}

}  // namespace biwa::a64
