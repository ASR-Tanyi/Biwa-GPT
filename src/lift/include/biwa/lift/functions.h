// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <cstdint>
#include <map>
#include <vector>

#include "biwa/lift/entries.h"
#include "biwa/lift/module.h"

namespace biwa::lift {

// How a basic block ends.
enum class BlockExit : std::uint8_t {
    kFallthrough,  // into the next block, which another branch also enters
    kBranch,       // B within the function: to `target`
    kConditional,  // B.cond, CBZ, CBNZ, TBZ, TBNZ: to `target` or the next block
    kTailCall,     // B to another function: `target`
    kReturn,       // RET
    kIndirect,     // BR that is neither of the next two: an indirect jump through dispatch
    kTrap,         // BRK, or a word that is not an instruction Biwa runs (raises an exception)
    kOutOfRange,   // falls off the end of its FDE or of .text (after a call that does not return)
    kJumpTable,    // BR through a jump table: `target` is the table (Function::jump_tables)
    kImport,       // a PLT stub's BR: a tail call to what the GOT slot at `target` holds
};

struct Block {
    std::uint64_t begin = 0;
    std::uint64_t end = 0;  // one past the last instruction
    BlockExit exit = BlockExit::kFallthrough;
    std::uint64_t target = 0;  // for kBranch, kConditional, kTailCall, kJumpTable and kImport

    bool operator==(const Block&) const = default;
};

// A jump table found by slicing back from its BR: entry i (of `count`) is `entry_size` bytes at
// table + i * entry_size, sign- or zero-extended, and the target is base + (entry << shift).
struct JumpTable {
    std::uint64_t branch = 0;  // the BR
    std::uint64_t table = 0;
    std::uint64_t base = 0;
    unsigned entry_size = 0;
    bool is_signed = false;
    unsigned shift = 0;
    std::uint64_t count = 0;
    std::vector<std::uint64_t> targets;  // sorted, without repeats

    bool operator==(const JumpTable&) const = default;
};

struct Function {
    std::uint64_t entry = 0;
    std::vector<Block> blocks;           // by address; code shared with other functions is in each
    std::vector<std::uint64_t> calls;    // BL targets, sorted, without repeats
    std::vector<JumpTable> jump_tables;  // by branch address
};

struct Analysis {
    std::vector<Entry> entries;       // the seeds and every entry the descent found, by address
    std::vector<Function> functions;  // one per entry, in the same order
    std::vector<Entry> rejected;      // entries whose first word is not an instruction
};

struct AnalysisHints {
    std::vector<Range> data_ranges;  // Aligned, sorted ranges in .text that contain data.
    std::map<std::uint64_t, std::vector<std::uint64_t>> jump_tables;  // BR offset to its verified targets.
    bool discover_entries = true;  // Discover callees and other entry points outside the supplied seeds.
};

// Recursive descent from `seeds` (docs/design/04-cpu-recompiler.md, "Analysis: finding
// functions"). BL targets, the targets of B out of the branch's FDE, and ADR / ADRP + ADD
// constants in .text outside every FDE (or at an FDE's start) become entries too. A B out of its FDE, or to an entry
// that starts an FDE (or has none), is a tail call; conditional branches stay in the function. A block also ends where
// its FDE ends, so code after a call that does not return is not followed into the next function.
Analysis Analyze(const Module& module, const std::vector<Entry>& seeds, const AnalysisHints& hints = {});

}  // namespace biwa::lift
