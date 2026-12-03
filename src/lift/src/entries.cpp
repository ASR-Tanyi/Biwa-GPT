// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/lift/entries.h"

#include <algorithm>
#include <array>
#include <cstddef>

namespace biwa::lift {

std::string_view EntrySourceName(EntrySource source) {
    static constexpr std::array<std::string_view, 10> kNames = {
        "module entry", "initializer", "symbol", "FDE", "call", "relocation", "address", "coverage", "profile",
        "landing pad",
    };
    return kNames[static_cast<std::size_t>(source)];
}

std::vector<Entry> SeedEntries(const Module& module) {
    std::vector<Entry> entries;
    const auto add = [&](std::uint64_t address, EntrySource source, std::uint64_t from) {
        if (module.text.Contains(address) && address % 4 == 0) {
            entries.push_back({.address = address, .source = source, .from = from});
        }
    };
    add(module.text.begin, EntrySource::kModuleEntry, module.text.begin);
    if (module.init) {
        add(*module.init, EntrySource::kInitializer, module.dynamic);
    }
    for (std::size_t i = 0; i < module.symbols.size(); ++i) {
        const Symbol& symbol = module.symbols[i];
        const bool assembly_export = symbol.type == kSymbolNoType && !symbol.name.empty() &&
            (symbol.binding == kBindingGlobal || symbol.binding == kBindingWeak) &&
            (symbol.visibility == kVisibilityDefault || symbol.visibility == kVisibilityProtected);
        if (symbol.defined && symbol.section < kFirstSpecialSection &&
            (symbol.type == kSymbolFunction || assembly_export)) {
            add(symbol.value, EntrySource::kSymbol, i);
        }
    }
    for (std::size_t i = 0; i < module.fdes.size(); ++i) {
        add(module.fdes[i].begin, EntrySource::kFde, i);
    }
    for (const auto address : module.landing_pads) {
        add(address, EntrySource::kLandingPad, address);
    }
    for (const Relocation& relocation : module.relocations) {
        const auto target = static_cast<std::uint64_t>(relocation.addend);
        if (relocation.type == kRelocRelative) {
            add(target, EntrySource::kRelocation, relocation.offset);
        } else if ((relocation.type == kRelocAbs64 || relocation.type == kRelocGlobDat ||
                    relocation.type == kRelocJumpSlot) &&
                   relocation.symbol < module.symbols.size() && module.symbols[relocation.symbol].defined &&
                   module.symbols[relocation.symbol].section < kFirstSpecialSection) {
            add(module.symbols[relocation.symbol].value + target, EntrySource::kRelocation, relocation.offset);
        }
    }
    // Keep the first entry at each address: sources were added in order of trust.
    std::ranges::stable_sort(entries, {}, &Entry::address);
    const auto [first, last] = std::ranges::unique(entries, {}, &Entry::address);
    entries.erase(first, last);
    return entries;
}

}  // namespace biwa::lift
