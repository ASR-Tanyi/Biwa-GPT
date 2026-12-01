// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "biwa/graphics/frame.h"
#include "biwa/runtime/module.h"

namespace biwa::graphics {

class NvnFrame {
   public:
    explicit NvnFrame(FrameMode mode, FramePipeline pipeline = FramePipeline::kClearOnly);

    static std::span<const BiwaGuestThunk> Thunks();
    static BiwaNsoResult Bootstrap(BiwaCpu* cpu, BiwaNsoContext* context);

    [[nodiscard]] std::size_t frames() const { return frames_; }
    [[nodiscard]] const std::optional<FramePixels>& pixels() const { return pixels_; }
    [[nodiscard]] const std::optional<Error>& failure() const { return failure_; }
    void WaitForClose();

   private:
    struct Procedure {
        std::string_view name;
        BiwaGuestThunk invoke;
    };
    static std::span<const Procedure> Procedures();

    enum class Object : std::size_t { kDevice, kQueue, kPool, kTexture, kWindow, kCommandBuffer, kBuffer, kCount };
    struct ObjectLayout {
        std::size_t size;
        std::size_t builder_size;
        std::string_view name;
    };
    static const ObjectLayout& Layout(Object kind);

    // Each builder uses the same small value record in its opaque guest storage.
    // Storage is an address for a pool, a pool object for a buffer or texture, or a texture for a window.
    struct Builder {
        std::uint64_t tag = 0;
        std::uint64_t device = 0;
        std::uint64_t storage = 0;
        std::uint64_t byte_count_or_offset = 0;
        std::uint32_t flags = 0;
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        std::uint32_t target = 0;
        std::uint32_t format = 0;
        std::uint32_t reserved = 0;
        std::uint64_t byte_count = 0;
    };
    static_assert(sizeof(Builder) == 64);

    struct Clear {
        Rgba8 color{};
        std::uint32_t mask = 0;
        void Apply(Rgba8& destination) const;
    };

    struct Recording {
        Clear clear;
        std::vector<DrawTriangle> triangles;
    };

    using Handler = BiwaNsoResult (NvnFrame::*)(BiwaCpu&, BiwaNsoContext&);
    template <Handler handler>
    static BiwaNsoResult Invoke(BiwaCpu* cpu, BiwaNsoContext* context);
    template <Object kind> BiwaNsoResult SetDefaults(BiwaCpu& cpu, BiwaNsoContext& context);
    template <Object kind> BiwaNsoResult SetDevice(BiwaCpu& cpu, BiwaNsoContext& context);
    template <Object kind, auto... fields> BiwaNsoResult SetBuilderFields(BiwaCpu& cpu, BiwaNsoContext& context);
    template <Object kind> BiwaNsoResult Initialize(BiwaCpu& cpu, BiwaNsoContext& context);
    template <Object kind> BiwaNsoResult Finalize(BiwaCpu& cpu, BiwaNsoContext& context);

    static std::uint64_t BuilderTag(Object kind);
    static Builder DefaultBuilder(Object kind);
    BiwaNsoResult ReadBuilder(BiwaNsoContext& context, Object kind, std::uint64_t address,
                              Builder& builder, bool allow_uninitialized = false);
    BiwaNsoResult WriteBuilder(BiwaNsoContext& context, Object kind, std::uint64_t address, const Builder& builder);
    [[nodiscard]] std::uint64_t Address(Object kind) const;
    [[nodiscard]] bool IsObject(Object kind, std::uint64_t address) const;
    [[nodiscard]] bool OverlapsObjects(std::uint64_t address, std::uint64_t size) const;
    [[nodiscard]] bool InUse(Object kind) const;

    BiwaNsoResult Lookup(BiwaCpu& cpu, BiwaNsoContext& context, std::uint64_t address, bool bootstrap);
    BiwaNsoResult GetProcAddress(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult MapPool(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult PoolSize(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult BufferAddress(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult WindowTextures(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult FinalizeHandle(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult AcquireTexture(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult BeginRecording(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult SetRenderTargets(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult ClearColor(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult BindVertexBuffer(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult DrawArrays(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult EndRecording(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult SubmitCommands(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult PresentTexture(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult Stop(std::string_view operation, std::string_view reason);

    const FrameMode mode_;
    const FramePipeline pipeline_;
    std::array<std::uint64_t, static_cast<std::size_t>(Object::kCount)> objects_{};
    std::uint64_t pool_address_ = 0;
    std::uint64_t pool_size_ = 0;
    std::uint64_t buffer_address_ = 0;
    std::uint64_t buffer_size_ = 0;
    FrameExtent texture_extent_{};
    bool acquired_ = false;
    bool submitted_ = false;
    bool recording_ = false;
    bool has_target_ = false;
    std::uint64_t vertex_address_ = 0;
    std::uint64_t vertex_size_ = 0;
    Recording recorded_;
    Rgba8 texture_color_{};
    std::vector<DrawTriangle> texture_triangles_;
    std::uint64_t next_handle_ = 1;
    std::map<std::uint64_t, Recording> recordings_;
    std::size_t frames_ = 0;
    std::optional<VulkanFrame> target_;
    std::optional<FramePixels> pixels_;
    std::optional<Error> failure_;
};

}  // namespace biwa::graphics
