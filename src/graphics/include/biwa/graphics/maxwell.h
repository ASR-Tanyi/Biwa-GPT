// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "biwa/core/error.h"

namespace biwa::graphics {

// Compute uses a separate Vulkan pipeline layout.
enum class ShaderStage : std::uint32_t { kVertex = 0, kFragment = 1, kCompute = 2 };

// Vulkan guarantees eight dynamic UBO bindings. Reserve one driver
// binding per graphics stage and interleave the remaining banks by stage.
inline constexpr unsigned kGraphicsIndexedBanks = 3;
inline constexpr unsigned kMaxwellUniformSlots = 14;
inline constexpr unsigned kMaxwellUniformBytes = 64 * 1024;
inline constexpr unsigned kMaxwellVaryingComponents = 32 * 4;
inline constexpr unsigned kMaxwellImageSlots = 8;
inline constexpr unsigned kMaxwellSampledSlots = 32;
inline constexpr unsigned kMaxwellStorageSlots = 16;
// Compute c[0] has 16 UBOs followed by 16 SSBOs.
inline constexpr unsigned kMaxwellBufferSlots = 2 * kMaxwellStorageSlots;
inline constexpr unsigned kGraphicsStorageBinding = 2 * kMaxwellSampledSlots;
inline constexpr unsigned kGraphicsBufferBase = 4;
inline constexpr unsigned kGraphicsDriverWords = kGraphicsBufferBase + 4 * kMaxwellStorageSlots;
inline constexpr unsigned kMaxwellBufferBase = 2 + kMaxwellImageSlots;
inline constexpr unsigned kMaxwellComputeDriverWords = kMaxwellBufferBase + 4 * kMaxwellBufferSlots;
inline constexpr unsigned kMaxwellComputeConstantsBinding = 2;
inline constexpr unsigned kMaxwellComputeIndexedBinding = 4;
inline constexpr unsigned kMaxwellStorageImageBinding = 8;
inline constexpr unsigned kMaxwellSampledImageBinding = 16;
inline constexpr unsigned kMaxwellStorageBufferBinding = 48;

enum class MaxwellImageFormat : std::uint8_t { kUnbound, kRgba32Float, kR32Float, kRgba8Unorm, kR8Unorm };

struct MaxwellComputeLayout {
    std::array<std::uint32_t, 3> local_size;
    std::uint32_t shared_bytes;
};

struct MaxwellImageAccess {
    bool read = false;
    bool write = false;
    bool query = false;
    [[nodiscard]] bool used() const { return read || write || query; }
};

struct MaxwellUniformWord {
    std::uint32_t slot;
    std::uint32_t offset;
    bool operator==(const MaxwellUniformWord&) const = default;
};

enum class VertexClass : std::uint8_t { kDisabled, kFloat, kSInt, kUInt };
using VertexClasses = std::array<VertexClass, 16>;
inline constexpr VertexClasses kPositionInput{VertexClass::kFloat};

constexpr std::uint16_t EnabledAttribMask(const VertexClasses& inputs) {
    std::uint16_t mask = 0;
    for (unsigned i = 0; i < inputs.size(); ++i) {
        if (inputs[i] != VertexClass::kDisabled) mask |= static_cast<std::uint16_t>(1u << i);
    }
    return mask;
}

using VaryingMask = std::bitset<kMaxwellVaryingComponents>;

struct MaxwellShader {
    ShaderStage stage;
    std::vector<std::uint32_t> spirv;
    bool reads_base_instance;
    bool reads_frame_height;
    std::vector<MaxwellUniformWord> uniform_words{};
    std::vector<unsigned> indexed_uniform_slots{};  // In descriptor order.
    VaryingMask varyings{};  // Actual AST writes or IPA reads, before linking.
    std::optional<MaxwellComputeLayout> compute;
    std::array<MaxwellImageAccess, kMaxwellImageSlots> images{};
    std::array<MaxwellImageAccess, kMaxwellBufferSlots> buffers{};
    std::bitset<kMaxwellSampledSlots> cubes{};
    std::bitset<kMaxwellSampledSlots> sampled_2d{};
    std::bitset<kMaxwellStorageSlots> graphics_storage{};
    VertexClasses inputs{};  // Only locations actually read by the shader.
    bool clip_distance = false;
    std::bitset<kMaxwellSampledSlots> depth_compare_2d_array{};

    bool uses_subgroup = false;
    std::uint16_t defaulted_attrib_mask = 0;  // Reachable generic ALD slots replaced by constants.

    std::uint32_t varying_slots = 0;  // Locations with a physical vec4 interface.
    VaryingMask definite_outputs{};    // Written on every path to a vertex exit.
    VaryingMask flat_inputs{};
    bool reads_vertex_index = false;
    VaryingMask folded_inputs{};       // Completely absent float locations.

    std::bitset<kMaxwellSampledSlots> sampled_2d_array{};
    std::bitset<kMaxwellSampledSlots> sampled_3d{};

    auto GraphicsTextures() const { return sampled_2d | sampled_2d_array | cubes | depth_compare_2d_array; }
};

// Vertex fetch defaults do not apply to the interface between programmable stages.
Status ValidateMaxwellVaryings(const MaxwellShader& vertex, const MaxwellShader& fragment);

struct DriverConstants {
    std::uint32_t base_instance;
    std::uint32_t frame_height;
    std::uint32_t first_vertex;
    float alpha_ref;
};
static_assert(sizeof(DriverConstants) == kGraphicsBufferBase * sizeof(std::uint32_t));

inline constexpr std::size_t kMaxwellHeaderSize = 0x50;
inline constexpr std::uint32_t kDriverBaseInstanceOffset = 0x644;
inline constexpr std::uint32_t kMaxwellZeroToOneDepthSpecId = 0;

// Identifies a supported graphics stage from its header without translating its code.
Result<ShaderStage> ReadMaxwellStage(std::span<const std::byte> image);

inline constexpr unsigned kMaxwellSelectorLimit = 2;
struct MaxwellSelector {
    MaxwellUniformWord word;
    std::uint32_t value;
};

// Only integer selectors that distinguish paths to disabled vertex inputs or missing SSBOs.
std::vector<MaxwellUniformWord> VertexSelectors(std::span<const std::byte> image,
    std::span<const std::byte> constants, VertexClasses inputs, unsigned missing_storage = 0);

// Candidate signed comparisons guarding a fragment cube sample. The translator
// checks the actual reaching predicate definition before removing an access.
std::vector<MaxwellUniformWord> FragmentCubeSelectors(std::span<const std::byte> image);

// Accepts a Maxwell Shader Program Header followed by scheduled instructions.
// Reports unsupported stages, instructions, and resource accesses at translation time.
Result<MaxwellShader> TranslateMaxwell(std::span<const std::byte> image,
                                       std::span<const std::byte> constants = {},
                                       VertexClasses inputs = kPositionInput,
                                       std::span<const MaxwellSelector> selectors = {},
                                       std::optional<std::uint16_t> enabled_attrib_mask = {},
                                       std::uint32_t vertex_output_slots = UINT32_MAX, bool export_color = true,
                                       unsigned alpha_test = 8, std::uint32_t stencil_slots = 0);

// Compute programs contain scheduled instructions without a graphics program header.
Result<MaxwellShader> TranslateMaxwellCompute(std::span<const std::byte> code, MaxwellComputeLayout layout,
    const std::array<MaxwellImageFormat, kMaxwellImageSlots>& formats, std::span<const std::byte> constants = {});

}  // namespace biwa::graphics
