// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstring>
#include <iostream>
#include <string>
#include <string_view>
#include <utility>

#include "biwa/core/file.h"
#include "biwa/graphics/maxwell.h"
#include "support/maxwell_compute.h"
#include "support/maxwell_sampled.h"

namespace {

using biwa::graphics::ShaderStage;
using biwa::graphics::TranslateMaxwell;

bool HasOpcode(std::span<const std::uint32_t> spirv, unsigned opcode) {
    for (std::size_t i = 5; i < spirv.size();) {
        const auto words = spirv[i] >> 16;
        if (words == 0 || words > spirv.size() - i) {
            return false;
        }
        if ((spirv[i] & 0xffff) == opcode) {
            return true;
        }
        i += words;
    }
    return false;
}

bool CheckTextureAndOutputForms() {
    using namespace biwa::graphics;
    auto header = biwa::test::kSampledFragment.header;
    auto code = std::to_array<std::uint64_t>({
        0, 0x010000000007f004, 0x010000000007f005, 0x010000000007f006,
        0, 0xda50008020570400, 0xf0f0000000070002, 0xe30000000007000f,
    });
    const auto translate = [&] {
        std::array<std::byte, kMaxwellHeaderSize + sizeof(code)> image{};
        std::memcpy(image.data(), header.data(), kMaxwellHeaderSize);
        std::memcpy(image.data() + kMaxwellHeaderSize, code.data(), sizeof(code));
        return TranslateMaxwell(image);
    };
    const auto fetch = translate();
    if (!fetch || !fetch->sampled_2d[0] || !HasOpcode(fetch->spirv, 95)) return false;
    code[5] = 0xdf00008020570400; // Gather red into two register pairs.
    code[6] = 0xdf5800812ff70407; // Unclamped LOD.
    const auto gather = translate();
    if (!gather || !HasOpcode(gather->spirv, 96) || !HasOpcode(gather->spirv, 105)) return false;
    code[5] = 0xd870008020670400; // Explicit level from R6.
    code[6] = 0x589b03800ff70407; // FSET.LEU
    header[18] = 0xff;
    const auto colors = translate();
    if (!colors || !HasOpcode(colors->spirv, 88) || !HasOpcode(colors->spirv, 189)) return false;
    header[18] = 0;
    header[19] = 2;
    code[5] = 0x5c98078000470001; // Depth-only output lives in R1.
    const auto depth = translate();
    if (!depth || !HasOpcode(depth->spirv, 62)) return false;
    header[19] = 1; // Sample-mask export is a different interface.
    return !translate();
}

bool CheckCompute(const char* dump) {
    using namespace biwa::graphics;
    const auto code = std::as_bytes(std::span(biwa::test::kComputeCode));
    std::array<MaxwellImageFormat, kMaxwellImageSlots> formats{};
    formats[0] = formats[1] = MaxwellImageFormat::kRgba8Unorm;
    const auto shader = TranslateMaxwellCompute(code, biwa::test::kComputeLayout, formats);
    if (!shader) {
        std::cerr << shader.error() << '\n';
        return false;
    }
    if (shader->stage != ShaderStage::kCompute || !shader->compute || !shader->images[0].read ||
        !shader->images[1].write || !shader->images[1].query || !HasOpcode(shader->spirv, 98) ||
        !HasOpcode(shader->spirv, 99) || !HasOpcode(shader->spirv, 224)) {
        return false;
    }
    formats[1] = MaxwellImageFormat::kUnbound;
    if (TranslateMaxwellCompute(code, biwa::test::kComputeLayout, formats)) {
        return false;
    }
    auto invalid_layout = biwa::test::kComputeLayout;
    invalid_layout.local_size[2] = 0;
    if (TranslateMaxwellCompute(code, invalid_layout, formats)) {
        return false;
    }
    return !dump || biwa::WriteFileAtomic(dump, std::as_bytes(std::span(shader->spirv))).has_value();
}

bool CheckShadow(const char* dump) {
    using namespace biwa::graphics;
    auto code = biwa::test::kShadowCode;
    std::array<std::byte, kMaxwellHeaderSize + sizeof(code)> image{};
    std::memcpy(image.data(), biwa::test::kSampledFragment.header.data(), kMaxwellHeaderSize);
    const auto translate = [&] {
        std::memcpy(image.data() + kMaxwellHeaderSize, code.data(), sizeof(code));
        return TranslateMaxwell(image);
    };
    const auto shader = translate();
    if (!shader || !shader->uses_subgroup || !shader->depth_compare_2d_array[0] ||
        shader->GraphicsTextures().count() != 1 || !HasOpcode(shader->spirv, 89) ||
        !HasOpcode(shader->spirv, 339) || !HasOpcode(shader->spirv, 345)) return false;
    code[9] = biwa::test::kSampledFragment.code[3];  // Cannot mix 2D color and array shadow on one slot.
    if (translate()) return false;
    code[9] = 0xebf9000000c70402;  // RED.MIN.U128 is not a 32-bit atomic OR.
    const auto unsupported = translate();
    if (unsupported || unsupported.error().message().find("unsupported Maxwell opcode") == std::string::npos) return false;
    return !dump || biwa::WriteFileAtomic(dump, std::as_bytes(std::span(shader->spirv))).has_value();
}

bool CheckReduction(const char* dump) {
    using namespace biwa::graphics;
    auto code = biwa::test::kReductionCode;
    const auto translate = [&](unsigned x) {
        return TranslateMaxwellCompute(std::as_bytes(std::span(code)), {{x, 2, 1}, 0}, {});
    };
    // A provably partial warp folds away the full-mask branch. Otherwise
    // the compute shader must keep both ballot and shuffle operations.
    const auto retains_warp = [&](unsigned x) {
        const auto full = translate(x);
        return full && full->uses_subgroup && HasOpcode(full->spirv, 339) && HasOpcode(full->spirv, 345);
    };
    const auto shader = translate(4);
    if (!shader || shader->uses_subgroup || !HasOpcode(shader->spirv, 236) || !HasOpcode(shader->spirv, 238) ||
        !shader->buffers[17].read || !shader->buffers[17].write || !retains_warp(16)) return false;
    code[9] |= 3; // The RED would expose the ballot as data.
    if (!retains_warp(4)) return false;
    code = biwa::test::kReductionCode;
    code[7] |= 7ull << 3;
    code[11] |= 7ull << 16; // An exit guarded by !PT is never taken.
    if (!retains_warp(4)) return false;
    code = biwa::test::kReductionCode;
    code[11] ^= 1ull << 16; // Exit uses a different predicate.
    if (!retains_warp(4)) return false;
    code[6] |= 1ull << 48; // VOTE.ANY also produces the mask.
    if (!retains_warp(4)) return false;
    code[6] |= 1ull << 49; // Reserved vote mode.
    return !translate(4) && (!dump || biwa::WriteFileAtomic(dump, std::as_bytes(std::span(shader->spirv))).has_value());
}

bool CheckTrig(const char* dump) {
    using namespace biwa::graphics;
    constexpr auto program = std::to_array<std::uint64_t>({
        0, 0x4c9807800c870000, 0x4c9807800c970001, 0x010c02000007f004, // SSBO 1, angle
        0, 0x5c90000000470005, 0x5080000000070502, 0x5080000000170503, // RRO.SINCOS, COS, SIN
        0, 0xeedd200000070002, 0xe30000000007000f, 0,                   // STG.E.64, EXIT
    });
    auto code = program;
    const auto translate = [&] {
        return TranslateMaxwellCompute(std::as_bytes(std::span(code)), biwa::test::kResourcesLayout, {});
    };
    const auto shader = translate();
    if (!shader) {
        std::cerr << shader.error() << '\n';
        return false;
    }
    // An old reduction survives only where the guarded MOV did not execute.
    auto guarded = std::to_array<std::uint64_t>({
        0, program[1], program[2], program[3],
        0, program[5], 0x5c98078000400005, 0x5c98078000470006, // @P0 MOV R5, R4 then independent MOV
        0, 0xe24000000080000f, 0x5c98078000470005, 0xeedc200000070005, // @P0 BRA to STG, MOV R5, R4, STG
        0, 0xe30000000007000f, 0, 0,
    });
    const auto check_guard = [&] {
        return TranslateMaxwellCompute(std::as_bytes(std::span(guarded)), biwa::test::kResourcesLayout, {});
    };
    if (!check_guard()) return false;
    guarded[9] ^= 8ull << 16; // Opposite predicate can expose the intermediate.
    if (check_guard()) return false;
    guarded[9] ^= 8ull << 16;
    guarded[7] = 0x5bb283800ff70407; // FSETP redefines P0.
    if (check_guard()) return false;
    guarded[7] = program[5]; // A new reduction invalidates the overwrite.
    if (check_guard()) return false;
    guarded[7] = 0x5c98078000470006;
    guarded[6] = 0x7a0400000000ff05; // @P0 overwrites only the low half.
    if (check_guard()) return false;
    guarded[6] = 0xe24000000081000f; // @P1 skips the guarded MOV.
    guarded[7] = 0x5c98078000400005;
    if (check_guard()) return false;
    guarded[6] = 0x5c98078000480005; // @!P0 MOV R5, R4
    guarded[7] = 0x0400000020000405; // @P0 LOP32I.AND R5, R4, 2
    guarded[9] = 0xeedc200000070005; // Both arms overwrote R5 before this store.
    if (!check_guard()) return false;
    guarded[7] |= 8ull << 16; // Both writes now require !P0.
    if (check_guard()) return false;
    code[5] &= ~(15ull << 16); // @P0 RRO
    code[6] &= ~(15ull << 16); // @P0 COS
    code[7] &= ~(15ull << 16); // @P0 SIN
    if (!translate()) return false;
    code[7] |= 8ull << 16; // @!P0 SIN cannot rely on @P0 RRO.
    if (translate()) return false;
    code = program;
    code[5] |= 1ull << 39; // RRO.EX2 cannot feed COS.
    if (translate()) return false;
    code = program;
    code[5] &= ~(15ull << 16); // Skipping the reduction leaves an unproven angle.
    if (translate()) return false;
    code = program;
    code[9] = 0xeedc200000070005; // STG cannot expose intermediate bits.
    if (translate()) return false;
    code = program;
    code[6] = 0x7a0400000007ff05; // Overwrite only the low half of R5.
    code[7] = 0x704202800007ff05; // HFMA2.F32 with R5.H0_H0.
    code[9] = 0xeedc200000070005;
    if (!translate()) return false;
    code[7] |= 1ull << 53; // The high half still contains a reduced angle.
    return !translate() && (!dump || biwa::WriteFileAtomic(dump, std::as_bytes(std::span(shader->spirv))).has_value());
}

bool CheckComputeResources(const char* dump) {
    using namespace biwa::graphics;
    auto code = biwa::test::kResourcesCode;
    const auto translate = [&] {
        return TranslateMaxwellCompute(std::as_bytes(std::span(code)), biwa::test::kResourcesLayout, {});
    };
    const auto shader = translate();
    if (!shader) {
        std::cerr << shader.error() << '\n';
        return false;
    }
    if (shader->cubes.count() != 1 || !shader->cubes.test(0) || !HasOpcode(shader->spirv, 88) ||
        !shader->buffers[kMaxwellStorageSlots].read || !shader->buffers[kMaxwellStorageSlots + 1].write) {
        return false;
    }
    const auto rejected_address = [&] {
        const auto unknown = translate();
        return !unknown && unknown.error().message().find("single c[0] buffer slot") != std::string::npos;
    };
    code[2] = 0x5c9807800ff70001;  // MOV R1, RZ loses the high word's c[0] provenance.
    if (!rejected_address()) {
        return false;
    }
    code = biwa::test::kResourcesCode;
    code[code.size() - 2] |= UINT64_C(1) << 16;  // @P1 cannot use the address defined under @P0.
    return rejected_address() &&
           (!dump || biwa::WriteFileAtomic(dump, std::as_bytes(std::span(shader->spirv))).has_value());
}

bool CheckRegisterIset(std::span<const std::byte> header) {
    constexpr auto size = biwa::graphics::kMaxwellHeaderSize;
    std::array<std::uint64_t, 8> code{
        0, 0x010000000007f00f,  // MOV32I R15, 0
        0x5b5513800ff70f11,     // ISET.EQ.AND.BF R17, R15, RZ, PT
        0xeff07f800707ff11,     // AST a[0x70], R17
        0, 0xe30000000007000f, 0, 0};
    std::array<std::byte, size + sizeof(code)> image{};
    std::memcpy(image.data(), header.data(), size);
    const auto translate = [&] {
        std::memcpy(image.data() + size, code.data(), sizeof(code));
        return TranslateMaxwell(image);
    };
    for (const auto word : {0x5b5513800ff70f11ull, 0x5b55038000f70f11ull}) {
        code[2] = word;
        auto shader = translate();
        if (!shader || !HasOpcode(shader->spirv, 170) || !HasOpcode(shader->spirv, 169) ||
            HasOpcode(shader->spirv, 178)) return false;
    }
    code[2] ^= UINT64_C(1) << 45;  // unsupported predicate combination
    return !translate();
}

bool CheckForwardBranch(std::span<const std::byte> header) {
    constexpr auto header_size = biwa::graphics::kMaxwellHeaderSize;
    std::array<std::uint64_t, 8> code{
        0,
        0x010000000007f000,  // MOV32I R0, 0.0
        0x5b6503800ff7ff07,  // ISETP.EQ.AND P0, PT, RZ, RZ, PT
        0xe24000000100000f,  // @P0 BRA +0x30
        0,
        0x0103f8000007f000,  // MOV32I R0, 1.0
        0xeff07f800707ff00,  // AST a[0x70], R0
        0xe30000000007000f,  // EXIT
    };
    std::array<std::byte, header_size + sizeof(code)> image{};
    std::memcpy(image.data(), header.data(), header_size);
    std::memcpy(image.data() + header_size, code.data(), sizeof(code));
    const auto shader = TranslateMaxwell(image);
    if (!shader || !HasOpcode(shader->spirv, 247) || HasOpcode(shader->spirv, 246)) {
        return false;
    }
    code[3] |= UINT64_C(0x1000) << 20;
    std::memcpy(image.data() + header_size, code.data(), sizeof(code));
    const auto invalid = TranslateMaxwell(image);
    return !invalid && invalid.error().code() == biwa::Errc::kCorrupt;
}

bool CheckDefaultedInputs(const char* path, const char* dump) {
    using namespace biwa::graphics;
    const auto header = biwa::ReadFileBytes(path);
    if (!header || header->size() < kMaxwellHeaderSize) return false;
    std::array<std::uint64_t, 8> code{
        0, 0xefd9ff801207ff00, 0xeff1ff800707ff00, 0xe30000000007000f, 0, 0, 0, 0};
    std::array<std::byte, kMaxwellHeaderSize + sizeof(code)> image{};
    std::memcpy(image.data(), header->data(), kMaxwellHeaderSize);
    const auto translate = [&](VertexClass type, std::uint16_t mask) {
        VertexClasses classes{};
        classes[10] = type;
        std::memcpy(image.data() + kMaxwellHeaderSize, code.data(), sizeof(code));
        return TranslateMaxwell(image, {}, classes, {}, mask);
    };
    // An all-disabled shader has no OpVariable with Input storage class.
    constexpr unsigned slot = 1u << 10;
    for (const auto type : {VertexClass::kDisabled, VertexClass::kFloat, VertexClass::kSInt, VertexClass::kUInt}) {
        const auto shader = translate(type, 0);
        if (!shader || shader->inputs != VertexClasses{} || shader->defaulted_attrib_mask != slot) return false;
        const auto& words = shader->spirv;
        const bool integer = type == VertexClass::kSInt || type == VertexClass::kUInt;
        bool one = false;
        for (std::size_t i = 5; i < words.size();) {
            const auto size = words[i] >> 16;
            const auto op = words[i] & 0xffff;
            if (!size || size > words.size() - i) return false;
            if (op == 59 && size >= 4 && words[i + 3] == 1) return false;
            if (op == 43 && size == 4 && words[i + 3] == (integer ? 1u : 0x3f800000u)) one = true;
            i += size;
        }
        if (!one) return false;
        if (dump && type == VertexClass::kDisabled &&
            !biwa::WriteFileAtomic(dump, std::as_bytes(std::span(words)))) return false;
    }
    const auto enabled = translate(VertexClass::kFloat, slot);
    if (!enabled || enabled->inputs[10] != VertexClass::kFloat || enabled->defaulted_attrib_mask ||
        translate(VertexClass::kDisabled, slot)) return false;
    code[1] = 0xefd87f802fc7ff00ull; // VertexIndex is independent of the generic attribute mask.
    code[2] = 0xeff07f800707ff00ull;
    const auto index = translate(VertexClass::kDisabled, 0);
    if (!index || !index->reads_vertex_index || index->defaulted_attrib_mask) return false;
    for (auto word : {0xefd87f801807ff00ull,  // Generic location 16.
                      0xefd9ff8017c7ff00ull,  // Crosses the end of location 15.
                      0xefd87f802f47ff00ull,  // Unsupported system input.
                      0xefd87f8012070100ull}) {  // Relative ALD.
        code[1] = word;
        if (translate(VertexClass::kDisabled, 0)) return false;
    }
    return true;
}

bool CheckSelector(std::span<const std::byte> header) {
    using namespace biwa::graphics;
    // c12[0] selects a one-based index into two c1 displacements.
    constexpr std::array<std::uint64_t, 16> code{
        0, 0x4c9807b000070000, 0x1c0ffffffff70000, 0x3820038000170000,
        0, 0x3848000000270000, 0xef94001000070000, 0xe25000000007000f,
        0, 0xefd9ff800807ff00, 0xeff1ff800707ff00, 0xe30000000007000f,
        0, 0xefd87f801047ff03, 0xeff07f8007c7ff03, 0xe30000000007000f};
    std::array<std::byte, kMaxwellHeaderSize + sizeof(code)> image{};
    std::memcpy(image.data(), header.data(), kMaxwellHeaderSize);
    std::memcpy(image.data() + kMaxwellHeaderSize, code.data(), sizeof(code));
    constexpr std::array<std::uint32_t, 2> offsets{8, 40};
    const auto constants = std::as_bytes(std::span(offsets));
    const auto plan = VertexSelectors(image, constants, kPositionInput);
    if (plan != std::vector<MaxwellUniformWord>{{9, 0}}) return false;
    auto inputs = kPositionInput;
    inputs[8] = VertexClass::kFloat;
    if (!VertexSelectors(image, constants, inputs).empty()) return false;
    std::array selectors{MaxwellSelector{plan.front(), 1}};
    auto valid = TranslateMaxwell(image, constants, kPositionInput, selectors);
    selectors[0].value = 2;
    auto defaulted = TranslateMaxwell(image, constants, kPositionInput, selectors);
    if (!valid || valid->defaulted_attrib_mask || !defaulted || defaulted->defaulted_attrib_mask != (1u << 8)) {
        return false;
    }
    // Either selector can skip the disabled load. Never fold a predicate
    // whose second input or reaching definition is unknown.
    constexpr std::array<std::uint64_t, 12> guarded{
        0, 0x4c9807b000170000, 0x3665038000170007, 0x4b6520300007ff0f,
        0, 0xe24000000281000f, 0xefd9ff800807ff00, 0xeff1ff800707ff00,
        0, 0xefd87f801047ff03, 0xeff07f8007c7ff03, 0xe30000000007000f};
    std::memcpy(image.data() + kMaxwellHeaderSize, guarded.data(), sizeof(guarded));
    const auto pair = VertexSelectors(image, {}, kPositionInput);
    if (pair != std::vector<MaxwellUniformWord>{{9, 4}, {9, 0}}) return false;
    std::array values{MaxwellSelector{pair[0], 1}, MaxwellSelector{pair[1], 2}};
    if (!TranslateMaxwell(image, {}, kPositionInput, values)) return false;
    values[0].value = 0;
    const auto reached = TranslateMaxwell(image, {}, kPositionInput, values);
    if (!reached || reached->defaulted_attrib_mask != (1u << 8)) return false;
    values[1].value = 0;
    if (!TranslateMaxwell(image, {}, kPositionInput, values)) return false;

    // After reconvergence P0 is reused alone to skip SSBO 0. No attribute
    // is missing. Replacing the NOP with a P0 writer must end the proof.
    std::array<std::uint64_t, 16> reuse{
        0, 0x4c9807b000170000, 0x3665038000170007, 0x4b6520300007ff0f,
        0, 0xe24000000081000f, 0x50b0000000070f00, 0xefd9ff800807ff00,
        0, 0xe24000000208000f, 0x4c1080000447ff04, 0x4c1008000457ff05,
        0, 0xeed4200000070403, 0xeff1ff800707ff00, 0xe30000000007000f};
    std::memcpy(image.data() + kMaxwellHeaderSize, reuse.data(), sizeof(reuse));
    if (!VertexSelectors(image, {}, kPositionInput).empty() ||
        VertexSelectors(image, {}, kPositionInput, 1) != std::vector<MaxwellUniformWord>{{9, 4}}) return false;
    auto one = std::span(values).first(1);
    auto skipped = TranslateMaxwell(image, {}, kPositionInput, one);
    values[0].value = 1;
    auto taken = TranslateMaxwell(image, {}, kPositionInput, one);
    if (!skipped || skipped->graphics_storage.any() || !taken || !taken->graphics_storage[0]) return false;
    // The instance base and scalar LDG can also execute under @P0
    // before a later @!P0 branch that skips a second, unguarded read.
    auto predicated = reuse;
    predicated[7] = 0x4c1080000440ff04;
    predicated[9] = 0x4c1008000450ff05;
    predicated[10] = 0xeed4a00000c00403;
    predicated[11] = 0xe24000000108000f;
    predicated[13] = 0x4c1080000447ff04;
    predicated[14] = 0xeff07f800707ff03;
    std::memcpy(image.data() + kMaxwellHeaderSize, predicated.data(), sizeof(predicated));
    if (VertexSelectors(image, {}, kPositionInput, 1) != std::vector<MaxwellUniformWord>{{9, 4}}) return false;
    values[0].value = 0;
    skipped = TranslateMaxwell(image, {}, kPositionInput, one);
    values[0].value = 1;
    taken = TranslateMaxwell(image, {}, kPositionInput, one);
    if (!skipped || skipped->graphics_storage.any() || !taken || !taken->graphics_storage[0] ||
        !taken->buffers[0].read) return false;
    // A constant-bank comparison can overwrite P1 while P0 remains live.
    reuse[6] = 0x4b65039401c7ff0f;
    std::memcpy(image.data() + kMaxwellHeaderSize, reuse.data(), sizeof(reuse));
    if (VertexSelectors(image, {}, kPositionInput, 1) != std::vector<MaxwellUniformWord>{{9, 4}}) return false;
    reuse[6] = 0x4b65039401c7ff07;
    std::memcpy(image.data() + kMaxwellHeaderSize, reuse.data(), sizeof(reuse));
    if (!VertexSelectors(image, {}, kPositionInput, 1).empty()) return false;
    reuse[6] = 0x3665038000070007;
    std::memcpy(image.data() + kMaxwellHeaderSize, reuse.data(), sizeof(reuse));
    return VertexSelectors(image, {}, kPositionInput, 1).empty();
}

bool CheckGuardedTable(std::span<const std::byte> header) {
    constexpr auto header_size = biwa::graphics::kMaxwellHeaderSize;
    const auto branch = [](std::uint64_t opcode, int from, int to) {
        return opcode | ((static_cast<std::uint64_t>(to - from - 8) & 0xffffff) << 20);
    };
    std::array<std::uint64_t, 14> code{
        0,
        0x010000001007f008,  // MOV32I R8, 1
        0x366c038000270807,  // ISETP.GE.U32.AND P0, PT, R8, 2, PT
        branch(0xe24000000000000f, 0x18, 0x68),
        0,
        0x5bd701000ff70809,  // LEA R9, R8, RZ, 2
        0xef94001000470908,  // LDC.B32 R8, c[1][R9 + 4]
        branch(0xe25000000007080f, 0x38, 0),
        0,
        0xe30000000007000f,
        0xe30000000007000f,
        0xe30000000007000f,
        0,
        0xe30000000007000f,
    };
    constexpr std::array table{0xffffffffu, 0x48u, 0x58u};
    std::array<std::byte, header_size + sizeof(code)> image{};
    std::memcpy(image.data(), header.data(), header_size);
    const auto translate = [&] {
        std::memcpy(image.data() + header_size, code.data(), sizeof(code));
        return TranslateMaxwell(image, std::as_bytes(std::span(table)));
    };
    const auto shader = translate();
    if (!shader || !HasOpcode(shader->spirv, 246) || !HasOpcode(shader->spirv, 251)) {
        if (!shader) {
            std::cerr << shader.error() << '\n';
        }
        return false;
    }
    code[9] = branch(0xe24000000007000f, 0x48, 0x28);
    const auto bypass = translate();
    return !bypass && bypass.error().message().find("enters a BRX table sequence") != std::string::npos;
}

bool CheckSampled(const char* dump) {
    using namespace biwa::graphics;
    auto header = biwa::test::kSampledFragment.header;
    header[6] = 2;  // Declare varying 0 for both LDG analysis and final emission.
    std::array<std::uint64_t, 24> code{
        0, 0x0103f4000007f004, 0x0103f4000007f005, 0xc0b80087aff70400, // TEX.LZ
        0, 0xe003ff880ff7ff06, 0xe083ffbfcff7ff07, 0x4c1080001447ff08, // IPA, FrontFacing, SSBO base
        0, 0x4c1008001457ff09, 0xeed420000007080a, 0x5d10000000a7060b, // LDG and packed add
        0, 0x5d2003b02ff70b07, 0xe33000000000000f, 0x5c9000800067000c, // HSETP2, @P0 KIL, RRO.EX2
        0, 0x5080000000270c02, 0xe30000000007000f, 0};                 // MUFU.EX2
    std::array<std::byte, kMaxwellHeaderSize + sizeof(code)> image{};
    std::memcpy(image.data(), header.data(), kMaxwellHeaderSize);
    const auto translate = [&] {
        std::memcpy(image.data() + kMaxwellHeaderSize, code.data(), sizeof(code));
        return TranslateMaxwell(image);
    };
    const auto shader = translate();
    if (!shader) {
        std::cerr << shader.error() << '\n';
        return false;
    }
    const auto depth = TranslateMaxwell(image, {}, {}, {}, {}, UINT32_MAX, false);
    const auto has_output = [](std::span<const std::uint32_t> words) {
        for (std::size_t i = 5; i < words.size(); i += words[i] >> 16) {
            const auto size = words[i] >> 16;
            if (!size || size > words.size() - i) return false;
            if ((words[i] & 0xffff) == 59 && size >= 4 && words[i + 3] == 3) return true; // OpVariable Output
        }
        return false;
    };
    if (!depth || !has_output(shader->spirv) || has_output(depth->spirv) || !HasOpcode(depth->spirv, 252) ||
        depth->graphics_storage != shader->graphics_storage || depth->sampled_2d != shader->sampled_2d) return false;
    const auto saved = code;
    code[3] = 0xdf4800840047ff08;  // TXQ levels before the first sample
    code[5] = 0x0103f8000007f006;
    code[6] = 0x5c9807800ff70007;
    code[7] = 0xd9a2008020670400;  // TEXS.LL RGB, cube slot zero
    code[9] = 0x712b03c030070502;  // HFMA2 immediate with negated addend
    code[10] = 0x0103f8000007f003;
    code[11] = 0xe30000000007000f;
    const auto cube = translate();
    if (!cube) std::cerr << cube.error() << std::endl;
    if (!cube || !cube->cubes[0] || cube->sampled_2d.any() || !HasOpcode(cube->spirv, 106)) return false;
    const auto cube_code = code;
    code[3] = 0x4b6303c00007ff07; // P0 = 0 < signed c16[0]
    code[7] = 0xd9a2024020600400; // @P0 TEXS.LL cube 14
    code[9] = 0xd9a2022020680400; // @!P0 TEXS.LL cube 13
    const auto dynamic = translate();
    if (!dynamic || !dynamic->cubes[13] || !dynamic->cubes[14] ||
        FragmentCubeSelectors(image) != std::vector<MaxwellUniformWord>{{13, 0}}) return false;
    std::array selection{MaxwellSelector{{13, 0}, 0}};
    for (unsigned value : {0u, 1u, 0xffffffffu}) {
        selection[0].value = value;
        auto selected = TranslateMaxwell(image, {}, {}, selection);
        if (!selected || selected->cubes.count() != 1 || !selected->cubes[value == 1 ? 14 : 13]) return false;
    }
    code[6] = 0x50900380e0077007; // PSETP overwrites P0, so neither sample can be pruned.
    std::memcpy(image.data() + kMaxwellHeaderSize, code.data(), sizeof(code));
    const auto changed = TranslateMaxwell(image, {}, {}, selection);
    if (!changed || changed->cubes.count() != 2) return false;
    code = cube_code;
    code[7] = saved[3];
    const auto flat = translate();
    if (!flat) std::cerr << flat.error() << std::endl;
    if (!flat || !flat->sampled_2d[0] || flat->cubes.any()) return false;
    code = saved;
    const auto original = code[13];
    code[13] = 0x50900380e0077007; // PSETP.AND.AND P0, PT, PT, PT, PT
    const auto always = translate();
    code[13] |= 1ull << 15; // !PT as first operand.
    if (!always || !HasOpcode(always->spirv, 167) || !translate()) return false;
    code[13] = 0x50880380e0070013; // PSET.AND.AND R19, P0, PT, PT
    const auto mask = translate();
    if (!mask || !HasOpcode(mask->spirv, 167) || !HasOpcode(mask->spirv, 169)) return false;
    code[13] |= (1ull << 44) | (1ull << 15); // BF and !P0
    if (!translate()) return false;
    code[13] |= 1ull << 47; // CC is unsupported.
    if (translate()) return false;
    code[13] = 0x5bb283800ff70507; // FSETP.EQ.FTZ.AND P0, PT, R5, RZ, PT
    const auto comparison = translate();
    if (!comparison || !HasOpcode(comparison->spirv, 180)) return false;
    code[13] = 0x48d1038c00070406; // FSET.BF.LT.AND.FTZ R6, |R4|, c3[0], PT
    const auto less = translate();
    if (!less || !HasOpcode(less->spirv, 184)) return false;
    code[13] = 0x4894038c00070406; // FSET.BF.GT.AND.FTZ
    const auto greater = translate();
    if (!greater || !HasOpcode(greater->spirv, 186)) return false;
    code[13] = 0x50a0038000070d07; // No local I2I.CC producer.
    if (translate()) return false;
    code[13] = 0xe24000000100000d; // BRA.NEU cannot use a stale flag from IADD.CC.
    if (translate()) return false;
    code[13] = 0xc13a0087a0470400; // TEX.LB with R4 bias.
    const auto biased = translate();
    if (!biased || !HasOpcode(biased->spirv, 87)) return false;
    code[13] |= 1ull << 54; // Combined bias and AOFFI not implemented.
    if (translate()) return false;
    code[13] = 0x5c681e0000570406; // Reserved FMUL scale.
    if (translate()) return false;
    code[13] = 0xc0fa0087a0670400; // Dynamic texel offset at level zero.
    const auto displaced = translate();
    if (!displaced || !HasOpcode(displaced->spirv, 103) || !HasOpcode(displaced->spirv, 202)) return false;
    code[13] &= ~(1ull << 55); // Implicit LOD cannot use the level-zero correction.
    if (translate()) return false;
    code[13] = 0x4ca0040c0017ff05; // SEL R5, RZ, c3[4], !P0
    if (!translate()) return false;
    code[13] = 0x5ca004000047ff05; // SEL R5, RZ, R4, !P0
    if (!translate()) return false;
    code[13] = original;
    code[18] = 0xe34000000007000f; // BRK needs a matching PBK.
    if (translate()) return false;
    code[17] = 0xe2a0000001800000; // PBK target at +0xa8.
    code[21] = 0xe30000000007000f;
    if (!translate()) return false;
    code[18] = 0xf0f800000007000f; // SYNC cannot pop PBK.
    if (translate()) return false;
    code[18] = 0xe30000000007000f;
    code[17] = 0x5c98078000c70002; // MOV must not consume RRO's internal representation.
    if (translate() || !shader->graphics_storage[0] || !shader->varyings[0] ||
        !HasOpcode(shader->spirv, 252) || !HasOpcode(shader->spirv, 88) || shader->sampled_2d.count() != 1 || !shader->sampled_2d[0]) {
        return false;
    }
    return !dump || biwa::WriteFileAtomic(dump, std::as_bytes(std::span(shader->spirv))).has_value();
}

bool CheckUnsupportedResources(std::span<const std::byte> header) {
    constexpr auto header_size = biwa::graphics::kMaxwellHeaderSize;
    std::array<std::uint64_t, 8> code{
        0,
        0xef9400300007ff00,  // LDC.B32 R0, c[3][RZ]
        0xef9400400007ff01,  // LDC.B32 R1, c[4][RZ]
        0xef9400300007ff02,  // Reuse c[3] rather than assigning another binding.
        0,
        0xef9400f00007ff03,  // LDC.B32 R3, c[15][RZ]
        0xe30000000007000f, 0};
    std::array<std::byte, header_size + sizeof(code)> image{};
    std::memcpy(image.data(), header.data(), header_size);
    std::memcpy(image.data() + header_size, code.data(), sizeof(code));
    const auto banks = TranslateMaxwell(image);
    if (!banks || banks->indexed_uniform_slots != std::vector<unsigned>{0, 1, 12}) {
        if (!banks) std::cerr << banks.error() << '\n';
        return false;
    }
    code[3] = 0xef9400500007ff02;  // Fourth bank exceeds the dynamic UBO budget.
    std::memcpy(image.data() + header_size, code.data(), sizeof(code));
    const auto excessive = TranslateMaxwell(image);
    if (excessive || excessive.error().code() != biwa::Errc::kUnsupported ||
        excessive.error().message().find("too many indexed") == std::string::npos) return false;
    code[3] = 0xe30000000007000f;
    constexpr std::pair<std::uint64_t, std::string_view> textured[] = {
        {0xc03800078007ff00, "TEX"},
        {0xd03800078007ff00, "TEXS"},
        {0xdc3800078007ff00, "TLD"},
        {0xdf4800000007ff00, "TXQ"},
    };
    for (const auto& [word, name] : textured) {
        code[2] = word;
        std::memcpy(image.data() + header_size, code.data(), sizeof(code));
        const auto shader = TranslateMaxwell(image);
        if (shader || shader.error().code() != biwa::Errc::kUnsupported ||
            shader.error().message().find(std::string("texture instruction ") + std::string(name) + " ") ==
                std::string::npos) {
            return false;
        }
    }
    return true;
}

bool CheckGraphicsBuffers(const char* path, const char* dump) {
    using namespace biwa::graphics;
    const auto read = biwa::ReadFileBytes(path);
    if (!read || read->size() < kMaxwellHeaderSize) return false;
    constexpr std::array<std::uint64_t, 16> code{
        0, 0xefd9ff800807ff00, 0xefd87f800f07ff07, 0x36007f8003070708,  // ALD loc 0, loc 7, XMAD R8,R7,48,RZ
        0, 0x3620041003070707, 0xef94006002070706, 0x4c10800004470604,  // XMAD.PSL, LDC c6[R7+32], IADD.CC
        0, 0x4c1008000457ff05, 0xeed4200000070403, 0xefd87f802f87ff04,  // IADD.X, LDG, InstanceIndex
        0, 0xeff07f802c07ff04, 0xeff1ff800707ff00, 0xe30000000007000f};
    std::array<std::byte, kMaxwellHeaderSize + sizeof(code)> image{};
    std::memcpy(image.data(), read->data(), kMaxwellHeaderSize);
    std::memcpy(image.data() + kMaxwellHeaderSize, code.data(), sizeof(code));
    const auto disabled = TranslateMaxwell(image);
    if (!disabled || disabled->defaulted_attrib_mask != (1u << 7) || disabled->inputs != kPositionInput) return false;
    auto inputs = kPositionInput;
    inputs[7] = VertexClass::kUInt;
    const auto shader = TranslateMaxwell(image, {}, inputs);
    if (!shader) {
        std::cerr << shader.error() << '\n';
        return false;
    }
    return shader->clip_distance && shader->inputs == inputs && shader->indexed_uniform_slots == std::vector<unsigned>{3} &&
           shader->graphics_storage.count() == 1 && shader->graphics_storage[0] && shader->buffers[0].read &&
           (!dump || biwa::WriteFileAtomic(dump, std::as_bytes(std::span(shader->spirv))).has_value());
}

bool Check(const char* path, ShaderStage stage, const char* dump) {
    auto read = biwa::ReadFileBytes(path);
    if (!read) {
        std::cerr << read.error() << '\n';
        return false;
    }
    // Constants from make_maxwell_nso.py: the two vertex jump targets and fragment literal 0.75.
    constexpr std::array<std::uint32_t, 2> vertex_table{0x98, 0xb0};
    constexpr std::array<std::uint32_t, 1> fragment_constants{0x3f400000};
    const auto constants = std::as_bytes(stage == ShaderStage::kFragment
        ? std::span<const std::uint32_t>(fragment_constants) : std::span<const std::uint32_t>(vertex_table));
    const auto shader = TranslateMaxwell(*read, constants);
    if (!shader) {
        std::cerr << shader.error() << '\n';
        return false;
    }
    if (shader->stage != stage || !shader->reads_base_instance ||
        shader->reads_frame_height || shader->spirv.front() != 0x07230203 ||
        shader->uniform_words.size() != (stage == ShaderStage::kFragment ? 1u : 0u) ||
        shader->indexed_uniform_slots != (stage == ShaderStage::kFragment ? std::vector<unsigned>{0} : std::vector<unsigned>{}) ||
        shader->varyings.count() != 3 || !shader->varyings[0] || !shader->varyings[4] || !shader->varyings[8] ||
        (stage == ShaderStage::kFragment &&
         shader->uniform_words.front() != biwa::graphics::MaxwellUniformWord{0, 4})) {
        return false;
    }
    if (dump) {
        const auto result = biwa::WriteFileAtomic(dump, std::as_bytes(std::span(shader->spirv)));
        if (!result) {
            std::cerr << result.error() << '\n';
            return false;
        }
    }
    auto bytes = std::span(*read);
    if (TranslateMaxwell(bytes.first(biwa::graphics::kMaxwellHeaderSize)) || TranslateMaxwell(bytes.first(bytes.size() - 1))) {
        return false;
    }
    if (stage == ShaderStage::kVertex) {
        // The BRX table must contain every reachable entry. Its dispatcher uses OpLoopMerge and OpSwitch.
        if (TranslateMaxwell(bytes, constants.first(4)) || !HasOpcode(shader->spirv, 246) ||
            !HasOpcode(shader->spirv, 251) || !CheckRegisterIset(bytes) || !CheckForwardBranch(bytes) || !CheckGuardedTable(bytes) || !CheckSelector(bytes)) {
            return false;
        }
    } else if (!CheckUnsupportedResources(bytes)) {
        return false;
    }

    // The I2F is in slot two of the first scheduled bundle in both stages.
    constexpr auto offset = biwa::graphics::kMaxwellHeaderSize + 16;
    std::uint64_t instruction;
    std::memcpy(&instruction, bytes.data() + offset, sizeof(instruction));
    const auto changed_bank = instruction | (UINT64_C(1) << 34);
    std::memcpy(bytes.data() + offset, &changed_bank, sizeof(changed_bank));
    const auto unsupported = TranslateMaxwell(bytes, constants);
    if (unsupported || unsupported.error().code() != biwa::Errc::kUnsupported ||
        unsupported.error().message().find("c[1][0x644]") == std::string::npos) {
        return false;
    }
    const auto predicated = instruction & ~(UINT64_C(7) << 16);
    std::memcpy(bytes.data() + offset, &predicated, sizeof(predicated));
    const auto conditional = TranslateMaxwell(bytes, constants);
    return conditional.has_value();
}

bool CheckVaryingLink(const char* path, char** dumps) {
    using namespace biwa::graphics;
    const auto source = biwa::ReadFileBytes(path);
    if (!source || source->size() < kMaxwellHeaderSize) return false;
    auto vs = biwa::test::kPartialVaryingVertex;
    const auto vertex = [&] {
        std::array<std::byte, kMaxwellHeaderSize + sizeof(vs)> image{};
        std::memcpy(image.data(), source->data(), kMaxwellHeaderSize);
        std::memcpy(image.data() + kMaxwellHeaderSize, vs.data(), sizeof(vs));
        return TranslateMaxwell(image);
    };
    auto fs = biwa::test::kVaryingFragment;
    const auto fragment = [&](unsigned modes, std::uint32_t slots, unsigned test = 8) {
        auto header = biwa::test::kSampledFragment.header;
        header[6] = modes << 8;
        std::array<std::byte, kMaxwellHeaderSize + sizeof(fs)> image{};
        std::memcpy(image.data(), header.data(), sizeof(header));
        std::memcpy(image.data() + kMaxwellHeaderSize, fs.data(), sizeof(fs));
        return TranslateMaxwell(image, {}, {}, {}, {}, slots, true, test);
    };
    const auto conditional = vertex();
    vs[10] |= UINT64_C(7) << 16;  // Unconditional W store.
    const auto complete = vertex();
    vs[13] = vs[11];
    vs[11] = vs[10];
    vs[10] = 0xe30000000000000f;  // @P0 EXIT can bypass the unconditional W store.
    const auto early_exit = vertex();
    vs[9] = 0xe30000000007000f;   // Exit before the predicate and W store.
    const auto partial = vertex();
    vs[7] = 0xeff0ff800987ff04;  // AST.64 a[0x98], R4 covers 1.zw.
    const auto pair = vertex();
    vs[7] = 0xeff1ff800907ff00;  // AST.128 a[0x90], R0 covers 1.xyzw.
    const auto vector = vertex();
    vs[7] &= ~UINT64_C(0xff00);  // Relative address through R0 is unsupported.
    if (vertex()) return false;
    vs[3] = 0xe30000000007000f;   // Exit immediately after position.
    const auto absent = vertex();
    if (!pair || pair->definite_outputs != VaryingMask{0xc0} ||
        !vector || vector->definite_outputs != VaryingMask{0xf0} ||
        !early_exit || !early_exit->varyings[7] || early_exit->definite_outputs != VaryingMask{0x70}) return false;
    if (!conditional || !complete || !partial || !absent || partial->varying_slots != 2 ||
        partial->varyings[7] || !conditional->varyings[7] || conditional->definite_outputs[7] ||
        !complete->definite_outputs[7] || absent->varying_slots) return false;
    // The linked dump goes through spirv-val, including the discard path.
    const auto linked = fragment(0xaa, partial->varying_slots, 5);
    if (fragment(0xaa, 0, 0) || fragment(0xaa, 0, 9)) return false;
    const auto folded = fragment(0xaa, absent->varying_slots);
    const auto flat = fragment(0x55, complete->varying_slots);
    if (!linked || !folded || !flat || linked->varying_slots != 2 || linked->folded_inputs.any() ||
        folded->varying_slots || folded->folded_inputs.count() != 3 || !folded->folded_inputs[7] ||
        !ValidateMaxwellVaryings(*partial, *linked) || !ValidateMaxwellVaryings(*conditional, *linked) ||
        !ValidateMaxwellVaryings(*absent, *folded) || ValidateMaxwellVaryings(*partial, *folded) ||
        !ValidateMaxwellVaryings(*early_exit, *linked) || ValidateMaxwellVaryings(*early_exit, *flat) ||
        ValidateMaxwellVaryings(*absent, *linked) || !ValidateMaxwellVaryings(*complete, *flat) ||
        ValidateMaxwellVaryings(*absent, *flat) || ValidateMaxwellVaryings(*conditional, *flat)) return false;
    const auto link = ValidateMaxwellVaryings(*partial, *flat);
    if (link || link.error().message().find("a[0x9c] (1.w)") == std::string::npos) return false;
    // A folded slot may still use FragCoord, but cannot have a Location-decorated input.
    for (std::size_t i = 5; i < folded->spirv.size();) {
        const auto& words = folded->spirv;
        const auto size = words[i] >> 16;
        if (!size || size > words.size() - i) return false;
        if ((words[i] & 0xffff) == 71 && size == 4 && words[i + 2] == 30 && words[i + 3] == 1) return false;
        i += size;
    }
    if (fragment(0x2a, 0)) return false;  // Undeclared 1.w.
    for (unsigned address : {0x2c0u, 0x2e0u}) {
        fs[3] = (biwa::test::kVaryingFragment[3] & ~(UINT64_C(0x3ff) << 28)) | (std::uint64_t{address} << 28);
        const auto invalid = fragment(0xaa, 0);
        if (invalid || invalid.error().code() != biwa::Errc::kUnsupported) return false;
    }
    if (!dumps) return true;
    for (const auto* shader : {&*partial, &*linked, &*folded}) {
        if (!biwa::WriteFileAtomic(*dumps++, std::as_bytes(std::span(shader->spirv)))) return false;
    }
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 3 && (argc < 5 || argc > 13) && argc != 16) return 2;
    if (!CheckVaryingLink(argv[1], argc == 16 ? argv + 13 : nullptr)) {
        std::cerr << "Maxwell interstage linking regression\n";
        return 1;
    }
    if (!Check(argv[1], ShaderStage::kVertex, argc >= 5 ? argv[3] : nullptr) ||
        !Check(argv[2], ShaderStage::kFragment, argc >= 5 ? argv[4] : nullptr) ||
        !CheckTextureAndOutputForms() ||
        !CheckCompute(argc >= 6 ? argv[5] : nullptr) ||
        !CheckDefaultedInputs(argv[1], argc >= 13 ? argv[12] : nullptr) ||
        !CheckShadow(argc >= 12 ? argv[11] : nullptr) ||
        !CheckReduction(argc >= 11 ? argv[10] : nullptr) ||
        !CheckTrig(argc >= 10 ? argv[9] : nullptr) ||
        !CheckComputeResources(argc >= 7 ? argv[6] : nullptr) ||
        !CheckSampled(argc >= 8 ? argv[7] : nullptr) ||
        !CheckGraphicsBuffers(argv[1], argc >= 9 ? argv[8] : nullptr)) {
        std::cerr << "Maxwell translation, driver reflection, or malformed stage validation failed\n";
        return 1;
    }
    return 0;
}
