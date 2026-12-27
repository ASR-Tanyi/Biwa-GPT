// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstdint>
#include <initializer_list>
#include <iostream>
#include <span>
#include <stdexcept>

#include "biwa/lift/emitter.h"

namespace {

using namespace biwa::lift;

constexpr std::uint32_t kRet = 0xd65f03c0;

Module MakeText(std::span<const std::uint32_t> words) {
    Module module;
    module.text = {0, words.size_bytes()};
    const auto bytes = std::as_bytes(words);
    module.image.assign(bytes.begin(), bytes.end());
    return module;
}

bool CheckAddress(std::initializer_list<std::uint32_t> code, std::uint64_t address, bool expected) {
    std::array<std::uint32_t, 1025> words{};
    std::ranges::copy(code, words.begin());
    words[0x40 / 4] = kRet;  // Direct call target.
    words[0x100 / 4] = kRet;
    words[0x1000 / 4] = kRet;
    const auto module = MakeText(words);
    const auto analysis = Analyze(module, {{.address = 0}});
    const auto entry = std::ranges::find(analysis.entries, address, &Entry::address);
    if ((entry != analysis.entries.end() && entry->source == EntrySource::kAddress) != expected) {
        std::cerr << "Incorrect ADRP-derived entry at " << std::hex << address << '\n';
        return false;
    }
    return true;
}

bool CheckReturnAddress() {
    const std::array<std::uint32_t, 3> words{0x94000002, 0, kRet};  // BL 8; the caller ends at 4.
    auto module = MakeText(words);
    module.fdes = {{.begin = 0, .size = 4}, {.begin = 8, .size = 4}};
    const PortRevision port{.module = "main"};
    const auto source = EmitModule(module, Analyze(module, SeedEntries(module)), port);
    if (!source.contains("c->x[30] = ctx->base + UINT64_C(0x4)")) {
        return false;
    }
    module = MakeText(std::array<std::uint32_t, 1>{0xd63f03c0});  // BLR X30 at the end of .text.
    const auto indirect = EmitModule(module, Analyze(module, SeedEntries(module)), port);
    const auto target = indirect.find("c->pc = sem_x(c, 30)");
    const auto link = indirect.find("c->x[30] = ctx->base + UINT64_C(0x4)");
    module = MakeText(std::array<std::uint32_t, 1>{0xd503201f});  // NOP at the end of .text.
    const auto fallthrough = EmitModule(module, Analyze(module, SeedEntries(module)), port);
    return target < link && link != std::string::npos &&
           fallthrough.contains("c->pc = ctx->base + UINT64_C(0x4)");
}

bool CheckChunkEmission() {
    const std::array<std::uint32_t, 6> words{0xb4000040, 0xd503201f, 0xd503201f, 0xd503201f, 0xf9400040, kRet};
    const auto module = MakeText(words);  // CBZ X0, 8; fallthrough into the second chunk; LDR X0, [X2].
    const auto analysis = Analyze(module, SeedEntries(module));
    PortRevision port{.module = "main"};
    auto emit = [&](std::map<std::uint64_t, std::string>& chunks) {
        return EmitModuleChunks(module, analysis, port, [&](std::uint64_t offset, std::string_view source) {
            chunks.emplace(offset, source);
        }, 16);
    };
    std::map<std::uint64_t, std::string> original;
    const auto descriptor = emit(original);
    port.hooks.emplace(16, PortBinding{"biwa_port_chunk_hook", false});
    std::map<std::uint64_t, std::string> changed;
    if (emit(changed) != descriptor || original.size() != 2 || changed.size() != 2 ||
        original.at(0) != changed.at(0) || original.at(16) == changed.at(16) ||
        !original.at(0).contains("goto block_8") || !original.at(0).contains("biwa_nso_next_block(ctx)") ||
        !original.at(0).contains("c->pc = ctx->base + UINT64_C(0x10)") ||
        !original.at(16).contains("BIWA_MEM_LOAD(ctx") || original.at(16).contains("biwa_nso_load_store")) {
        std::cerr << "Local edges, direct loads, and fixed code chunks must be emitted independently\n";
        return false;
    }
    return true;
}

bool CheckByteSwitch() {
    // LDRB W1,[X0]; LSR W2,W1,#6; ADR X3,table; ADR X4,cases;
    // LDRB W5,[X3,X2]; ADD X4,X4,X5,LSL #2; BR X4.
    const auto check = [](std::uint32_t load, std::uint32_t shift, std::uint32_t table, bool expected) {
        const std::array words{load, shift, 0x10000103u, 0x10000084u, 0x38626865u, 0x8b050884u,
                               0xd61f0080u, kRet, kRet, kRet, table};
        auto module = MakeText(words);
        module.text.end = 40;
        module.fdes = {{.begin = 0, .size = 40}};
        const auto analysis = Analyze(module, {{.address = 0}});
        const auto& tables = analysis.functions.at(0).jump_tables;
        if (!expected) return tables.empty();
        return tables.size() == 1 && tables.front().count == 4 &&
               tables.front().targets == std::vector<std::uint64_t>{28, 32, 36};
    };
    return check(0x39400001, 0x53067c22, 0x01020100, true) &&
           check(0x39c00001, 0x53067c22, 0x01020100, false) &&  // LDRSB
           check(0x79400001, 0x53067c22, 0x01020100, false) &&  // LDRH
           check(0x39400001, 0x53067c62, 0x01020100, false) &&  // Unrelated source
           check(0x39400001, 0x53057c22, 0x01020100, false) &&  // Truncated table
           check(0x39400001, 0x53067c22, 0xff020100, false);    // Invalid target
}

bool CheckHintsAndPatches() {
    // The data's bytes decode as RET. A hinted BR reaches across that data.
    const auto module = MakeText(std::array<std::uint32_t, 3>{0xd61f0000, kRet, kRet});
    const AnalysisHints hints{.data_ranges = {{4, 8}}, .jump_tables = {{0, {8}}}};
    const auto analysis = Analyze(module, {{.address = 0}, {.address = 4}}, hints);
    if (analysis.functions.size() != 1 || analysis.functions[0].blocks.size() != 2 ||
        analysis.functions[0].blocks[1].begin != 8) {
        std::cerr << "Analysis must reach the hinted target and skip declared data\n";
        return false;
    }
    auto image = module;
    const std::array patches{BiwaCodePatch{0, 0xd61f0000, kRet}, BiwaCodePatch{8, 0, kRet}};
    if (ApplyCodePatches(image, patches) || module.image != image.image) {
        std::cerr << "A mismatched patch must leave the image intact\n";
        return false;
    }
    PortRevision port;
    port.patches.push_back(patches[0]);
    if (!ApplyCodePatches(image, port.patches)) {
        return false;
    }
    const auto source = EmitModule(image, Analyze(image, SeedEntries(image)), port);
    return source.contains("c->pc = sem_x(c, 30)") && source.contains(".patches = code_patches");
}

bool CheckLibnxText() {
    const std::array<std::uint32_t, 15> words{
        0x10000040, kRet,  // ADR X0, 8; RET.
        0x30444f4d, 0, 0, 0, 0, 0, 0,  // The MOD0 magic also decodes as an instruction.
        0xd503241f, 0xd503245f, 0xd503249f, 0xd50324df, 0xd503229f, kRet,
    };
    auto module = MakeText(words);
    module.mod0 = {8, 8 + biwa::nx::Mod0::kSize};
    const auto analysis = Analyze(module, {{.address = 0}, {.address = 0x24}});
    if (analysis.entries.size() != 2 || analysis.entries[1].address != 0x24 ||
        !EmitModule(module, analysis, PortRevision{.module = "main"}).contains("sem_csdb();")) {
        std::cerr << "The lifter must skip MOD0 data in .text and lower BTI and CSDB hints\n";
        return false;
    }
    return true;
}

bool CheckUnsupportedFallback() {
    const auto module = MakeText(std::array<std::uint32_t, 3>{0xd2800020, 0x4e22a420, kRet});
    const auto analysis = Analyze(module, SeedEntries(module));  // MOV X0, 1; SMAXP; RET.
    PortRevision port;
    try {
        (void)EmitModule(module, analysis, port);
        std::cerr << "Strict lifting must reject unported instructions\n";
        return false;
    } catch (const std::runtime_error&) {
        port.fallback_on_unsupported = true;
    }
    const auto source = EmitModule(module, analysis, port);
    const auto write = source.find("c->x[0] =");
    const auto pc = source.find("c->pc = ctx->base + UINT64_C(0x4)");
    const auto fallback = source.find("biwa_nso_fallback(c, ctx, true)");
    return write < pc && pc < fallback && fallback != std::string::npos;
}

}  // namespace

int main() {
    constexpr std::uint32_t adrp_x0 = 0x90000000;
    constexpr std::uint32_t add_x0 = 0x91040001;  // ADD X1, X0, #0x100
    return CheckByteSwitch() && CheckReturnAddress() && CheckChunkEmission() && CheckHintsAndPatches() && CheckLibnxText() &&
           CheckUnsupportedFallback() &&
           CheckAddress({adrp_x0, add_x0, kRet}, 0x100, true) &&
           CheckAddress({adrp_x0, 0xd2800000, add_x0, kRet}, 0x100, false) &&  // MOVZ X0
           CheckAddress({adrp_x0, 0xf9400040, add_x0, kRet}, 0x100, false) &&  // LDR X0
           CheckAddress({adrp_x0, 0x9400000f, add_x0, kRet}, 0x100, false) &&  // BL 0x40
           CheckAddress({adrp_x0, 0xd63f0020, add_x0, kRet}, 0x100, false) &&  // BLR X1
           CheckAddress({0x90000013, 0x9400000f, 0x91040261, kRet}, 0x100, true) &&  // X19 survives BL.
           CheckAddress({0x9000001f, 0x910403e1, kRet}, 0x100, false) &&  // ADRP XZR; ADD X1, SP
           CheckAddress({adrp_x0, 0x91400401, kRet}, 0x1000, false) ? 0 : 1;  // ADD X1, X0, #1, LSL #12
}
