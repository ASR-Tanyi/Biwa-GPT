// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <bitset>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "biwa/core/error.h"

namespace biwa::graphics {

// These indices are also the Vulkan bindings for the two stage uniforms.
enum class ShaderStage : std::uint32_t { kVertex = 0, kFragment = 1 };

inline constexpr unsigned kMaxwellUniformSlots = 14;
inline constexpr unsigned kMaxwellUniformBytes = 64 * 1024;
inline constexpr unsigned kMaxwellVaryingComponents = 32 * 4;

struct MaxwellUniformWord {
    std::uint32_t slot;
    std::uint32_t offset;
    bool operator==(const MaxwellUniformWord&) const = default;
};

struct MaxwellShader {
    ShaderStage stage;
    std::vector<std::uint32_t> spirv;
    bool reads_base_instance;
    bool reads_frame_height;
    std::vector<MaxwellUniformWord> uniform_words{};
    std::optional<unsigned> indexed_uniform_slot{};
    std::bitset<kMaxwellVaryingComponents> varyings{};
};

struct DriverConstants {
    std::uint32_t base_instance;
    std::uint32_t frame_height;
};
static_assert(sizeof(DriverConstants) == 8);

inline constexpr std::size_t kMaxwellHeaderSize = 0x50;
inline constexpr std::uint32_t kDriverBaseInstanceOffset = 0x644;
inline constexpr std::uint32_t kMaxwellZeroToOneDepthSpecId = 0;

// Identifies a supported graphics stage from its header without translating its code.
Result<ShaderStage> ReadMaxwellStage(std::span<const std::byte> image);

// Accepts a Maxwell Shader Program Header followed by scheduled instructions.
// Reports unsupported stages, instructions, and resource accesses at translation time.
Result<MaxwellShader> TranslateMaxwell(std::span<const std::byte> image,
                                       std::span<const std::byte> constants = {});

}  // namespace biwa::graphics
