// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>

#include "biwa/core/error.h"

namespace biwa::graphics {

enum class FrameMode { kOffscreen, kWindow };
enum class FramePipeline { kClearOnly, kPositionColor };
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

struct FramePixels {
    Rgba8 center;
    Rgba8 corner;
};

class VulkanFrame {
   public:
    static Result<VulkanFrame> Create(FrameMode mode, FrameExtent extent = {},
                                      FramePipeline pipeline = FramePipeline::kClearOnly,
                                      std::uint32_t preferred_images = 2);

    VulkanFrame(VulkanFrame&&) noexcept;
    VulkanFrame& operator=(VulkanFrame&&) noexcept;
    ~VulkanFrame();

    // Clears the target and waits for the rendering work. Returns a sampled pixel
    // for an offscreen target. A window target presents its swapchain image.
    // On error the target closes, including any acquired swapchain images.
    Result<std::optional<Rgba8>> Clear(const Rgba8& color);
    Result<std::optional<FramePixels>> Render(const Rgba8& background, std::span<const DrawTriangle> triangles);
    void WaitForClose();

   private:
    struct Impl;
    explicit VulkanFrame(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

}  // namespace biwa::graphics
