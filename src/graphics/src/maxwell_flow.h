// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <utility>
#include <vector>

#include "biwa/core/error.h"

namespace biwa::graphics::maxwell {

using Pc = std::uint32_t;
constexpr Pc kEntry = 8;
constexpr Pc kExit = UINT32_MAX;
constexpr unsigned kAlways = 7;
constexpr unsigned kNever = 15;
constexpr std::uint64_t kPredicate = UINT64_C(0xf0000);

constexpr unsigned Predicate(std::uint64_t word) { return (word >> 16) & 15; }

constexpr Pc SkipSchedule(Pc pc) { return pc % 32 == 0 ? pc + 8 : pc; }
constexpr Pc Next(Pc pc) { return SkipSchedule(pc + 8); }
constexpr Pc Previous(Pc pc) { return pc - (pc % 32 == 8 ? 16 : 8); }

constexpr std::int32_t SignedField(std::uint64_t word, unsigned shift, unsigned bits) {
    const auto value = static_cast<std::uint32_t>(word >> shift) & ((std::uint32_t{1} << bits) - 1);
    const auto sign = std::uint32_t{1} << (bits - 1);
    return std::bit_cast<std::int32_t>((value ^ sign) - sign);
}

constexpr Pc BranchBase(Pc pc, std::uint64_t word) { return pc + 8 + SignedField(word, 20, 24); }

constexpr unsigned SourceA(std::uint64_t word) { return (word >> 8) & 255; }
constexpr unsigned Destination(std::uint64_t word) { return word & 255; }

constexpr bool IsUnsignedImmediateMin(std::uint64_t word) {
    return (word & UINT64_C(0xfffffff8000f0000)) == UINT64_C(0x3820038000070000);
}
constexpr bool IsImmediateShiftLeft(std::uint64_t word) {
    return (word & UINT64_C(0xfffffff8000f0000)) == UINT64_C(0x3848000000070000);
}

struct ConstantLoad {
    unsigned bank;
    std::int32_t offset;
    unsigned words;
};

inline std::optional<ConstantLoad> DecodeConstantLoad(std::uint64_t word) {
    // The signed byte offset and the five-bit bank are contiguous in bits 20..40.
    constexpr auto operands = (UINT64_C(1) << 48) | (UINT64_C(0x1fffff) << 20) | UINT64_C(0xffff);
    if ((word & ~operands) != UINT64_C(0xef94000000070000)) {
        return std::nullopt;
    }
    return ConstantLoad{static_cast<unsigned>((word >> 36) & 31), SignedField(word, 20, 16),
                        1u + static_cast<unsigned>((word >> 48) & 1)};
}

enum class Flow { kInstruction, kSsy, kJump, kIndirect, kExit };

struct Instruction {
    std::uint64_t word;
    Flow flow;
    Pc next;
    Pc taken;
};

struct Graph {
    std::map<Pc, Instruction> instructions;
    std::set<Pc> leaders{kEntry};
    bool dispatch = false;
    std::map<Pc, std::vector<Pc>> indirect_targets;
};

// Follow the address producers inside one straight-line region. Only instructions
// with a known GPR write set may be skipped. BuildGraph rejects incoming edges
// after the proof begins, including edges discovered later in the traversal.
struct BrxTable {
    std::int64_t offset;
    std::uint32_t count;
    Pc proof;
    Pc guard_exit = kExit;
};

template <typename Read>
std::optional<BrxTable> FindBrxTable(Pc pc, std::uint64_t branch, const Read& read) {
    constexpr auto regs = UINT64_C(0xffff);
    constexpr auto imm19 = UINT64_C(0x7ffff) << 20;
    constexpr auto imm32 = UINT64_C(0xffffffff) << 20;
    constexpr auto src_b = UINT64_C(0xff) << 20;
    constexpr auto shift = UINT64_C(31) << 39;
    constexpr auto always = UINT64_C(7) << 16;
    constexpr auto displacement = UINT64_C(0xffffff) << 20;
    const auto match = [](std::uint64_t w, std::uint64_t opcode, std::uint64_t args) {
        return (w & ~(args | kPredicate)) == opcode;
    };
    auto current = pc;
    auto reg = SourceA(branch);
    if (reg == 255) {
        return std::nullopt;
    }
    std::optional<ConstantLoad> table;
    std::int64_t offset = 0;
    std::uint64_t stride = 1;
    for (unsigned scanned = 0; current > kEntry && scanned < 96; ++scanned) {
        current = Previous(current);
        const auto word = read(current);
        const auto body = (word & ~kPredicate) | always;
        if (table && stride == 4 && offset >= 0 && offset % 4 == 0 && current > kEntry &&
            match(word, UINT64_C(0xe24000000000000f), displacement) && SkipSchedule(BranchBase(current, word)) > pc) {
            // A branch around the whole table guards its fallthrough. Require
            // the immediately preceding unsigned compare that defines its predicate.
            const auto cmp_pc = Previous(current);
            const auto cmp = read(cmp_pc);
            constexpr auto operands = (UINT64_C(0xff) << 8) | imm19 | (UINT64_C(7) << 3) | (UINT64_C(7) << 49);
            const auto relation = (cmp >> 49) & 7;
            const auto pred = (cmp >> 3) & 7;
            const auto branch_pred = Predicate(word);
            if ((cmp & ~operands) == UINT64_C(0x3660038000070007) && SourceA(cmp) == reg && pred != 7 &&
                (((relation == 4 || relation == 6) && branch_pred == pred) ||
                 ((relation == 1 || relation == 3) && branch_pred == (pred | 8)))) {
                const auto count = ((cmp >> 20) & 0x7ffff) + (relation == 3 || relation == 4);
                if (count && count <= 16384) {
                    return BrxTable{offset, static_cast<std::uint32_t>(count), cmp_pc, Next(current)};
                }
            }
            return std::nullopt;
        }
        const auto load = DecodeConstantLoad(body);
        const bool min = IsUnsignedImmediateMin(body);
        const bool shl = IsImmediateShiftLeft(body);
        const bool add = match(word, UINT64_C(0x1c00000000000000), regs | imm32);
        const bool iscadd = match(word, UINT64_C(0x5c18000000000000), regs | src_b | shift);
        const bool lea = match(word, UINT64_C(0x5bd7000000000000), regs | src_b | shift);
        const bool iadd = match(word, UINT64_C(0x5c10000000000000), regs | src_b);
        const bool mask = match(word, UINT64_C(0x0400000000000000), regs | imm32);
        const bool bfe = match(word, UINT64_C(0x3800000000000000), regs | imm19);
        // These floating operations have exactly one write in bits 0..7.
        const auto fp = word >> 52;
        const bool float_alu = fp == 0x4c6 || fp == 0x5c6 || fp == 0x49a || fp == 0x59a ||
            fp == 0x4c5 || fp == 0x5c5 || fp == 0x51a || fp == 0x61a || fp == 0x5d0 ||
            (word >> 54) == 0xd8;
        // Scheduled IPA, MOV and MUFU instructions can separate the
        // table index calculation from LDC and BRX. Each writes only dst.
        const auto opcode = word >> 51;
        const bool scalar = (word >> 56) == 0xe0 || opcode == (0x5080 >> 3) ||
                            opcode == (0x5c98 >> 3) || opcode == (0x4c98 >> 3);
        // A global store has no register destination. IADD.X writes dst
        // only, and cannot establish an index bound on its own.
        if (opcode == (0xeed8 >> 3)) continue;
        const bool carry_add = opcode == (0x4c10 >> 3);
        if (!(carry_add || scalar || load || min || shl || add || iscadd || lea || iadd || mask || bfe || float_alu)) {
            return std::nullopt;
        }
        const auto dst = Destination(word);
        if (dst != reg) {
            if (load && load->words == 2 && dst + 1 == reg) {
                return std::nullopt;
            }
            continue;
        }
        if (Predicate(word) != kAlways) {
            return std::nullopt;
        }
        reg = SourceA(word);
        if (!table) {
            if (!load || load->bank != 1 || load->words != 1) {
                return std::nullopt;
            }
            table = load;
            offset = load->offset;
        } else if (shl) {
            const auto count = (word >> 20) & 0x7ffff;
            if (count > 2 || (stride <<= count) > 4) {
                return std::nullopt;
            }
        } else if ((iscadd || lea) && ((word >> 20) & 255) == 255) {
            stride <<= (word >> 39) & 31;
            if (stride > 4) {
                return std::nullopt;
            }
        } else if (add || (iadd && ((word >> 20) & 255) == 255)) {
            if (add) {
                offset += static_cast<std::int64_t>(stride) *
                    std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(word >> 20));
            }
        } else if (min || mask || bfe) {
            auto bound = static_cast<std::uint32_t>((word >> 20) & 0x7ffff);
            if (mask) {
                bound = static_cast<std::uint32_t>(word >> 20);
            } else if (bfe) {
                const auto start = bound & 255;
                const auto bits = start < 32 ? std::min((bound >> 8) & 255, 32 - start) : 0;
                bound = bits < 32 ? (std::uint32_t{1} << bits) - 1 : UINT32_MAX;
            }
            if (stride != 4 || offset < 0 || offset % 4 || bound >= 16384) {
                return std::nullopt;
            }
            return BrxTable{offset, bound + 1, current};
        } else {
            return std::nullopt;
        }
        if (reg == 255) {
            return offset >= 0 && offset % 4 == 0 ? std::optional{BrxTable{offset, 1, current}} : std::nullopt;
        }
    }
    return std::nullopt;
}

inline Result<Graph> BuildGraph(std::span<const std::byte> code, std::span<const std::byte> constants) {
    Graph graph;
    using Stack = std::vector<std::pair<Pc, bool>>; // Target and whether it belongs to PBK.
    std::map<Pc, Stack> stacks{{kEntry, {}}};
    std::vector<Pc> pending{kEntry};
    std::map<Pc, bool> table_interiors;
    bool exits = false;
    const auto read = [&](Pc pc) {
        std::uint64_t word;
        std::memcpy(&word, code.data() + pc, sizeof(word));
        return word;
    };
    const auto enqueue = [&](Pc pc, const Stack& stack, bool leader) -> Status {
        if (pc >= code.size() || pc % 8 != 0 || pc % 32 == 0) {
            return Failf(Errc::kCorrupt, "Maxwell target +0x{:x} lies outside the instruction stream", pc);
        }
        if (leader) {
            graph.leaders.insert(pc);
        }
        const auto [it, inserted] = stacks.try_emplace(pc, stack);
        if (inserted) {
            pending.push_back(pc);
        } else if (it->second != stack) {
            return Failf(Errc::kUnsupported, "Maxwell target +0x{:x} has incompatible reconvergence stacks", pc);
        }
        return {};
    };

    while (!pending.empty()) {
        const auto pc = pending.back();
        pending.pop_back();
        const auto word = read(pc);
        const auto pred = Predicate(word);
        const auto unconditional = pred == kAlways;
        const auto opcode = word & UINT64_C(0xfff0000000000000);
        const auto following = Next(pc);
        const auto& stack = stacks.at(pc);
        auto node = Instruction{word, Flow::kInstruction, following, kExit};
        const auto branch = [&](Pc target, const Stack& next_stack) -> Status {
            node.flow = Flow::kJump;
            node.taken = target;
            graph.dispatch |= target <= pc;
            BIWA_RETURN_IF_ERROR(enqueue(target, next_stack, true));
            return unconditional ? Status{} : enqueue(following, stack, true);
        };
        constexpr auto displacement = UINT64_C(0x00000ffffff00000);
        const bool push_break = opcode == UINT64_C(0xe2a0000000000000);
        if (push_break || opcode == UINT64_C(0xe290000000000000)) {  // PBK or SSY
            if ((word & ~displacement) != opcode || stack.size() == 16) {
                return Failf(Errc::kUnsupported, "unsupported Maxwell {} at +0x{:x}", push_break ? "PBK" : "SSY", pc);
            }
            const auto target = SkipSchedule(BranchBase(pc, word));
            if (target >= code.size() || target % 8 != 0) {
                return Failf(Errc::kCorrupt, "Maxwell {} at +0x{:x} has invalid target +0x{:x}",
                             push_break ? "PBK" : "SSY", pc, target);
            }
            auto pushed = stack;
            pushed.emplace_back(target, push_break);
            node.flow = Flow::kSsy;
            graph.dispatch = true;
            BIWA_RETURN_IF_ERROR(enqueue(following, pushed, false));
        } else if (pred == kNever) {
            BIWA_RETURN_IF_ERROR(enqueue(following, stack, false));
        } else if ((word & ~kPredicate) == UINT64_C(0xe30000000000000f) ||
                   (!unconditional && (word & ~kPredicate) == UINT64_C(0xe30000000000000d))) {  // EXIT / @Pn EXIT.NEU
            node.flow = Flow::kExit;
            exits = true;
            if (!unconditional) {
                BIWA_RETURN_IF_ERROR(enqueue(following, stack, true));
            }
        } else if ((word & ~(displacement | kPredicate)) == UINT64_C(0xe24000000000000f) ||
                   (!unconditional && (word & ~(displacement | kPredicate)) == UINT64_C(0xe24000000000000d))) {
            // BRA or @Pn BRA.NEU. The latter always retains its fallthrough edge.
            BIWA_RETURN_IF_ERROR(branch(SkipSchedule(BranchBase(pc, word)), stack));
        } else if ((word & ~kPredicate) == UINT64_C(0xf0f800000000000f)) {  // SYNC
            if (stack.empty() || stack.back().second) {
                return Failf(Errc::kCorrupt, "Maxwell SYNC at +0x{:x} has no SSY", pc);
            }
            auto popped = stack;
            popped.pop_back();
            graph.dispatch = true;
            BIWA_RETURN_IF_ERROR(branch(stack.back().first, popped));
        } else if ((word & ~kPredicate) == UINT64_C(0xe34000000000000f)) {  // BRK
            auto popped = stack;
            while (!popped.empty() && !popped.back().second) popped.pop_back();
            if (popped.empty()) {
                return Failf(Errc::kCorrupt, "Maxwell BRK at +0x{:x} has no PBK", pc);
            }
            const auto target = popped.back().first;
            popped.pop_back();
            graph.dispatch = true;
            BIWA_RETURN_IF_ERROR(branch(target, popped));
        } else if ((word & ~(displacement | kPredicate | UINT64_C(0xff00))) ==
                   UINT64_C(0xe25000000000000f)) {  // BRX
            const auto table = FindBrxTable(pc, word, read);
            if (!table) {
                return Failf(Errc::kUnsupported, "unrecognized Maxwell BRX table at +0x{:x}", pc);
            }
            const auto offset = static_cast<std::size_t>(table->offset);
            if (offset > constants.size() || table->count > (constants.size() - offset) / 4) {
                return Failf(Errc::kCorrupt, "Maxwell BRX table at +0x{:x} exceeds embedded constants", pc);
            }
            node.flow = Flow::kIndirect;
            node.taken = BranchBase(pc, word);
            graph.dispatch = true;
            for (auto interior = Next(table->proof); interior <= pc; interior = Next(interior)) {
                const bool guard_fallthrough = interior == table->guard_exit;
                const auto [it, inserted] = table_interiors.try_emplace(interior, guard_fallthrough);
                if (!inserted) {
                    it->second &= guard_fallthrough;
                }
            }
            for (unsigned i = 0; i < table->count; ++i) {
                std::uint32_t displacement;
                std::memcpy(&displacement, constants.data() + offset + i * 4, 4);
                const auto target = SkipSchedule(node.taken + displacement);
                graph.indirect_targets[pc].push_back(target);
                BIWA_RETURN_IF_ERROR(enqueue(target, stack, true));
            }
            if (!unconditional) {
                BIWA_RETURN_IF_ERROR(enqueue(following, stack, true));
            }
        } else {
            BIWA_RETURN_IF_ERROR(enqueue(following, stack, false));
        }
        graph.instructions.emplace(pc, node);
    }
    if (!exits) {
        return Fail(Errc::kCorrupt, "Maxwell shader has no reachable EXIT");
    }
    // OpSwitch encodes its word count in 16 bits, with two operands per case.
    if (graph.dispatch && graph.leaders.size() > (UINT16_MAX - 3) / 2) {
        return Fail(Errc::kUnsupported, "Maxwell shader has too many dispatch targets for SPIR-V");
    }
    std::set<Pc> taken_targets;
    for (const auto& [pc, instruction] : graph.instructions) {
        if (instruction.flow == Flow::kJump) {
            taken_targets.insert(instruction.taken);
        }
    }
    for (const auto& [pc, targets] : graph.indirect_targets) {
        taken_targets.insert(targets.begin(), targets.end());
    }
    for (const auto& [pc, guard_fallthrough] : table_interiors) {
        if (graph.leaders.contains(pc) && (!guard_fallthrough || taken_targets.contains(pc))) {
            return Failf(Errc::kUnsupported, "Maxwell control flow enters a BRX table sequence at +0x{:x}", pc);
        }
    }
    return graph;
}

}  // namespace biwa::graphics::maxwell
