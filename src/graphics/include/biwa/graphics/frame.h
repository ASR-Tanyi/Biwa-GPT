// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>

#include "biwa/core/error.h"
#include "biwa/graphics/maxwell.h"

namespace biwa::graphics {

enum class FrameMode { kOffscreen, kWindow };
enum class FramePipeline { kClearOnly, kPositionColor, kProgrammable };
enum class FrameColorFormat { kRgba8, kRgba8Srgb };
struct FrameExtent {
    std::uint32_t width = 64;
    std::uint32_t height = 64;
    bool operator==(const FrameExtent&) const = default;
};
using Rgba8 = std::array<std::uint8_t, 4>;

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

struct FrameDraw {
    GraphicsShaders shaders;
    VertexLayout layout;
    std::size_t vertex_offset = 0;
    std::uint32_t vertex_count = 0;
    std::uint32_t base_instance = 0;
    std::uint32_t instance_count = 1;
};

struct FramePixels {
    Rgba8 center;
    Rgba8 corner;
};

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
                                                    FrameColorFormat format = FrameColorFormat::kRgba8);
    void ReleaseTexture(std::uint64_t texture);
    void WaitForClose();

   private:
    struct Impl;
    explicit VulkanFrame(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

}  // namespace biwa::graphics
