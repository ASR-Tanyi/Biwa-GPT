// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <variant>

#include "biwa/core/error.h"
#include "biwa/core/sha256.h"
#include "biwa/graphics/maxwell.h"
#include "biwa/runtime/module.h"

namespace biwa::graphics {

// Display readback uses the final window blit with the requested extent and
// RGBA8 encoding, without creating a native window or requiring WSI.
enum class FrameMode { kOffscreen, kWindow, kDisplayReadback };
enum class FramePipeline { kClearOnly, kPositionColor, kProgrammable };
enum class FrameColorFormat { kRgba8, kRgba8Srgb, kR11G11B10Float, kR8Unorm, kR32Float, kRgba32Float,
                              kBc1Unorm, kBc1Srgb, kBc4Unorm, kBc5Unorm, kBc5Snorm, kBc7Srgb, kBc3Srgb, kRg8Unorm,
                              kBc7Unorm, kRgb565Unorm, kAstc4x4Unorm, kAstc4x4Srgb, kAstc6x5Srgb, kAstc6x6Srgb,
                              kAstc8x6Srgb, kAstc8x8Srgb, kAstc10x10Srgb, kAstc12x12Srgb, kBc3Unorm, kRg8Snorm };
struct FrameExtent {
    std::uint32_t width = 64;
    std::uint32_t height = 64;
    bool operator==(const FrameExtent&) const = default;
};

using Rgba8 = std::array<std::uint8_t, 4>;
using FrameClearColor = std::array<float, 4>;

struct DrawVertex {
    float x;
    float y;
    Rgba8 color;
};
static_assert(sizeof(DrawVertex) == 12);
using DrawTriangle = std::array<DrawVertex, 3>;
static_assert(sizeof(DrawTriangle) == 3 * sizeof(DrawVertex));

using GraphicsShaders = std::array<std::shared_ptr<const MaxwellShader>, 2>;

// NVN formats 1..48 contain the same twelve scalar encodings for R, RG,
// RGB and RGBA. Packed formats have their own alignment and numeric class.
struct VertexAttribute {
    std::uint8_t format = 0;
    std::uint8_t stream = 0;
    std::uint16_t offset = 0;
    bool operator==(const VertexAttribute&) const = default;

    constexpr unsigned Alignment() const {
        if (format == 0x3d || format == 0x3e || format == 0x69) return 4;
        if (!format || format > 48) return 0;
        const unsigned scalar = (format - 1) % 12;
        return scalar < 4 ? 1 : scalar < 9 ? 2 : 4;
    }
    constexpr unsigned Bytes() const {
        return format > 48 ? Alignment() : Alignment() * (1 + (format - 1) / 12);
    }
    constexpr VertexClass Class() const {
        if (!Alignment()) return VertexClass::kDisabled;
        if (format > 48) return format == 0x3e ? VertexClass::kUInt : VertexClass::kFloat;
        switch ((format - 1) % 12) {
            case 2: case 7: case 10: return VertexClass::kUInt;
            case 3: case 8: case 11: return VertexClass::kSInt;
            default: return VertexClass::kFloat;
        }
    }
};

struct VertexBinding {
    std::uint32_t stride = 0;
    std::uint32_t divisor = 0;
    std::uint32_t end = 0;
    bool operator==(const VertexBinding&) const = default;
    std::uint64_t Size(unsigned vertices, unsigned base, unsigned instances) const {
        const auto count = divisor ? std::uint64_t{base} + instances : vertices;
        return count && end ? (count - 1) * stride + end : 0;
    }
};

struct VertexLayout {
    std::array<VertexAttribute, 16> attributes{};
    std::array<VertexBinding, 16> bindings{};
    bool operator==(const VertexLayout&) const = default;
    std::uint16_t EnabledAttribMask() const {
        std::uint16_t mask = 0;
        for (unsigned i = 0; i < attributes.size(); ++i) {
            if (attributes[i].format) mask |= static_cast<std::uint16_t>(1u << i);
        }
        return mask;
    }
    VertexClasses Classes() const {
        VertexClasses result{};
        for (unsigned i = 0; i < result.size(); ++i) result[i] = attributes[i].Class();
        return result;
    }
};

struct FrameRect {
    std::int32_t x;
    std::int32_t y;
    std::uint32_t width;
    std::uint32_t height;
};

struct FramePresentation {
    std::optional<FrameRect> crop;
    bool lower_left = false;
    std::uint32_t present_interval = 1;
};

struct FrameViewport {
    float x;
    float y;
    float width;
    float height;
};

struct FrameStencilValues {
    std::uint32_t compare_mask = 0xff;
    std::uint32_t write_mask = 0xff;
    std::uint32_t reference = 0;
};

struct FrameDepthBias {
    float factor = 0.f;
    float units = 0.f;
    float clamp = 0.f;
};

struct FrameRasterState {
    std::optional<FrameViewport> viewport;
    std::optional<FrameRect> scissor;
    std::array<float, 2> depth_range{0.f, 1.f};
    std::uint8_t cull_face = 0;
    bool counter_clockwise = true;
    std::uint8_t primitive = 4;
    std::optional<FrameDepthBias> depth_bias;
    bool depth_clamp = false;
    bool rasterizer_discard = false;
    bool sample_enabled = true;
    bool depth_test = false;
    bool depth_write = true;
    std::uint8_t depth_compare = 2;
    bool stencil_test = false;
    std::array<std::uint16_t, 2> stencil{0x1118, 0x1118};
    std::array<FrameStencilValues, 2> stencil_values{};
};

constexpr bool IsSupportedBlendFactor(std::uint8_t value) {
    return (value >= 1 && value <= 11) || (value >= 0x61 && value <= 0x64);
}

struct FrameColorState {
    // Factors and equations retain their NVN enum values.
    std::uint8_t write_mask = 15;
    bool blend_enable = false;
    std::array<std::uint8_t, 4> factors{2, 1, 2, 1};
    std::array<std::uint8_t, 2> equations{1, 1};
    bool operator==(const FrameColorState&) const = default;
};

struct FrameIndices {
    std::size_t offset;
    std::uint32_t count;
    std::int32_t base_vertex;
    std::uint8_t index_size;
};

struct FrameSampledTexture {
    unsigned slot;
    std::uint64_t texture;
    FrameExtent extent;
    FrameColorFormat format;
    FrameColorFormat view_format;
    std::uint32_t levels, layers;
    std::uint32_t first_level, level_count, layer;
    std::uint16_t swizzle;
    std::array<std::uint8_t, 3> wrap;
    std::uint8_t min_filter, mag_filter;
    float min_lod, max_lod, bias, anisotropy;
    std::array<float, 4> border{};
    // Called synchronously for subresources without authoritative GPU contents.
    std::function<Result<std::vector<std::byte>>(std::uint32_t, std::uint32_t)> load;
    std::uint32_t layer_count = 1;
    std::uint8_t compare_func = 0;  // NVN compare function, zero disables comparison.
    bool depth = false;
    bool stencil = false;  // Select the unsigned stencil aspect of a depth/stencil texture.
};

struct FrameBufferData {
    std::uint64_t address;
    std::vector<std::byte> bytes;
};

struct FrameDraw {
    GraphicsShaders shaders;
    VertexLayout layout;
    std::array<std::size_t, 16> vertex_offsets{};
    std::uint32_t vertex_count = 0;
    std::uint32_t first_vertex = 0;  // Already reflected in staged buffer offsets.
    std::uint32_t base_instance = 0;
    std::uint32_t instance_count = 1;
    FrameRasterState raster{};
    FrameColorState color{}, second_color{};
    FrameClearColor blend_constants{};
    unsigned alpha_test = 8;
    float alpha_ref = 0;
    std::optional<FrameIndices> indices;
    bool zero_to_one_depth = false;
    std::array<std::vector<std::uint32_t>, 2> uniform_words{};
    std::array<std::vector<std::byte>, 2 * kGraphicsIndexedBanks> indexed_uniforms{};
    std::array<std::vector<FrameSampledTexture>, 2> sampled{};
    std::array<std::array<FrameBufferData, kMaxwellStorageSlots>, 2> storage{};

    bool WritesStorage() const {
        for (const auto& shader : shaders) {
            if (!shader || shader->graphics_storage.none()) continue;
            for (unsigned slot = 0; slot < kMaxwellStorageSlots; ++slot) {
                if (shader->graphics_storage[slot] && shader->buffers[slot].write) return true;
            }
        }
        return false;
    }
};

struct FramePixels {
    Rgba8 center;
    Rgba8 corner;
};

struct FrameDepthTarget {
    std::uint64_t texture;
    FrameExtent extent;
    bool operator==(const FrameDepthTarget&) const = default;
};

struct FrameDepthClear {
    FrameDepthTarget target;
    std::optional<float> depth;
    std::optional<std::uint8_t> stencil;
    std::optional<FrameRect> scissor;
};

struct FrameColorTarget {
    std::uint64_t texture;
    FrameColorFormat format;
    FrameColorFormat view_format;
    bool operator==(const FrameColorTarget&) const = default;
};

struct FramePass {
    std::optional<std::uint64_t> texture;  // Absent for depth-only and attachmentless passes. Zero is a valid target ID.
    FrameExtent extent;
    FrameColorFormat format;
    FrameColorFormat view_format;
    std::optional<FrameClearColor> clear;
    std::size_t first_draw = 0;
    std::size_t draw_count = 0;
    std::optional<FrameDepthTarget> depth;
    std::optional<FrameColorTarget> second;  // Same extent as attachment zero.
};

struct FrameCopyRegion {
    std::uint64_t texture;
    FrameExtent extent;
    std::optional<FrameColorFormat> color_format;  // Empty for a D24S8 image.
    std::uint32_t x, y;
    FrameExtent size;
};

struct FrameCopy {
    FrameCopyRegion source;
    FrameCopyRegion destination;
    bool linear = false;
    bool flip_x = false;
    bool flip_y = false;
};

struct FrameBarrier {};

struct FrameStorageImage {
    std::uint64_t texture;
    FrameExtent extent;
    FrameColorFormat format;
    FrameColorFormat view_format;
    std::uint32_t levels = 1;
    std::uint32_t layers = 1;
    std::uint32_t level = 0;
    std::uint32_t layer = 0;
};

struct FrameVolumeSample {
    std::uint64_t texture;
    std::array<std::uint8_t, 3> wrap;
    std::uint8_t min_filter, mag_filter;
};

struct FrameDepthSample {
    std::uint64_t texture;
    FrameExtent extent;
    std::array<std::uint8_t, 2> wrap;
};

struct FrameCube {
    std::uint64_t texture;
    FrameExtent extent;
    FrameColorFormat format;
    FrameColorFormat view_format;
    std::uint32_t levels;
    std::uint32_t layers;
    std::uint32_t first_level;
    std::uint32_t level_count;
    std::uint32_t first_layer;
    std::array<std::uint8_t, 3> wrap;
    std::uint8_t min_filter;
    std::uint8_t mag_filter;
    float min_lod;
    float max_lod;
    float bias;
    std::function<Result<std::vector<std::byte>>(std::uint32_t, std::uint32_t)> load{};
};

struct FrameDispatch {
    std::array<std::uint32_t, 3> groups;
    std::shared_ptr<const MaxwellShader> shader;
    std::array<std::optional<FrameStorageImage>, kMaxwellImageSlots> images{};
    std::vector<std::uint32_t> constants;
    std::vector<std::byte> indexed_constants;
    std::array<FrameBufferData, kMaxwellBufferSlots> buffers{};
    std::array<std::optional<FrameCube>, kMaxwellSampledSlots> cubes{};
    std::array<std::optional<FrameDepthSample>, kMaxwellSampledSlots> depth_samples{};
    std::array<std::optional<FrameVolumeSample>, kMaxwellSampledSlots> volumes{};
    std::vector<FrameSampledTexture> color_samples{};
};

using FrameCommand = std::variant<FramePass, FrameCopy, FrameDepthClear, FrameBarrier, FrameDispatch>;

struct InputConfig {
    // Npad buttons followed by negative and positive LX, LY, RX, RY keys.
    std::array<std::uint8_t, 24> keys{'K','J','I','U','F','H','Q','E','Z','C',13,8,37,38,39,40,
                                      'A','S',100,98,'D','W',102,104};
    std::array<int, 2> deadzones{7849, 8689};
};

struct RenderStats {
    std::uint64_t depth_reads = 0, depth_copies = 0, color_copies = 0, reused_reads = 0, merged_barriers = 0;
    std::uint64_t passes = 0, barriers = 0, pipelines = 0;
    double pipeline_ms = 0;
};

struct CacheStats {
    std::uint64_t shader_hits = 0, shader_misses = 0, write_errors = 0;
    std::uint64_t image_bytes_reused = 0, buffer_bytes_reused = 0;
    std::uint64_t image_bytes_hashed = 0;
    bool pipeline_loaded = false;
    std::uint64_t pipeline_bytes_loaded = 0;
};

class VulkanFrame {
   public:
    static Result<VulkanFrame> Create(FrameMode mode, FrameExtent extent = {},
                                      FramePipeline pipeline = FramePipeline::kClearOnly,
                                      std::uint32_t preferred_images = 2,
                                      FrameColorFormat format = FrameColorFormat::kRgba8,
                                      std::filesystem::path dump_frames = {});

    VulkanFrame(VulkanFrame&&) noexcept;
    VulkanFrame& operator=(VulkanFrame&&) noexcept;
    ~VulkanFrame();

    void ConfigureCache(const std::filesystem::path& root);
    std::optional<MaxwellShader> LoadShader(const Sha256Digest& key);
    void SaveShader(const Sha256Digest& key, const MaxwellShader& shader);
    CacheStats cache_stats() const;
    RenderStats render_stats() const;
    bool LastDumpMatches(const Sha256Digest& hash) const;

    // Clears the target and waits for the rendering work. Returns a sampled pixel
    // for an offscreen target. A window target presents its swapchain image.
    // On error the target closes, including any acquired swapchain images.
    Result<std::optional<Rgba8>> Clear(const Rgba8& color);
    Result<std::optional<FramePixels>> Render(const Rgba8& background, std::span<const DrawTriangle> triangles);
    Result<std::optional<FramePixels>> RenderTexture(std::uint64_t texture, FrameExtent extent, const Rgba8& background,
                                                    std::span<const std::byte> vertices, std::span<const FrameDraw> draws,
                                                    FrameColorFormat format = FrameColorFormat::kRgba8,
                                                    std::optional<FrameColorFormat> view_format = {});
    Status SubmitCommands(std::span<const FrameCommand> commands, std::span<const std::byte> vertices,
                           std::span<const FrameDraw> draws, std::vector<FrameBufferData>* writes = nullptr);
    // Raw GPU rows in texture order, independent of presentation or frame dumping.
    Status UploadTexture(const FrameCopyRegion& destination, std::span<const std::byte> bytes);
    Result<std::vector<std::byte>> ReadTexture(const FrameCopyRegion& source);
    Status UploadCube(std::uint64_t texture, FrameExtent extent, FrameColorFormat format, std::uint32_t levels,
                      std::uint32_t layers, std::uint32_t level, std::uint32_t first_layer,
                      std::uint32_t count, std::span<const std::byte> rgba8);
    Status UploadVolume(std::uint64_t texture, FrameExtent extent, std::uint32_t depth,
                        std::span<const std::byte> rgba8);
    Result<std::optional<FramePixels>> PresentTexture(std::uint64_t texture, std::uint64_t window = 0,
                                                      std::uint32_t preferred_images = 2, FramePresentation presentation = {});
    void ReleaseTexture(std::uint64_t texture);
    void ReleaseWindow(std::uint64_t window);
    Status StartWindow(bool fastmem, std::stop_source close);
    // A closed window returns nullopt. An unfocused window returns a neutral pad.
    [[nodiscard]] std::optional<BiwaPadState> PollWindow(const InputConfig& config = {}) const;
    void WaitForClose();

   private:
    struct Impl;
    explicit VulkanFrame(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

}  // namespace biwa::graphics
