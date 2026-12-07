// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace biwa::a64 {

// One A64 instruction form: an entry of the decoder table (third_party/dynarmic/a64.inc), named
// after it.
enum class Op : std::uint16_t {
#define BIWA_A64_OP(id, name, pattern) id,
#include "biwa/a64/ops.inc"
#undef BIWA_A64_OP
};

namespace detail {
enum OpCounter : std::uint16_t {
#define BIWA_A64_OP(id, name, pattern) kCounter_##id,
#include "biwa/a64/ops.inc"
#undef BIWA_A64_OP
    kOpCounterEnd
};
}  // namespace detail

inline constexpr std::size_t kOpCount = detail::kOpCounterEnd;

struct OpInfo {
    std::string_view id;       // "ADD_imm"
    std::string_view name;     // "ADD (immediate)"
    std::string_view pattern;  // bit 31 first: 0 and 1 must match, '-' is ignored, letters are fields
    std::uint32_t mask = 0;    // the bits that must match ...
    std::uint32_t value = 0;   // ... and their values
    bool unallocated = false;  // a pattern that marks encodings as not allocated
};

// The five fields of an MRS or MSR register selector, packed into bits 19..5.
constexpr std::uint32_t SystemRegisterEncoding(std::uint32_t op0, std::uint32_t op1, std::uint32_t crn,
                                                std::uint32_t crm, std::uint32_t op2) {
    return ((op0 & 1) << 14) | (op1 << 11) | (crn << 7) | (crm << 3) | op2;
}

// The caller has already identified an MRS instruction.
constexpr bool ReadsSystemCounter(std::uint32_t word) {
    const auto selector = (word >> 5) & 0x7fff;
    return selector == SystemRegisterEncoding(3, 3, 14, 0, 1) ||
           selector == SystemRegisterEncoding(3, 3, 14, 0, 2);
}

const OpInfo& Info(Op op);

// The scalar memory forms implemented by the shared lowering layer.
enum class GeneralMemoryForm { kOther, kHint, kLiteral, kImmediate, kRegisterOffset, kPair };
GeneralMemoryForm ClassifyGeneralMemory(Op op);

enum class VectorMemoryForm { kOther, kLiteral, kImmediate, kRegisterOffset, kPair, kStructures, kLane, kReplicate };
VectorMemoryForm ClassifyVectorMemory(Op op);

enum class OrderedMemoryForm {
    kOther, kClearExclusive, kLoadAcquire, kStoreRelease,
    kLoadExclusive, kStoreExclusive, kLoadExclusivePair, kStoreExclusivePair,
};

OrderedMemoryForm ClassifyOrderedMemory(Op op);
inline bool IsCheckedMemory(Op op) {
    return ClassifyGeneralMemory(op) != GeneralMemoryForm::kOther ||
           ClassifyVectorMemory(op) != VectorMemoryForm::kOther ||
           ClassifyOrderedMemory(op) != OrderedMemoryForm::kOther || op == Op::DC_ZVA;
}

// The instruction form `word` encodes; nullopt if it is unallocated or not an instruction Biwa
// handles (extensions after ARMv8.0). More specific patterns win over general ones.
std::optional<Op> Decode(std::uint32_t word);

// The bits of the field named `letter` in `word`, taken from the most significant position of the
// pattern down and concatenated (a field may be split, like ADR's immhi:immlo). 0 if the pattern
// has no such field.
std::uint32_t Field(Op op, std::uint32_t word, char letter);

}  // namespace biwa::a64
