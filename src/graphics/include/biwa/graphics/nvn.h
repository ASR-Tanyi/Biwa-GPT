// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <variant>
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

    enum class Object : std::size_t {
        kDevice, kQueue, kPool, kTexture, kWindow, kCommandBuffer, kBuffer, kProgram, kSync,
        kTexturePool, kSamplerPool, kCount
    };
    struct ObjectLayout {
        std::size_t size;
        std::size_t builder_size;
        std::string_view name;
    };
    static const ObjectLayout& Layout(Object kind);

    // Each builder uses the same small value record in its opaque guest storage.
    // Storage is an address for a pool, a pool object for a buffer or texture, or a texture for a window.
    struct Builder {
        std::uint64_t tag;
        std::uint64_t device;
        std::uint64_t storage;
        std::uint64_t byte_count_or_offset;
        std::uint32_t flags;
        std::uint32_t width;
        std::uint32_t height;
        std::uint32_t target;
        std::uint32_t format;
        std::uint32_t reserved;
        std::uint64_t byte_count;
    };
    static_assert(sizeof(Builder) == 64);

    struct TextureBuilder {
        std::uint64_t tag;
        std::uint64_t device;
        std::uint64_t storage;
        std::uint64_t offset;
        std::uint32_t flags;
        std::uint32_t width;
        std::uint32_t height;
        std::uint32_t target;
        std::uint32_t format;
        std::uint32_t depth;
        std::uint16_t levels;
        std::uint16_t samples;
        std::uint32_t stride;
    };
    static_assert(sizeof(TextureBuilder) == sizeof(Builder) && std::is_trivial_v<TextureBuilder>);

    struct TextureLayout {
        std::uint64_t size;
        std::uint64_t alignment;
    };
    static std::optional<TextureLayout> GuestTextureLayout(const TextureBuilder& texture);

    struct TextureView {
        std::uint32_t first_level;
        std::uint32_t levels;
        std::uint32_t first_layer;
        std::uint32_t layers;
        std::uint32_t format;
        std::uint32_t target = UINT32_MAX;
        std::array<std::uint32_t, 4> reserved;
    };
    static_assert(sizeof(TextureView) == 0x28);

    struct QueueBuilder {
        std::uint64_t tag;
        std::uint64_t device;
        std::uint64_t command_memory_size;
        std::uint64_t control_memory_size;
        std::uint64_t flush_threshold;
        std::array<std::uint64_t, 3> reserved;
    };
    static_assert(sizeof(QueueBuilder) == sizeof(Builder) && std::is_trivial_v<QueueBuilder>);

    struct WindowBuilder {
        std::uint64_t tag;
        std::uint64_t device;
        std::array<std::uint64_t, 4> textures;
        std::uint64_t native_window;
        std::uint32_t count;
        std::uint32_t present_interval;
    };
    static_assert(sizeof(WindowBuilder) == sizeof(Builder));
    static_assert(std::is_trivial_v<Builder> && std::is_trivial_v<WindowBuilder>);

    struct ColorState {
        std::uint32_t blend_enable;
    };
    struct VertexAttribState {
        std::uint8_t format;
        std::uint8_t stream;
        std::uint16_t offset;
    };
    struct VertexStreamState {
        std::uint32_t stride;
        std::uint32_t divisor;
    };
    static_assert(sizeof(ColorState) == 4 && std::is_trivial_v<ColorState>);
    static_assert(sizeof(VertexAttribState) == 4 && std::is_trivial_v<VertexAttribState>);
    static_assert(sizeof(VertexStreamState) == 8 && std::is_trivial_v<VertexStreamState>);

    struct Clear {
        Rgba8 color{};
        std::uint32_t mask = 0;
        void Apply(Rgba8& destination) const;
    };

    struct Texture;
    struct ClearTarget {
        std::shared_ptr<Texture> texture;
        Clear clear;
    };

    struct DrawRange {
        std::shared_ptr<Texture> texture;
        std::uint64_t buffer;
        std::uint64_t address;
        std::size_t bytes;
        FrameDraw draw;
    };

    struct UniformUpdate {
        std::uint64_t buffer;
        std::uint64_t address;
        std::vector<std::byte> data;
    };

    using Command = std::variant<ClearTarget, DrawRange, UniformUpdate>;

    struct Recording {
        std::uint64_t device;
        std::vector<Command> commands;
        [[nodiscard]] bool References(Object kind, std::uint64_t address) const;
    };

    struct FrameContents {
        Rgba8 color{};
        std::vector<std::byte> vertices;
        std::vector<FrameDraw> draws;
    };

    struct Texture {
        std::uint64_t id;
        FrameExtent extent;
        FrameColorFormat format;
        FrameContents contents;
        std::uint64_t submission = 0;
    };

    struct Window {
        std::vector<std::uint64_t> textures;
        std::uint32_t next_texture = 0;
        std::uint32_t active_texture = 0;
        std::uint64_t acquiring_queue = 0;
        std::uint64_t acquired_at = 0;
        bool acquired = false;
        std::optional<VulkanFrame> swapchain;
    };

    struct Sync {
        bool signaled = false;
    };

    struct CommandBuffer {
        std::uint64_t memory_callback = 0;
        std::uint64_t memory_callback_data = 0;
        std::optional<Recording> recording;
        std::shared_ptr<Texture> texture;
        std::uint64_t vertex_buffer = 0;
        std::uint64_t vertex_address = 0;
        std::uint64_t vertex_size = 0;
        VertexAttribState attrib{};
        VertexStreamState stream{};
        GraphicsShaders shaders{};
    };

    struct Resource {
        Object kind;
        Builder builder;
        std::variant<std::monostate, std::shared_ptr<Texture>, Window, CommandBuffer, GraphicsShaders, Sync> state;
        std::string debug_label{};
    };

    using Handler = BiwaNsoResult (NvnFrame::*)(BiwaCpu&, BiwaNsoContext&);
    template <Handler handler>
    static BiwaNsoResult Invoke(BiwaCpu* cpu, BiwaNsoContext* context);
    template <Object kind> BiwaNsoResult SetDefaults(BiwaCpu& cpu, BiwaNsoContext& context);
    template <Object kind> BiwaNsoResult SetDevice(BiwaCpu& cpu, BiwaNsoContext& context);
    template <Object kind, auto... fields> BiwaNsoResult SetBuilderFields(BiwaCpu& cpu, BiwaNsoContext& context);
    template <auto field, bool wide = false> BiwaNsoResult SetTextureField(BiwaCpu& cpu, BiwaNsoContext& context);
    template <std::uint64_t QueueBuilder::*field> BiwaNsoResult SetQueueSize(BiwaCpu& cpu, BiwaNsoContext& context);
    template <Object kind> BiwaNsoResult Initialize(BiwaCpu& cpu, BiwaNsoContext& context);
    template <Object kind> BiwaNsoResult Finalize(BiwaCpu& cpu, BiwaNsoContext& context);
    template <typename State> BiwaNsoResult StateDefaults(BiwaCpu& cpu, BiwaNsoContext& context);
    template <typename State, unsigned wide_arguments, auto... fields>
    BiwaNsoResult SetStateFields(BiwaCpu& cpu, BiwaNsoContext& context);
    template <typename State, State CommandBuffer::*field>
    BiwaNsoResult BindVertexState(BiwaCpu& cpu, BiwaNsoContext& context);

    static std::uint64_t BuilderTag(Object kind);
    static Builder DefaultBuilder(Object kind);
    BiwaNsoResult ReadBuilder(BiwaNsoContext& context, Object kind, std::uint64_t address,
                              Builder& builder, bool allow_uninitialized = false);
    BiwaNsoResult WriteBuilder(BiwaNsoContext& context, Object kind, std::uint64_t address, const Builder& builder);
    [[nodiscard]] const Resource* FindObject(Object kind, std::uint64_t address) const;
    [[nodiscard]] Resource* FindObject(Object kind, std::uint64_t address);
    [[nodiscard]] bool IsObject(Object kind, std::uint64_t address) const;
    [[nodiscard]] bool OverlapsObjects(std::uint64_t address, std::uint64_t size) const;
    [[nodiscard]] bool OverlapsPoolStorage(std::uint64_t address, std::uint64_t size) const;
    [[nodiscard]] bool InUse(Object kind, std::uint64_t address) const;
    void CollectRetiredTextures();
    [[nodiscard]] std::uint64_t FindBuffer(std::uint64_t device, std::uint64_t address, std::uint64_t size) const;
    [[nodiscard]] std::uint64_t BufferBase(const Builder& buffer) const;
    [[nodiscard]] CommandBuffer* ActiveCommands(std::uint64_t address);
    BiwaNsoResult ReadHandles(BiwaNsoContext& context, std::uint64_t device, std::uint64_t address,
                              std::uint32_t count, std::vector<const Recording*>& out);

    BiwaNsoResult Lookup(BiwaCpu& cpu, BiwaNsoContext& context, std::uint64_t address, bool bootstrap);
    BiwaNsoResult GetProcAddress(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult GetDeviceInteger(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult MapPool(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult LabelPool(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult PoolAddress(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult PoolSize(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult BufferAddress(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult WindowTextures(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult WindowNativeWindow(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult WindowPresentInterval(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult TextureHandle(BiwaCpu& cpu, BiwaNsoContext& context);
    template <bool alignment> BiwaNsoResult TextureStorage(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult SetBlendEnable(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult GetBlendEnable(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult SetShaders(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult BindProgram(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult FinalizeHandle(BiwaCpu& cpu, BiwaNsoContext& context);
    template <bool with_queue> BiwaNsoResult AcquireTexture(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult QueueFenceSync(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult QueueWaitSync(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult SyncWait(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult BeginRecording(BiwaCpu& cpu, BiwaNsoContext& context);
    template <std::uint64_t CommandBuffer::*field>
    BiwaNsoResult SetCommandBufferField(BiwaCpu& cpu, BiwaNsoContext& context);
    template <bool command> BiwaNsoResult AddCommandBufferMemory(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult SetRenderTargets(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult ClearColor(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult BindVertexBuffer(BiwaCpu& cpu, BiwaNsoContext& context);
    template <bool instanced> BiwaNsoResult DrawArrays(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult UpdateUniformBuffer(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult CallCommands(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult EndRecording(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult SubmitCommands(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult PresentTexture(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult Stop(std::string_view operation, std::string_view reason);
    void TraceCall(const BiwaCpu& cpu, BiwaNsoContext& context, const char* name, BiwaNsoResult result) const;

    std::mutex mutex_;
    const FrameMode mode_;
    const FramePipeline pipeline_;
    std::map<std::uint64_t, Resource> objects_;
    std::uint64_t next_texture_id_ = 1;
    std::map<std::uint64_t, std::weak_ptr<Texture>> retired_textures_;
    std::uint64_t next_handle_ = 1;
    std::map<std::uint64_t, Recording> recordings_;
    std::uint64_t submission_ = 0;
    std::size_t frames_ = 0;
    std::uint64_t last_window_ = 0;
    std::optional<VulkanFrame> offscreen_;
    std::optional<VulkanFrame> retired_display_;
    std::optional<FramePixels> pixels_;
    std::optional<Error> failure_;
};

}  // namespace biwa::graphics
