// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <variant>

#include "biwa/core/error.h"
#include "biwa/graphics/maxwell.h"

namespace biwa::graphics {

enum class FrameMode { kOffscreen, kWindow };
enum class FramePipeline { kClearOnly, kPositionColor, kProgrammable };
enum class FrameColorFormat { kRgba8, kRgba8Srgb, kR11G11B10Float };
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

struct VertexLayout {
    std::uint32_t stride = sizeof(DrawVertex);
    std::uint32_t position_offset = 0;
    bool operator==(const VertexLayout&) const = default;
};

struct FrameRect {
    std::int32_t x;
    std::int32_t y;
    std::uint32_t width;
    std::uint32_t height;
};

struct FrameRasterState {
    std::optional<FrameRect> viewport;
    std::optional<FrameRect> scissor;
    std::uint8_t cull_face = 0;
    bool counter_clockwise = true;
    std::uint8_t primitive = 4;
    bool depth_test = false;
    bool depth_write = true;
    std::uint8_t depth_compare = 2;
    bool stencil_test = false;
    std::array<std::uint16_t, 2> stencil{0x1118, 0x1118};
};

struct FrameColorState {
    // Factors and equations retain their NVN enum values.
    std::uint8_t write_mask = 15;
    bool blend_enable = false;
    std::array<std::uint8_t, 4> factors{2, 1, 2, 1};
    std::array<std::uint8_t, 2> equations{1, 1};
    bool operator==(const FrameColorState&) const = default;
};

struct FrameDraw {
    GraphicsShaders shaders;
    VertexLayout layout;
    std::size_t vertex_offset = 0;
    std::uint32_t vertex_count = 0;
    std::uint32_t base_instance = 0;
    std::uint32_t instance_count = 1;
    FrameRasterState raster{};
    FrameColorState color{};
    bool zero_to_one_depth = false;
};

struct FramePixels {
    Rgba8 center;
    Rgba8 corner;
};

struct FramePass {
    std::uint64_t texture;
    FrameExtent extent;
    FrameColorFormat format;
    FrameColorFormat view_format;
    std::optional<FrameClearColor> clear;
    std::size_t first_draw = 0;
    std::size_t draw_count = 0;
};

struct FrameCopyRegion {
    std::uint64_t texture;
    FrameExtent extent;
    FrameColorFormat format;
    std::uint32_t x, y;
    FrameExtent size;
};

struct FrameCopy {
    FrameCopyRegion source;
    FrameCopyRegion destination;
    bool linear = false;
};

struct FrameBarrier {};
using FrameCommand = std::variant<FramePass, FrameCopy, FrameBarrier>;

class VulkanFrame {
   public:
    static Result<VulkanFrame> Create(FrameMode mode, FrameExtent extent = {},
                                      FramePipeline pipeline = FramePipeline::kClearOnly,
                                      std::uint32_t preferred_images = 2,
                                      FrameColorFormat format = FrameColorFormat::kRgba8);

    VulkanFrame(VulkanFrame&&) noexcept;
    VulkanFrame& operator=(VulkanFrame&&) noexcept;
    ~VulkanFrame();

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
                           std::span<const FrameDraw> draws);
    Result<std::optional<FramePixels>> PresentTexture(std::uint64_t texture, std::uint64_t window = 0,
                                                      std::uint32_t preferred_images = 2);
    void ReleaseTexture(std::uint64_t texture);
    void ReleaseWindow(std::uint64_t window);
    void WaitForClose();

   private:
    struct Impl;
    explicit VulkanFrame(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

}  // namespace biwa::graphics
