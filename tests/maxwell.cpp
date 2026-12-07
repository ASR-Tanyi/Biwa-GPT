// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstring>
#include <iostream>

#include "biwa/core/file.h"
#include "biwa/graphics/maxwell.h"

namespace {

using biwa::graphics::ShaderStage;
using biwa::graphics::TranslateMaxwell;

bool Check(const char* path, ShaderStage stage, const char* dump) {
    auto read = biwa::ReadFileBytes(path);
    if (!read) {
        std::cerr << read.error() << '\n';
        return false;
    }
    constexpr std::array<std::uint32_t, 1> bank_one{0x3f400000};  // 0.75 from make_maxwell_nso.py
    const auto constants = stage == ShaderStage::kFragment
        ? std::as_bytes(std::span<const std::uint32_t>(bank_one)) : std::span<const std::byte>{};
    const auto shader = TranslateMaxwell(*read, constants);
    if (!shader) {
        std::cerr << shader.error() << '\n';
        return false;
    }
    if (shader->stage != stage || !shader->reads_base_instance ||
        shader->reads_frame_height != (stage == ShaderStage::kFragment) || shader->spirv.front() != 0x07230203 ||
        shader->uniform_words.size() != (stage == ShaderStage::kFragment ? 1u : 0u) ||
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
    return !conditional && conditional.error().code() == biwa::Errc::kUnsupported;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 3 && argc != 5) {
        return 2;
    }
    if (!Check(argv[1], ShaderStage::kVertex, argc == 5 ? argv[3] : nullptr) ||
        !Check(argv[2], ShaderStage::kFragment, argc == 5 ? argv[4] : nullptr)) {
        std::cerr << "Maxwell translation, driver reflection, or malformed stage validation failed\n";
        return 1;
    }
    return 0;
}
