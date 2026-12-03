// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "biwa/core/error.h"
#include "biwa/a64/patch.h"
#include "biwa/nx/nso.h"

namespace biwa::lift {

// A half-open range of offsets from the module's base.
struct Range {
    std::uint64_t begin = 0;
    std::uint64_t end = 0;

    [[nodiscard]] bool Contains(std::uint64_t offset) const { return offset >= begin && offset < end; }
    [[nodiscard]] std::uint64_t Size() const { return end - begin; }
};

// ELF symbol types and bindings the analysis looks at.
inline constexpr std::uint8_t kSymbolNoType = 0;    // STT_NOTYPE
inline constexpr std::uint8_t kSymbolObject = 1;    // STT_OBJECT
inline constexpr std::uint8_t kSymbolFunction = 2;  // STT_FUNC
inline constexpr std::uint8_t kSymbolTls = 6;       // STT_TLS
inline constexpr std::uint8_t kSymbolIfunc = 10;    // STT_GNU_IFUNC
inline constexpr std::uint8_t kBindingLocal = 0;    // STB_LOCAL
inline constexpr std::uint8_t kBindingGlobal = 1;  // STB_GLOBAL
inline constexpr std::uint8_t kBindingWeak = 2;     // STB_WEAK
inline constexpr std::uint8_t kVisibilityDefault = 0;    // STV_DEFAULT
inline constexpr std::uint8_t kVisibilityProtected = 3;  // STV_PROTECTED
inline constexpr std::uint16_t kFirstSpecialSection = 0xff00;  // SHN_LORESERVE
inline constexpr std::uint16_t kAbsoluteSection = 0xfff1;

// A dynamic symbol (.dynsym).
struct Symbol {
    std::string name;
    std::uint64_t value = 0;  // module-relative for ordinary definitions, literal for SHN_ABS
    std::uint64_t size = 0;
    std::uint8_t type = 0;     // STT_*
    std::uint8_t binding = 0;  // STB_*
    bool defined = false;
    std::uint16_t section = 0;  // st_shndx
    std::uint8_t visibility = kVisibilityDefault;  // ELF64_ST_VISIBILITY(st_other)
};

// AArch64 relocation types.
inline constexpr std::uint32_t kRelocAbs64 = 257;      // R_AARCH64_ABS64
inline constexpr std::uint32_t kRelocGlobDat = 1025;   // R_AARCH64_GLOB_DAT
inline constexpr std::uint32_t kRelocJumpSlot = 1026;  // R_AARCH64_JUMP_SLOT
inline constexpr std::uint32_t kRelocRelative = 1027;  // R_AARCH64_RELATIVE

// A dynamic relocation. RELR entries become kRelocRelative with the addend read from the image.
struct Relocation {
    std::uint64_t offset = 0;  // the place, from the module's base
    std::uint32_t type = 0;
    std::uint32_t symbol = 0;  // index into Module::symbols; 0 for none
    std::int64_t addend = 0;

    bool operator==(const Relocation&) const = default;
};

// A function's unwind entry: an .eh_frame FDE.
struct Fde {
    std::uint64_t begin = 0;  // the function's first instruction, from the module's base
    std::uint64_t size = 0;
    std::uint64_t lsda = 0;  // its language-specific data (C++ exception tables); 0 for none

    bool operator==(const Fde&) const = default;
};

// A module as the analysis sees it: the memory image of an NSO with its segments, dynamic symbols,
// relocations and unwind entries (docs/design/04-cpu-recompiler.md, "Analysis: finding
// functions"). Offsets count from the module's base; the image starts there.
struct Module {
    std::array<std::uint8_t, 0x20> build_id{};
    std::vector<std::byte> image;
    Range text;
    Range rodata;
    Range data;
    Range bss;        // Logical BSS from MOD0.
    Range zero_fill;  // The NSO header reserves this writable tail after the file-backed data.
    Range mod0;       // The mandatory MOD0 header fields, which may be embedded in .text.
    std::optional<std::uint64_t> init;  // DT_INIT, relative to the module base.
    Range init_array;                  // DT_INIT_ARRAY, an array of guest pointers.
    std::uint64_t dynamic = 0;            // .dynamic
    std::vector<Symbol> symbols;          // .dynsym, the null symbol first
    std::vector<Relocation> relocations;  // DT_RELA, DT_RELR, then DT_JMPREL (the PLT's)
    std::vector<Fde> fdes;                // those .eh_frame_hdr's search table lists, by address
    std::vector<std::uint64_t> landing_pads;  // distinct LSDA destinations, by address
};

// Reads the module's layout, .dynamic, symbols, relocations and FDEs. Errc::kCorrupt when MOD0,
// the dynamic section or a table it points to is missing, out of the image or malformed, or an
// FDE disagrees with .eh_frame_hdr; Errc::kUnsupported for REL (not RELA) relocations and for
// unwind data in forms compilers do not emit for the console (no search table, 64-bit entries,
// indirect or text-relative pointers).
Result<Module> LoadModule(nx::Nso nso);
Status ApplyCodePatches(Module& module, std::span<const BiwaCodePatch> patches);

}  // namespace biwa::lift
