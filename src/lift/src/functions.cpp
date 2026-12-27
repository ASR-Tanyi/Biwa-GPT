// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/lift/functions.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <format>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>

#include "biwa/a64/decoder.h"

namespace biwa::lift {
namespace {

using a64::Op;

// A function stops being followed after this many instructions (a guard against runaway code).
constexpr std::size_t kMaxInstructions = std::size_t{1} << 20;

// How many instructions a backward slice from a BR looks at, at most (tables' addresses are
// often set up well before the dispatch, outside a loop).
constexpr std::uint64_t kSliceLength = 256;

// What an instruction does to control flow.
enum class Flow : std::uint8_t {
    kNext,
    kCall,
    kBranch,
    kConditional,
    kTailCall,
    kReturn,
    kIndirect,
    kTrap,
    kJumpTable,
    kImport,
};

struct Instruction {
    Flow flow = Flow::kNext;
    std::uint64_t target = 0;  // kCall, kBranch, kConditional, kTailCall; the table or GOT slot
};

std::uint64_t SignExtend(std::uint64_t value, unsigned bits) {
    const std::uint64_t sign = std::uint64_t{1} << (bits - 1);
    return ((value & ((sign << 1) - 1)) ^ sign) - sign;
}

// The branch target of a PC-relative immediate in bits [low, low + width) of `word`, in words.
std::uint64_t Target(std::uint64_t address, std::uint32_t word, unsigned low, unsigned width) {
    return address + 4 * SignExtend((word >> low) & ((1u << width) - 1), width);
}

Instruction Classify(std::optional<Op> op, std::uint32_t word, std::uint64_t address) {
    if (!op) {
        return {.flow = Flow::kTrap};
    }
    switch (*op) {
        case Op::B_uncond:
            return {.flow = Flow::kBranch, .target = Target(address, word, 0, 26)};
        case Op::BL:
            return {.flow = Flow::kCall, .target = Target(address, word, 0, 26)};
        case Op::B_cond:
        case Op::CBZ:
        case Op::CBNZ:
            return {.flow = Flow::kConditional, .target = Target(address, word, 5, 19)};
        case Op::TBZ:
        case Op::TBNZ:
            return {.flow = Flow::kConditional, .target = Target(address, word, 5, 14)};
        case Op::BR:
            return {.flow = Flow::kIndirect};
        case Op::RET:
            return {.flow = Flow::kReturn};
        case Op::BRK:
            return {.flow = Flow::kTrap};
        default:
            return {};
    }
}

bool EndsBlock(Flow flow) { return flow != Flow::kNext && flow != Flow::kCall; }

// The module's code: .text words and its FDEs.
class Code {
   public:
    Code(const Module& module, const AnalysisHints& hints) : module_(module), hints_(hints) {
        auto previous_end = module_.text.begin;
        for (const auto& range : hints_.data_ranges) {
            if (range.begin % 4 || range.end % 4 || range.begin < previous_end ||
                range.end <= range.begin || range.end > module_.text.end) {
                throw std::runtime_error("data_ranges must be disjoint aligned ranges within .text");
            }
            previous_end = range.end;
        }
        for (const auto& [branch, targets] : hints_.jump_tables) {
            if (!Contains(branch) || a64::Decode(Word(branch)) != Op::BR || targets.empty() ||
                !std::ranges::all_of(targets, [&](std::uint64_t target) {
                    return Contains(target) && a64::Decode(Word(target)).has_value();
                })) {
                throw std::runtime_error(std::format("invalid jump table at {:#x}: expected BR and decodable .text targets",
                                                     branch));
            }
        }
        for (const Fde& fde : module.fdes) {
            boundaries_.push_back(fde.begin);
            boundaries_.push_back(fde.begin + fde.size);
        }
        std::ranges::sort(boundaries_);
    }

    // Whether `address` is an instruction slot in .text.
    [[nodiscard]] bool Contains(std::uint64_t address) const {
        return address % 4 == 0 && module_.text.Contains(address) && module_.text.end - address >= 4 &&
               nx::RangeFits(address, 4, module_.image.size()) && !IsData(address);
    }

    [[nodiscard]] std::uint32_t Word(std::uint64_t address) const {
        std::uint32_t word = 0;
        std::memcpy(&word, module_.image.data() + address, 4);
        return word;
    }

    // Whether running on from the instruction before `next` leaves the code it belongs to: the end
    // of .text, or an FDE's end or start (FDEs do not overlap).
    [[nodiscard]] bool StopsFallthrough(std::uint64_t next) const {
        return !Contains(next) || std::ranges::binary_search(boundaries_, next);
    }

    // Whether a B at `site` to `target` leaves the function that starts at `entry`: a target
    // outside .text or in another FDE (or out of the site's FDE), or an entry that is not inside
    // the site's FDE (a mid-function entry, such as an ADR's label, stays a branch).
    [[nodiscard]] bool IsTailCall(std::uint64_t entry, std::uint64_t site, std::uint64_t target,
                                  const std::map<std::uint64_t, Entry>& entries) const {
        if (target == entry) {
            return false;
        }
        if (!Contains(target)) {
            return true;
        }
        const std::size_t fde = FdeOf(target);
        if (fde != FdeOf(site)) {
            return true;
        }
        return entries.contains(target) && (fde == module_.fdes.size() || module_.fdes[fde].begin == target);
    }

    // The `size` bytes (1, 2, 4 or 8) of the image at `offset`, little-endian, if they lie in it.
    [[nodiscard]] std::optional<std::uint64_t> Read(std::uint64_t offset, unsigned size) const {
        if (offset > module_.image.size() || module_.image.size() - offset < size) {
            return std::nullopt;
        }
        std::uint64_t value = 0;
        std::memcpy(&value, module_.image.data() + offset, size);
        return value;
    }

    // Where a backward slice from `address` stops: the start of its FDE, or kSliceLength
    // instructions back (not before .text).
    [[nodiscard]] std::uint64_t SliceStart(std::uint64_t address) const {
        const std::size_t fde = FdeOf(address);
        const std::uint64_t floor = fde != module_.fdes.size() ? module_.fdes[fde].begin : module_.text.begin;
        const std::uint64_t back = address - std::min<std::uint64_t>(address, 4 * kSliceLength);
        const auto after_data = std::ranges::upper_bound(hints_.data_ranges, address, {}, &Range::end);
        const auto last_data_end = after_data == hints_.data_ranges.begin() ? 0 : std::prev(after_data)->end;
        const auto mod0_end = address >= module_.mod0.end ? module_.mod0.end : 0;
        return std::max({floor, back, last_data_end, mod0_end});
    }

    // Whether `address` lies inside an FDE, past its start: a label of that function.
    [[nodiscard]] bool IsInsideFde(std::uint64_t address) const {
        const std::size_t fde = FdeOf(address);
        return fde != module_.fdes.size() && module_.fdes[fde].begin != address;
    }

    // The FDE `address` lies in, or the number of FDEs when none does.
    [[nodiscard]] std::size_t FdeOf(std::uint64_t address) const {
        const auto it = std::ranges::upper_bound(module_.fdes, address, {}, [](const Fde& fde) { return fde.begin; });
        if (it == module_.fdes.begin()) {
            return module_.fdes.size();
        }
        const auto& fde = *std::prev(it);
        return address < fde.begin + fde.size ? static_cast<std::size_t>(std::prev(it) - module_.fdes.begin())
                                              : module_.fdes.size();
    }

    [[nodiscard]] std::size_t FdeCount() const { return module_.fdes.size(); }

    [[nodiscard]] std::optional<JumpTable> HintedJumpTable(std::uint64_t branch) const {
        if (const auto hint = hints_.jump_tables.find(branch); hint != hints_.jump_tables.end()) {
            return JumpTable{.branch = branch, .count = hint->second.size(), .targets = hint->second};
        }
        return std::nullopt;
    }

   private:
    [[nodiscard]] bool IsData(std::uint64_t address) const {
        if (module_.mod0.Contains(address)) {
            return true;
        }
        const auto next = std::ranges::upper_bound(hints_.data_ranges, address, {}, &Range::begin);
        return next != hints_.data_ranges.begin() && std::prev(next)->Contains(address);
    }

    const Module& module_;
    const AnalysisHints& hints_;
    std::vector<std::uint64_t> boundaries_;
};

// An instruction of a backward slice.
struct Insn {
    std::uint64_t at = 0;
    std::uint32_t word = 0;
    std::optional<Op> op;

    [[nodiscard]] unsigned Rd() const { return word & 31; }
    [[nodiscard]] unsigned Rn() const { return (word >> 5) & 31; }
    [[nodiscard]] unsigned Rm() const { return (word >> 16) & 31; }
};

// Whether `insn` may write general register `r`. Conservative: a word that does not decode, and
// any general-register form not known to leave its bits 4..0 unwritten, counts as a write.
bool MayWrite(const Insn& insn, unsigned r) {
    if (!insn.op) {
        return true;
    }
    const std::uint32_t w = insn.word;
    if (((w >> 25) & 5) == 4 && ((w >> 26) & 1) != 0) {
        return insn.Rn() == r;  // SIMD & FP load or store: only a writeback changes a general register
    }
    if (((w >> 25) & 7) == 7) {  // SIMD & FP data processing: a few forms write a general register
        switch (*insn.op) {
            case Op::FMOV_float_gen:
            case Op::UMOV:
            case Op::SMOV:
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
            case Op::FCVTZU_float_fix:
                return insn.Rd() == r;
            default:
                return false;
        }
    }
    switch (*insn.op) {
        case Op::B_cond:
        case Op::CBZ:
        case Op::CBNZ:
        case Op::TBZ:
        case Op::TBNZ:
        case Op::B_uncond:
        case Op::BR:
        case Op::RET:
        case Op::NOP:
        case Op::HINT:
            return false;
        case Op::STRx_reg:  // with LDRx_reg: STR, LDR, LDRS and PRFM (register offset), by opc
        case Op::LDRx_reg: {
            const unsigned opc = (w >> 22) & 3;
            const bool prefetch = (w >> 30) == 3 && opc == 2;
            return opc != 0 && !prefetch && insn.Rd() == r;
        }
        case Op::BL:
        case Op::BLR:
            return r <= 18 || r == 30;  // a call may change the caller-saved registers
        case Op::SVC:
            return r <= 7;  // results come back in X0..X7
        case Op::STXR:
        case Op::STLXR:
        case Op::STXP:
        case Op::STLXP:
            return insn.Rm() == r;  // the status register
        case Op::LDXP:
        case Op::LDAXP:
            return insn.Rd() == r || ((w >> 10) & 31) == r;
        case Op::STNP_LDNP_gen:
            return ((w >> 22) & 1) != 0 && (insn.Rd() == r || ((w >> 10) & 31) == r);
        case Op::STRx_LDRx_imm_1: {  // pre- or post-indexed: writes the base too
            const bool load = ((w >> 22) & 3) != 0;
            return insn.Rn() == r || (load && insn.Rd() == r);
        }
        case Op::STRx_LDRx_imm_2:
            return ((w >> 22) & 3) != 0 && insn.Rd() == r;
        case Op::STP_LDP_gen: {
            const bool load = ((w >> 22) & 1) != 0;
            const bool writeback = ((w >> 23) & 3) != 2;
            return (writeback && insn.Rn() == r) || (load && (insn.Rd() == r || ((w >> 10) & 31) == r));
        }
        default:
            return insn.Rd() == r;
    }
}

bool SetsFlags(const Insn& insn) {
    if (!insn.op) {
        return true;
    }
    switch (*insn.op) {
        case Op::ADDS_imm:
        case Op::SUBS_imm:
        case Op::ADDS_shift:
        case Op::SUBS_shift:
        case Op::ADDS_ext:
        case Op::SUBS_ext:
        case Op::ANDS_imm:
        case Op::ANDS_shift:
        case Op::BICS:
        case Op::ADCS:
        case Op::SBCS:
        case Op::CCMN_reg:
        case Op::CCMP_reg:
        case Op::CCMN_imm:
        case Op::CCMP_imm:
        case Op::FCMP_float:
        case Op::FCMPE_float:
        case Op::FCCMP_float:
        case Op::FCCMPE_float:
        case Op::MSR_reg:
            return true;
        default:
            return false;
    }
}

// The slice's instruction that last writes `r` before slice[before], if any.
std::optional<std::size_t> Writer(const std::vector<Insn>& slice, std::size_t before, unsigned r) {
    for (std::size_t i = before; i-- > 0;) {
        if (MayWrite(slice[i], r)) {
            return i;
        }
    }
    return std::nullopt;
}

// The address `r` holds before slice[before], when the slice builds it with ADR, or ADRP and ADDs.
std::optional<std::uint64_t> Constant(const std::vector<Insn>& slice, std::size_t before, unsigned r) {
    const std::optional<std::size_t> writer = Writer(slice, before, r);
    if (!writer) {
        return std::nullopt;
    }
    const Insn& insn = slice[*writer];
    const std::uint64_t imm21 = (((insn.word >> 5) & 0x7FFFF) << 2) | ((insn.word >> 29) & 3);
    if (insn.op == Op::ADR) {
        return insn.at + SignExtend(imm21, 21);
    }
    if (insn.op == Op::ADRP) {
        return (insn.at & ~std::uint64_t{0xFFF}) + (SignExtend(imm21, 21) << 12);
    }
    if (insn.op == Op::ADD_imm && (insn.word >> 31) != 0) {
        const std::optional<std::uint64_t> base = Constant(slice, *writer, insn.Rn());
        if (base) {
            return *base + (std::uint64_t{(insn.word >> 10) & 0xFFF} << (((insn.word >> 22) & 1) * 12));
        }
    }
    return std::nullopt;
}

// A value as the slice computes it: register `reg` as written by slice[writer] (or as it was
// before the slice), with only its low bits in `mask` kept by copies and zero-extensions since.
struct Root {
    std::optional<std::size_t> writer;
    unsigned reg = 0;
    std::uint64_t mask = ~std::uint64_t{0};
};

// The low-bit mask (2^k - 1) of an AND (immediate) or UBFM #0 that keeps the low bits, if it is one.
std::optional<std::uint64_t> LowBitsMask(const Insn& insn) {
    const std::uint32_t w = insn.word;
    const bool sf = (w >> 31) != 0;
    const unsigned n = (w >> 22) & 1;
    const unsigned immr = (w >> 16) & 0x3F;
    const unsigned imms = (w >> 10) & 0x3F;
    if ((insn.op != Op::AND_imm && insn.op != Op::UBFM) || immr != 0 || n != (sf ? 1u : 0u) || (!sf && imms >= 31)) {
        return std::nullopt;
    }
    return imms == 63 ? ~std::uint64_t{0} : (std::uint64_t{1} << (imms + 1)) - 1;
}

// Follows `reg` before slice[before] back through register copies and low-bit masks.
Root Trace(const std::vector<Insn>& slice, std::size_t before, unsigned reg) {
    Root root{.writer = std::nullopt, .reg = reg, .mask = ~std::uint64_t{0}};
    for (int step = 0; step < 8; ++step) {
        root.writer = Writer(slice, before, root.reg);
        if (!root.writer) {
            return root;
        }
        const Insn& insn = slice[*root.writer];
        const std::uint64_t width = (insn.word >> 31) != 0 ? ~std::uint64_t{0} : 0xFFFFFFFF;
        if (insn.op == Op::ORR_shift && insn.Rn() == 31 && ((insn.word >> 10) & 0x3F) == 0) {  // MOV
            root.reg = insn.Rm();
        } else if (const std::optional<std::uint64_t> mask = LowBitsMask(insn)) {
            root.reg = insn.Rn();
            root.mask &= *mask;
        } else {
            // Data processing on W registers clears the upper half.
            const bool data_processing = ((insn.word >> 26) & 7) == 4 || ((insn.word >> 25) & 7) == 5;
            if (data_processing && (insn.word >> 31) == 0) {
                root.mask &= 0xFFFFFFFF;
            }
            return root;
        }
        root.mask &= width;
        before = *root.writer;
    }
    return root;
}

// The index of the last slice instruction before slice[before] that `match` accepts.
template <class Match>
std::optional<std::size_t> Last(const std::vector<Insn>& slice, std::size_t before, Match match) {
    for (std::size_t i = before; i > 0; --i) {
        if (match(slice[i - 1])) {
            return i - 1;
        }
    }
    return std::nullopt;
}

// A switch on the high bits of an unsigned byte needs no CMP. Require the
// exact LDRB -> LSR definition chain in straight-line code. A signed load,
// a wider source or a clobber cannot establish this bound.
std::optional<std::uint64_t> ByteIndexBound(const std::vector<Insn>& slice, std::size_t load, unsigned index) {
    const auto shift = Writer(slice, load, index);
    if (!shift || index == 31) return std::nullopt;
    const auto& lsr = slice[*shift];
    if ((lsr.word & 0xffe0fc00) != 0x53007c00 || lsr.Rn() == 31) return std::nullopt;  // UBFM Wd, Wn, #n, #31
    const auto bits = (lsr.word >> 16) & 31;
    if (!bits || bits >= 8) return std::nullopt;
    const auto source = Writer(slice, *shift, lsr.Rn());
    if (!source || (slice[*source].word & 0xffc00000) != 0x39400000) return std::nullopt;  // LDRB (unsigned offset)
    for (auto i = *source + 1; i < load; ++i) {
        const auto& insn = slice[i];
        if (Classify(insn.op, insn.word, insn.at).flow != Flow::kNext || insn.op == Op::BLR) return std::nullopt;
    }
    return 256u >> bits;
}

// The number of table entries the bounds check before slice[load] allows: a CMP with an
// immediate of the index register (or of one it was copied or masked from), then a B.cond that
// leaves the table code for larger indices.
std::optional<std::uint64_t> Bound(const std::vector<Insn>& slice, std::size_t load, unsigned index) {
    const std::optional<std::size_t> b = Last(slice, load, [](const Insn& i) { return i.op == Op::B_cond; });
    if (!b) {
        return std::nullopt;
    }
    const Insn& branch = slice[*b];
    const unsigned cond = branch.word & 15;
    const std::uint64_t target = Target(branch.at, branch.word, 5, 19);
    const bool into_table = target > branch.at && target <= slice[load].at;
    std::uint64_t extra = 0;
    if ((cond == 8 && !into_table) || (cond == 9 && into_table)) {  // HI leaves it, or LS enters it
        extra = 1;
    } else if (!((cond == 2 && !into_table) || (cond == 3 && into_table))) {  // HS leaves, LO enters
        return std::nullopt;
    }
    const std::optional<std::size_t> c = Last(slice, *b, SetsFlags);
    if (!c || slice[*c].op != Op::SUBS_imm || slice[*c].Rd() != 31) {
        return std::nullopt;
    }
    const Insn& compare = slice[*c];
    // The index and the compared register must hold the same value, up to low-bit masks that
    // keep the index no larger than the compared value.
    Root compared = Trace(slice, *c, compare.Rn());
    Root indexed = Trace(slice, load, index);
    const unsigned option = (slice[load].word >> 13) & 7;
    if ((compare.word >> 31) == 0 || option == 2 || option == 6) {
        // A CMP of Wn, or a W index (UXTW, or SXTW of a value an unsigned 32-bit check keeps
        // positive): compilers check the low half only when the upper half is known to be zero.
        compared.mask &= 0xFFFFFFFF;
        indexed.mask &= 0xFFFFFFFF;
    }
    if (indexed.reg != compared.reg || indexed.writer != compared.writer || indexed.mask > compared.mask) {
        return std::nullopt;
    }
    const std::uint64_t imm = std::uint64_t{(compare.word >> 10) & 0xFFF} << (((compare.word >> 22) & 1) * 12);
    return imm + extra;
}

// The jump table behind the BR at `at`, by a backward slice over Clang's patterns: a target
// computed as base + (entry << shift) from an entry loaded from table + index * size.
std::optional<JumpTable> MatchJumpTable(const Code& code, std::uint64_t at) {
    std::vector<Insn> slice;
    for (std::uint64_t a = code.SliceStart(at); a <= at; a += 4) {
        const std::uint32_t word = code.Word(a);
        slice.push_back({.at = a, .word = word, .op = a64::Decode(word)});
    }
    const std::size_t br = slice.size() - 1;
    const std::optional<std::size_t> add = Writer(slice, br, slice[br].Rn());
    if (!add || (slice[*add].word >> 31) == 0) {
        return std::nullopt;
    }
    const Insn& sum = slice[*add];
    unsigned shift = 0;
    unsigned extend = 3;  // UXTX: the value as it is
    if (sum.op == Op::ADD_shift && ((sum.word >> 22) & 3) == 0) {
        shift = (sum.word >> 10) & 0x3F;
    } else if (sum.op == Op::ADD_ext) {
        shift = (sum.word >> 10) & 7;
        extend = (sum.word >> 13) & 7;
    } else {
        return std::nullopt;
    }
    if (shift > 4) {
        return std::nullopt;
    }
    // Which operand is the loaded entry: Rm, or Rn when an unshifted ADD has it first.
    for (const bool entry_in_rm : {true, false}) {
        if (!entry_in_rm && (shift != 0 || sum.op != Op::ADD_shift)) {
            break;
        }
        const unsigned entry_reg = entry_in_rm ? sum.Rm() : sum.Rn();
        const unsigned base_reg = entry_in_rm ? sum.Rn() : sum.Rm();
        const std::optional<std::size_t> load = Writer(slice, *add, entry_reg);
        if (!load || (slice[*load].op != Op::LDRx_reg && slice[*load].op != Op::STRx_reg)) {
            continue;  // (LDRSW and LDRSB / LDRSH into X decode as STRx_reg, with opc 2)
        }
        const Insn& ldr = slice[*load];
        const unsigned size = ldr.word >> 30;
        const unsigned opc = (ldr.word >> 22) & 3;
        const bool scaled = ((ldr.word >> 12) & 1) != 0;
        if (opc == 0 || (size == 3 && opc != 1) || (size > 0 && !scaled)) {
            continue;
        }
        const std::optional<std::uint64_t> table = Constant(slice, *load, ldr.Rn());
        const std::optional<std::uint64_t> base = Constant(slice, *add, base_reg);
        auto count = Bound(slice, *load, ldr.Rm());
        if (!count) count = ByteIndexBound(slice, *load, ldr.Rm());
        if (!table || !base || !count || *count == 0 || *count > 0x10000) {
            continue;
        }
        JumpTable jt{.branch = at,
                     .table = *table,
                     .base = *base,
                     .entry_size = 1u << size,
                     .is_signed = opc != 1,
                     .shift = shift,
                     .count = *count,
                     .targets = {}};
        const std::size_t fde = code.FdeOf(at);
        bool valid = true;
        for (std::uint64_t i = 0; i < jt.count && valid; ++i) {
            const std::optional<std::uint64_t> raw = code.Read(jt.table + i * jt.entry_size, jt.entry_size);
            if (!raw) {
                valid = false;
                break;
            }
            std::uint64_t value = jt.is_signed ? SignExtend(*raw, 8 * jt.entry_size) : *raw;
            if (opc == 3) {
                value &= 0xFFFFFFFF;  // sign-extended to 32 bits only
            }
            if (extend == 2) {
                value &= 0xFFFFFFFF;  // UXTW
            } else if (extend == 6) {
                value = SignExtend(value, 32);  // SXTW
            }
            const std::uint64_t target = jt.base + (value << shift);
            valid = code.Contains(target) && (fde == code.FdeCount() || code.FdeOf(target) == fde);
            jt.targets.push_back(target);
        }
        if (!valid) {
            continue;
        }
        std::ranges::sort(jt.targets);
        const auto [first, last] = std::ranges::unique(jt.targets);
        jt.targets.erase(first, last);
        return jt;
    }
    return std::nullopt;
}

// The GOT slot a PLT stub ending at the BR at `at` jumps through: ADRP x16; LDR x17, [x16, #o];
// ADD x16, x16, #o; BR x17 (with any registers).
std::optional<std::uint64_t> MatchPlt(const Code& code, std::uint64_t at) {
    if (at < 12 || !code.Contains(at - 12)) {
        return std::nullopt;
    }
    const std::uint32_t br = code.Word(at);
    const std::uint32_t add = code.Word(at - 4);
    const std::uint32_t ldr = code.Word(at - 8);
    const std::uint32_t adrp = code.Word(at - 12);
    const unsigned target = (br >> 5) & 31;
    const unsigned page = adrp & 31;
    const bool shape = a64::Decode(adrp) == Op::ADRP && (ldr & 0xFFC00000) == 0xF9400000 && (ldr & 31) == target &&
                       ((ldr >> 5) & 31) == page && (add & 0xFFC00000) == 0x91000000 && (add & 31) == page &&
                       ((add >> 5) & 31) == page;
    if (!shape) {
        return std::nullopt;
    }
    const std::uint64_t imm21 = (((adrp >> 5) & 0x7FFFF) << 2) | ((adrp >> 29) & 3);
    const std::uint64_t slot =
        ((at - 12) & ~std::uint64_t{0xFFF}) + (SignExtend(imm21, 21) << 12) + std::uint64_t{(ldr >> 10) & 0xFFF} * 8;
    if (!code.Read(slot, 8)) {
        return std::nullopt;
    }
    return slot;
}

// Follows the code reachable from `entry` and cuts it into blocks. Entries it finds (calls, tail
// calls out of the FDE, ADR / ADRP + ADD constants in .text) go to `found`.
Function Build(const Code& code, std::uint64_t entry, const std::map<std::uint64_t, Entry>& entries,
               std::vector<Entry>& found) {
    const auto discover = [&](std::uint64_t address, EntrySource source, std::uint64_t from) {
        if (code.Contains(address) && !entries.contains(address) &&
            (source != EntrySource::kAddress || !code.IsInsideFde(address))) {
            found.push_back({.address = address, .source = source, .from = from});
        }
    };
    std::map<std::uint64_t, Instruction> seen;
    std::vector<JumpTable> tables;
    std::set<std::uint64_t> leaders{entry};
    std::vector<std::uint64_t> work{entry};
    while (!work.empty() && seen.size() < kMaxInstructions) {
        std::uint64_t at = work.back();
        work.pop_back();
        std::array<std::optional<std::uint64_t>, 31> pages{};  // ADRP results in X0..X30
        while (!seen.contains(at)) {
            const std::uint32_t word = code.Word(at);
            const std::optional<Op> op = a64::Decode(word);
            Instruction instruction = Classify(op, word, at);
            if (op == Op::ADR) {
                discover(at + SignExtend((((word >> 5) & 0x7FFFF) << 2) | ((word >> 29) & 3), 21),
                         EntrySource::kAddress, at);
            } else if (op == Op::ADD_imm && (word >> 31) != 0 && ((word >> 22) & 1) == 0) {
                const auto rn = (word >> 5) & 31;
                if (rn < pages.size() && pages[rn]) {
                    discover(*pages[rn] + ((word >> 10) & 0xFFF), EntrySource::kAddress, at);
                }
            }
            const Insn insn{at, word, op};
            for (unsigned reg = 0; reg < pages.size(); ++reg) {
                if (pages[reg] && MayWrite(insn, reg)) {
                    pages[reg].reset();
                }
            }
            if (op == Op::ADRP && insn.Rd() < pages.size()) {
                const std::uint64_t page = (((word >> 5) & 0x7FFFF) << 2) | ((word >> 29) & 3);
                pages[insn.Rd()] = (at & ~std::uint64_t{0xFFF}) + (SignExtend(page, 21) << 12);
            }
            if (instruction.flow == Flow::kIndirect) {
                auto table = code.HintedJumpTable(at);
                if (!table) {
                    if (const auto slot = MatchPlt(code, at)) {
                        instruction = {.flow = Flow::kImport, .target = *slot};
                    } else {
                        table = MatchJumpTable(code, at);
                    }
                }
                if (table) {
                    instruction = {.flow = Flow::kJumpTable, .target = table->table};
                    for (const std::uint64_t target : table->targets) {
                        leaders.insert(target);
                        work.push_back(target);
                    }
                    tables.push_back(std::move(*table));
                }
            }
            if (instruction.flow == Flow::kBranch && code.IsTailCall(entry, at, instruction.target, entries)) {
                instruction.flow = Flow::kTailCall;
                discover(instruction.target, EntrySource::kCall, at);
            }
            seen.emplace(at, instruction);
            if (instruction.flow == Flow::kCall) {
                discover(instruction.target, EntrySource::kCall, at);
            }
            if ((instruction.flow == Flow::kBranch || instruction.flow == Flow::kConditional) &&
                code.Contains(instruction.target)) {
                leaders.insert(instruction.target);
                work.push_back(instruction.target);
            }
            if (EndsBlock(instruction.flow) && instruction.flow != Flow::kConditional) {
                break;
            }
            if (code.StopsFallthrough(at + 4)) {
                break;
            }
            at += 4;
            if (instruction.flow == Flow::kConditional) {
                leaders.insert(at);
                work.push_back(at);
                break;
            }
        }
    }

    Function function;
    function.entry = entry;
    std::optional<Block> open;
    const auto close = [&](BlockExit exit) {
        open->exit = exit;
        function.blocks.push_back(*open);
        open.reset();
    };
    for (const auto& [at, instruction] : seen) {
        if (open && (at != open->end || leaders.contains(at))) {
            close(at == open->end ? BlockExit::kFallthrough : BlockExit::kOutOfRange);
        }
        if (!open) {
            open = Block{.begin = at, .end = at};
        }
        open->end = at + 4;
        if (EndsBlock(instruction.flow)) {
            open->target = instruction.target;
        }
        switch (instruction.flow) {
            case Flow::kNext:
            case Flow::kCall:
                break;
            case Flow::kBranch:
                close(BlockExit::kBranch);
                break;
            case Flow::kConditional:
                close(BlockExit::kConditional);
                break;
            case Flow::kTailCall:
                close(BlockExit::kTailCall);
                break;
            case Flow::kReturn:
                close(BlockExit::kReturn);
                break;
            case Flow::kIndirect:
                close(BlockExit::kIndirect);
                break;
            case Flow::kTrap:
                close(BlockExit::kTrap);
                break;
            case Flow::kJumpTable:
                close(BlockExit::kJumpTable);
                break;
            case Flow::kImport:
                close(BlockExit::kImport);
                break;
        }
        if (instruction.flow == Flow::kCall) {
            function.calls.push_back(instruction.target);
        }
    }
    if (open) {
        close(BlockExit::kOutOfRange);
    }
    std::ranges::sort(function.calls);
    const auto [first, last] = std::ranges::unique(function.calls);
    function.calls.erase(first, last);
    std::ranges::sort(tables, {}, &JumpTable::branch);
    function.jump_tables = std::move(tables);
    return function;
}

}  // namespace

Analysis Analyze(const Module& module, const std::vector<Entry>& seeds, const AnalysisHints& hints) {
    const Code code(module, hints);
    std::map<std::uint64_t, Entry> entries;
    std::vector<std::uint64_t> work;
    for (const Entry& seed : seeds) {
        if (code.Contains(seed.address) && entries.try_emplace(seed.address, seed).second) {
            if (hints.discover_entries) {
                work.push_back(seed.address);
            }
        }
    }
    // Find every entry first, so that the final pass knows them all when it tells a branch from
    // a tail call.
    std::vector<Entry> found;
    while (!work.empty()) {
        const std::uint64_t address = work.back();
        work.pop_back();
        if (!a64::Decode(code.Word(address))) {
            continue;
        }
        found.clear();
        Build(code, address, entries, found);
        for (const Entry& entry : found) {
            if (entries.try_emplace(entry.address, entry).second) {
                work.push_back(entry.address);
            }
        }
    }
    Analysis analysis;
    std::map<std::uint64_t, Entry> accepted;
    for (const auto& [address, entry] : entries) {
        if (a64::Decode(code.Word(address))) {
            accepted.emplace(address, entry);
            analysis.entries.push_back(entry);
        } else {
            analysis.rejected.push_back(entry);
        }
    }
    analysis.functions.reserve(analysis.entries.size());
    for (const Entry& entry : analysis.entries) {
        analysis.functions.push_back(Build(code, entry.address, accepted, found));
    }
    return analysis;
}

}  // namespace biwa::lift
