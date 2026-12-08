// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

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

inline Result<Graph> BuildGraph(std::span<const std::byte> code, std::span<const std::byte> constants) {
    Graph graph;
    using Stack = std::vector<Pc>;
    std::map<Pc, Stack> stacks{{kEntry, {}}};
    std::vector<Pc> pending{kEntry};
    std::set<Pc> table_interiors;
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
        if (opcode == UINT64_C(0xe290000000000000)) {  // SSY
            if ((word & ~displacement) != opcode || stack.size() == 16) {
                return Failf(Errc::kUnsupported, "unsupported Maxwell SSY at +0x{:x}", pc);
            }
            const auto target = SkipSchedule(BranchBase(pc, word));
            if (target >= code.size() || target % 8 != 0) {
                return Failf(Errc::kCorrupt, "Maxwell SSY at +0x{:x} has invalid target +0x{:x}", pc, target);
            }
            auto pushed = stack;
            pushed.push_back(target);
            node.flow = Flow::kSsy;
            graph.dispatch = true;
            BIWA_RETURN_IF_ERROR(enqueue(following, pushed, false));
        } else if (pred == kNever) {
            BIWA_RETURN_IF_ERROR(enqueue(following, stack, false));
        } else if ((word & ~kPredicate) == UINT64_C(0xe30000000000000f)) {  // EXIT
            node.flow = Flow::kExit;
            exits = true;
            if (!unconditional) {
                BIWA_RETURN_IF_ERROR(enqueue(following, stack, true));
            }
        } else if ((word & ~(displacement | kPredicate)) == UINT64_C(0xe24000000000000f)) {  // BRA
            BIWA_RETURN_IF_ERROR(branch(SkipSchedule(BranchBase(pc, word)), stack));
        } else if ((word & ~kPredicate) == UINT64_C(0xf0f800000000000f)) {  // SYNC
            if (stack.empty()) {
                return Failf(Errc::kCorrupt, "Maxwell SYNC at +0x{:x} has no SSY", pc);
            }
            auto popped = stack;
            popped.pop_back();
            graph.dispatch = true;
            BIWA_RETURN_IF_ERROR(branch(stack.back(), popped));
        } else if ((word & ~(displacement | kPredicate | UINT64_C(0xff00))) ==
                   UINT64_C(0xe25000000000000f)) {  // BRX
            // Recover the immediate-bounded, word-indexed embedded constant table. No edge may
            // enter after the clamp, since that would bypass the proof of the table bounds.
            const auto load_pc = Previous(pc);
            const auto shift_pc = load_pc > kEntry ? Previous(load_pc) : 0;
            const auto clamp_pc = shift_pc > kEntry ? Previous(shift_pc) : 0;
            if (clamp_pc < kEntry || load_pc >= pc) {
                return Failf(Errc::kUnsupported, "unbounded Maxwell BRX at +0x{:x}", pc);
            }
            const auto load_word = read(load_pc);
            const auto shift = read(shift_pc);
            const auto clamp = read(clamp_pc);
            const auto load = DecodeConstantLoad(load_word);
            const auto reg = SourceA(word);
            const auto index = SourceA(load_word);
            if (!load || load->bank != 1 || load->words != 1 || load->offset < 0 || load->offset % 4 ||
                Destination(load_word) != reg || reg == 255 || index == 255 ||
                !IsImmediateShiftLeft(shift) || ((shift >> 20) & 0x7ffff) != 2 ||
                Destination(shift) != index || !IsUnsignedImmediateMin(clamp) ||
                Destination(clamp) != SourceA(shift)) {
                return Failf(Errc::kUnsupported, "unrecognized Maxwell BRX table at +0x{:x}", pc);
            }
            const auto count = 1u + static_cast<unsigned>((clamp >> 20) & 0x7ffff);
            if (static_cast<std::size_t>(load->offset) + count * 4 > constants.size()) {
                return Failf(Errc::kCorrupt, "Maxwell BRX table at +0x{:x} exceeds embedded constants", pc);
            }
            node.flow = Flow::kIndirect;
            node.taken = BranchBase(pc, word);
            graph.dispatch = true;
            table_interiors.insert({shift_pc, load_pc, pc});
            for (unsigned i = 0; i < count; ++i) {
                std::uint32_t displacement;
                std::memcpy(&displacement, constants.data() + load->offset + i * 4, 4);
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
    for (auto pc : table_interiors) {
        if (graph.leaders.contains(pc)) {
            return Failf(Errc::kUnsupported, "Maxwell control flow enters a BRX table sequence at +0x{:x}", pc);
        }
    }
    return graph;
}

}  // namespace biwa::graphics::maxwell
