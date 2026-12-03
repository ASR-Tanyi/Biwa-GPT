// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <cstdint>
#include <string_view>
#include <vector>

#include "biwa/lift/module.h"

namespace biwa::lift {

// Where a function entry was found, most trusted first (docs/design/04-cpu-recompiler.md,
// "Analysis: finding functions").
enum class EntrySource : std::uint8_t {
    kModuleEntry,  // the start of .text
    kInitializer,  // DT_INIT
    kSymbol,       // a defined STT_FUNC dynamic symbol
    kFde,          // the start of an .eh_frame FDE
    kCall,         // a BL target
    kRelocation,   // a relocation's target in .text: vtables, function-pointer tables
    kAddress,      // an ADR or ADRP + ADD constant
    kCoverage,     // an address an earlier run entered the interpreter at
    kProfile,      // an extra entry from the game profile
    kLandingPad,   // an exception continuation in the LSDA
};

std::string_view EntrySourceName(EntrySource source);

struct Entry {
    std::uint64_t address = 0;  // from the module's base
    EntrySource source = EntrySource::kModuleEntry;
    // What gave it: the index of the symbol or FDE, or the offset of the relocation's place or
    // of the instruction.
    std::uint64_t from = 0;

    bool operator==(const Entry&) const = default;
};

// The entries the module's own tables give: the module entry, DT_INIT, function symbols, FDE starts, landing pads and
// relocation targets (RELATIVE addends; ABS64, GLOB_DAT and JUMP_SLOT on symbols the module
// defines). One per address, from its most trusted source (the first of that source), sorted by
// address. Addresses outside .text or not a multiple of 4 are left out.
std::vector<Entry> SeedEntries(const Module& module);

}  // namespace biwa::lift
