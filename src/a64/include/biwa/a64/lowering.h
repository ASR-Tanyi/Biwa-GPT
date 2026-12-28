// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <array>
#include <bit>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <format>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "biwa/a64/a64_sem.h"
#include "biwa/a64/decoder.h"
#include "biwa/a64/fp_fast.h"

// Lowering: each instruction form's operand fields read once, reserved values rejected, and its
// semantics described as typed operations (docs/design/04-cpu-recompiler.md, "Lowering"):
// register reads, calls of value-level cores from a64_sem.h, register writes. A backend decides
// what they mean: CpuBackend carries them out on a BiwaCpu (the interpreter); CallWriter writes
// them as C, the way lifted code does them.
//
// A backend provides scalar `Value` and 16-byte `Vector` types and
//     Value Const(std::uint64_t value);
//     Value PcAddress(std::uint64_t value);  // address calculated relative to PC
//     Value ReadX(unsigned n);      // XZR for 31
//     Value ReadXsp(unsigned n);    // SP for 31
//     Vector ReadV(unsigned n);     // all 128 bits
//     Value ReadFlags();            // NZCV in bits 31..28
//     Value ReadThreadPointer(bool read_only);
//     template <class R, class... P, class... A> auto Call(Semantic<R (*)(P...)>, A... args);
//     void Csdb();                   // consumption of speculative data barrier
//     void Barrier(unsigned option); // data memory barrier scope and access type
//     void Discard(Value value);     // preserve side effects when the destination is XZR
//     void WriteX(unsigned d, Value value);    // discarded for 31
//     void WriteXsp(unsigned d, Value value);  // SP for 31
//     void WriteV(unsigned d, Vector value);  // full overwrite; a lane update reads Vd first
//     void WriteFlags(Value value);
//     void WriteThreadPointer(Value value);
//     void Commit();                // the end of the instruction
// A call's arguments are Values or decode-time constants. Calls compute values without side
// effects. Memory backends provide scalar and vector accesses, with pairs transferred in one
// operation. They suppress register writes if the access faults.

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
    kOther,      // a form this layer does not lower
};

// Evaluates register operations on a BiwaCpu.
struct RegisterBackend {
    struct Value {
        std::uint64_t bits;
    };
    using Vector = SemVector;

    BiwaCpu* cpu;

    static Value Const(std::uint64_t value) { return Value{value}; }
    static Value PcAddress(std::uint64_t value) { return Const(value); }
    [[nodiscard]] Value ReadX(unsigned n) const { return Value{sem_x(cpu, n)}; }
    [[nodiscard]] Value ReadXsp(unsigned n) const { return Value{sem_xsp(cpu, n)}; }
    [[nodiscard]] Vector ReadV(unsigned n) const { return sem_read_v(cpu, n); }
    [[nodiscard]] Value ReadFlags() const { return Value{cpu->nzcv}; }
    [[nodiscard]] Value ReadFpRegister(bool status) const { return {status ? cpu->fpsr : cpu->fpcr}; }
    [[nodiscard]] Value ReadThreadPointer(bool read_only) const {
        return {read_only ? cpu->tpidrro_el0 : cpu->tpidr_el0};
    }

    template <class R, class... Params, class... Args>
    auto Call(Semantic<R (*)(Params...)> semantic, Args... args) {
        const auto result = semantic.fn(static_cast<Params>(Unwrap(args))...);
        if constexpr (std::is_same_v<R, Vector>) {
            return result;
        } else {
            return Value{static_cast<std::uint64_t>(result)};
        }
    }

    template <class Fn, class... Args>
    auto FpCall(Semantic<Fn>, Fn exact, const Args&... args) {
        return Call(Semantic<Fn>{exact, {}}, cpu->fpcr, &cpu->fpsr, args...);
    }

    template <class F>
    Value Select(Value condition, F when_true, Value when_false) {
        return condition.bits ? when_true() : when_false;
    }

    void WriteX(unsigned d, Value value) const { sem_set_x(cpu, d, value.bits); }
    void WriteXsp(unsigned d, Value value) const { sem_set_xsp(cpu, d, value.bits); }
    void WriteV(unsigned d, Vector value) const { sem_write_v(cpu, d, value); }
    void WriteFlags(Value value) const { cpu->nzcv = static_cast<std::uint32_t>(value.bits); }
    void WriteFpRegister(bool status, Value value) const {
        if (status) {
            cpu->fpsr = static_cast<std::uint32_t>(value.bits) & SEM_FPSR_MASK;
        } else {
            cpu->fpcr = static_cast<std::uint32_t>(value.bits) & SEM_FPCR_MASK;
        }
    }
    void WriteThreadPointer(Value value) const { cpu->tpidr_el0 = value.bits; }
    void Csdb() const { sem_csdb(); }
    void Barrier(unsigned option) const { sem_barrier(option); }
    void Discard(Value) const {}  // The expression has already been evaluated.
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
   private:
    static constexpr unsigned kSp = 31;
    static constexpr unsigned kFlags = 32;
    static constexpr unsigned kTpidr = 33;
    static constexpr unsigned kTpidrro = 34;
    static constexpr unsigned kFpcr = 35;
    static constexpr unsigned kFpsr = 36;
    static constexpr unsigned kFirstV = 37;
    using RegisterSet = std::bitset<kFirstV + 32>;

   public:
    struct Value {
        std::string text;
        std::string_view type;  // its C type
        RegisterSet reads{};
    };
    using Vector = Value;  // Expressions carry their C type, including SemVector.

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
    Vector ReadV(unsigned n) { return Read(std::format("sem_read_v(c, {})", n), "SemVector", kFirstV + n); }
    Value ReadFlags() { return Read("c->nzcv", "uint32_t", kFlags); }
    Value ReadFpRegister(bool status) {
        return status ? Read("biwa_fp_read_status(c)", "uint32_t", kFpsr) : Read("c->fpcr", "uint32_t", kFpcr);
    }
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

    template <class Fn, class... Args>
    Value FpCall(Semantic<Fn> fast, Fn, const Args&... args) {
        return Call(fast, ReadFpRegister(false), Value{"&c->fpsr", "uint32_t*"}, args...);
    }

    template <class F>
    Value Select(Value condition, F when_true, Value when_false) {
        const auto selected = when_true();
        return {std::format("({} ? {} : {})", condition.text, selected.text, when_false.text),
                when_false.type, condition.reads | selected.reads | when_false.reads};
    }

    void WriteX(unsigned d, Value value) {
        if (d != 31) {
            Write(std::format("c->x[{}] = ", d), d, std::move(value));
        }
    }
    void WriteXsp(unsigned d, Value value) {
        if (d == 31) {
            Write("c->sp = ", kSp, std::move(value));
        } else {
            WriteX(d, std::move(value));
        }
    }
    void WriteV(unsigned d, Vector value) {
        Write(std::format("sem_write_v(c, {}, ", d), kFirstV + d, std::move(value), ");\n");
    }
    void WriteFlags(Value value) { Write("c->nzcv = ", kFlags, std::move(value)); }
    void WriteFpRegister(bool status, Value value) {
        Write(status ? "biwa_fp_write_status(c, " : "biwa_fp_write_control(c, ", status ? kFpsr : kFpcr,
              std::move(value), ");\n");
    }
    void WriteThreadPointer(Value value) { Write("c->tpidr_el0 = ", kTpidr, std::move(value)); }
    void Csdb() { text += "sem_csdb();\n"; }
    void Barrier(unsigned option) { text += std::format("sem_barrier({});\n", option); }
    void Discard(const Value& value) { text += std::format("(void){};\n", value.text); }

    void Commit() {
        bool overlap = false;
        RegisterSet written;
        for (const Pending& write : pending_) {
            overlap = overlap || (write.value.reads & written).any();
            written.set(write.reg);
        }
        if (!overlap) {
            for (const Pending& write : pending_) {
                text += write.target;
                text += write.value.text;
                text += write.end;
            }
        } else {
            text += "{\n";
            for (std::size_t i = 0; i < pending_.size(); ++i) {
                text += std::format("    const {} t{} = {};\n", pending_[i].value.type, i, pending_[i].value.text);
            }
            for (std::size_t i = 0; i < pending_.size(); ++i) {
                text += std::format("    {}t{}{}", pending_[i].target, i, pending_[i].end);
            }
            text += "}\n";
        }
        pending_.clear();
        written_.reset();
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
    struct Pending {
        std::string target;
        unsigned reg;
        Value value;
        std::string_view end;
    };

    std::vector<Pending> pending_;
    RegisterSet written_;

    Value Read(std::string expression, std::string_view type, unsigned reg) {
        if (written_.test(reg)) {
            throw std::logic_error("lowering reads a register after writing it: " + expression);
        }
        RegisterSet reads;
        reads.set(reg);
        return Value{std::move(expression), type, reads};
    }
    void Write(std::string target, unsigned reg, Value value, std::string_view end = ";\n") {
        written_.set(reg);
        pending_.push_back(Pending{std::move(target), reg, std::move(value), end});
    }

    static std::string Argument(const Value& value, RegisterSet& reads) {
        reads |= value.reads;
        return value.text;
    }
    template <class T>
    static std::string Argument(const T& constant, RegisterSet& /*reads*/) {
        return Literal(constant);
    }

    template <class T>
    static constexpr std::string_view CType() {
        if constexpr (std::is_same_v<T, bool>) {
            return "bool";
        } else if constexpr (std::is_same_v<T, std::uint32_t>) {
            return "uint32_t";
        } else if constexpr (std::is_same_v<T, SemVector>) {
            return "SemVector";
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
template <bool Vector, class B>
void AccessRegister(B& b, unsigned size, unsigned opc, unsigned t, const typename B::Value& address) {
    if constexpr (Vector) {
        if ((opc & 1) != 0) {
            b.WriteV(t, b.LoadV(address, 1u << size));
        } else {
            b.StoreV(address, 1u << size, b.ReadV(t));
        }
    } else if (opc == 0) {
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
template <bool Vector, class B>
Lowered LoadLiteral(B& b, Op op, std::uint32_t word, std::uint64_t pc) {
    const Fields f{op, word};
    const auto address = b.PcAddress(pc + (SignExtend(f('i'), 19) << 2));
    const auto opc = word >> 30;
    if constexpr (Vector) {
        if (opc == 3) {
            return Lowered::kUndefined;
        }
        b.WriteV(f('t'), b.LoadV(address, 4u << opc));
    } else {
        b.WriteX(f('t'), b.Load(address, opc == 1 ? 3 : 2, op == Op::LDRSW_lit ? 2u : 1u));
    }
    return Lowered::kDone;
}

template <bool Vector>
unsigned AccessScale(std::uint32_t word) {
    const unsigned size = word >> 30;
    if constexpr (Vector) {
        return size | ((word >> 21) & 4);
    }
    return size;
}

template <bool Vector>
bool UnallocatedAccess(unsigned size, unsigned opc, bool has_prefetch) {
    if constexpr (Vector) {
        return size > 4;
    }
    return GeneralUnallocated(size, opc, has_prefetch);
}

// STR / LDR (immediate): the unsigned offset (`scaled`), unscaled,
// unprivileged (ordinary accesses at EL0), and pre- or post-indexed (`writeback`). The access
// comes first and the writeback last: with Rt == Rn the result is CONSTRAINED UNPREDICTABLE, and
// this matches Unicorn.
template <bool Vector, class B>
Lowered MemoryImmediate(B& b, Op op, std::uint32_t word) {
    const Fields f{op, word};
    const unsigned size = AccessScale<Vector>(word);
    const unsigned opc = (word >> 22) & 3;
    const bool scaled = ((word >> 24) & 1) != 0;
    const bool writeback = !scaled && ((word >> 10) & 1) != 0;
    if (UnallocatedAccess<Vector>(size, opc, scaled || op == Op::STURx_LDURx)) {
        return Lowered::kUndefined;
    }
    if (!Vector && size == 3 && opc == 2) {
        return Lowered::kDone;  // PRFM / PRFUM: a hint, nothing to do
    }
    const std::int64_t offset = scaled ? static_cast<std::int64_t>(std::uint64_t{f('i')} << size)
                                       : static_cast<std::int64_t>(SignExtend(f('i'), 9));
    const bool postindex = writeback && ((word >> 11) & 1) == 0;
    const auto base = b.ReadXsp(f('n'));
    AccessRegister<Vector>(b, size, opc, f('t'), Offset(b, base, postindex ? 0 : offset));
    if (writeback) {
        b.WriteXsp(f('n'), Offset(b, base, offset));
    }
    return Lowered::kDone;
}

// STR / LDR (register offset): Rm extended by option (UXTW, LSL, SXTW,
// SXTX), scaled when S is set.
template <bool Vector, class B>
Lowered MemoryRegisterOffset(B& b, Op op, std::uint32_t word) {
    const Fields f{op, word};
    const unsigned size = AccessScale<Vector>(word);
    const unsigned opc = (word >> 22) & 3;
    const std::uint32_t option = f('x');
    if ((option & 2) == 0 || UnallocatedAccess<Vector>(size, opc, true)) {
        return Lowered::kUndefined;
    }
    if (!Vector && size == 3 && opc == 2) {
        return Lowered::kDone;  // PRFM (register): a hint, nothing to do
    }
    const auto base = b.ReadXsp(f('n'));
    const auto index = b.Call(BIWA_SEM(sem_extend), b.ReadX(f('m')), option, f('S') != 0 ? size : 0u);
    AccessRegister<Vector>(b, size, opc, f('t'), b.Call(BIWA_SEM(sem_address), base, index));
    return Lowered::kDone;
}

// STP, LDP, LDPSW, STNP, LDNP.
template <bool Vector, class B>
Lowered MemoryPair(B& b, Op op, std::uint32_t word) {
    const Fields f{op, word};
    // Index mode in bits 24..23: 1 post-index, 2 signed offset, 3 pre-index (0 is no-allocate).
    const unsigned mode = (word >> 23) & 3;
    const bool no_allocate = mode == 0;
    const unsigned opc = word >> 30;
    const bool load = ((word >> 22) & 1) != 0;
    if (opc == 3 || (!Vector && opc == 1 && (!load || no_allocate))) {
        return Lowered::kUndefined;  // STGP and the 64-bit LDPSW slots are not ARMv8.0
    }
    const bool writeback = !no_allocate && mode != 2;
    const bool postindex = mode == 1;
    const unsigned size = Vector ? opc + 2 : opc == 2 ? 3 : 2;
    const auto offset = static_cast<std::int64_t>(SignExtend(f('i'), 7) << size);
    const auto base = b.ReadXsp(f('n'));
    const auto address = Offset(b, base, postindex ? 0 : offset);
    if constexpr (Vector) {
        if (load) {
            const auto [low, high] = b.LoadPairV(address, 1u << size);
            // For the constrained-unpredictable Vt == Vt2 case, use the interpreter's order.
            b.WriteV(f('t'), low);
            b.WriteV(f('u'), high);
        } else {
            b.StorePairV(address, 1u << size, b.ReadV(f('t')), b.ReadV(f('u')));
        }
    } else if (load) {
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
Lowered LowerGeneralMemoryForm(B& b, Op op, std::uint32_t word, std::uint64_t pc) {
    switch (ClassifyGeneralMemory(op)) {
        case GeneralMemoryForm::kHint:
            return Lowered::kDone;
        case GeneralMemoryForm::kLiteral:
            return LoadLiteral<false>(b, op, word, pc);
        case GeneralMemoryForm::kImmediate:
            return MemoryImmediate<false>(b, op, word);
        case GeneralMemoryForm::kRegisterOffset:
            return MemoryRegisterOffset<false>(b, op, word);
        case GeneralMemoryForm::kPair:
            return MemoryPair<false>(b, op, word);
        case GeneralMemoryForm::kOther:
            return Lowered::kOther;
    }
    return Lowered::kOther;
}

// Full-register structure transfers access a single span before writeback.
template <class B>
Lowered MemoryStructures(B& b, std::uint32_t word) {
    const unsigned opcode = (word >> 12) & 15;
    // LD1/ST1 register lists are contiguous. Only LD2/ST2 and
    // LD4/ST4 need a lane permutation across registers.
    const bool contiguous = opcode == 7 || opcode == 10 || opcode == 6 || opcode == 2;
    unsigned count;
    switch (opcode) {
        case 7: count = 1; break;
        case 8: case 10: count = 2; break;
        case 6: count = 3; break;
        case 0: case 2: count = 4; break;
        default: return Lowered::kOther;
    }
    const bool q = ((word >> 30) & 1) != 0;
    const bool load = ((word >> 22) & 1) != 0;
    const unsigned size = (word >> 10) & 3;
    if (!contiguous && !q && size == 3) {
        return Lowered::kUndefined;
    }
    const unsigned bytes = q ? 16 : 8;
    const unsigned n = (word >> 5) & 31;
    const unsigned t = word & 31;
    const auto base = b.ReadXsp(n);
    auto values = load ? b.LoadVectors(base, bytes, count) : std::array<typename B::Vector, 4>{};
    if (!load) {
        for (unsigned i = 0; i < count; ++i) {
            values[i] = b.ReadV((t + i) & 31);
        }
    }
    std::array<typename B::Vector, 4> output{};
    if (contiguous) {
        output = values;
    } else if (count == 2) {
        output[0] = b.Call(BIWA_SEM(sem_vector_permute), load ? SEM_UZP1 : SEM_ZIP1, q, size, values[0], values[1]);
        output[1] = b.Call(BIWA_SEM(sem_vector_permute), load ? SEM_UZP2 : SEM_ZIP2, q, size, values[0], values[1]);
    } else {
        for (unsigned i = 0; i < count; ++i) {
            output[i] = b.Call(BIWA_SEM(sem_vector_structure4), load, q, size, i,
                               values[0], values[1], values[2], values[3]);
        }
    }
    if (load) {
        for (unsigned i = 0; i < count; ++i) {
            b.WriteV((t + i) & 31, output[i]);
        }
    } else {
        b.StoreVectors(base, bytes, count, output);
    }
    if ((word >> 23) & 1) {
        const unsigned m = (word >> 16) & 31;
        const auto increment = m == 31 ? b.Const(count * bytes) : b.ReadX(m);
        b.WriteXsp(n, b.Call(BIWA_SEM(sem_address), base, increment));
    }
    return Lowered::kDone;
}

template <class B>
Lowered MemoryLane(B& b, std::uint32_t word) {
    const unsigned q = (word >> 30) & 1;
    const unsigned s = (word >> 12) & 1;
    const unsigned encoded_size = (word >> 10) & 3;
    unsigned size = (word >> 14) & 3;
    unsigned lane = ((q << 3) | (s << 2) | encoded_size) >> size;
    if (size == 1 && (encoded_size & 1)) {
        return Lowered::kUndefined;
    }
    if (size == 2) {
        if ((encoded_size & 2) || (encoded_size == 1 && s)) {
            return Lowered::kUndefined;
        }
        if (encoded_size == 1) {
            size = 3;
            lane = q;
        }
    }
    const unsigned n = (word >> 5) & 31;
    const unsigned t = word & 31;
    const auto base = b.ReadXsp(n);
    const auto reg = b.ReadV(t);
    if ((word >> 22) & 1) {
        const auto loaded = b.Call(BIWA_SEM(sem_vector_extract), b.LoadV(base, 1u << size), size, 0u);
        b.WriteV(t, b.Call(BIWA_SEM(sem_vector_insert), reg, size, lane, loaded));
    } else {
        const auto value = b.Call(BIWA_SEM(sem_vector_extract), reg, size, lane);
        b.StoreV(base, 1u << size, b.Call(BIWA_SEM(sem_vector_halves), value, 0u));
    }
    if ((word >> 23) & 1) {
        const unsigned m = (word >> 16) & 31;
        const auto increment = m == 31 ? b.Const(1u << size) : b.ReadX(m);
        b.WriteXsp(n, b.Call(BIWA_SEM(sem_address), base, increment));
    }
    return Lowered::kDone;
}

template <class B>
void WriteVector(B& b, unsigned reg, bool q, const typename B::Vector& value) {
    b.WriteV(reg, q ? value : b.Call(BIWA_SEM(sem_vector_low64), value));
}

// LD1R–LD4R read one element per destination and broadcast it across that register.
template <class B>
Lowered MemoryReplicate(B& b, std::uint32_t word) {
    const bool q = ((word >> 30) & 1) != 0;
    const unsigned count = (((word >> 12) & 2) | ((word >> 21) & 1)) + 1;
    const unsigned size = (word >> 10) & 3;
    const unsigned bytes = 1u << size;
    const unsigned n = (word >> 5) & 31;
    const unsigned t = word & 31;
    const auto base = b.ReadXsp(n);
    const auto values = b.LoadVectors(base, bytes, count);
    for (unsigned i = 0; i < count; ++i) {
        const auto element = b.Call(BIWA_SEM(sem_vector_extract), values[i], size, 0u);
        WriteVector(b, (t + i) & 31, q, b.Call(BIWA_SEM(sem_vector_dup), element, size));
    }
    if ((word >> 23) & 1) {
        const unsigned m = (word >> 16) & 31;
        const auto increment = m == 31 ? b.Const(count * bytes) : b.ReadX(m);
        b.WriteXsp(n, b.Call(BIWA_SEM(sem_address), base, increment));
    }
    return Lowered::kDone;
}

template <class B>
Lowered LowerVectorMemoryForm(B& b, Op op, std::uint32_t word, std::uint64_t pc) {
    switch (ClassifyVectorMemory(op)) {
        case VectorMemoryForm::kLiteral:
            return LoadLiteral<true>(b, op, word, pc);
        case VectorMemoryForm::kImmediate:
            return MemoryImmediate<true>(b, op, word);
        case VectorMemoryForm::kRegisterOffset:
            return MemoryRegisterOffset<true>(b, op, word);
        case VectorMemoryForm::kPair:
            return MemoryPair<true>(b, op, word);
        case VectorMemoryForm::kStructures:
            return MemoryStructures(b, word);
        case VectorMemoryForm::kLane:
            return MemoryLane(b, word);
        case VectorMemoryForm::kReplicate:
            return MemoryReplicate(b, word);
        case VectorMemoryForm::kOther:
            return Lowered::kOther;
    }
    return Lowered::kOther;
}

template <class B>
Lowered SystemRegister(B& b, Op op, std::uint32_t word) {
    constexpr auto writable = SystemRegisterEncoding(3, 3, 13, 0, 2);
    constexpr auto read_only = SystemRegisterEncoding(3, 3, 13, 0, 3);
    constexpr auto ctr = SystemRegisterEncoding(3, 3, 0, 0, 1);
    constexpr auto dczid = SystemRegisterEncoding(3, 3, 0, 0, 7);
    const auto system_reg = (word >> 5) & 0x7fff;
    const auto general_reg = word & 31;
    if (op == Op::MRS && (system_reg == ctr || system_reg == dczid)) {
        b.WriteX(general_reg, b.Const(system_reg == ctr ? SEM_CTR_EL0 : SEM_DCZID_EL0));
        return Lowered::kDone;
    }
    if (system_reg != writable && system_reg != read_only) {
        return Lowered::kOther;
    }

    if (op == Op::MRS) {
        b.WriteX(general_reg, b.ReadThreadPointer(system_reg == read_only));
    } else if (system_reg == writable) {
        b.WriteThreadPointer(b.ReadX(general_reg));
    } else {
        return Lowered::kUndefined;
    }
    return Lowered::kDone;
}

inline std::optional<unsigned> FpBinaryKind(Op op) {
    switch (op) {
        case Op::FADDP_vec_2:
        case Op::FADD_float:
        case Op::FADD_2: return SEM_VF_ADD;
        case Op::FSUB_float:
        case Op::FSUB_2: return SEM_VF_SUB;
        case Op::FABD_2:
        case Op::FABD_4: return SEM_VF_ABD;
        case Op::FMUL_float:
        case Op::FNMUL_float:
        case Op::FMUL_vec_2: return SEM_VF_MUL;
        case Op::FDIV_float:
        case Op::FDIV_2: return SEM_VF_DIV;
        case Op::FMAXP_vec_2:
        case Op::FMAX_float:
        case Op::FMAX_2: return SEM_VF_MAX;
        case Op::FMINP_vec_2:
        case Op::FMIN_float:
        case Op::FMIN_2: return SEM_VF_MIN;
        case Op::FMAXNMP_vec_2:
        case Op::FMAXNM_float:
        case Op::FMAXNM_2: return SEM_VF_MAXNM;
        case Op::FMINNMP_vec_2:
        case Op::FMINNM_float:
        case Op::FMINNM_2: return SEM_VF_MINNM;
        case Op::FCMEQ_reg_2:
        case Op::FCMEQ_reg_4:
        case Op::FCMEQ_zero_2:
        case Op::FCMEQ_zero_4: return SEM_VF_CMEQ;
        case Op::FCMGE_reg_2:
        case Op::FCMGE_reg_4:
        case Op::FCMGE_zero_2:
        case Op::FCMGE_zero_4:
        case Op::FCMLE_2:
        case Op::FCMLE_4: return SEM_VF_CMGE;
        case Op::FCMGT_reg_2:
        case Op::FCMGT_reg_4:
        case Op::FCMGT_zero_2:
        case Op::FCMGT_zero_4:
        case Op::FCMLT_2:
        case Op::FCMLT_4: return SEM_VF_CMGT;
        default: return std::nullopt;
    }
}

template <class B>
Lowered LowerFpRegisterForm(B& b, Op op, std::uint32_t word) {
    const unsigned d = word & 31;
    if (op == Op::MRS || op == Op::MSR_reg) {
        constexpr auto fpcr = SystemRegisterEncoding(3, 3, 4, 4, 0);
        constexpr auto fpsr = SystemRegisterEncoding(3, 3, 4, 4, 1);
        const auto reg = (word >> 5) & 0x7fff;
        if (reg != fpcr && reg != fpsr) {
            return Lowered::kOther;
        }
        if (op == Op::MRS) {
            b.WriteX(d, b.ReadFpRegister(reg == fpsr));
        } else {
            b.WriteFpRegister(reg == fpsr, b.ReadX(d));
        }
        return Lowered::kDone;
    }
    const unsigned n = (word >> 5) & 31;
    const unsigned type = (word >> 22) & 3;
    const bool dbl = (type & 1) != 0;
    const bool q = ((word >> 30) & 1) != 0;
    if (op == Op::FMOV_float || op == Op::FMOV_float_imm || op == Op::FABS_float || op == Op::FNEG_float) {
        if (type > 1) {
            return Lowered::kUndefined;
        }
        auto value = op == Op::FMOV_float_imm
            ? b.Call(BIWA_SEM(sem_fp_expand_imm), dbl, (word >> 13) & 0xff)
            : b.Call(BIWA_SEM(sem_vector_extract), b.ReadV(n), dbl ? 3u : 2u, 0u);
        if (op == Op::FABS_float || op == Op::FNEG_float) {
            const auto sign = b.Call(BIWA_SEM(sem_fp_sign_bit), dbl);
            value = b.Call(BIWA_SEM(sem_logical), dbl, op == Op::FNEG_float ? 2u : 0u,
                           op == Op::FABS_float, value, sign);
        }
        b.WriteV(d, b.Call(BIWA_SEM(sem_vector_halves), value, 0u));
        return Lowered::kDone;
    }
    if (op == Op::SCVTF_int_2 || op == Op::UCVTF_int_2) {
        const auto input = b.Call(BIWA_SEM(sem_vector_extract), b.ReadV(n), dbl ? 3u : 2u, 0u);
        b.WriteV(d, b.FpCall(BIWA_SEM(biwa_fp_from_integer_exact), biwa_fp_from_integer_exact, dbl, input,
                            dbl ? 64u : 32u, op == Op::UCVTF_int_2));
        return Lowered::kDone;
    }
    if (op == Op::FCVTZS_int_2 || op == Op::FCVTZU_int_2) {
        const auto value = b.FpCall(BIWA_SEM(biwa_fp_to_integer_exact), biwa_fp_to_integer_exact, dbl, b.ReadV(n),
                                    SEM_ROUND_ZERO, dbl ? 64u : 32u, op == Op::FCVTZU_int_2, 0u);
        b.WriteV(d, b.Call(BIWA_SEM(sem_vector_halves), value, 0u));
        return Lowered::kDone;
    }
    if (op == Op::SCVTF_float_int || op == Op::UCVTF_float_int) {
        if (type > 1) {
            return Lowered::kUndefined;
        }
        b.WriteV(d, b.FpCall(BIWA_SEM(biwa_fp_from_integer_exact), biwa_fp_from_integer_exact, dbl, b.ReadX(n),
                            (word >> 31) ? 64u : 32u, op == Op::UCVTF_float_int));
        return Lowered::kDone;
    }
    switch (op) {
        case Op::FCVTNS_float:
        case Op::FCVTNU_float:
        case Op::FCVTAS_float:
        case Op::FCVTAU_float:
        case Op::FCVTPS_float:
        case Op::FCVTPU_float:
        case Op::FCVTMS_float:
        case Op::FCVTMU_float:
        case Op::FCVTZS_float_int:
        case Op::FCVTZU_float_int:
        case Op::FCVTZS_float_fix:
        case Op::FCVTZU_float_fix: {
            const unsigned bits = (word >> 31) ? 64u : 32u;
            const bool fixed = op == Op::FCVTZS_float_fix || op == Op::FCVTZU_float_fix;
            const unsigned fractional_bits = fixed ? 64 - ((word >> 10) & 63u) : 0;
            if (type > 1 || fractional_bits > bits) {
                return Lowered::kUndefined;
            }
            const unsigned rounding = (word & (1u << 18)) ? SEM_ROUND_AWAY : (word >> 19) & 3;
            const auto value = b.FpCall(BIWA_SEM(biwa_fp_to_integer_exact), biwa_fp_to_integer_exact, dbl, b.ReadV(n),
                                        rounding, bits, ((word >> 16) & 1) != 0, fractional_bits);
            if (d == 31) {
                b.Discard(value);
            } else {
                b.WriteX(d, value);
            }
            return Lowered::kDone;
        }
        default:
            break;
    }
    if (op == Op::FCVT_float) {
        const unsigned to = (word >> 15) & 3;
        if (type == to || type == 2 || to == 2) {
            return Lowered::kUndefined;
        }
        b.WriteV(d, b.FpCall(BIWA_SEM(biwa_fp_convert_fast), biwa_fp_convert_exact,
                            type == 3 ? 1u : type + 2, to == 3 ? 1u : to + 2, 1u, b.ReadV(n)));
        return Lowered::kDone;
    }
    if (op == Op::FCVTN) {
        const auto low = b.FpCall(BIWA_SEM(biwa_fp_convert_fast), biwa_fp_convert_exact,
                                  dbl ? 3u : 2u, dbl ? 2u : 1u, dbl ? 2u : 4u, b.ReadV(n));
        if (q) {
            b.WriteV(d, b.Call(BIWA_SEM(sem_vector_halves), b.Call(BIWA_SEM(sem_vector_extract), b.ReadV(d), 3u, 0u),
                                b.Call(BIWA_SEM(sem_vector_extract), low, 3u, 0u)));
        } else {
            b.WriteV(d, low);
        }
        return Lowered::kDone;
    }
    const auto zero = [&] { return b.Call(BIWA_SEM(sem_vector_halves), 0u, 0u); };
    if (op == Op::FNEG_2 || op == Op::FABS_2) {
        if (dbl && !q) {
            return Lowered::kUndefined;
        }
        const auto sign = b.Call(BIWA_SEM(sem_fp_sign_bit), dbl);
        const auto mask = b.Call(BIWA_SEM(sem_vector_dup), sign, dbl ? 3u : 2u);
        const auto result = b.Call(BIWA_SEM(sem_vector_logic), op == Op::FNEG_2 ? SEM_VEOR : SEM_VBIC,
                                   b.ReadV(n), mask, zero());
        b.WriteV(d, q ? result : b.Call(BIWA_SEM(sem_vector_low64), result));
        return Lowered::kDone;
    }
    const unsigned m = (word >> 16) & 31;
    switch (op) {
        case Op::FRINTN_float:
        case Op::FRINTP_float:
        case Op::FRINTM_float:
        case Op::FRINTZ_float:
        case Op::FRINTA_float:
        case Op::FRINTI_float:
        case Op::FRINTX_float: {
            if (type > 1) {
                return Lowered::kUndefined;
            }
            const unsigned mode = (word >> 15) & 7;
            // The encodings 0–4 match SEM_ROUND_*; 6 and 7 read FPCR.
            b.WriteV(d, b.FpCall(BIWA_SEM(biwa_fp_round_exact), biwa_fp_round_exact, dbl,
                                mode, mode >= 6, op == Op::FRINTX_float, b.ReadV(n)));
            return Lowered::kDone;
        }
        case Op::FRINTN_2:
        case Op::FRINTP_2:
        case Op::FRINTM_2:
        case Op::FRINTZ_2:
        case Op::FRINTA_2:
        case Op::FRINTI_2:
        case Op::FRINTX_2: {
            if (dbl && !q) {
                return Lowered::kUndefined;
            }
            const unsigned mode = op == Op::FRINTP_2   ? SEM_ROUND_UP
                                  : op == Op::FRINTM_2 ? SEM_ROUND_DOWN
                                  : op == Op::FRINTZ_2 ? SEM_ROUND_ZERO
                                  : op == Op::FRINTA_2 ? SEM_ROUND_AWAY
                                                       : SEM_ROUND_NEAREST;
            const bool current = op == Op::FRINTI_2 || op == Op::FRINTX_2;
            b.WriteV(d, b.FpCall(BIWA_SEM(biwa_fp_vector_round_exact), biwa_fp_vector_round_exact,
                                dbl, !dbl && q ? 4u : 2u, mode, current, op == Op::FRINTX_2, b.ReadV(n)));
            return Lowered::kDone;
        }
        default:
            break;
    }
    if (op == Op::FSQRT_float) {
        if (type > 1) {
            return Lowered::kUndefined;
        }
        b.WriteV(d, b.FpCall(BIWA_SEM(biwa_fp_sqrt_exact), biwa_fp_sqrt_exact, dbl, b.ReadV(n)));
        return Lowered::kDone;
    }
    if (op == Op::FCSEL_float) {
        if (type > 1) {
            return Lowered::kUndefined;
        }
        const auto condition = b.Call(BIWA_SEM(sem_condition_holds), b.ReadFlags(), (word >> 12) & 15);
        const auto scalar = [&](unsigned r) {
            return b.Call(BIWA_SEM(sem_vector_extract), b.ReadV(r), dbl ? 3u : 2u, 0u);
        };
        const auto selected = b.Select(condition, [&] { return scalar(n); }, scalar(m));
        b.WriteV(d, b.Call(BIWA_SEM(sem_vector_halves), selected, 0u));
        return Lowered::kDone;
    }
    if (op == Op::FMADD_float || op == Op::FMSUB_float || op == Op::FNMADD_float || op == Op::FNMSUB_float) {
        if (type > 1) {
            return Lowered::kUndefined;
        }
        const bool negate_product = op == Op::FMSUB_float || op == Op::FNMADD_float;
        const bool negate_addend = op == Op::FNMADD_float || op == Op::FNMSUB_float;
        b.WriteV(d, b.FpCall(BIWA_SEM(biwa_fp_fma_exact), biwa_fp_fma_exact, dbl, negate_product, negate_addend,
                            b.ReadV(n), b.ReadV(m), b.ReadV((word >> 10) & 31)));
        return Lowered::kDone;
    }
    if (op == Op::FCMP_float || op == Op::FCMPE_float) {
        if (type > 1) {
            return Lowered::kUndefined;
        }
        const auto rhs = (word & 8) != 0 ? zero() : b.ReadV(m);
        b.WriteFlags(b.FpCall(BIWA_SEM(biwa_fp_compare_fast), biwa_fp_compare_exact, dbl, op == Op::FCMPE_float,
                              b.ReadV(n), rhs));
        return Lowered::kDone;
    }
    if (op == Op::FCCMP_float || op == Op::FCCMPE_float) {
        if (type > 1) {
            return Lowered::kUndefined;
        }
        const auto condition = b.Call(BIWA_SEM(sem_condition_holds), b.ReadFlags(), (word >> 12) & 15);
        const auto compare = [&] {
            return b.FpCall(BIWA_SEM(biwa_fp_compare_fast), biwa_fp_compare_exact, dbl, op == Op::FCCMPE_float,
                            b.ReadV(n), b.ReadV(m));
        };
        // A failed predicate writes the immediate NZCV without evaluating either FP operand.
        b.WriteFlags(b.Select(condition, compare, b.Const((word & 15) << 28)));
        return Lowered::kDone;
    }
    switch (op) {
        case Op::FMLA_elt_2:
        case Op::FMLA_elt_4:
        case Op::FMLS_elt_2:
        case Op::FMLS_elt_4:
        case Op::FMUL_elt_2:
        case Op::FMUL_elt_4:
        case Op::FMULX_elt_2:
        case Op::FMULX_elt_4: {
            const bool scalar = (word & (1u << 28)) != 0;
            const unsigned h = (word >> 11) & 1;
            const unsigned l = (word >> 21) & 1;
            if (dbl && (l || (!scalar && !q))) {
                return Lowered::kUndefined;
            }
            const unsigned size = dbl ? 3 : 2;
            const unsigned lanes = scalar ? 1 : dbl || !q ? 2 : 4;
            const unsigned index = dbl ? h : (h << 1) | l;
            const auto a = b.ReadV(n);
            const auto element = b.Call(BIWA_SEM(sem_vector_extract), b.ReadV(m), size, index);
            const auto broadcast = b.Call(BIWA_SEM(sem_vector_dup), element, size);
            if (op == Op::FMUL_elt_2 || op == Op::FMUL_elt_4) {
                b.WriteV(d, b.FpCall(BIWA_SEM(biwa_fp_binary_fast), biwa_fp_binary_exact, SEM_VF_MUL,
                                    dbl, lanes, a, broadcast));
            } else if (op == Op::FMULX_elt_2 || op == Op::FMULX_elt_4) {
                b.WriteV(d, b.FpCall(BIWA_SEM(biwa_fp_binary_exact), biwa_fp_binary_exact, SEM_VF_MULX,
                                    dbl, lanes, a, broadcast));
            } else {
                const bool subtract = op == Op::FMLS_elt_2 || op == Op::FMLS_elt_4;
                b.WriteV(d, b.FpCall(BIWA_SEM(biwa_fp_accumulate_exact), biwa_fp_accumulate_exact,
                                    dbl, lanes, subtract, a, broadcast, b.ReadV(d)));
            }
            return Lowered::kDone;
        }
        default:
            break;
    }
    switch (op) {
        case Op::FSQRT_2:
        case Op::FRECPE_2:
        case Op::FRECPE_4:
        case Op::FRSQRTE_2:
        case Op::FRSQRTE_4: {
            const bool scalar = op == Op::FRECPE_2 || op == Op::FRSQRTE_2;
            if (!scalar && dbl && !q) {
                return Lowered::kUndefined;
            }
            const unsigned lanes = scalar ? 1 : dbl || !q ? 2 : 4;
            const unsigned kind = op == Op::FSQRT_2 ? SEM_VF1_SQRT
                                : op == Op::FRECPE_2 || op == Op::FRECPE_4 ? SEM_VF1_RECPE : SEM_VF1_RSQRTE;
            b.WriteV(d, b.FpCall(BIWA_SEM(biwa_fp_unary_exact), biwa_fp_unary_exact, kind, dbl, lanes, b.ReadV(n)));
            return Lowered::kDone;
        }
        default:
            break;
    }
    switch (op) {
        case Op::FMLA_vec_2:
        case Op::FMLS_vec_2:
        case Op::FADDP_vec_2:
        case Op::FMINP_vec_2:
        case Op::FMAXP_vec_2:
        case Op::FMINNMP_vec_2:
        case Op::FMAXNMP_vec_2:
        case Op::FRECPS_2:
        case Op::FRECPS_4:
        case Op::FRSQRTS_2:
        case Op::FRSQRTS_4: {
            const bool scalar = op == Op::FRECPS_2 || op == Op::FRSQRTS_2;
            if (!scalar && dbl && !q) {
                return Lowered::kUndefined;
            }
            const unsigned lanes = scalar ? 1 : dbl || !q ? 2 : 4;
            const auto a = b.ReadV(n);
            const auto c = b.ReadV(m);
            if (op == Op::FMLA_vec_2 || op == Op::FMLS_vec_2) {
                b.WriteV(d, b.FpCall(BIWA_SEM(biwa_fp_accumulate_exact), biwa_fp_accumulate_exact,
                                    dbl, lanes, op == Op::FMLS_vec_2, a, c, b.ReadV(d)));
            } else if (const auto pair = FpBinaryKind(op)) {
                // Take the even and odd lanes of Vn:Vm before writing Vd,
                // which may alias either input. Keep MIN and MINNM distinct.
                const auto lo = b.Call(BIWA_SEM(sem_vector_permute), SEM_UZP1, q, dbl ? 3u : 2u, a, c);
                const auto hi = b.Call(BIWA_SEM(sem_vector_permute), SEM_UZP2, q, dbl ? 3u : 2u, a, c);
                b.WriteV(d, b.FpCall(BIWA_SEM(biwa_fp_binary_fast), biwa_fp_binary_exact, *pair, dbl, lanes, lo, hi));
            } else {
                const unsigned kind = op == Op::FRECPS_2 || op == Op::FRECPS_4 ? SEM_VF_RECPS : SEM_VF_RSQRTS;
                b.WriteV(d, b.FpCall(BIWA_SEM(biwa_fp_binary_exact), biwa_fp_binary_exact, kind, dbl, lanes, a, c));
            }
            return Lowered::kDone;
        }
        default:
            break;
    }
    const auto kind = FpBinaryKind(op);
    if (!kind) {
        return Lowered::kOther;
    }
    const bool scalar_fp = (word >> 24) == 0x1e;
    const bool scalar = scalar_fp || (word >> 28) == 5 || (word >> 28) == 7;
    if ((scalar_fp && type > 1) || (!scalar && dbl && !q)) {
        return Lowered::kUndefined;
    }
    const bool reverse = op == Op::FCMLE_2 || op == Op::FCMLE_4 || op == Op::FCMLT_2 || op == Op::FCMLT_4;
    const bool against_zero = reverse || op == Op::FCMEQ_zero_2 || op == Op::FCMEQ_zero_4 ||
        op == Op::FCMGT_zero_2 || op == Op::FCMGT_zero_4 || op == Op::FCMGE_zero_2 || op == Op::FCMGE_zero_4;
    const auto value = b.ReadV(n);
    const auto rhs = against_zero ? zero() : b.ReadV(m);
    const unsigned lanes = scalar ? 1 : dbl || !q ? 2 : 4;
    auto result = b.FpCall(BIWA_SEM(biwa_fp_binary_fast), biwa_fp_binary_exact, *kind, dbl, lanes,
                          reverse ? rhs : value, reverse ? value : rhs);
    if (op == Op::FNMUL_float) {
        const auto product = b.Call(BIWA_SEM(sem_vector_extract), result, dbl ? 3u : 2u, 0u);
        const auto sign = b.Call(BIWA_SEM(sem_fp_sign_bit), dbl);
        const auto negated = b.Call(BIWA_SEM(sem_logical), dbl, 2u, false, product, sign);
        result = b.Call(BIWA_SEM(sem_vector_halves), negated, 0u);
    }
    b.WriteV(d, result);
    return Lowered::kDone;
}

template <class B>
Lowered VectorCopy(B& b, Op op, std::uint32_t word) {
    const unsigned imm5 = (word >> 16) & 31;
    if ((imm5 & 15) == 0) {
        return Lowered::kUndefined;
    }
    const auto size = static_cast<unsigned>(std::countr_zero(imm5));
    const unsigned lane = imm5 >> (size + 1);
    const bool q = ((word >> 30) & 1) != 0;
    const unsigned n = (word >> 5) & 31;
    const unsigned d = word & 31;

    switch (op) {
        case Op::DUP_elt_1:
            b.WriteV(d, b.Call(BIWA_SEM(sem_vector_halves),
                                b.Call(BIWA_SEM(sem_vector_extract), b.ReadV(n), size, lane), 0u));
            break;
        case Op::DUP_elt_2:
        case Op::DUP_gen: {
            if (size == 3 && !q) {
                return Lowered::kUndefined;
            }
            const auto source = op == Op::DUP_gen ? b.ReadX(n)
                                                 : b.Call(BIWA_SEM(sem_vector_extract), b.ReadV(n), size, lane);
            WriteVector(b, d, q, b.Call(BIWA_SEM(sem_vector_dup), source, size));
            break;
        }
        case Op::SMOV:
        case Op::UMOV: {
            const bool sign = op == Op::SMOV;
            if (sign ? size > (q ? 2u : 1u) : q ? size != 3 : size == 3) {
                return Lowered::kUndefined;
            }
            const auto element = b.Call(BIWA_SEM(sem_vector_extract), b.ReadV(n), size, lane);
            const auto value = sign ? b.Call(BIWA_SEM(sem_sign_extend), element, 8u << size) : element;
            b.WriteX(d, b.Call(BIWA_SEM(sem_width), q, value));
            break;
        }
        case Op::INS_gen:
        case Op::INS_elt: {
            const unsigned from = ((word >> 11) & 15) >> size;
            const auto value = op == Op::INS_gen ? b.ReadX(n)
                                                : b.Call(BIWA_SEM(sem_vector_extract), b.ReadV(n), size, from);
            b.WriteV(d, b.Call(BIWA_SEM(sem_vector_insert), b.ReadV(d), size, lane, value));
            break;
        }
        default:
            return Lowered::kOther;
    }
    return Lowered::kDone;
}

template <class B>
Lowered VectorImmediate(B& b, std::uint32_t word) {
    const unsigned o = (word >> 29) & 1;
    const unsigned cmode = (word >> 12) & 15;
    const bool q = ((word >> 30) & 1) != 0;
    const unsigned d = word & 31;
    if (cmode == 15 && o != 0 && !q) {
        return Lowered::kUndefined;
    }
    const unsigned imm8 = (((word >> 16) & 7) << 5) | ((word >> 5) & 31);
    const bool logical = (cmode & 1) != 0 && cmode < 12;
    const auto bits = sem_simd_expand_imm(o, cmode, imm8);
    const auto pattern = !logical && o != 0 && cmode < 14 ? ~bits : bits;
    const auto expanded = b.Call(BIWA_SEM(sem_vector_halves), pattern, pattern);
    if (logical) {
        const auto zero = b.Call(BIWA_SEM(sem_vector_halves), 0u, 0u);
        WriteVector(b, d, q,
                    b.Call(BIWA_SEM(sem_vector_logic), o == 0 ? SEM_VORR : SEM_VBIC, b.ReadV(d), expanded, zero));
    } else {
        WriteVector(b, d, q, expanded);
    }
    return Lowered::kDone;
}

template <class B>
Lowered FpMoveGeneral(B& b, std::uint32_t word) {
    const bool sf = (word >> 31) != 0;
    const unsigned type = (word >> 22) & 3;
    const unsigned rmode = (word >> 19) & 3;
    const bool to_vector = ((word >> 16) & 1) != 0;
    const bool single = !sf && type == 0 && rmode == 0;
    const bool dbl = sf && type == 1 && rmode == 0;
    const bool upper = sf && type == 2 && rmode == 1;
    if (!single && !dbl && !upper) {
        return Lowered::kUndefined;
    }
    const unsigned n = (word >> 5) & 31;
    const unsigned d = word & 31;
    if (!to_vector) {
        b.WriteX(d, b.Call(BIWA_SEM(sem_vector_extract), b.ReadV(n), single ? 2u : 3u, upper ? 1u : 0u));
    } else if (upper) {
        b.WriteV(d, b.Call(BIWA_SEM(sem_vector_insert), b.ReadV(d), 3u, 1u, b.ReadX(n)));
    } else {
        b.WriteV(d, b.Call(BIWA_SEM(sem_vector_halves), b.Call(BIWA_SEM(sem_width), sf, b.ReadX(n)), 0u));
    }
    return Lowered::kDone;
}

template <class B>
Lowered LowerVectorRegisterForm(B& b, Op op, std::uint32_t word) {
    const bool q = ((word >> 30) & 1) != 0;
    const unsigned d = word & 31;
    const unsigned n = (word >> 5) & 31;
    switch (op) {
        case Op::DUP_elt_1:
        case Op::DUP_elt_2:
        case Op::DUP_gen:
        case Op::UMOV:
        case Op::SMOV:
        case Op::INS_gen:
        case Op::INS_elt:
            return VectorCopy(b, op, word);
        case Op::MOVI:
        case Op::FMOV_2:
            return VectorImmediate(b, word);
        case Op::FMOV_float_gen:
            return FpMoveGeneral(b, word);
        case Op::CMGE_zero_1:
            if (((word >> 22) & 3) != 3) {
                return Lowered::kUndefined;
            }
            b.WriteV(d, b.Call(BIWA_SEM(sem_vector_cmge_zero_d), b.ReadV(n)));
            return Lowered::kDone;
        case Op::EXT: {
            const unsigned index = (word >> 11) & 15;
            if (!q && index >= 8) {
                return Lowered::kUndefined;
            }
            b.WriteV(d, b.Call(BIWA_SEM(sem_vector_ext), q, index, b.ReadV(n), b.ReadV((word >> 16) & 31)));
            return Lowered::kDone;
        }
        case Op::TBL:
        case Op::TBX: {
            const auto count = ((word >> 13) & 3) + 1;
            const auto zero = b.Call(BIWA_SEM(sem_vector_halves), 0u, 0u);
            const auto table = [&](unsigned i) { return i < count ? b.ReadV((n + i) & 31) : zero; };
            b.WriteV(d, b.Call(BIWA_SEM(sem_vector_table), q, count, b.ReadV((word >> 16) & 31),
                               op == Op::TBX ? b.ReadV(d) : zero, table(0), table(1), table(2), table(3)));
            return Lowered::kDone;
        }
        case Op::UZP1:
        case Op::UZP2:
        case Op::TRN1:
        case Op::TRN2:
        case Op::ZIP1:
        case Op::ZIP2: {
            const unsigned size = (word >> 22) & 3;
            if (!q && size == 3) {
                return Lowered::kUndefined;
            }
            const unsigned kind = op == Op::UZP1 ? SEM_UZP1 : op == Op::UZP2 ? SEM_UZP2
                                : op == Op::TRN1 ? SEM_TRN1 : op == Op::TRN2 ? SEM_TRN2
                                : op == Op::ZIP1 ? SEM_ZIP1 : SEM_ZIP2;
            b.WriteV(d, b.Call(BIWA_SEM(sem_vector_permute), kind, q, size, b.ReadV(n), b.ReadV((word >> 16) & 31)));
            return Lowered::kDone;
        }
        case Op::ADD_vector: {
            const auto size = (word >> 22) & 3;
            if (!q && size == 3) {
                return Lowered::kUndefined;
            }
            WriteVector(b, d, q,
                        b.Call(BIWA_SEM(sem_vector_add), b.ReadV(n), b.ReadV((word >> 16) & 31), size));
            return Lowered::kDone;
        }
        case Op::REV16_asimd:
        case Op::REV32_asimd:
        case Op::REV64_asimd: {
            const unsigned size = (word >> 22) & 3;
            const unsigned container = op == Op::REV16_asimd ? 1 : op == Op::REV32_asimd ? 2 : 3;
            if (size >= container) {
                return Lowered::kUndefined;
            }
            const auto result = b.Call(BIWA_SEM(sem_vector_reverse), b.ReadV(n), size, 1u << (container - size));
            WriteVector(b, d, q, result);
            return Lowered::kDone;
        }
        case Op::CMLT_2:
        case Op::CMGE_zero_2:
        case Op::CMLE_2:
        case Op::CMGT_zero_2: {
            const auto size = (word >> 22) & 3;
            if (!q && size == 3) return Lowered::kUndefined;
            // An unsigned lane at or above its sign bit is negative. Build a
            // full mask per lane before clearing the upper half of a D result.
            const auto value = b.ReadV(n);
            const auto sign = b.Const(UINT64_C(1) << ((8u << size) - 1));
            const auto threshold = b.Call(BIWA_SEM(sem_vector_dup), sign, size);
            auto mask = b.Call(BIWA_SEM(sem_vector_cmhs), value, threshold, size);
            if (op == Op::CMLE_2 || op == Op::CMGT_zero_2) {
                const auto zero = b.Call(BIWA_SEM(sem_vector_halves), 0u, 0u);
                const auto equal = b.Call(BIWA_SEM(sem_vector_cmeq), value, zero, size);
                mask = b.Call(BIWA_SEM(sem_vector_logic), SEM_VORR, mask, equal, zero);
            }
            if (op == Op::CMGE_zero_2 || op == Op::CMGT_zero_2)
                mask = b.Call(BIWA_SEM(sem_vector_not), mask);
            WriteVector(b, d, q, mask);
            return Lowered::kDone;
        }
        case Op::CMHI_2:
        case Op::CMHS_2:
        case Op::CMGT_reg_2:
        case Op::CMGE_reg_2: {
            const auto size = (word >> 22) & 3;
            if (!q && size == 3) return Lowered::kUndefined;
            auto left = b.ReadV(n);
            auto right = b.ReadV((word >> 16) & 31);
            if (op == Op::CMGT_reg_2 || op == Op::CMGE_reg_2) {
                // Bias signed lanes into unsigned order by flipping each sign bit.
                const auto sign = b.Const(UINT64_C(1) << ((8u << size) - 1));
                const auto bias = b.Call(BIWA_SEM(sem_vector_dup), sign, size);
                const auto zero = b.Call(BIWA_SEM(sem_vector_halves), 0u, 0u);
                left = b.Call(BIWA_SEM(sem_vector_logic), SEM_VEOR, left, bias, zero);
                right = b.Call(BIWA_SEM(sem_vector_logic), SEM_VEOR, right, bias, zero);
            }
            // Strict greater-than is the complement of reversed greater-or-equal.
            const bool strict = op == Op::CMHI_2 || op == Op::CMGT_reg_2;
            auto mask = b.Call(BIWA_SEM(sem_vector_cmhs), strict ? right : left, strict ? left : right, size);
            if (strict) mask = b.Call(BIWA_SEM(sem_vector_not), mask);
            WriteVector(b, d, q, mask);
            return Lowered::kDone;
        }
        case Op::CMEQ_reg_2:
        case Op::CMEQ_zero_2: {
            const auto size = (word >> 22) & 3;
            if (!q && size == 3) {
                return Lowered::kUndefined;
            }
            const auto right = op == Op::CMEQ_zero_2 ? b.Call(BIWA_SEM(sem_vector_halves), 0u, 0u)
                                                     : b.ReadV((word >> 16) & 31);
            const auto result = b.Call(BIWA_SEM(sem_vector_cmeq), b.ReadV(n), right, size);
            WriteVector(b, d, q, result);
            return Lowered::kDone;
        }
        case Op::ADDV:
        case Op::SMAXV:
        case Op::UMAXV:
        case Op::SMINV:
        case Op::UMINV: {
            const auto size = (word >> 22) & 3;
            if (size == 3 || (size == 2 && !q)) {
                return Lowered::kUndefined;
            }
            const unsigned kind = op == Op::ADDV ? SEM_ADDV : op == Op::SMAXV ? SEM_SMAXV :
                                  op == Op::UMAXV ? SEM_UMAXV : op == Op::SMINV ? SEM_SMINV : SEM_UMINV;
            b.WriteV(d, b.Call(BIWA_SEM(sem_vector_reduce), b.ReadV(n), kind, size, q));
            return Lowered::kDone;
        }
        case Op::ADDP_vec:
        case Op::UMAXP:
        case Op::UMINP: {
            const auto size = (word >> 22) & 3;
            if (size == 3 && (!q || op != Op::ADDP_vec)) {
                return Lowered::kUndefined;
            }
            const unsigned kind = op == Op::ADDP_vec ? SEM_ADDV : op == Op::UMAXP ? SEM_UMAXV : SEM_UMINV;
            WriteVector(b, d, q, b.Call(BIWA_SEM(sem_vector_pairwise), b.ReadV(n), b.ReadV((word >> 16) & 31),
                                        size, q, kind));
            return Lowered::kDone;
        }
        case Op::SHLL:
        case Op::SSHLL:
        case Op::USHLL: {
            const auto immediate = (word >> 16) & 127;
            const bool fixed = op == Op::SHLL;
            const unsigned size = fixed ? (word >> 22) & 3 : immediate < 16 ? 0 : immediate < 32 ? 1 : 2;
            if (size == 3 || (!fixed && (immediate < 8 || immediate >= 64))) {
                return Lowered::kUndefined;
            }
            const unsigned bits = 8u << size;
            const unsigned shift = fixed ? bits : immediate - bits;
            // Q selects the source half. Both forms overwrite all 128 destination bits.
            b.WriteV(d, b.Call(BIWA_SEM(sem_vector_shll), b.ReadV(n), size, shift, q, op == Op::SSHLL));
            return Lowered::kDone;
        }
        case Op::SHL_1:
        case Op::SHL_2:
        case Op::SSHR_1:
        case Op::SSHR_2:
        case Op::USHR_1:
        case Op::USHR_2: {
            const auto immediate = (word >> 16) & 127;
            const unsigned size = immediate < 16 ? 0 : immediate < 32 ? 1 : immediate < 64 ? 2 : 3;
            const bool scalar = op == Op::SHL_1 || op == Op::SSHR_1 || op == Op::USHR_1;
            if (immediate < 8 || (scalar && size != 3) || (!q && size == 3)) {
                return Lowered::kUndefined;
            }
            const unsigned bits = 8u << size;
            const unsigned kind = op == Op::SHL_1 || op == Op::SHL_2 ? SEM_VSHL :
                                  op == Op::SSHR_1 || op == Op::SSHR_2 ? SEM_VSSHR : SEM_VUSHR;
            const unsigned shift = kind == SEM_VSHL ? immediate - bits : 2 * bits - immediate;
            WriteVector(b, d, q && !scalar, b.Call(BIWA_SEM(sem_vector_shift), b.ReadV(n), size, shift, kind));
            return Lowered::kDone;
        }
        case Op::SHRN:
        case Op::XTN: {
            const bool shifted = op == Op::SHRN;
            const auto immediate = (word >> 16) & 127;
            const unsigned size = shifted ? (immediate < 16 ? 0 : immediate < 32 ? 1 : 2) : (word >> 22) & 3;
            if ((shifted && (immediate < 8 || immediate >= 64)) || size == 3) {
                return Lowered::kUndefined;
            }
            const unsigned shift = shifted ? (16u << size) - immediate : 0;
            const auto narrowed = b.Call(BIWA_SEM(sem_vector_shrn), b.ReadV(n), size, shift);
            if (q) {
                const auto low = b.Call(BIWA_SEM(sem_vector_extract), b.ReadV(d), 3u, 0u);
                b.WriteV(d, b.Call(BIWA_SEM(sem_vector_halves), low, narrowed));
            } else {
                b.WriteV(d, b.Call(BIWA_SEM(sem_vector_halves), narrowed, 0u));
            }
            return Lowered::kDone;
        }
        case Op::AND_asimd:
        case Op::BIC_asimd_reg:
        case Op::ORR_asimd_reg:
        case Op::ORN_asimd:
        case Op::EOR_asimd:
        case Op::BSL:
        case Op::BIT:
        case Op::BIF: {
            // The SEM_V* enumeration follows the three encoding bits.
            const unsigned kind = ((word >> 27) & 4) | ((word >> 22) & 3);
            const auto old = kind >= SEM_VBSL ? b.ReadV(d) : b.Call(BIWA_SEM(sem_vector_halves), 0u, 0u);
            WriteVector(b, d, q,
                        b.Call(BIWA_SEM(sem_vector_logic), kind, b.ReadV(n), b.ReadV((word >> 16) & 31), old));
            return Lowered::kDone;
        }
        case Op::NOT:
            WriteVector(b, d, q, b.Call(BIWA_SEM(sem_vector_not), b.ReadV(n)));
            return Lowered::kDone;
        default:
            return Lowered::kOther;
    }
}

template <class B>
Lowered LowerGeneralRegisterForm(B& b, Op op, std::uint32_t word, std::uint64_t pc) {
    switch (op) {
        case Op::DMB:
        case Op::DSB:
            b.Barrier((word >> 8) & 15);
            return Lowered::kDone;
        // Host RAM is coherent and guest executable text is immutable. Keep
        // the guest's explicit DSB above and handle DC ZVA as a real store.
        case Op::DC_CVAC:
        case Op::DC_CVAU:
        case Op::DC_CIVAC:
        case Op::IC_IVAU:
        case Op::ISB:
        case Op::YIELD:  // Host threads are preemptive, so the processor hint has no guest-visible effect.
            return Lowered::kDone;
        case Op::HINT:
            if (word == UINT32_C(0xd503229f)) {  // CSDB (HINT #20)
                b.Csdb();
                return Lowered::kDone;
            }
            // Unguarded BTI, XPACLRI without pointer authentication, and CHKFEAT without GCS.
            return (word & UINT32_C(0xffffff3f)) == UINT32_C(0xd503241f) ||
                   word == UINT32_C(0xd50320ff) || word == UINT32_C(0xd503251f)
                       ? Lowered::kDone : Lowered::kOther;
        case Op::MRS:
        case Op::MSR_reg:
            return SystemRegister(b, op, word);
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
    auto lowered = lowering_detail::LowerGeneralRegisterForm(b, op, word, pc);
    if (lowered == Lowered::kOther) {
        lowered = lowering_detail::LowerVectorRegisterForm(b, op, word);
    }
    if (lowered == Lowered::kOther) {
        lowered = lowering_detail::LowerFpRegisterForm(b, op, word);
    }
    if (lowered == Lowered::kDone) {
        b.Commit();
    }
    return lowered;
}

template <class B>
Lowered LowerMemory(B& b, Op op, std::uint32_t word, std::uint64_t pc) {
    auto lowered = lowering_detail::LowerGeneralMemoryForm(b, op, word, pc);
    if (lowered == Lowered::kOther) {
        lowered = lowering_detail::LowerVectorMemoryForm(b, op, word, pc);
    }
    if (op == Op::DC_ZVA) {
        const auto address = b.Call(BIWA_SEM(sem_align_down), b.ReadX(word & 31), SEM_DC_ZVA_BYTES);
        b.Zero(address, SEM_DC_ZVA_BYTES);
        lowered = Lowered::kDone;
    }
    if (lowered == Lowered::kDone) {
        b.Commit();
    }
    return lowered;
}

}  // namespace biwa::a64
