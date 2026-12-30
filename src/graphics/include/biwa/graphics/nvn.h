// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iosfwd>
#include <map>
#include <memory>
#include <tuple>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "biwa/core/sha256.h"
#include "biwa/graphics/frame.h"
#include "biwa/runtime/module.h"

namespace biwa::graphics {

namespace vp9 { class Session; }

Result<InputConfig> ReadInputConfig(std::istream& input);

struct ScriptedInput {
    std::size_t frame;
    BiwaPadState pad;
};
Result<std::vector<ScriptedInput>> ReadInputScript(std::istream& input);

class NvnFrame {
   public:
    explicit NvnFrame(FrameMode mode, FramePipeline pipeline = FramePipeline::kClearOnly,
                      std::filesystem::path dump_frames = {});

    // Ports can identify optional, unbound inputs for a known compute variant.
    using OptionalComputeCube = bool (*)(const Sha256Digest& shader, unsigned slot,
        std::span<const MaxwellUniformWord> words, std::span<const std::uint32_t> values);
    void SetOptionalComputeCube(OptionalComputeCube policy);

    static std::span<const BiwaGuestThunk> Thunks();
    static BiwaNsoResult Bootstrap(BiwaCpu* cpu, BiwaNsoContext* context);
    enum class DriverCall { kOpen, kClose, kIoctl, kFenceWait, kChannelWait };
    static BiwaNsoResult Driver(BiwaCpu* cpu, BiwaNsoContext* context, DriverCall call);

    [[nodiscard]] std::size_t defaulted_attributes() const { return defaulted_attributes_; }
    [[nodiscard]] std::size_t initialized_varyings() const { return initialized_varyings_; }
    [[nodiscard]] std::size_t folded_varyings() const { return folded_varyings_; }
    [[nodiscard]] std::size_t varying_draws() const { return varying_draws_; }
    [[nodiscard]] std::size_t defaulted_draws() const { return defaulted_draws_; }
    [[nodiscard]] std::size_t frames() const { return frames_.load(std::memory_order_relaxed); }
    [[nodiscard]] const std::atomic_size_t& frame_counter() const { return frames_; }
    [[nodiscard]] const std::optional<FramePixels>& pixels() const { return pixels_; }
    [[nodiscard]] const std::optional<Error>& failure() const { return failure_; }
    void SetCacheDirectory(std::filesystem::path root) { cache_root_ = std::move(root); }
    RenderStats render_stats() const {
        auto result = renderer_ ? renderer_->render_stats() : RenderStats{};
        result.merged_barriers = merged_barriers_;
        return result;
    }
    CacheStats cache_stats() const { return renderer_ ? renderer_->cache_stats() : CacheStats{}; }
    void StopOnFrame(std::optional<Sha256Digest> hash) { stop_hash_ = hash; }
    bool matched_frame() const { return matched_frame_; }
    void EnableStats(std::ostream& stream) { stats_output_ = &stream; }
    void WriteSummary() const;
    void SetInputConfig(const InputConfig& config) { input_config_ = config; }
    void SetPlayback(std::vector<ScriptedInput> script, std::size_t frame_limit);
    Status StartWindow(bool fastmem, std::stop_source close);
    void WaitForClose();

   private:
    struct Procedure {
        std::string_view name;
        BiwaGuestThunk invoke;
    };
    static std::span<const Procedure> Procedures();
    static BiwaNsoResult UnimplementedProcedure(BiwaCpu* cpu, BiwaNsoContext* context);

    enum class Object : std::size_t {
        kDevice, kQueue, kPool, kTexture, kWindow, kCommandBuffer, kBuffer, kProgram, kSync,
        kTexturePool, kSamplerPool, kSampler, kCount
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

    struct PackagedTextureLayout {
        std::uint64_t bits;
        std::uint64_t present;
    };
    struct TextureBuilderStorage {
        Builder builder;
        PackagedTextureLayout packaged;
    };
    static_assert(sizeof(TextureBuilderStorage) <= 0x80 && std::is_trivial_v<TextureBuilderStorage>);

    struct TextureLayout {
        std::uint64_t size;
        std::uint64_t alignment;
        std::uint64_t layer_stride = 0;
        struct Mip { std::uint64_t offset, size, gob_height; };
        std::array<Mip, 16> mips{};
    };
    static std::optional<TextureLayout> GuestTextureLayout(const TextureBuilder& texture,
                                                           const PackagedTextureLayout& packaged);

    struct TextureView {
        static constexpr std::uint32_t kIdentitySwizzle = 2 | (3 << 3) | (4 << 6) | (5 << 9);
        static constexpr std::uint8_t kInheritTarget = UINT8_MAX;
        std::uint16_t first_level, levels, first_layer, layers, format, swizzle;
        std::uint8_t target, depth_stencil_mode, range_overrides, reserved;
        static constexpr TextureView Defaults() { return {.swizzle = kIdentitySwizzle, .target = kInheritTarget}; }
    };
    static_assert(sizeof(TextureView) == 16 && std::is_trivial_v<TextureView>);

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

    struct SamplerState {
        std::array<float, 4> border;
        float lod_min;
        float lod_max;
        float lod_bias;
        float max_anisotropy;
        std::uint8_t min_filter;
        std::uint8_t mag_filter;
        std::uint8_t wrap_s;
        std::uint8_t wrap_t;
        std::uint8_t wrap_r;
        std::uint8_t compare_mode;
        std::uint8_t compare_func;
        std::uint8_t reduction;
        std::array<std::uint8_t, 8> reserved;
    };
    struct SamplerBuilder {
        std::uint64_t tag;
        std::uint64_t device;
        SamplerState state;
    };
    static_assert(sizeof(SamplerState) == 0x30 && sizeof(SamplerBuilder) == sizeof(Builder));
    static_assert(std::is_trivial_v<SamplerBuilder>);

    // These opaque NVN objects are copied by guest code before binding. Their entire
    // mutable state therefore lives in the guest allocation, within the Switch byte size.
    struct ChannelMaskState {
        std::uint32_t rgba;
        static constexpr ChannelMaskState Defaults() { return {UINT32_MAX}; }
    };
    struct ColorState {
        std::uint8_t blend_enable;
        std::uint8_t logic_op;
        std::uint8_t alpha_test;
        std::uint8_t reserved;
        static constexpr ColorState Defaults() { return {.logic_op = 3, .alpha_test = 8}; }
    };
    struct PolygonState {
        std::uint8_t cull_face;
        std::uint8_t front_face;
        std::uint8_t mode;
        std::uint8_t offset_enables;
        static constexpr PolygonState Defaults() { return {.front_face = 1, .mode = 2}; }
    };
    struct BlendState {
        std::uint8_t target;
        std::uint8_t src_color;
        std::uint8_t dst_color;
        std::uint8_t src_alpha;
        std::uint8_t dst_alpha;
        std::uint8_t color_op;
        std::uint8_t alpha_op;
        std::uint8_t reserved;
        static constexpr BlendState Defaults() { return {0, 2, 1, 2, 1, 1, 1, 0}; }
    };
    struct DepthStencilState {
        std::uint8_t depth_test;
        std::uint8_t depth_write;
        std::uint8_t depth_func;
        std::uint8_t stencil_test;
        // Each face packs compare, fail, depth fail and pass into four nibbles.
        std::array<std::uint16_t, 2> stencil;
        static constexpr DepthStencilState Defaults() {
            return {.depth_write = 1, .depth_func = 2, .stencil = {0x1118, 0x1118}};
        }
    };
    struct MultisampleState {
        std::uint32_t enables;
        std::uint8_t samples;
        std::uint8_t raster_samples;
        std::uint8_t coverage_mode;
        std::uint8_t coverage_output;
        std::array<std::uint8_t, 16> locations;
        static constexpr MultisampleState Defaults() { return {.enables = 1}; }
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
    static_assert(sizeof(ChannelMaskState) == 4 && std::is_trivial_v<ChannelMaskState>);
    static_assert(sizeof(ColorState) == 4 && std::is_trivial_v<ColorState>);
    static_assert(sizeof(PolygonState) == 4 && std::is_trivial_v<PolygonState>);
    static_assert(sizeof(BlendState) == 8 && std::is_trivial_v<BlendState>);
    static_assert(sizeof(DepthStencilState) == 8 && std::is_trivial_v<DepthStencilState>);
    static_assert(sizeof(MultisampleState) == 24 && std::is_trivial_v<MultisampleState>);
    static_assert(sizeof(VertexAttribState) == 4 && std::is_trivial_v<VertexAttribState>);
    static_assert(sizeof(VertexStreamState) == 8 && std::is_trivial_v<VertexStreamState>);

    struct Clear {
        FrameClearColor color{};
        std::uint32_t mask = 0;
        void Apply(FrameClearColor& destination) const;
    };

    struct Texture;
    struct ClearTarget {
        std::shared_ptr<Texture> texture;
        FrameColorFormat format;
        Clear clear;
    };

    struct ShaderSource {
        Sha256Digest digest;
        std::size_t code_size;
        std::vector<std::byte> image;
        std::optional<MaxwellComputeLayout> compute;
    };
    static constexpr auto kComputeStage = std::tuple_size_v<GraphicsShaders>;
    using ProgramStages = std::array<std::shared_ptr<const ShaderSource>, kComputeStage + 1>;
    static constexpr std::size_t kNvnShaderStages = 6;

    struct UniformRange {
        std::uint64_t buffer = 0;
        std::uint64_t address = 0;
        std::uint32_t size = 0;
        bool written = false;  // Includes an explicit unbind.
    };
    using StageUniforms = std::array<UniformRange, kMaxwellUniformSlots>;

    using UniformBindings = std::array<StageUniforms, kNvnShaderStages>;
    static void InheritUniforms(StageUniforms& local, const StageUniforms& inherited);

    struct IndexedArguments {
        std::uint32_t count, instances, first_index;
        std::int32_t base_vertex;
        std::uint32_t base_instance;
    };
    static_assert(sizeof(IndexedArguments) == 20);

    struct IndexRange {
        std::uint64_t buffer;
        std::uint64_t address;
        std::uint32_t count;
        std::int32_t base_vertex;
        std::uint8_t index_size;
        std::uint64_t argument_buffer = 0;
        std::uint64_t argument_address = 0;
    };

    struct ClearDepthTarget {
        std::shared_ptr<Texture> texture;
        FrameDepthClear clear;
    };

    struct SampledBinding {
        unsigned slot;
        std::uint32_t handle;
        std::shared_ptr<Texture> texture;
        TextureView view{};
        SamplerState sampler{};
    };

    struct TextureBind {
        unsigned stage;
        unsigned first;
        std::vector<std::uint32_t> handles;
    };

    struct DescriptorPoolBind {
        Object kind;
        std::uint64_t address;
    };

    struct StorageRange {
        std::uint64_t pool = 0;
        std::uint64_t offset = 0;
        std::uint32_t size = 0;
    };
    using StageStorage = std::array<StorageRange, kMaxwellStorageSlots>;
    using QueueStorage = std::array<StageStorage, kNvnShaderStages>;
    struct StorageBind {
        unsigned stage, slot;
        StorageRange range;
    };
    struct VertexRange {
        std::uint64_t buffer = 0;
        std::uint64_t address = 0;
        std::uint64_t size = 0;
    };
    using VertexRanges = std::array<VertexRange, 16>;
    struct AttribBind {
        std::uint64_t serial = 0;
        unsigned count = 0;
    };
    struct RenderTargets {
        // An explicit empty set must override the caller's attachments.
        bool written = false;
        std::shared_ptr<Texture> texture;
        std::shared_ptr<Texture> depth_texture;
        std::shared_ptr<Texture> second_texture;
        FrameColorFormat second_format = FrameColorFormat::kRgba8;
        FrameColorFormat format = FrameColorFormat::kRgba8;
    };
    struct DrawRange {
        AttribBind attrib_bind;
        RenderTargets targets;
        VertexRanges vertices;
        std::optional<IndexRange> indices;
        FrameDraw draw;
        ProgramStages shaders;
        std::array<StageUniforms, kComputeStage> uniforms{};
        std::array<std::vector<SampledBinding>, 2> sampled{};
        bool inherited_targets = false;
    };

    struct UniformUpdate {
        std::uint64_t buffer;
        std::uint64_t address;
        std::vector<std::byte> data;
    };

    struct TimestampReport {
        std::uint64_t pool;
        std::uint64_t address;
    };

    struct CopyTextures {
        std::shared_ptr<Texture> source;
        std::shared_ptr<Texture> destination;
        FrameCopy copy;
    };

    struct TextureTransfer {
        std::shared_ptr<Texture> texture;
        FrameCopyRegion region;
        std::uint64_t pool, address, pitch, row_bytes;
        bool upload;
    };

    struct ComputeImage {
        std::shared_ptr<Texture> texture;
        std::optional<FrameStorageImage> view;
        MaxwellImageFormat format = MaxwellImageFormat::kUnbound;
        std::uint32_t handle = 0;
    };

    struct SampledCube {
        std::shared_ptr<Texture> texture;
        FrameCube view;
    };

    struct DispatchRange {
        std::array<std::uint32_t, 3> groups;
        std::shared_ptr<const ShaderSource> shader;
        std::array<ComputeImage, kMaxwellImageSlots> images;
        StageUniforms uniforms;
        std::array<std::optional<std::uint32_t>, kMaxwellSampledSlots> texture_handles;
        std::array<std::optional<SampledCube>, kMaxwellSampledSlots> cubes{};
        std::array<std::optional<FrameDepthSample>, kMaxwellSampledSlots> depth_samples{};
        std::array<std::optional<FrameVolumeSample>, kMaxwellSampledSlots> volumes{};
        std::vector<SampledBinding> color_samples{};
    };

    using Command = std::variant<ClearTarget, ClearDepthTarget, DrawRange, UniformUpdate, TimestampReport,
                                 CopyTextures, TextureTransfer, FrameBarrier, DispatchRange, DescriptorPoolBind,
                                 TextureBind, StorageBind>;

    struct Recording {
        std::uint64_t device;
        std::vector<Command> commands;
        RenderTargets targets;
        std::optional<FrameViewport> viewport;
        std::optional<FrameRect> scissor;
        // A called recording can set bindings without issuing a draw. Preserve
        // the final writes, distinguishing unbound slots from untouched ones.
        VertexRanges vertices{};
        std::array<bool, 16> vertex_writes{};
        std::array<VertexAttribState, 16> attribs{};
        std::array<VertexStreamState, 16> streams{};
        ProgramStages shaders{};
        UniformBindings uniforms{};
        AttribBind attrib_bind{};
        bool has_streams = false;
        std::array<bool, kComputeStage + 1> shader_writes{};
        void ApplyUniforms(UniformBindings& target) const;
        void ApplyBindings(const Recording& source);
        [[nodiscard]] bool References(Object kind, std::uint64_t address) const;
    };

    struct KnownClear {
        FrameClearColor color;
        FrameColorFormat format;
    };

    struct Texture {
        std::uint64_t id;
        FrameExtent extent;
        std::uint32_t format;
        PackagedTextureLayout packaged{};
        std::uint32_t target;
        std::uint16_t levels;
        std::uint32_t layers;
        std::optional<KnownClear> uniform_color;
        bool has_contents = false;
        TextureBuilder builder{};
        bool cpu_mapped = false;
    };

    struct TextureDescriptor {
        std::weak_ptr<Texture> texture;
        TextureView view;
    };
    using TextureDescriptorPool = std::map<std::uint32_t, TextureDescriptor>;
    using SamplerDescriptorPool = std::map<std::uint32_t, SamplerState>;

    struct Window {
        std::uint64_t id = 0;
        std::vector<std::uint64_t> textures;
        std::uint32_t next_texture = 0;
        std::uint32_t active_texture = 0;
        std::uint64_t acquiring_queue = 0;
        bool acquired = false;
        FrameExtent extent{};
        bool native = false;
        FrameRect default_crop{};
        std::optional<FrameRect> explicit_crop;
        FrameRect Crop(BiwaNsoContext& context) const {
            if (explicit_crop) return *explicit_crop;
            if (native && context.producer_crop) {
                const auto crop = context.producer_crop(context.state, active_texture);
                if (crop.width && crop.height) return {crop.x, crop.y, crop.width, crop.height};
            }
            return default_crop;
        }
    };

    struct Sync {
        bool signaled = false;
    };

    struct CommandBuffer {
        std::uint64_t memory_callback = 0;
        std::uint64_t memory_callback_data = 0;
        std::optional<Recording> recording;
        std::uint64_t copy_row_stride = 0;
        std::uint64_t copy_image_stride = 0;
        std::uint64_t texture_pool = 0;
        std::uint64_t sampler_pool = 0;
        ChannelMaskState channels = ChannelMaskState::Defaults();
        ColorState color = ColorState::Defaults();
        PolygonState polygon = PolygonState::Defaults();
        std::array<BlendState, 8> blends{};
        FrameClearColor blend_constants{};
        float alpha_ref = 0;
        FrameDepthBias polygon_offset;
        bool depth_clamp = false;
        bool rasterizer_discard = false;
        bool sample_enabled = true;
        DepthStencilState depth_stencil = DepthStencilState::Defaults();
        std::array<FrameStencilValues, 2> stencil_values{};
        MultisampleState multisample = MultisampleState::Defaults();
        std::array<float, 2> depth_range{0.f, 1.f};
        std::array<std::uint32_t, kMaxwellImageSlots> compute_images{};
        using TextureHandles = std::array<std::optional<std::uint32_t>, kMaxwellSampledSlots>;
        std::array<TextureHandles, kNvnShaderStages> sampled_textures{};
    };

    struct QueueBindings {
        QueueStorage storage{};
        UniformBindings uniforms{};
        std::array<CommandBuffer::TextureHandles, 2> graphics_textures{};
        std::uint64_t texture_pool = 0;
        std::uint64_t sampler_pool = 0;
    };

    struct Device {
        bool upper_left = false;
        bool zero_to_one_depth = false;
    };

    struct Resource {
        Object kind;
        Builder builder;
        std::variant<std::monostate, Device, std::shared_ptr<Texture>, Window, CommandBuffer, ProgramStages, Sync,
                     TextureDescriptorPool, SamplerDescriptorPool, SamplerState, std::shared_ptr<QueueBindings>> state;
        std::string debug_label{};
    };

    using Handler = BiwaNsoResult (NvnFrame::*)(BiwaCpu&, BiwaNsoContext&);
    template <Handler handler>
    static BiwaNsoResult Invoke(BiwaCpu* cpu, BiwaNsoContext* context);
    template <Object kind> BiwaNsoResult SetDefaults(BiwaCpu& cpu, BiwaNsoContext& context);
    template <Object kind> BiwaNsoResult SetDevice(BiwaCpu& cpu, BiwaNsoContext& context);
    template <Object kind, auto... fields> BiwaNsoResult SetBuilderFields(BiwaCpu& cpu, BiwaNsoContext& context);
    template <auto field, bool wide = false> BiwaNsoResult SetTextureField(BiwaCpu& cpu, BiwaNsoContext& context);
    template <auto... fields> BiwaNsoResult SetSamplerFields(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult SetSamplerBorder(BiwaCpu& cpu, BiwaNsoContext& context);
    template <std::uint64_t QueueBuilder::*field> BiwaNsoResult SetQueueSize(BiwaCpu& cpu, BiwaNsoContext& context);
    template <Object kind> BiwaNsoResult Initialize(BiwaCpu& cpu, BiwaNsoContext& context);
    template <Object kind> BiwaNsoResult Finalize(BiwaCpu& cpu, BiwaNsoContext& context);
    template <typename State> BiwaNsoResult StateDefaults(BiwaCpu& cpu, BiwaNsoContext& context);
    template <typename State, unsigned wide_arguments, auto... fields>
    BiwaNsoResult SetStateFields(BiwaCpu& cpu, BiwaNsoContext& context);
    template <typename State, std::array<State, 16> Recording::*field>
    BiwaNsoResult BindVertexState(BiwaCpu& cpu, BiwaNsoContext& context);
    template <typename State, State CommandBuffer::*field>
    BiwaNsoResult BindState(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult SetAlphaRef(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult SetBlendColor(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult BindBlendState(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult SetChannelMask(BiwaCpu& cpu, BiwaNsoContext& context);
    template <bool ops> BiwaNsoResult SetStencil(BiwaCpu& cpu, BiwaNsoContext& context);
    template <std::uint32_t bit> BiwaNsoResult SetMultisampleEnable(BiwaCpu& cpu, BiwaNsoContext& context);

    static std::uint64_t BuilderTag(Object kind);
    static Builder DefaultBuilder(Object kind);
    BiwaNsoResult ReadBuilder(BiwaNsoContext& context, Object kind, std::uint64_t address,
                              Builder& builder, bool allow_uninitialized = false, bool* initialized = nullptr);
    BiwaNsoResult WriteBuilder(BiwaNsoContext& context, Object kind, std::uint64_t address, const Builder& builder,
                               const PackagedTextureLayout* packaged = nullptr);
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
    template <bool set> BiwaNsoResult WindowOrigin(BiwaCpu& cpu, BiwaNsoContext& context);
    template <bool set> BiwaNsoResult WindowCrop(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult SetDepthMode(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult MapPool(BiwaCpu& cpu, BiwaNsoContext& context);
    template <Object kind> BiwaNsoResult LabelObject(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult PoolAddress(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult PoolSize(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult PoolFlags(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult MapBuffer(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult BufferAddress(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult WindowTextures(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult WindowNativeWindow(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult WindowPresentInterval(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult SetWindowPresentInterval(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult GetWindowPresentInterval(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult TextureHandle(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult ImageHandle(BiwaCpu& cpu, BiwaNsoContext& context);
    template <bool storage> BiwaNsoResult RegisterTexture(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult RegisterSampler(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult TextureBuilderFlags(BiwaCpu& cpu, BiwaNsoContext& context);
    template <auto field>
    BiwaNsoResult GetTextureField(BiwaCpu& cpu, BiwaNsoContext& context);
    template <bool set, bool levels> BiwaNsoResult TextureViewRange(BiwaCpu& cpu, BiwaNsoContext& context);
    template <auto field> BiwaNsoResult SetTextureViewField(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult GetTextureViewTarget(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult GetNvRmSurface(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult GetZCullStorageSize(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult SetPackagedTextureLayout(BiwaCpu& cpu, BiwaNsoContext& context);
    template <bool alignment> BiwaNsoResult TextureStorage(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult SetTextureViewSwizzle(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult SetBlendEnable(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult GetBlendEnable(BiwaCpu& cpu, BiwaNsoContext& context);
    template <bool extended>
    BiwaNsoResult SetShaders(BiwaCpu& cpu, BiwaNsoContext& context);
    Result<std::shared_ptr<const MaxwellShader>> CachedShader(const ShaderSource& source,
        const std::array<MaxwellImageFormat, kMaxwellImageSlots>& formats = {}, VertexClasses inputs = {},
        std::span<const MaxwellSelector> selectors = {}, std::uint16_t enabled_attrib_mask = 0,
        std::uint32_t vertex_output_slots = UINT32_MAX, bool export_color = true, unsigned alpha_test = 8,
        std::uint32_t stencil_slots = 0);
    BiwaNsoResult BindProgram(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult BindImage(BiwaCpu& cpu, BiwaNsoContext& context);
    template <bool many>
    BiwaNsoResult BindTexture(BiwaCpu& cpu, BiwaNsoContext& context);
    void ResolveCompute(DispatchRange& dispatch, const Resource* pool, const Resource* sampler_pool) const;
    void ResolveSampled(SampledBinding& binding, const Resource* texture_pool, const Resource* sampler_pool) const;
    Result<FrameSampledTexture> SampledTexture(const SampledBinding& binding, BiwaNsoContext& context);
    Result<std::vector<std::byte>> SampledTexels(const Texture& texture, BiwaNsoContext& context,
                                                std::uint32_t level, std::uint32_t layer);
    BiwaNsoResult BindStorageBuffer(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult RecordDispatch(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult FinalizeHandle(BiwaCpu& cpu, BiwaNsoContext& context);
    template <bool with_queue> BiwaNsoResult AcquireTexture(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult QueueFenceSync(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult QueueFinish(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult QueueWaitSync(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult SyncWait(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult BeginRecording(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult RecordDebugAnnotation(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult RecordZCullTransfer(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult SetShaderScratchMemory(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult Barrier(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult ReportCounter(BiwaCpu& cpu, BiwaNsoContext& context);
    template <Object kind, std::uint64_t CommandBuffer::*field>
    BiwaNsoResult SetDescriptorPool(BiwaCpu& cpu, BiwaNsoContext& context);
    template <std::uint64_t CommandBuffer::*field>
    BiwaNsoResult SetCommandBufferField(BiwaCpu& cpu, BiwaNsoContext& context);
    template <bool command> BiwaNsoResult AddCommandBufferMemory(BiwaCpu& cpu, BiwaNsoContext& context);
    template <bool array>
    BiwaNsoResult SetViewport(BiwaCpu& cpu, BiwaNsoContext& context);
    template <bool array>
    BiwaNsoResult SetScissor(BiwaCpu& cpu, BiwaNsoContext& context);
    template <bool array>
    BiwaNsoResult SetDepthRange(BiwaCpu& cpu, BiwaNsoContext& context);
    template <std::uint32_t FrameStencilValues::*field>
    BiwaNsoResult SetStencilValue(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult SetDepthBounds(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult SetPolygonOffsetClamp(BiwaCpu& cpu, BiwaNsoContext& context);
    template <bool CommandBuffer::*field>
    BiwaNsoResult SetRasterControl(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult SetRenderTargets(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult ClearColor(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult ClearDepthStencil(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult ClearTexture(BiwaCpu& cpu, BiwaNsoContext& context);
    template <bool flush>
    BiwaNsoResult VolumeTexels(BiwaCpu& cpu, BiwaNsoContext& context);
    template <bool flush>
    BiwaNsoResult CubeTexels(BiwaCpu& cpu, BiwaNsoContext& context, const Resource& resource);
    Status OpenRenderer();
    Result<FrameCube> ZeroCube();
    template <bool row> BiwaNsoResult SetCopyStride(BiwaCpu& cpu, BiwaNsoContext& context);
    template<bool upload>
    BiwaNsoResult CopyTextureBuffer(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult CopyTextureToTexture(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult RecordColorClear(BiwaNsoContext& context, Recording& recording, std::shared_ptr<Texture> texture,
                                   FrameColorFormat format, std::uint64_t values, std::uint32_t mask,
                                   std::string_view operation);
    template <bool many> BiwaNsoResult BindVertexBuffer(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult BindUniformBuffer(BiwaCpu& cpu, BiwaNsoContext& context);
    enum class DrawKind { kArrays, kArraysInstanced, kElementsBaseVertex, kElementsInstanced, kElementsIndirect };
    template <DrawKind kind> BiwaNsoResult RecordDraw(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult UpdateUniformBuffer(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult CallCommands(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult EndRecording(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult SubmitCommands(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult PresentTexture(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult Stop(std::string_view operation, std::string_view reason);
    void TraceCall(const BiwaCpu& cpu, BiwaNsoContext& context, const char* name, BiwaNsoResult result) const;

    struct NvMapObject {
        std::uint32_t size;
        std::uint64_t address = 0;
        std::uint64_t owner_pool = 0;
        std::uint32_t imports = 0;
    };
    enum class DriverDevice { kNvMap, kControl, kNvdec, kVic };
    struct MediaMapping {
        std::uint32_t handle;
        std::uint32_t size;
        std::uint32_t references;
    };
    struct DriverFile {
        DriverDevice device;
        std::uint32_t bound_nvmap = 0;
        std::uint32_t submit_timeout_ms = 0;
        std::uint32_t syncpoint_id = 0;
        std::uint32_t syncpoint_value = 0;
        std::shared_ptr<vp9::Session> decoder{};
        std::map<std::uint32_t, MediaMapping> mappings{};  // Channel-local DMA address to NvMap object.
    };
    std::map<std::uint32_t, DriverFile> driver_files_;
    BiwaNsoResult SubmitMedia(BiwaCpu& cpu, BiwaNsoContext& context, DriverFile& channel,
                                     std::string_view path);
    BiwaNsoResult MapMediaBuffers(BiwaCpu& cpu, BiwaNsoContext& context, DriverFile& channel, bool unmap);
    BiwaNsoResult DriverRequest(BiwaCpu& cpu, BiwaNsoContext& context, DriverCall call, const char* name);
    std::uint32_t nvmap_fd_ = 0, next_driver_fd_ = 1, next_nvmap_handle_ = 1;
    std::map<std::uint32_t, NvMapObject> nvmap_objects_;
    std::mutex mutex_;
    OptionalComputeCube optional_compute_cube_ = nullptr;
    bool zero_cube_uploaded_ = false;
    InputConfig input_config_;
    std::vector<ScriptedInput> script_;
    std::size_t next_input_ = 0;
    std::size_t frame_limit_ = 0;
    std::optional<Sha256Digest> stop_hash_;
    bool matched_frame_ = false;
    const FrameMode mode_;
    const FramePipeline pipeline_;
    const std::filesystem::path dump_frames_;
    std::vector<std::string> unimplemented_procedures_;
    struct CachedStage {
        std::shared_ptr<const MaxwellShader> shader;
        std::uint64_t last_use;
    };
    std::map<std::tuple<Sha256Digest, VertexClasses, unsigned>, std::vector<MaxwellUniformWord>> selector_plans_;
    std::map<Sha256Digest, CachedStage> shader_cache_;
    std::uint64_t shader_use_ = 0;
    std::size_t shader_cache_bytes_ = 0;
    std::map<std::uint64_t, Resource> objects_;
    std::uint64_t next_texture_id_ = 1;
    std::map<std::uint64_t, std::weak_ptr<Texture>> retired_textures_;
    std::uint64_t next_attrib_bind_ = 1;
    std::uint64_t next_handle_ = 1;
    std::map<std::uint64_t, Recording> recordings_;
    std::atomic_size_t frames_ = 0;
    void RecordPresent();
    void WriteStats(bool summary) const;
    std::ostream* stats_output_ = nullptr;
    enum class ZeroTargetAction { kReadOnly, kStorageWrite, kNoOp, kMissingArea };
    std::set<std::tuple<Sha256Digest, Sha256Digest, bool, ZeroTargetAction>> zero_target_notes_;
    bool noted_target_inheritance_ = false;
    std::chrono::steady_clock::time_point last_present_{};
    std::vector<float> intervals_ms_;
    std::size_t interval_start_ = 0;
    double interval_ms_ = 0, elapsed_ms_ = 0;
    RenderStats previous_stats_{};
    std::uint64_t merged_barriers_ = 0;
    std::size_t defaulted_attributes_ = 0;
    std::size_t defaulted_draws_ = 0;
    std::size_t initialized_varyings_ = 0;
    std::size_t folded_varyings_ = 0;
    std::size_t varying_draws_ = 0;
    std::uint64_t next_window_id_ = 1;
    std::uint64_t last_window_ = 0;
    bool last_window_retired_ = false;
    std::filesystem::path cache_root_;
    std::optional<VulkanFrame> renderer_;
    std::optional<FramePixels> pixels_;
    std::optional<Error> failure_;
};

}  // namespace biwa::graphics
