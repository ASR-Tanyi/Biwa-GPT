// SPDX-License-Identifier: GPL-3.0-or-later

#include "biwa/graphics/frame.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <compare>
#include <cmath>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <ranges>
#include <set>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <astcenc.h>

#include "astc_formats.h"

#include "biwa/core/file.h"
#include "blit_spirv.h"
#include "disk_cache.h"
#include "position_color_spirv.h"
#include "vulkan_dispatch.h"

#ifdef _WIN32
#include <xinput.h>
#include "win32_window.h"
#endif

#include "player.h"

namespace biwa::graphics {
namespace {

constexpr VkFormat kDepthFormat = VK_FORMAT_D24_UNORM_S8_UINT;
constexpr auto kDepthAspect = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
constexpr VkImageSubresourceRange kColorRange{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
constexpr std::array kColorFormats{VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB};

constexpr VkFormat VertexFormat(unsigned format) {
    constexpr std::array formats{
        VK_FORMAT_R8_UNORM, VK_FORMAT_R8_SNORM, VK_FORMAT_R8_UINT,
        VK_FORMAT_R8_SINT,
        VK_FORMAT_R16_SFLOAT, VK_FORMAT_R16_UNORM, VK_FORMAT_R16_SNORM,
        VK_FORMAT_R16_UINT, VK_FORMAT_R16_SINT,
        VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32_UINT, VK_FORMAT_R32_SINT,
        VK_FORMAT_R8G8_UNORM, VK_FORMAT_R8G8_SNORM, VK_FORMAT_R8G8_UINT,
        VK_FORMAT_R8G8_SINT,
        VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R16G16_UNORM, VK_FORMAT_R16G16_SNORM,
        VK_FORMAT_R16G16_UINT, VK_FORMAT_R16G16_SINT,
        VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_R32G32_UINT, VK_FORMAT_R32G32_SINT,
        VK_FORMAT_R8G8B8_UNORM, VK_FORMAT_R8G8B8_SNORM, VK_FORMAT_R8G8B8_UINT,
        VK_FORMAT_R8G8B8_SINT,
        VK_FORMAT_R16G16B16_SFLOAT, VK_FORMAT_R16G16B16_UNORM, VK_FORMAT_R16G16B16_SNORM,
        VK_FORMAT_R16G16B16_UINT, VK_FORMAT_R16G16B16_SINT,
        VK_FORMAT_R32G32B32_SFLOAT, VK_FORMAT_R32G32B32_UINT, VK_FORMAT_R32G32B32_SINT,
        VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SNORM, VK_FORMAT_R8G8B8A8_UINT,
        VK_FORMAT_R8G8B8A8_SINT,
        VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16B16A16_UNORM, VK_FORMAT_R16G16B16A16_SNORM,
        VK_FORMAT_R16G16B16A16_UINT, VK_FORMAT_R16G16B16A16_SINT,
        VK_FORMAT_R32G32B32A32_SFLOAT, VK_FORMAT_R32G32B32A32_UINT, VK_FORMAT_R32G32B32A32_SINT,
    };
    if (format && format <= formats.size()) return formats[format - 1];
    switch (format) {
        case 0x3d: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
        case 0x3e: return VK_FORMAT_A2B10G10R10_UINT_PACK32;
        case 0x69: return VK_FORMAT_A2B10G10R10_SNORM_PACK32;
        default: return VK_FORMAT_UNDEFINED;
    }
}

constexpr VkFormat ColorFormat(FrameColorFormat format) {
    switch (format) {
        case FrameColorFormat::kRgba8: return kColorFormats[0];
        case FrameColorFormat::kRgba8Srgb: return kColorFormats[1];
        case FrameColorFormat::kR11G11B10Float: return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
        case FrameColorFormat::kR8Unorm: return VK_FORMAT_R8_UNORM;
        case FrameColorFormat::kRg8Unorm: return VK_FORMAT_R8G8_UNORM;
        case FrameColorFormat::kRg8Snorm: return VK_FORMAT_R8G8_SNORM;
        case FrameColorFormat::kRgb565Unorm: return VK_FORMAT_B5G6R5_UNORM_PACK16;  // NVN puts red in bits 0–4.
        case FrameColorFormat::kR32Float: return VK_FORMAT_R32_SFLOAT;
        case FrameColorFormat::kRgba32Float: return VK_FORMAT_R32G32B32A32_SFLOAT;
        case FrameColorFormat::kBc1Unorm: return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
        case FrameColorFormat::kBc1Srgb: return VK_FORMAT_BC1_RGBA_SRGB_BLOCK;
        case FrameColorFormat::kBc3Unorm: return VK_FORMAT_BC3_UNORM_BLOCK;
        case FrameColorFormat::kBc3Srgb: return VK_FORMAT_BC3_SRGB_BLOCK;
        case FrameColorFormat::kBc4Unorm: return VK_FORMAT_BC4_UNORM_BLOCK;
        case FrameColorFormat::kBc5Unorm: return VK_FORMAT_BC5_UNORM_BLOCK;
        case FrameColorFormat::kBc5Snorm: return VK_FORMAT_BC5_SNORM_BLOCK;
        case FrameColorFormat::kBc7Unorm: return VK_FORMAT_BC7_UNORM_BLOCK;
        case FrameColorFormat::kBc7Srgb: return VK_FORMAT_BC7_SRGB_BLOCK;
        case FrameColorFormat::kAstc4x4Unorm: return VK_FORMAT_ASTC_4x4_UNORM_BLOCK;
        case FrameColorFormat::kAstc4x4Srgb: return VK_FORMAT_ASTC_4x4_SRGB_BLOCK;
        case FrameColorFormat::kAstc6x5Srgb: return VK_FORMAT_ASTC_6x5_SRGB_BLOCK;
        case FrameColorFormat::kAstc6x6Srgb: return VK_FORMAT_ASTC_6x6_SRGB_BLOCK;
        case FrameColorFormat::kAstc8x6Srgb: return VK_FORMAT_ASTC_8x6_SRGB_BLOCK;
        case FrameColorFormat::kAstc8x8Srgb: return VK_FORMAT_ASTC_8x8_SRGB_BLOCK;
        case FrameColorFormat::kAstc10x10Srgb: return VK_FORMAT_ASTC_10x10_SRGB_BLOCK;
        case FrameColorFormat::kAstc12x12Srgb: return VK_FORMAT_ASTC_12x12_SRGB_BLOCK;
    }
    return VK_FORMAT_UNDEFINED;
}
constexpr std::array kMutableViewFormats{
    kColorFormats,
    std::array{VK_FORMAT_BC1_RGBA_UNORM_BLOCK, VK_FORMAT_BC1_RGBA_SRGB_BLOCK},
    std::array{VK_FORMAT_BC3_UNORM_BLOCK, VK_FORMAT_BC3_SRGB_BLOCK},
    std::array{VK_FORMAT_BC7_UNORM_BLOCK, VK_FORMAT_BC7_SRGB_BLOCK},
};

std::span<const VkFormat> MutableViewFormats(VkFormat base) {
    const auto pair = std::ranges::find_if(kMutableViewFormats, [base](const auto& formats) {
        return std::ranges::contains(formats, base);
    });
    return pair == kMutableViewFormats.end() ? std::span<const VkFormat>{} : std::span<const VkFormat>{*pair};
}

bool CompatibleSampledView(VkFormat base, VkFormat view) {
    return base == view || std::ranges::contains(MutableViewFormats(base), view);
}

bool IsAstc(VkFormat format) {
    return format >= VK_FORMAT_ASTC_4x4_UNORM_BLOCK && format <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK;
}

unsigned CompressedBytes(VkFormat format) {
    switch (format) {
        case VK_FORMAT_BC1_RGBA_UNORM_BLOCK:
        case VK_FORMAT_BC1_RGBA_SRGB_BLOCK:
        case VK_FORMAT_BC4_UNORM_BLOCK: return 8;
        case VK_FORMAT_BC3_UNORM_BLOCK:
        case VK_FORMAT_BC3_SRGB_BLOCK:
        case VK_FORMAT_BC5_UNORM_BLOCK:
        case VK_FORMAT_BC5_SNORM_BLOCK:
        case VK_FORMAT_BC7_UNORM_BLOCK:
        case VK_FORMAT_BC7_SRGB_BLOCK: return 16;
        default: return IsAstc(format) ? 16 : 0;
    }
}

unsigned ColorTexelBytes(VkFormat format) {
    if (format == VK_FORMAT_R8_UNORM) return 1;
    if (format == VK_FORMAT_R8G8_UNORM || format == VK_FORMAT_R8G8_SNORM ||
        format == VK_FORMAT_B5G6R5_UNORM_PACK16) return 2;
    return format == VK_FORMAT_R32G32B32A32_SFLOAT ? 16 : 4;
}

Result<std::vector<std::byte>> DecodeAstc(std::span<const std::byte> blocks, std::uint32_t width,
                                          std::uint32_t height, const AstcFormat& format) {
    const auto [x, y] = format.block;
    const auto count = std::uint64_t{(width + x - 1) / x} * ((height + y - 1) / y);
    if (blocks.size() != count * 16) {
        return Fail(Errc::kCorrupt, "incorrect ASTC mip byte count");
    }
    astcenc_config config{};
    const auto profile = format.srgb ? ASTCENC_PRF_LDR_SRGB : ASTCENC_PRF_LDR;
    auto status = astcenc_config_init(profile, x, y, 1, ASTCENC_PRE_FAST, ASTCENC_FLG_DECOMPRESS_ONLY, &config);
    if (status != ASTCENC_SUCCESS) {
        return Failf(Errc::kUnsupported, "configure ASTC decoder: {}", astcenc_get_error_string(status));
    }
    astcenc_context* raw_context = nullptr;
    status = astcenc_context_alloc(&config, 1, &raw_context);
    if (status != ASTCENC_SUCCESS) {
        return Failf(Errc::kIo, "allocate ASTC decoder: {}", astcenc_get_error_string(status));
    }
    const std::unique_ptr<astcenc_context, decltype(&astcenc_context_free)> context(raw_context, astcenc_context_free);
    std::vector<std::byte> pixels(std::size_t{width} * height * sizeof(Rgba8));
    void* slices[]{pixels.data()};
    astcenc_image image{width, height, 1, ASTCENC_TYPE_U8, slices};
    const astcenc_swizzle rgba{ASTCENC_SWZ_R, ASTCENC_SWZ_G, ASTCENC_SWZ_B, ASTCENC_SWZ_A};
    status = astcenc_decompress_image(context.get(), reinterpret_cast<const std::uint8_t*>(blocks.data()), blocks.size(),
                                      &image, &rgba, 0);
    if (status != ASTCENC_SUCCESS) {
        return Failf(Errc::kCorrupt, "decompress ASTC mip: {}", astcenc_get_error_string(status));
    }
    return pixels;
}

constexpr std::array kShaderStages{VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT};
constexpr unsigned kIndexedBindings = kGraphicsIndexedBanks * kShaderStages.size();
constexpr unsigned kDriverBindings = kShaderStages.size() + kIndexedBindings;
constexpr std::array kTriangleTopologies{VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP,
                                         VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN};
constexpr std::array kBlendFactors{
    VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC_COLOR, VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,
    VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_FACTOR_DST_ALPHA,
    VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA, VK_BLEND_FACTOR_DST_COLOR, VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR,
    VK_BLEND_FACTOR_SRC_ALPHA_SATURATE,
};

VkBlendFactor BlendFactor(std::uint8_t value) {
    constexpr std::array constants{
        VK_BLEND_FACTOR_CONSTANT_COLOR, VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR,
        VK_BLEND_FACTOR_CONSTANT_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA,
    };
    return value >= 0x61 ? constants[value - 0x61] : kBlendFactors[value - 1];
}

VkViewport DrawViewport(const FrameRasterState& state, VkExtent2D extent) {
    const auto rect = state.viewport.value_or(
        FrameViewport{0.f, 0.f, static_cast<float>(extent.width), static_cast<float>(extent.height)});
    // Guest row zero is also texture row zero. The presentation blit
    // handles the lower-left origin after all rendering and sampling.
    return {rect.x, rect.y, rect.width, rect.height,
            state.depth_range[0], state.depth_range[1]};
}

VkRect2D DrawScissor(const FrameRasterState& state, VkExtent2D extent) {
    if (!state.scissor) {
        return {{0, 0}, extent};
    }
    const auto& rect = *state.scissor;
    const auto top = std::int64_t{rect.y};
    const auto x = std::clamp<std::int64_t>(rect.x, 0, extent.width);
    const auto y = std::clamp<std::int64_t>(top, 0, extent.height);
    const auto right = std::clamp<std::int64_t>(std::int64_t{rect.x} + rect.width, x, extent.width);
    const auto bottom = std::clamp<std::int64_t>(top + rect.height, y, extent.height);
    return {{static_cast<std::int32_t>(x), static_cast<std::int32_t>(y)},
            {static_cast<std::uint32_t>(right - x), static_cast<std::uint32_t>(bottom - y)}};
}

Status VkCheck(VkResult result, std::string_view operation) {
    if (result != VK_SUCCESS) {
        return Failf(Errc::kIo, "{} failed (VkResult {})", operation, static_cast<int>(result));
    }
    return {};
}

template <class T, class Enumerate>
Result<std::vector<T>> List(Enumerate enumerate, std::string_view operation) {
    for (;;) {
        std::uint32_t count = 0;
        BIWA_RETURN_IF_ERROR(VkCheck(enumerate(&count, static_cast<T*>(nullptr)), operation));
        std::vector<T> values(count);
        if (count == 0) {
            return values;
        }
        const auto result = enumerate(&count, values.data());
        if (result != VK_INCOMPLETE) {
            BIWA_RETURN_IF_ERROR(VkCheck(result, operation));
            values.resize(count);
            return values;
        }
    }
}

struct ImageAllocation;

struct FrameAttachment {
    ImageAllocation* image;
    VkImageView view;
    VkExtent2D extent;
};

struct ImageViewKey {
    VkFormat format;
    VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    std::uint32_t first_level = 0;
    std::uint32_t levels = 1;
    std::uint32_t first_layer = 0;
    std::uint32_t layers = 1;
    VkImageViewType type = VK_IMAGE_VIEW_TYPE_MAX_ENUM;
    std::uint16_t swizzle = 2 | (3 << 3) | (4 << 6) | (5 << 9);
    bool sampled = false;
    auto operator<=>(const ImageViewKey&) const = default;
};

struct ImageAllocation {
    VkImage image = VK_NULL_HANDLE;
    VkExtent2D extent{};
    VkImageType type = VK_IMAGE_TYPE_2D;
    std::uint32_t depth = 1;
    std::uint32_t levels = 1;
    std::uint32_t layers = 1;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkImageUsageFlags usage = 0;
    VkFormatFeatureFlags features = 0;
    VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    std::map<ImageViewKey, VkImageView> views;
    std::set<std::pair<std::uint32_t, std::uint32_t>> initialized_slices;
    using Slice = std::pair<std::uint32_t, std::uint32_t>;
    using Upload = std::variant<std::vector<std::byte>, Sha256Digest>;
    std::map<Slice, Upload> guest_uploads;
    bool initialized = false;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
    VkAccessFlags access = 0;
};

struct BufferAllocation {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkDeviceSize size = 0;
    bool coherent = false;
};

struct ComputePipeline {
    VkDescriptorSetLayout descriptors = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline handle = VK_NULL_HANDLE;
};

struct PreparedDispatch {
    const ComputePipeline* pipeline = nullptr;
    VkDescriptorSet set = VK_NULL_HANDLE;
    struct ImageUse { ImageAllocation* image; VkAccessFlags access; VkImageLayout layout; };
    std::vector<ImageUse> images;
};

struct BlitConstants {
    std::array<float, 4> uv_bounds;
    std::uint32_t manual_linear;
};
static_assert(sizeof(BlitConstants) == 20);

struct PreparedBlit {
    ImageAllocation* source;
    FrameAttachment destination;
    VkPipeline pipeline;
    VkDescriptorSet set;
    bool manual_linear;
};

bool ExactCopy(const FrameCopy& copy, VkFormat source, VkFormat destination) {
    return !copy.linear && !copy.flip_x && !copy.flip_y && source == destination &&
           copy.source.size == copy.destination.size;
}

struct DeviceChoice {
    VkPhysicalDevice device = VK_NULL_HANDLE;
    std::uint32_t family = 0;
    bool discrete = false;
};

struct DrawTextureLayout {
    VkDescriptorSetLayout descriptors = VK_NULL_HANDLE;
    VkPipelineLayout pipeline = VK_NULL_HANDLE;
};

struct PreparedDraw {
    struct Snapshot {
        ImageAllocation* image = nullptr;
        VkPipelineStageFlags stages = 0;
        VkImageAspectFlags aspects = 0;
    };
    Snapshot color, second, depth;
    VkPipelineStageFlags depth_sampling = 0;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkDescriptorSet textures = VK_NULL_HANDLE;
};

using ColorFormats = std::array<VkFormat, 2>;
using ColorImages = std::array<ImageAllocation*, 2>;

struct DrawPipeline {
    VkPipeline handle;
    VertexLayout layout;
    std::uint16_t enabled_attrib_mask;
    FrameColorState color, second_color;
    ColorFormats formats;
    VkFormat depth_format;
    bool programmable;
    bool zero_to_one_depth;
    bool depth_clamp;
    bool sample_enabled;
    std::array<std::weak_ptr<const MaxwellShader>, 2> shaders;
};

bool ReadsUniforms(const FrameDraw& draw) {
    return draw.alpha_test != 8 || std::ranges::any_of(draw.shaders, [](const auto& shader) {
        return shader && (shader->reads_base_instance || shader->reads_frame_height || shader->reads_vertex_index ||
                          !shader->uniform_words.empty() || !shader->indexed_uniform_slots.empty() || shader->graphics_storage.any());
    });
}

#ifdef _WIN32
struct Display : Win32Window {
    FramePacer pacer;
    VkFormat blit_source = VK_FORMAT_UNDEFINED;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    std::vector<VkImage> images;
    VkExtent2D extent{};
};

#endif

}  // namespace

struct VulkanFrame::Impl {
    explicit Impl(FrameMode target, FrameExtent size, FramePipeline requested, std::uint32_t images,
                  FrameColorFormat format, std::filesystem::path dumps)
        : mode(target), default_extent(size), draw_enabled(requested != FramePipeline::kClearOnly),
          preferred_images(images), default_format(format), dump_frames(std::move(dumps)) {}
    ~Impl();

    Status Initialize();
    Status ChooseDevice();
    Status CreateDevice();
    Result<FrameAttachment> TargetImage(std::uint64_t key, FrameExtent extent, VkFormat format, VkFormat view_format,
                                       bool use_view, std::uint32_t levels = 1, std::uint32_t layers = 1);
    Status CreateTargetImage(ImageAllocation& image, FrameExtent extent, VkFormat format,
                             VkImageType type = VK_IMAGE_TYPE_2D, std::uint32_t slices = 1,
                             std::uint32_t levels = 1, std::uint32_t layers = 1);
    void ReleaseImage(ImageAllocation& image);
    void ForgetUploads(ImageAllocation& image);
    bool SameUpload(const ImageAllocation& image, ImageAllocation::Slice slice, std::span<const std::byte> bytes);
    void RememberUpload(ImageAllocation& image, ImageAllocation::Slice slice, std::span<const std::byte> bytes);
    void ReleaseTexture(std::uint64_t key);
    Status CreateBuffer(BufferAllocation& out, VkDeviceSize size, VkBufferUsageFlags usage,
                        VkMemoryPropertyFlags required, VkMemoryPropertyFlags preferred);
    void ReleaseBuffer(BufferAllocation& allocation);
    Status WriteBuffer(const BufferAllocation& buffer, std::span<const std::byte> data);
    Status UploadVertices(std::span<const std::byte> vertices);
    Status UploadRegion(ImageAllocation& image, const VkBufferImageCopy& copy, std::span<const std::byte> bytes);
    Status UploadCube(std::uint64_t key, FrameExtent extent, FrameColorFormat format, std::uint32_t levels,
                      std::uint32_t layers, std::uint32_t level, std::uint32_t first_layer,
                      std::uint32_t count, std::span<const std::byte> rgba8);
    Status UploadVolume(std::uint64_t key, FrameExtent extent, std::uint32_t slices,
                        std::span<const std::byte> rgba8);
    Status CreateDrawLayout();
    Result<const ComputePipeline*> ComputeProgram(const std::shared_ptr<const MaxwellShader>& shader);
    void ReleaseComputePipeline(ComputePipeline& pipeline);
    struct ComputeBatch;
    Result<PreparedDispatch> PrepareDispatch(const FrameDispatch& dispatch, ComputeBatch& batch,
                                             std::set<ImageAllocation*>& written);
    void RecordDispatch(const FrameDispatch& command, const PreparedDispatch& prepared);
    Status UploadUniforms(std::span<const FrameCommand> work, std::span<const FrameDraw> draws);
    struct DrawBatch;
    Result<std::vector<PreparedDraw>> PrepareDraws(std::span<const FrameDraw> draws, ColorFormats formats, VkFormat depth_format,
        DrawBatch& batch, ColorImages targets, ImageAllocation* depth, bool clear, const std::set<ImageAllocation*>& written,
        const ComputeBatch& compute, std::map<ImageAllocation*, VkPipelineStageFlags>& sample_uses);
    Result<const DrawTextureLayout*> DrawLayout(const FrameDraw& draw);
    Result<VkDescriptorSet> PrepareSampled(const FrameDraw& draw, const DrawTextureLayout& layout, DrawBatch& batch,
        ColorImages targets, ImageAllocation* depth, bool clear, bool prior_draw, bool read_depth, PreparedDraw& prepared,
        const std::set<ImageAllocation*>& written, const ComputeBatch& compute,
        std::map<ImageAllocation*, VkPipelineStageFlags>& sample_uses);
    Status UploadSampled(ImageAllocation& image, const FrameSampledTexture& binding, bool base_written,
                         const std::set<std::pair<std::uint32_t, std::uint32_t>>* slices_written);
    Result<VkImageView> View(ImageAllocation& image, ImageViewKey key);
    Result<VkPipeline> CreateDrawPipeline(const FrameDraw& draw, ColorFormats formats, VkFormat depth_format,
                                          VkPipelineLayout layout);
    Result<VkShaderModule> Shader(std::span<const std::uint32_t> words);
    void RecordDraws(const FrameAttachment& target, const FrameAttachment& second,
                     const VkRenderingAttachmentInfo* depth,
                     const std::optional<FrameClearColor>& clear,
                     std::span<const FrameDraw> draws, std::span<const PreparedDraw> draw_pipelines,
                     std::size_t first_draw, bool undefined) const;
    void ClearDepth(const FrameAttachment& target, const FrameDepthClear& clear);
    VkRenderingAttachmentInfo UseDepth(const FrameAttachment& target, VkPipelineStageFlags sampling = 0);
    Result<std::uint32_t> MemoryType(std::uint32_t bits, VkMemoryPropertyFlags required,
                                      VkMemoryPropertyFlags preferred) const;
    void Transition(VkImage target, VkImageLayout before, VkImageLayout after,
                    VkPipelineStageFlags before_stage, VkPipelineStageFlags after_stage,
                    VkAccessFlags before_access, VkAccessFlags after_access,
                    VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT,
                    std::uint32_t levels = 1, std::uint32_t layers = 1) const;
    void UseImage(ImageAllocation& target, VkImageLayout layout, VkPipelineStageFlags stage, VkAccessFlags access,
                  bool guest_upload = false);
    Status BeginCommands();
    Status EndAndSubmit();
    void CopyVertices(std::size_t vertex_bytes) const;
    Status DrawCommands(std::span<const FrameCommand> work, std::span<const std::byte> vertices,
                         std::span<const FrameDraw> draws, std::vector<FrameBufferData>* writes);
    Status CreateBlitLayout();
    Result<VkPipeline> BlitPipeline(VkFormat format);
    Result<VkSampler> BlitSampler(bool linear);
    struct BlitBatch;
    Result<PreparedBlit> PrepareBlit(ImageAllocation& source, ImageAllocation& destination, const FrameCopy& copy,
                                     BlitBatch& batch);
    void RecordShaderBlit(const PreparedBlit& prepared, const FrameCopy& copy);
    void CopyImage(ImageAllocation& source, ImageAllocation& destination, const FrameCopy& copy);
    Status ValidateDraws(FrameExtent extent, bool has_depth, std::span<const std::byte> vertices,
                         std::span<const FrameDraw> draws) const;
    Result<std::optional<FramePixels>> PresentTexture(std::uint64_t key, std::uint64_t window, std::uint32_t count,
                                                      FramePresentation presentation);
    Status PrepareOutput(ImageAllocation& output, FrameExtent extent, VkFormat format);
    void RecordOutput(ImageAllocation& source, FrameRect crop, bool lower_left, bool cropped);
    void RecordReadback(const ImageAllocation& image) const;
    Status Submit();
    Status PrepareReadback(VkExtent2D extent);
    Status EnsureReadback(VkDeviceSize size);
    void CopyToReadback(const ImageAllocation& image, std::span<const VkBufferImageCopy> copies) const;
    Result<const void*> MapReadback();
    Status UploadTexture(const FrameCopyRegion& destination, std::span<const std::byte> bytes);
    Result<std::vector<std::byte>> ReadTexture(const FrameCopyRegion& source);
    Result<FramePixels> ReadPixels(VkExtent2D extent);
    Status DumpFrame(VkExtent2D extent, std::span<const Rgba8> pixels);
#ifdef _WIN32
    Status CreateSurface(Display& display);
    Status CreateSwapchain(Display& display, VkFormat backing, std::uint32_t count);
    void DestroyDisplay(Display& display);
    Result<std::optional<std::uint32_t>> Acquire(Display& display);
    Status Present(Display& display, std::uint32_t index);
#endif
    Status PrepareBlitSource(const ImageAllocation& image, VkFormat format);
    void RecordBlit(const ImageAllocation& source, VkFormat format, VkExtent2D extent, VkImage present_image);

    const FrameMode mode;
    const FrameExtent default_extent;
    const bool draw_enabled;
    const std::uint32_t preferred_images;
    const FrameColorFormat default_format;
    VulkanLibrary library;
    VulkanDispatch vk;
    VkInstance instance = VK_NULL_HANDLE;
    DeviceChoice choice;
    CacheStats stats;
    mutable RenderStats render_stats;
    VkResult TimePipeline(auto create) {
        const auto start = std::chrono::steady_clock::now();
        const auto result = create();
        const auto elapsed = std::chrono::steady_clock::now() - start;
        ++render_stats.pipelines;
        render_stats.pipeline_ms += std::chrono::duration<double, std::milli>(elapsed).count();
        return result;
    }
    std::optional<Sha256Digest> loaded_pipeline_digest;
    std::size_t snapshot_bytes = 0;
    std::optional<DiskCache> cache;
    VkPipelineCache pipeline_cache = VK_NULL_HANDLE;
    void SavePipelines();
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer commands = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties memory{};
    VkPhysicalDeviceLimits limits{};
    VkBool32 dynamic_rendering_supported = VK_FALSE;
    VkBool32 depth_clamp_supported = VK_FALSE;
    VkBool32 clip_distance_supported = VK_FALSE;
    VkBool32 bias_clamp_supported = VK_FALSE;
    bool fragment_subgroup_supported = false, compute_subgroup_supported = false;
    VkBool32 independent_blend_supported = VK_FALSE;
    VkBool32 fragment_atomics_supported = VK_FALSE;
    VkBool32 storage_formats_supported = VK_FALSE;
    VkBool32 bc_supported = VK_FALSE;
    VkBool32 astc_ldr_supported = VK_FALSE;
    VkBool32 anisotropy_supported = VK_FALSE;
    std::map<std::uint64_t, ImageAllocation> images;
    ImageAllocation crop_image, output_image, encoded_image, display_image;
    BufferAllocation readback;
    const std::filesystem::path dump_frames;
    std::uint64_t frame_number = 0;
    std::vector<std::byte> dump_payload;
    std::vector<std::byte> previous_dump;
    BufferAllocation vertex_upload;
    BufferAllocation vertex_buffer;
    // Only shadow read-only GPU buffers. Writable storage always follows the readback path.
    static constexpr std::size_t kShadowLimit = 16 * 1024 * 1024;
    std::vector<std::byte> previous_vertices, previous_uniforms;
    BufferAllocation driver_buffer;
    VkDeviceSize driver_stride = 0;
    VkDeviceSize driver_range = 0;
    VkDeviceSize indexed_range = 0;
    std::vector<std::array<std::uint32_t, kIndexedBindings>> indexed_offsets;
    VkDescriptorSetLayout driver_layout = VK_NULL_HANDLE;
    VkDescriptorPool driver_pool = VK_NULL_HANDLE;
    VkDescriptorSet driver_set = VK_NULL_HANDLE;
    VkPipelineLayout pipeline_layout = VK_NULL_HANDLE;
    std::map<std::array<std::uint32_t, 4>, DrawTextureLayout> texture_layouts;
    VkDescriptorSetLayout blit_descriptor_layout = VK_NULL_HANDLE;
    VkPipelineLayout blit_pipeline_layout = VK_NULL_HANDLE;
    std::array<VkSampler, 2> blit_samplers{};
    std::map<VkFormat, VkPipeline> blit_pipelines;
    std::vector<DrawPipeline> pipelines;
    std::map<std::shared_ptr<const MaxwellShader>, ComputePipeline, std::owner_less<>> compute_pipelines;
#ifdef _WIN32
    std::map<std::uint64_t, Display> displays;
    std::stop_source close;
    bool fastmem = false;
    bool initial_window = false;
    std::uint64_t last_display = 0;
#endif
};

void VulkanFrame::ConfigureCache(const std::filesystem::path& root) {
    if (!impl_ || impl_->cache || root.empty()) return;
    auto& self = *impl_;
    VkPhysicalDeviceIDProperties ids{};
    ids.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
    VkPhysicalDeviceProperties2 details{};
    details.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    details.pNext = &ids;
    self.vk.GetPhysicalDeviceProperties2(self.choice.device, &details);
    const auto& props = details.properties;
    const std::array versions{props.vendorID, props.deviceID, props.driverVersion, props.apiVersion};
    Sha256 identity;
    identity.Update(std::as_bytes(std::span(versions)));
    identity.Update(std::as_bytes(std::span(ids.deviceUUID)));
    identity.Update(std::as_bytes(std::span(ids.driverUUID)));
    identity.Update(std::as_bytes(std::span(props.pipelineCacheUUID)));
    self.cache.emplace(root, identity.Finish());
    auto data = self.cache->LoadPipeline();
    VkPipelineCacheCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
    VkPipelineCacheHeaderVersionOne header{};
    if (data.size() >= sizeof(header)) {
        std::memcpy(&header, data.data(), sizeof(header));
        if (header.headerSize == sizeof(header) && header.headerVersion == VK_PIPELINE_CACHE_HEADER_VERSION_ONE &&
            header.vendorID == props.vendorID && header.deviceID == props.deviceID &&
            std::ranges::equal(header.pipelineCacheUUID, props.pipelineCacheUUID)) {
            info.initialDataSize = data.size();
            info.pInitialData = data.data();
            if (self.vk.CreatePipelineCache(self.device, &info, nullptr, &self.pipeline_cache) == VK_SUCCESS) {
                self.loaded_pipeline_digest = Sha256Of(data);
                self.stats.pipeline_loaded = true;
                self.stats.pipeline_bytes_loaded = data.size();
                return;
            }
        }
    }
    info.initialDataSize = 0;
    info.pInitialData = nullptr;
    if (self.vk.CreatePipelineCache(self.device, &info, nullptr, &self.pipeline_cache) != VK_SUCCESS) {
        self.pipeline_cache = VK_NULL_HANDLE;
    }
}

void VulkanFrame::Impl::SavePipelines() {
    std::size_t bytes = 0;
    if (vk.GetPipelineCacheData(device, pipeline_cache, &bytes, nullptr) != VK_SUCCESS ||
        bytes < sizeof(VkPipelineCacheHeaderVersionOne) || bytes > DiskCache::kPipelineLimit) return;
    std::vector<std::byte> data(bytes);
    if (vk.GetPipelineCacheData(device, pipeline_cache, &bytes, data.data()) == VK_SUCCESS) {
        const auto blob = std::span(data).first(bytes);
        // A warm driver may hand back exactly the bytes it accepted on startup.
        if (loaded_pipeline_digest && *loaded_pipeline_digest == Sha256Of(blob)) return;
        if (!cache->SavePipeline(blob)) ++stats.write_errors;
    }
}

std::optional<MaxwellShader> VulkanFrame::LoadShader(const Sha256Digest& key) {
    if (!impl_ || !impl_->cache) return {};
    auto shader = impl_->cache->LoadShader(key);
    if (shader) ++impl_->stats.shader_hits;
    else ++impl_->stats.shader_misses;
    return shader;
}

void VulkanFrame::SaveShader(const Sha256Digest& key, const MaxwellShader& shader) {
    if (impl_ && impl_->cache && !impl_->cache->SaveShader(key, shader)) ++impl_->stats.write_errors;
}

bool VulkanFrame::LastDumpMatches(const Sha256Digest& hash) const {
    return impl_ && !impl_->previous_dump.empty() && Sha256Of(impl_->previous_dump) == hash;
}

RenderStats VulkanFrame::render_stats() const {
    return impl_ ? impl_->render_stats : RenderStats{};
}

CacheStats VulkanFrame::cache_stats() const {
    return impl_ ? impl_->stats : CacheStats{};
}

VulkanFrame::Impl::~Impl() {
    if (device) {
        vk.DeviceWaitIdle(device);
        if (pipeline_cache) {
            try {
                SavePipelines();
            } catch (...) {
                // Cache I/O and allocation failures must not interrupt teardown.
            }
            vk.DestroyPipelineCache(device, pipeline_cache, nullptr);
        }
        for (const auto& pipeline : pipelines) {
            vk.DestroyPipeline(device, pipeline.handle, nullptr);
        }
        for (auto& [shader, pipeline] : compute_pipelines) {
            ReleaseComputePipeline(pipeline);
        }
        for (const auto& [format, pipeline] : blit_pipelines) {
            vk.DestroyPipeline(device, pipeline, nullptr);
        }
        for (const auto sampler : blit_samplers) {
            if (sampler) {
                vk.DestroySampler(device, sampler, nullptr);
            }
        }
        if (blit_pipeline_layout) {
            vk.DestroyPipelineLayout(device, blit_pipeline_layout, nullptr);
        }
        if (blit_descriptor_layout) {
            vk.DestroyDescriptorSetLayout(device, blit_descriptor_layout, nullptr);
        }
        for (const auto& [key, layout] : texture_layouts) {
            vk.DestroyPipelineLayout(device, layout.pipeline, nullptr);
            vk.DestroyDescriptorSetLayout(device, layout.descriptors, nullptr);
        }
        if (pipeline_layout) {
            vk.DestroyPipelineLayout(device, pipeline_layout, nullptr);
        }
        if (driver_pool) {
            vk.DestroyDescriptorPool(device, driver_pool, nullptr);
        }
        if (driver_layout) {
            vk.DestroyDescriptorSetLayout(device, driver_layout, nullptr);
        }
#ifdef _WIN32
        for (auto& [key, display] : displays) {
            DestroyDisplay(display);
        }
#endif
        if (fence) {
            vk.DestroyFence(device, fence, nullptr);
        }
        if (pool) {
            vk.DestroyCommandPool(device, pool, nullptr);
        }
        ReleaseBuffer(vertex_buffer);
        ReleaseBuffer(vertex_upload);
        ReleaseImage(crop_image);
        ReleaseImage(output_image);
        ReleaseImage(encoded_image);
        ReleaseImage(display_image);
        ReleaseBuffer(readback);
        ReleaseBuffer(driver_buffer);
        for (auto& [key, image] : images) {
            ReleaseImage(image);
        }
        vk.DestroyDevice(device, nullptr);
    }
    if (instance) {
        vk.DestroyInstance(instance, nullptr);
    }
}

Status VulkanFrame::Impl::Initialize() {
#ifndef _WIN32
    if (mode == FrameMode::kWindow) {
        return Fail(Errc::kUnsupported, "the Vulkan window target requires Win32");
    }
#endif
    const auto get = library.GetProc();
    if (!get) {
        return Fail(Errc::kNotFound, "the Vulkan loader is unavailable");
    }
    const auto version = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(get(nullptr, "vkEnumerateInstanceVersion"));
    const auto create = reinterpret_cast<PFN_vkCreateInstance>(get(nullptr, "vkCreateInstance"));
    std::uint32_t api = 0;
    if (!version || !create || version(&api) != VK_SUCCESS || api < VK_API_VERSION_1_3) {
        return Fail(Errc::kNotFound, "the Vulkan loader does not provide Vulkan 1.3");
    }

    VkApplicationInfo app{};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "Biwa";
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    info.pApplicationInfo = &app;
#ifdef _WIN32
    const char* extensions[]{VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME};
    if (mode == FrameMode::kWindow) {
        info.enabledExtensionCount = 2;
        info.ppEnabledExtensionNames = extensions;
    }
#endif
    const auto result = create(&info, nullptr, &instance);
    if (result == VK_ERROR_INCOMPATIBLE_DRIVER) {
        return Fail(Errc::kNotFound, "no compatible Vulkan driver is available");
    }
    BIWA_RETURN_IF_ERROR(VkCheck(result, "vkCreateInstance"));
    vk.LoadInstance(get, instance, mode == FrameMode::kWindow);
    BIWA_RETURN_IF_ERROR(ChooseDevice());
    BIWA_RETURN_IF_ERROR(CreateDevice());
    if (!dump_frames.empty()) {
        std::error_code error;
        std::filesystem::create_directories(dump_frames, error);
        if (error) {
            return Failf(Errc::kIo, "cannot use frame dump directory {} ({})", dump_frames.string(), error.message());
        }
    }
    return {};
}

Status VulkanFrame::Impl::ChooseDevice() {
    const auto devices = List<VkPhysicalDevice>(
        [&](auto* size, auto* data) { return vk.EnumeratePhysicalDevices(instance, size, data); },
        "vkEnumeratePhysicalDevices");
    if (!devices) {
        return std::unexpected(devices.error());
    }
    for (const auto candidate : *devices) {
        VkPhysicalDeviceSubgroupProperties subgroup{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES};
        VkPhysicalDeviceProperties2 details{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        details.pNext = &subgroup;
        vk.GetPhysicalDeviceProperties2(candidate, &details);
        const auto& properties = details.properties;
        if (properties.apiVersion < VK_API_VERSION_1_3) {
            continue;
        }
        if (default_extent.width > properties.limits.maxImageDimension2D ||
            default_extent.height > properties.limits.maxImageDimension2D) {
            continue;
        }
        VkPhysicalDeviceDynamicRenderingFeatures dynamic{};
        dynamic.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES;
        VkPhysicalDeviceFeatures2 features{};
        features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        features.pNext = &dynamic;
        vk.GetPhysicalDeviceFeatures2(candidate, &features);
        if (draw_enabled && !dynamic.dynamicRendering) {
            continue;
        }
        const bool discrete = properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
        if (choice.device && (choice.discrete || !discrete)) {
            continue;
        }
#ifdef _WIN32
        if (mode == FrameMode::kWindow) {
            const auto extensions = List<VkExtensionProperties>(
                [&](auto* size, auto* data) {
                    return vk.EnumerateDeviceExtensionProperties(candidate, nullptr, size, data);
                }, "vkEnumerateDeviceExtensionProperties");
            if (!extensions) {
                return std::unexpected(extensions.error());
            }
            if (std::ranges::none_of(*extensions, [](const VkExtensionProperties& extension) {
                    return std::string_view(extension.extensionName) == VK_KHR_SWAPCHAIN_EXTENSION_NAME;
                })) {
                continue;
            }
        }
#endif
        std::uint32_t count = 0;
        vk.GetPhysicalDeviceQueueFamilyProperties(candidate, &count, nullptr);
        std::vector<VkQueueFamilyProperties> families(count);
        vk.GetPhysicalDeviceQueueFamilyProperties(candidate, &count, families.data());
        for (std::uint32_t i = 0; i < count; ++i) {
            constexpr auto required = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
            if (families[i].queueCount == 0 || (families[i].queueFlags & required) != required) {
                continue;
            }
#ifdef _WIN32
            if (mode == FrameMode::kWindow && !vk.GetPhysicalDeviceWin32PresentationSupportKHR(candidate, i)) {
                continue;
            }
#endif
            choice = {candidate, i, discrete};
            constexpr VkSubgroupFeatureFlags operations = VK_SUBGROUP_FEATURE_BASIC_BIT |
                VK_SUBGROUP_FEATURE_BALLOT_BIT | VK_SUBGROUP_FEATURE_SHUFFLE_BIT;
            const bool warp = subgroup.subgroupSize > 0 && subgroup.subgroupSize <= 32 &&
                              (subgroup.supportedOperations & operations) == operations;
            fragment_subgroup_supported = warp && (subgroup.supportedStages & VK_SHADER_STAGE_FRAGMENT_BIT);
            compute_subgroup_supported = warp && (subgroup.supportedStages & VK_SHADER_STAGE_COMPUTE_BIT);
            limits = properties.limits;
            dynamic_rendering_supported = dynamic.dynamicRendering;
            depth_clamp_supported = features.features.depthClamp;
            clip_distance_supported = features.features.shaderClipDistance;
            bc_supported = features.features.textureCompressionBC;
            astc_ldr_supported = features.features.textureCompressionASTC_LDR;
            anisotropy_supported = features.features.samplerAnisotropy;
            bias_clamp_supported = features.features.depthBiasClamp;
            independent_blend_supported = features.features.independentBlend;
            fragment_atomics_supported = features.features.fragmentStoresAndAtomics;
            storage_formats_supported = features.features.shaderStorageImageExtendedFormats;
            break;
        }
    }
    if (!choice.device) {
        return Fail(Errc::kNotFound, "no Vulkan 1.3 device supports the requested frame target");
    }
    return {};
}

Status VulkanFrame::Impl::CreateDevice() {
    const float priority = 1.0f;
    VkDeviceQueueCreateInfo family{};
    family.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    family.queueFamilyIndex = choice.family;
    family.queueCount = 1;
    family.pQueuePriorities = &priority;
    VkDeviceCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    info.queueCreateInfoCount = 1;
    info.pQueueCreateInfos = &family;
    VkPhysicalDeviceDynamicRenderingFeatures dynamic{};
    VkPhysicalDeviceFeatures features{};
    features.independentBlend = independent_blend_supported;
    features.fragmentStoresAndAtomics = fragment_atomics_supported;
    features.shaderStorageImageExtendedFormats = storage_formats_supported;
    features.shaderClipDistance = clip_distance_supported;
    features.textureCompressionBC = bc_supported;
    features.textureCompressionASTC_LDR = astc_ldr_supported;
    features.samplerAnisotropy = anisotropy_supported;
    info.pEnabledFeatures = &features;
    if (dynamic_rendering_supported) {
        dynamic.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES;
        dynamic.dynamicRendering = VK_TRUE;
        info.pNext = &dynamic;
    }
    if (draw_enabled) {
        features.depthClamp = depth_clamp_supported;
        features.depthBiasClamp = bias_clamp_supported;
    }
#ifdef _WIN32
    const char* extension = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    if (mode == FrameMode::kWindow) {
        info.enabledExtensionCount = 1;
        info.ppEnabledExtensionNames = &extension;
    }
#endif
    BIWA_RETURN_IF_ERROR(VkCheck(vk.CreateDevice(choice.device, &info, nullptr, &device), "vkCreateDevice"));
    vk.LoadDevice(device, mode == FrameMode::kWindow);
    vk.GetDeviceQueue(device, choice.family, 0, &queue);
    vk.GetPhysicalDeviceMemoryProperties(choice.device, &memory);

    VkCommandPoolCreateInfo pool_info{};
    pool_info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pool_info.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    pool_info.queueFamilyIndex = choice.family;
    BIWA_RETURN_IF_ERROR(VkCheck(vk.CreateCommandPool(device, &pool_info, nullptr, &pool), "vkCreateCommandPool"));
    VkCommandBufferAllocateInfo allocate{};
    allocate.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    allocate.commandPool = pool;
    allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocate.commandBufferCount = 1;
    BIWA_RETURN_IF_ERROR(VkCheck(vk.AllocateCommandBuffers(device, &allocate, &commands), "vkAllocateCommandBuffers"));
    VkFenceCreateInfo fence_info{};
    fence_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    return VkCheck(vk.CreateFence(device, &fence_info, nullptr, &fence), "vkCreateFence");
}

Result<std::uint32_t> VulkanFrame::Impl::MemoryType(std::uint32_t bits, VkMemoryPropertyFlags required,
                                                    VkMemoryPropertyFlags preferred) const {
    std::optional<std::uint32_t> compatible;
    for (std::uint32_t i = 0; i < memory.memoryTypeCount; ++i) {
        const auto flags = memory.memoryTypes[i].propertyFlags;
        if ((bits & (1u << i)) && (flags & required) == required) {
            if ((flags & preferred) == preferred) {
                return i;
            }
            compatible = i;
        }
    }
    if (!compatible) {
        return Fail(Errc::kUnsupported, "no compatible Vulkan memory type for the frame target");
    }
    return *compatible;
}

Status VulkanFrame::Impl::CreateBuffer(BufferAllocation& out, VkDeviceSize size, VkBufferUsageFlags usage,
                                        VkMemoryPropertyFlags required, VkMemoryPropertyFlags preferred) {
    VkBufferCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    info.size = size;
    info.usage = usage;
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    BIWA_RETURN_IF_ERROR(VkCheck(vk.CreateBuffer(device, &info, nullptr, &out.buffer), "vkCreateBuffer"));
    VkMemoryRequirements requirements{};
    vk.GetBufferMemoryRequirements(device, out.buffer, &requirements);
    const auto type = MemoryType(requirements.memoryTypeBits, required, preferred);
    if (!type) {
        return std::unexpected(type.error());
    }
    VkMemoryAllocateInfo allocation{};
    allocation.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocation.allocationSize = requirements.size;
    allocation.memoryTypeIndex = *type;
    BIWA_RETURN_IF_ERROR(VkCheck(vk.AllocateMemory(device, &allocation, nullptr, &out.memory), "allocate buffer memory"));
    BIWA_RETURN_IF_ERROR(VkCheck(vk.BindBufferMemory(device, out.buffer, out.memory, 0), "vkBindBufferMemory"));
    out.size = size;
    out.coherent = (memory.memoryTypes[*type].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
    return {};
}

void VulkanFrame::Impl::ReleaseBuffer(BufferAllocation& allocation) {
    if (allocation.buffer) {
        vk.DestroyBuffer(device, allocation.buffer, nullptr);
    }
    if (allocation.memory) {
        vk.FreeMemory(device, allocation.memory, nullptr);
    }
    allocation = {};
}

Status VulkanFrame::Impl::UploadVertices(std::span<const std::byte> vertices) {
    if (vertices.empty()) {
        return {};
    }
    if (vertex_buffer.size < vertices.size()) {
        // The preceding frame completed its fence before returning to the guest.
        ReleaseBuffer(vertex_buffer);
        ReleaseBuffer(vertex_upload);
        const auto size = std::max<VkDeviceSize>(vertices.size(), 64 * 1024);
        BIWA_RETURN_IF_ERROR(CreateBuffer(vertex_upload, size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, VK_MEMORY_PROPERTY_HOST_COHERENT_BIT));
        BIWA_RETURN_IF_ERROR(CreateBuffer(vertex_buffer, size,
            VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0));
    }
    return WriteBuffer(vertex_upload, vertices);
}

Status VulkanFrame::Impl::WriteBuffer(const BufferAllocation& buffer, std::span<const std::byte> data) {
    void* mapped = nullptr;
    BIWA_RETURN_IF_ERROR(VkCheck(vk.MapMemory(device, buffer.memory, 0, VK_WHOLE_SIZE, 0, &mapped), "map buffer upload"));
    std::memcpy(mapped, data.data(), data.size());
    Status flush;
    if (!buffer.coherent) {
        VkMappedMemoryRange range{};
        range.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
        range.memory = buffer.memory;
        range.size = VK_WHOLE_SIZE;
        flush = VkCheck(vk.FlushMappedMemoryRanges(device, 1, &range), "flush buffer upload");
    }
    vk.UnmapMemory(device, buffer.memory);
    return flush;
}

Result<FrameAttachment> VulkanFrame::Impl::TargetImage(std::uint64_t key, FrameExtent extent, VkFormat format,
                                                      VkFormat view_format, bool use_view,
                                                      std::uint32_t levels, std::uint32_t layers) {
    const auto [it, inserted] = images.try_emplace(key);
    auto& image = it->second;
    if (inserted) {
        const auto created = CreateTargetImage(image, extent, format, VK_IMAGE_TYPE_2D, 1, levels, layers);
        if (!created) {
            ReleaseImage(image);
            images.erase(it);
            return std::unexpected(created.error());
        }
    }
    if (image.type != VK_IMAGE_TYPE_2D || image.extent.width != extent.width || image.extent.height != extent.height ||
        image.format != format || (levels != 1 && image.levels != levels) || (layers != 1 && image.layers != layers)) {
        return Fail(Errc::kInvalidArgument, "Vulkan texture layout changed without releasing its image");
    }
    FrameAttachment attachment{&image, VK_NULL_HANDLE, image.extent};
    if (use_view) {
        const auto view = View(image, {view_format, image.aspect});
        if (!view) {
            return std::unexpected(view.error());
        }
        attachment.view = *view;
    }
    return attachment;
}

Status VulkanFrame::Impl::CreateTargetImage(ImageAllocation& image, FrameExtent extent, VkFormat format,
                                            VkImageType type, std::uint32_t slices,
                                            std::uint32_t levels, std::uint32_t layers) {
    const bool volume = type == VK_IMAGE_TYPE_3D;
    const auto max_extent = volume ? limits.maxImageDimension3D : limits.maxImageDimension2D;
    if (extent.width == 0 || extent.height == 0 || slices == 0 || extent.width > max_extent ||
        extent.height > max_extent || slices > max_extent || !layers || layers > limits.maxImageArrayLayers ||
        !levels || levels > static_cast<unsigned>(std::bit_width(std::max({extent.width, extent.height, slices}))) ||
        (volume && layers != 1)) {
        return Fail(Errc::kInvalidArgument, "image extent exceeds the Vulkan device limits");
    }
    if (format == VK_FORMAT_UNDEFINED) {
        return Fail(Errc::kUnsupported, "unknown Vulkan image format");
    }
    VkFormatProperties properties{};
    vk.GetPhysicalDeviceFormatProperties(choice.device, format, &properties);
    const bool depth = format == kDepthFormat;
    const bool compressed = CompressedBytes(format) != 0;
    const bool astc = IsAstc(format);
    if (astc && !astc_ldr_supported) {
        return Fail(Errc::kUnsupported, "Vulkan device does not support ASTC LDR texture compression");
    }
    if (compressed && !astc && !bc_supported) {
        return Fail(Errc::kUnsupported, "Vulkan device does not support BC texture compression");
    }
    const auto required = VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT |
                          VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | (depth ? VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT :
                           (draw_enabled && !volume && !compressed ? VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT : 0));
    if ((properties.optimalTilingFeatures & required) != required) {
        return Failf(Errc::kUnsupported, "Vulkan format {} lacks the required attachment features",
                     static_cast<int>(format));
    }
    VkImageFormatListCreateInfo formats{};
    formats.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO;
    const auto mutable_views = MutableViewFormats(format);
    formats.viewFormatCount = static_cast<std::uint32_t>(mutable_views.size());
    formats.pViewFormats = mutable_views.data();
    VkImageCreateInfo target{};
    target.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    target.imageType = type;
    if (!mutable_views.empty()) {
        target.pNext = &formats;
        target.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    }
    if (!volume && layers >= 6 && extent.width == extent.height) {
        target.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    }
    target.format = format;
    target.extent = {extent.width, extent.height, slices};
    target.mipLevels = levels;
    target.arrayLayers = layers;
    target.samples = VK_SAMPLE_COUNT_1_BIT;
    target.tiling = VK_IMAGE_TILING_OPTIMAL;
    target.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                   VK_IMAGE_USAGE_SAMPLED_BIT | (depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT :
                    (!volume && dynamic_rendering_supported &&
                     (properties.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)
                        ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : 0));
    if (!depth) {
        auto storage_features = properties.optimalTilingFeatures;
        if (format == VK_FORMAT_R8G8B8A8_SRGB) {
            VkFormatProperties unorm{};
            vk.GetPhysicalDeviceFormatProperties(choice.device, VK_FORMAT_R8G8B8A8_UNORM, &unorm);
            storage_features = unorm.optimalTilingFeatures;
            if (storage_features & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) {
                target.flags |= VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
            }
        }
        if (storage_features & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) {
            target.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
        }
    }
    target.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    target.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    image.extent = {extent.width, extent.height};
    image.type = type;
    image.depth = slices;
    image.levels = levels;
    image.layers = layers;
    image.format = format;
    image.usage = target.usage;
    image.features = properties.optimalTilingFeatures;
    if (depth) {
        image.aspect = kDepthAspect;
    }
    BIWA_RETURN_IF_ERROR(VkCheck(vk.CreateImage(device, &target, nullptr, &image.image), "vkCreateImage"));

    VkMemoryRequirements requirements{};
    vk.GetImageMemoryRequirements(device, image.image, &requirements);
    const auto image_type = MemoryType(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
    if (!image_type) {
        return std::unexpected(image_type.error());
    }
    VkMemoryAllocateInfo allocate{};
    allocate.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocate.allocationSize = requirements.size;
    allocate.memoryTypeIndex = *image_type;
    BIWA_RETURN_IF_ERROR(VkCheck(vk.AllocateMemory(device, &allocate, nullptr, &image.memory), "allocate image memory"));
    return VkCheck(vk.BindImageMemory(device, image.image, image.memory, 0), "vkBindImageMemory");
}

// Keep a bounded copy of recurring full uploads (notably mapped glyph atlases).
// A direct byte comparison is cheaper than hashing the same pixels every frame.
// Large or excess slices keep the digest-only path. Lazy packaged images never
// need either representation: the initialized-slice tracker already owns them.
bool VulkanFrame::Impl::SameUpload(const ImageAllocation& image, ImageAllocation::Slice slice,
                                   std::span<const std::byte> bytes) {
    const auto it = image.guest_uploads.find(slice);
    if (it == image.guest_uploads.end()) return false;
    if (const auto* copy = std::get_if<std::vector<std::byte>>(&it->second)) {
        return copy->size() == bytes.size() && !std::memcmp(copy->data(), bytes.data(), bytes.size());
    }
    stats.image_bytes_hashed += bytes.size();
    return std::get<Sha256Digest>(it->second) == Sha256Of(bytes);
}

void VulkanFrame::Impl::RememberUpload(ImageAllocation& image, ImageAllocation::Slice slice,
                                       std::span<const std::byte> bytes) {
    constexpr std::size_t budget = 16 * 1024 * 1024;
    auto& record = image.guest_uploads[slice];
    if (auto* copy = std::get_if<std::vector<std::byte>>(&record)) {
        snapshot_bytes -= copy->size();
        if (bytes.size() <= budget - snapshot_bytes) {
            copy->assign(bytes.begin(), bytes.end());
            snapshot_bytes += bytes.size();
            return;
        }
    }
    stats.image_bytes_hashed += bytes.size();
    record = Sha256Of(bytes);
}

void VulkanFrame::Impl::ForgetUploads(ImageAllocation& image) {
    for (const auto& [slice, record] : image.guest_uploads) {
        if (const auto* copy = std::get_if<std::vector<std::byte>>(&record)) snapshot_bytes -= copy->size();
    }
    image.guest_uploads.clear();
}

void VulkanFrame::Impl::ReleaseImage(ImageAllocation& image) {
    ForgetUploads(image);
    for (const auto& [key, view] : image.views) {
        vk.DestroyImageView(device, view, nullptr);
    }
    if (image.image) {
        vk.DestroyImage(device, image.image, nullptr);
    }
    if (image.memory) {
        vk.FreeMemory(device, image.memory, nullptr);
    }
}

void VulkanFrame::Impl::ReleaseTexture(std::uint64_t key) {
    const auto it = images.find(key);
    if (it != images.end()) {
        // All rendering using the image has completed its fence.
        ReleaseImage(it->second);
        images.erase(it);
    }
}

Status VulkanFrame::Impl::UploadVolume(std::uint64_t key, FrameExtent extent, std::uint32_t slices,
                                      std::span<const std::byte> rgba8) {
    const auto max_extent = limits.maxImageDimension3D;
    if (extent.width > max_extent || extent.height > max_extent || slices > max_extent ||
        rgba8.empty() || rgba8.size() != std::uint64_t{extent.width} * extent.height * slices * sizeof(Rgba8)) {
        return Fail(Errc::kInvalidArgument, "invalid Vulkan volume upload dimensions or data");
    }
    constexpr auto format = VK_FORMAT_R8G8B8A8_UNORM;
    const auto [it, inserted] = images.try_emplace(key);
    auto& image = it->second;
    if (inserted) {
        auto created = CreateTargetImage(image, extent, format, VK_IMAGE_TYPE_3D, slices);
        if (!created) {
            ReleaseTexture(key);
            return created;
        }
    }
    if (image.type != VK_IMAGE_TYPE_3D || image.extent.width != extent.width || image.extent.height != extent.height ||
        image.depth != slices || image.format != format) {
        return Fail(Errc::kInvalidArgument, "Vulkan volume layout changed without releasing its image");
    }
    if (SameUpload(image, {0, 0}, rgba8)) {
        stats.image_bytes_reused += rgba8.size();
        return {};
    }
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {extent.width, extent.height, slices};
    BIWA_RETURN_IF_ERROR(UploadRegion(image, copy, rgba8));
    image.initialized = true;
    RememberUpload(image, {0, 0}, rgba8);
    return {};
}

Status VulkanFrame::Impl::UploadRegion(ImageAllocation& image, const VkBufferImageCopy& copy,
                                      std::span<const std::byte> bytes) {
    BufferAllocation staging;
    const auto upload = [&]() -> Status {
        BIWA_RETURN_IF_ERROR(CreateBuffer(staging, bytes.size(), VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, VK_MEMORY_PROPERTY_HOST_COHERENT_BIT));
        BIWA_RETURN_IF_ERROR(WriteBuffer(staging, bytes));
        BIWA_RETURN_IF_ERROR(BeginCommands());
        UseImage(image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, true);
        vk.CmdCopyBufferToImage(commands, staging.buffer, image.image, image.layout, 1, &copy);
        return EndAndSubmit();
    };
    auto result = upload();
    if (!result) vk.DeviceWaitIdle(device);
    ReleaseBuffer(staging);
    return result;
}

Status VulkanFrame::Impl::UploadTexture(const FrameCopyRegion& destination, std::span<const std::byte> bytes) {
    const auto [w, h] = destination.size;
    const auto [width, height] = destination.extent;
    if (!destination.color_format || !w || !h || destination.x >= width || w > width - destination.x ||
        destination.y >= height || h > height - destination.y) {
        return Fail(Errc::kInvalidArgument, "invalid Vulkan texture upload region");
    }
    const auto format = ColorFormat(*destination.color_format);
    if (CompressedBytes(format) || bytes.size() != std::uint64_t{w} * h * ColorTexelBytes(format)) {
        return Fail(Errc::kInvalidArgument, "expected uncompressed texture data matching the upload region");
    }
    const auto target = TargetImage(destination.texture, destination.extent, format, format, false);
    if (!target) return std::unexpected(target.error());
    auto& image = *target->image;
    const bool full = w == width && h == height;
    if (!full && !image.initialized) {
        return Fail(Errc::kInvalidArgument, "partial upload requires initialized texture contents");
    }
    if (full && SameUpload(image, {0, 0}, bytes)) {
        stats.image_bytes_reused += bytes.size();
        return {};
    }
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageOffset = {static_cast<std::int32_t>(destination.x), static_cast<std::int32_t>(destination.y), 0};
    copy.imageExtent = {w, h, 1};
    BIWA_RETURN_IF_ERROR(UploadRegion(image, copy, bytes));
    image.initialized = true;
    image.initialized_slices.emplace(0, 0);
    if (full) RememberUpload(image, {0, 0}, bytes);
    else ForgetUploads(image);
    return {};
}

Status VulkanFrame::Impl::UploadCube(std::uint64_t key, FrameExtent extent, FrameColorFormat format,
                                    std::uint32_t levels, std::uint32_t layers, std::uint32_t level,
                                    std::uint32_t first_layer, std::uint32_t count, std::span<const std::byte> rgba8) {
    if (level >= levels || level >= 32 || layers < 6 || layers % 6 || extent.width != extent.height ||
        first_layer >= layers || !count || count > layers - first_layer ||
        (format != FrameColorFormat::kRgba8 && format != FrameColorFormat::kRgba8Srgb)) {
        return Fail(Errc::kInvalidArgument, "invalid Vulkan cube upload subresources");
    }
    const auto width = std::max(1u, extent.width >> level);
    if (rgba8.size() != std::uint64_t{width} * width * count * sizeof(Rgba8)) {
        return Fail(Errc::kInvalidArgument, "incorrect Vulkan cube upload byte count");
    }
    const auto target = TargetImage(key, extent, ColorFormat(format), ColorFormat(format), false, levels, layers);
    if (!target) {
        return std::unexpected(target.error());
    }
    auto& image = *target->image;
    const auto layer_bytes = rgba8.size() / count;
    bool unchanged = true;
    for (unsigned i = 0; i < count && unchanged; ++i) {
        unchanged = SameUpload(image, {level, first_layer + i}, rgba8.subspan(i * layer_bytes, layer_bytes));
    }
    if (unchanged) {
        stats.image_bytes_reused += rgba8.size();
        return {};
    }
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, first_layer, count};
    copy.imageExtent = {width, width, 1};
    BIWA_RETURN_IF_ERROR(UploadRegion(image, copy, rgba8));
    for (unsigned i = 0; i < count; ++i) {
        image.initialized_slices.emplace(level, first_layer + i);
        RememberUpload(image, {level, first_layer + i}, rgba8.subspan(i * layer_bytes, layer_bytes));
    }
    return {};
}

Result<VkImageView> VulkanFrame::Impl::View(ImageAllocation& image, ImageViewKey key) {
    if (const auto it = image.views.find(key); it != image.views.end()) {
        return it->second;
    }
    VkImageViewCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    VkImageViewUsageCreateInfo usage{};
    if (key.sampled || (key.format == VK_FORMAT_R8G8B8A8_SRGB && (image.usage & VK_IMAGE_USAGE_STORAGE_BIT))) {
        usage.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO;
        usage.usage = key.sampled ? VK_IMAGE_USAGE_SAMPLED_BIT : image.usage & ~VK_IMAGE_USAGE_STORAGE_BIT;
        info.pNext = &usage;
    }
    constexpr std::array components{VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ONE,
        VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_A};
    if (key.sampled) {
        std::array<VkComponentSwizzle, 4> mapped{};
        for (unsigned i = 0; i < mapped.size(); ++i) {
            const auto component = (key.swizzle >> (3 * i)) & 7;
            if (component >= components.size()) {
                return Fail(Errc::kInvalidArgument, "invalid sampled texture swizzle");
            }
            mapped[i] = components[component];
        }
        info.components = {mapped[0], mapped[1], mapped[2], mapped[3]};
    }
    info.image = image.image;
    info.viewType = key.type != VK_IMAGE_VIEW_TYPE_MAX_ENUM ? key.type :
        image.type == VK_IMAGE_TYPE_3D ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
    info.format = key.format;
    info.subresourceRange = {key.aspect, key.first_level, key.levels, key.first_layer, key.layers};
    VkImageView view = VK_NULL_HANDLE;
    BIWA_RETURN_IF_ERROR(VkCheck(vk.CreateImageView(device, &info, nullptr, &view), "vkCreateImageView"));
    image.views.emplace(key, view);
    return view;
}

Result<VkShaderModule> VulkanFrame::Impl::Shader(std::span<const std::uint32_t> words) {
    VkShaderModuleCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    info.codeSize = words.size_bytes();
    info.pCode = words.data();
    VkShaderModule shader = VK_NULL_HANDLE;
    BIWA_RETURN_IF_ERROR(VkCheck(vk.CreateShaderModule(device, &info, nullptr, &shader), "vkCreateShaderModule"));
    return shader;
}

Status VulkanFrame::Impl::CreateDrawLayout() {
    std::array<VkDescriptorSetLayoutBinding, kDriverBindings> bindings{};
    for (std::uint32_t i = 0; i < bindings.size(); ++i) {
        bindings[i] = {i, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, kShaderStages[i % kShaderStages.size()], nullptr};
    }
    VkDescriptorSetLayoutCreateInfo set_layout{};
    set_layout.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    set_layout.bindingCount = bindings.size();
    set_layout.pBindings = bindings.data();
    BIWA_RETURN_IF_ERROR(VkCheck(vk.CreateDescriptorSetLayout(device, &set_layout, nullptr, &driver_layout),
                                 "create driver constant layout"));
    VkPipelineLayoutCreateInfo layout_info{};
    layout_info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    layout_info.setLayoutCount = 1;
    layout_info.pSetLayouts = &driver_layout;
    return VkCheck(vk.CreatePipelineLayout(device, &layout_info, nullptr, &pipeline_layout), "vkCreatePipelineLayout");
}

struct VulkanFrame::Impl::ComputeBatch {
    explicit ComputeBatch(Impl& owner) : owner(owner) {}
    ~ComputeBatch() {
        if (pool) {
            owner.vk.DestroyDescriptorPool(owner.device, pool, nullptr);
        }
        for (auto sampler : samplers) {
            owner.vk.DestroySampler(owner.device, sampler, nullptr);
        }
        owner.ReleaseBuffer(storage);
        owner.ReleaseBuffer(uniforms);
    }

    using Interval = std::pair<std::uint64_t, std::uint64_t>;

    static std::vector<Interval> Merge(std::vector<Interval> ranges) {
        std::ranges::sort(ranges);
        std::vector<Interval> result;
        for (const auto& range : ranges) {
            if (!result.empty() && range.first <= result.back().second) {
                result.back().second = std::max(result.back().second, range.second);
            } else {
                result.push_back(range);
            }
        }
        return result;
    }

    Status PrepareBuffers(std::span<const FrameCommand> work, std::span<const FrameDraw> draws) {
        const auto alignment = std::max<VkDeviceSize>(4, owner.limits.minStorageBufferOffsetAlignment);
        std::vector<Interval> all, dirty;
        std::vector<const FrameBufferData*> inputs;
        const auto add = [&](const FrameBufferData& buffer, bool write) -> Status {
            const auto prefix = buffer.address % alignment;
            if (buffer.bytes.empty() || buffer.address % 4 || buffer.bytes.size() % 4 ||
                prefix + buffer.bytes.size() > owner.limits.maxStorageBufferRange ||
                buffer.bytes.size() > UINT64_MAX - buffer.address) {
                return Fail(Errc::kInvalidArgument, "invalid Vulkan storage buffer range");
            }
            const auto end = buffer.address + buffer.bytes.size();
            all.emplace_back(buffer.address - prefix, end);
            if (write) dirty.emplace_back(buffer.address, end);
            inputs.push_back(&buffer);
            return {};
        };
        for (const auto& command : work) {
            const auto* dispatch = std::get_if<FrameDispatch>(&command);
            if (!dispatch || !dispatch->shader) continue;
            for (unsigned i = 0; i < dispatch->buffers.size(); ++i) {
                const auto access = dispatch->shader->buffers[i];
                if (access.used()) BIWA_RETURN_IF_ERROR(add(dispatch->buffers[i], access.write));
            }
        }
        for (const auto& draw : draws) {
            for (unsigned stage = 0; stage < draw.shaders.size(); ++stage) {
                const auto& shader = draw.shaders[stage];
                if (!shader) continue;
                for (unsigned slot = 0; slot < kMaxwellStorageSlots; ++slot) {
                    if (!shader->graphics_storage[slot]) continue;
                    const bool write = shader->buffers[slot].write;
                    if (write && (stage != 1 || !owner.fragment_atomics_supported)) {
                        return Fail(Errc::kUnsupported, "Vulkan fragment stores and atomics required");
                    }
                    BIWA_RETURN_IF_ERROR(add(draw.storage[stage][slot], write));
                }
            }
        }
        if (all.empty()) {
            return {};
        }
        VkDeviceSize byte_count = 0;
        for (const auto& [begin, end] : Merge(std::move(all))) {
            byte_count = (byte_count + alignment - 1) & ~(alignment - 1);
            mappings.emplace(begin, byte_count);
            if (end - begin > SIZE_MAX - byte_count) {
                return Fail(Errc::kInvalidArgument, "compute storage buffers exceed host address space");
            }
            byte_count += end - begin;
        }
        dirty_ranges = Merge(std::move(dirty));
        std::vector<std::byte> data(byte_count);
        for (const auto* buffer : inputs) {
            std::ranges::copy(buffer->bytes, data.begin() + Offset(buffer->address));
        }
        BIWA_RETURN_IF_ERROR(owner.CreateBuffer(storage, data.size(), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, VK_MEMORY_PROPERTY_HOST_COHERENT_BIT));
        return owner.WriteBuffer(storage, data);
    }

    VkDeviceSize Offset(std::uint64_t address) const {
        const auto it = std::prev(mappings.upper_bound(address));
        return it->second + (address - it->first);
    }

    VkDescriptorBufferInfo Buffer(const FrameBufferData& range) const {
        const auto alignment = std::max<VkDeviceSize>(4, owner.limits.minStorageBufferOffsetAlignment);
        const auto prefix = range.address % alignment;
        return {storage.buffer, Offset(range.address - prefix), prefix + range.bytes.size()};
    }

    void Barrier(std::uint64_t address, std::uint64_t size, VkAccessFlags source, VkAccessFlags destination,
                 VkPipelineStageFlags stages) const {
        const VkBufferMemoryBarrier barrier{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, nullptr, source, destination,
            VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, storage.buffer, Offset(address), size};
        ++owner.render_stats.barriers;
        owner.vk.CmdPipelineBarrier(owner.commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
            stages, 0, 0, nullptr, 1, &barrier, 0, nullptr);
    }

    Status Readback(std::vector<FrameBufferData>* output) const {
        if (dirty_ranges.empty()) {
            return {};
        }
        void* mapped = nullptr;
        BIWA_RETURN_IF_ERROR(VkCheck(owner.vk.MapMemory(owner.device, storage.memory, 0, VK_WHOLE_SIZE, 0, &mapped),
                                    "map compute storage results"));
        if (!storage.coherent) {
            const VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr,
                                           storage.memory, 0, VK_WHOLE_SIZE};
            auto status = VkCheck(owner.vk.InvalidateMappedMemoryRanges(owner.device, 1, &range),
                                  "invalidate compute storage results");
            if (!status) {
                owner.vk.UnmapMemory(owner.device, storage.memory);
                return status;
            }
        }
        const auto* bytes = static_cast<const std::byte*>(mapped);
        for (const auto& [begin, end] : dirty_ranges) {
            const auto* start = bytes + Offset(begin);
            output->push_back({begin, {start, start + (end - begin)}});
        }
        owner.vk.UnmapMemory(owner.device, storage.memory);
        return {};
    }

    Status Prepare(std::span<const FrameCommand> work, std::span<const FrameDraw> draws) {
        BIWA_RETURN_IF_ERROR(PrepareBuffers(work, draws));
        std::vector<std::byte> data;
        std::uint64_t image_count = 0, uniform_count = 0, storage_count = 0, cubes = 0;
        const auto alignment = std::max<VkDeviceSize>(1, owner.limits.minUniformBufferOffsetAlignment);
        const auto append = [&](std::span<const std::byte> input, std::size_t range) {
            const auto offset = (data.size() + alignment - 1) & ~(alignment - 1);
            data.resize(offset + range);
            std::copy(input.begin(), input.end(), data.begin() + offset);
            return offset;
        };
        for (const auto& entry : work) {
            const auto* dispatch = std::get_if<FrameDispatch>(&entry);
            if (!dispatch) {
                continue;
            }
            const auto bytes = std::as_bytes(std::span(dispatch->constants));
            if (!dispatch->shader || !dispatch->shader->compute || dispatch->shader->stage != ShaderStage::kCompute ||
                dispatch->constants.size() != kMaxwellComputeDriverWords + dispatch->shader->uniform_words.size() ||
                bytes.size() > owner.limits.maxUniformBufferRange ||
                dispatch->indexed_constants.size() > kMaxwellUniformBytes) {
                return Fail(Errc::kInvalidArgument, "invalid compute shader or constant buffer range");
            }
            auto& offsets = spans[dispatch];
            const auto offset = append(bytes, bytes.size());
            offsets[0] = {VK_NULL_HANDLE, offset, bytes.size()};
            const auto storage_alignment = std::max<VkDeviceSize>(4, owner.limits.minStorageBufferOffsetAlignment);
            for (unsigned i = 0; i < dispatch->buffers.size(); ++i) {
                if (dispatch->shader->buffers[i].used()) {
                    const auto bias = static_cast<std::uint32_t>(dispatch->buffers[i].address % storage_alignment / 4);
                    const auto member = kMaxwellBufferBase + 4 * i + 3;
                    std::memcpy(data.data() + offset + member * sizeof(bias), &bias, sizeof(bias));
                    ++storage_count;
                }
            }
            cubes += (dispatch->shader->cubes | dispatch->shader->sampled_2d | dispatch->shader->sampled_3d).count();
            ++uniform_count;
            if (!dispatch->shader->indexed_uniform_slots.empty()) {
                if (kMaxwellUniformBytes > owner.limits.maxUniformBufferRange) {
                    return Fail(Errc::kUnsupported, "indexed compute constants exceed the Vulkan uniform range");
                }
                offsets[1] = {VK_NULL_HANDLE, append(dispatch->indexed_constants, kMaxwellUniformBytes),
                              kMaxwellUniformBytes};
                ++uniform_count;
            }
            image_count += std::ranges::count_if(dispatch->shader->images, [](const MaxwellImageAccess& access) {
                return access.used();
            });
        }
        if (spans.empty()) {
            return {};
        }
        if (image_count > UINT32_MAX || uniform_count > UINT32_MAX || storage_count > UINT32_MAX || cubes > UINT32_MAX) {
            return Fail(Errc::kInvalidArgument, "compute submission exceeds Vulkan descriptor counts");
        }
        BIWA_RETURN_IF_ERROR(owner.CreateBuffer(uniforms, data.size(), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                                               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, VK_MEMORY_PROPERTY_HOST_COHERENT_BIT));
        BIWA_RETURN_IF_ERROR(owner.WriteBuffer(uniforms, data));
        std::vector<VkDescriptorPoolSize> sizes{{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, static_cast<std::uint32_t>(uniform_count)}};
        if (image_count) {
            sizes.push_back({VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, static_cast<std::uint32_t>(image_count)});
        }
        if (storage_count) {
            sizes.push_back({VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, static_cast<std::uint32_t>(storage_count)});
        }
        if (cubes) {
            sizes.push_back({VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, static_cast<std::uint32_t>(cubes)});
        }
        const VkDescriptorPoolCreateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0,
            static_cast<std::uint32_t>(spans.size()), static_cast<std::uint32_t>(sizes.size()), sizes.data()};
        return VkCheck(owner.vk.CreateDescriptorPool(owner.device, &info, nullptr, &pool), "create compute descriptor pool");
    }

    Impl& owner;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    BufferAllocation uniforms;
    BufferAllocation storage;
    std::map<std::uint64_t, VkDeviceSize> mappings;
    std::vector<Interval> dirty_ranges;
    std::vector<VkSampler> samplers;
    std::map<const FrameDispatch*, std::array<VkDescriptorBufferInfo, 2>> spans;
    std::map<ImageAllocation*, std::set<std::pair<std::uint32_t, std::uint32_t>>> written_slices;
};

void VulkanFrame::Impl::ReleaseComputePipeline(ComputePipeline& pipeline) {
    if (pipeline.handle) {
        vk.DestroyPipeline(device, pipeline.handle, nullptr);
    }
    if (pipeline.layout) {
        vk.DestroyPipelineLayout(device, pipeline.layout, nullptr);
    }
    if (pipeline.descriptors) {
        vk.DestroyDescriptorSetLayout(device, pipeline.descriptors, nullptr);
    }
}

Result<const ComputePipeline*> VulkanFrame::Impl::ComputeProgram(const std::shared_ptr<const MaxwellShader>& shader) {
    if (shader->uses_subgroup && !compute_subgroup_supported) {
        return Fail(Errc::kUnsupported, "compute shader needs ballot and shuffle in a subgroup of at most 32 lanes");
    }
    const auto storage_count = std::ranges::count_if(shader->buffers, &MaxwellImageAccess::used);
    const auto cube_count = (shader->cubes | shader->sampled_2d | shader->sampled_3d).count();
    if (storage_count > limits.maxPerStageDescriptorStorageBuffers || cube_count > limits.maxPerStageDescriptorSamplers ||
        cube_count > limits.maxPerStageDescriptorSampledImages) {
        return Fail(Errc::kUnsupported, "compute buffers or cubemaps exceed Vulkan per-stage descriptor limits");
    }
    const auto [entry, inserted] = compute_pipelines.try_emplace(shader);
    auto& pipeline = entry->second;
    if (!inserted) {
        return &pipeline;
    }
    auto status = [&]() -> Status {
        std::vector<VkDescriptorSetLayoutBinding> bindings{
            {kMaxwellComputeConstantsBinding, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        };
        if (!shader->indexed_uniform_slots.empty()) {
            bindings.push_back({kMaxwellComputeIndexedBinding, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1,
                                VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
        }
        unsigned count = 0;
        for (unsigned i = 0; i < shader->images.size(); ++i) {
            if (shader->images[i].used()) {
                ++count;
                bindings.push_back({kMaxwellStorageImageBinding + i, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1,
                                    VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
            }
        }
        if (count > limits.maxPerStageDescriptorStorageImages || count > limits.maxDescriptorSetStorageImages) {
            return Fail(Errc::kUnsupported, "compute storage image count exceeds Vulkan limits");
        }
        for (unsigned i = 0; i < shader->buffers.size(); ++i) {
            if (shader->buffers[i].used()) {
                bindings.push_back({kMaxwellStorageBufferBinding + i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1,
                                    VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
            }
        }
        for (unsigned i = 0; i < shader->cubes.size(); ++i) {
            if (shader->cubes[i] || shader->sampled_2d[i] || shader->sampled_3d[i]) {
                bindings.push_back({kMaxwellSampledImageBinding + i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
                                    VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
            }
        }
        const VkDescriptorSetLayoutCreateInfo descriptors{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0,
            static_cast<std::uint32_t>(bindings.size()), bindings.data()};
        BIWA_RETURN_IF_ERROR(VkCheck(vk.CreateDescriptorSetLayout(device, &descriptors, nullptr, &pipeline.descriptors),
                                     "create compute descriptor layout"));
        const VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0,
                                               1, &pipeline.descriptors, 0, nullptr};
        BIWA_RETURN_IF_ERROR(VkCheck(vk.CreatePipelineLayout(device, &layout, nullptr, &pipeline.layout),
                                     "create compute pipeline layout"));
        const auto module = Shader(shader->spirv);
        if (!module) {
            return std::unexpected(module.error());
        }
        const VkPipelineShaderStageCreateInfo stage{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
            VK_SHADER_STAGE_COMPUTE_BIT, *module, "main", nullptr};
        const VkComputePipelineCreateInfo info{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, nullptr, 0,
                                               stage, pipeline.layout, VK_NULL_HANDLE, -1};
        const auto result = TimePipeline([&] {
            return vk.CreateComputePipelines(device, pipeline_cache, 1, &info, nullptr, &pipeline.handle);
        });
        vk.DestroyShaderModule(device, *module, nullptr);
        return VkCheck(result, "create Maxwell compute pipeline");
    }();
    if (!status) {
        ReleaseComputePipeline(pipeline);
        compute_pipelines.erase(entry);
        return std::unexpected(std::move(status.error()));
    }
    return &pipeline;
}

Result<PreparedDispatch> VulkanFrame::Impl::PrepareDispatch(const FrameDispatch& dispatch, ComputeBatch& batch,
                                                            std::set<ImageAllocation*>& written) {
    const auto& meta = *dispatch.shader->compute;
    std::uint64_t invocations = 1;
    for (unsigned i = 0; i < 3; ++i) {
        if (dispatch.groups[i] == 0 || dispatch.groups[i] > limits.maxComputeWorkGroupCount[i] ||
            meta.local_size[i] == 0 || meta.local_size[i] > limits.maxComputeWorkGroupSize[i]) {
            return Fail(Errc::kUnsupported, "Maxwell compute dimensions exceed Vulkan limits");
        }
        invocations *= meta.local_size[i];
    }
    if (invocations > limits.maxComputeWorkGroupInvocations || meta.shared_bytes > limits.maxComputeSharedMemorySize) {
        return Fail(Errc::kUnsupported, "Maxwell compute workgroup resources exceed Vulkan limits");
    }
    PreparedDispatch prepared;
    std::array<VkDescriptorImageInfo, kMaxwellImageSlots> views{};
    struct SliceWrite {
        ImageAllocation* image;
        std::pair<std::uint32_t, std::uint32_t> slice;
    };
    std::vector<SliceWrite> writes_to_slices;
    for (unsigned i = 0; i < dispatch.images.size(); ++i) {
        const auto access = dispatch.shader->images[i];
        if (!access.used()) {
            continue;
        }
        const auto& image = dispatch.images[i];
        if (!image || image->level >= image->levels || image->layer >= image->layers) {
            return Failf(Errc::kInvalidArgument, "compute storage image slot {} is unbound", i);
        }
        const auto base = ColorFormat(image->format);
        const auto format = ColorFormat(image->view_format);
        VkFormatProperties features{};
        vk.GetPhysicalDeviceFormatProperties(choice.device, format, &features);
        if (!(features.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) ||
            (format == VK_FORMAT_R8_UNORM && !storage_formats_supported) ||
            (base != format && (base != VK_FORMAT_R8G8B8A8_SRGB || format != VK_FORMAT_R8G8B8A8_UNORM))) {
            return Failf(Errc::kUnsupported, "compute storage image slot {} has an unsupported Vulkan format or view", i);
        }
        const auto target = TargetImage(image->texture, image->extent, base, format, false, image->levels, image->layers);
        if (!target) {
            return std::unexpected(target.error());
        }
        auto* allocation = target->image;
        const auto slice = std::pair{image->level, image->layer};
        const bool layered = image->levels > 1 || image->layers > 1;
        const auto prior_slices = batch.written_slices.find(allocation);
        const bool initialized = (slice.first == 0 && slice.second == 0 &&
                                  (allocation->initialized || written.contains(allocation))) ||
            allocation->initialized_slices.contains(slice) ||
            (prior_slices != batch.written_slices.end() && prior_slices->second.contains(slice));
        if (access.read && !initialized) {
            return Failf(Errc::kInvalidArgument, "compute storage image slot {} has no initialized contents", i);
        }
        const auto view = View(*allocation, {format, VK_IMAGE_ASPECT_COLOR_BIT, image->level, 1, image->layer, 1});
        if (!view) {
            return std::unexpected(view.error());
        }
        views[i] = {VK_NULL_HANDLE, *view, VK_IMAGE_LAYOUT_GENERAL};
        const VkAccessFlags flags = (access.read ? VK_ACCESS_SHADER_READ_BIT : 0u) |
                                    (access.write ? VK_ACCESS_SHADER_WRITE_BIT : 0u);
        const auto prior = std::ranges::find(prepared.images, allocation, &PreparedDispatch::ImageUse::image);
        if (prior == prepared.images.end()) {
            prepared.images.push_back({allocation, flags, VK_IMAGE_LAYOUT_GENERAL});
        } else {
            prior->access |= flags;
        }
        if (access.write && layered) {
            writes_to_slices.push_back({allocation, slice});
        }
    }
    for (const auto& [image, slice] : writes_to_slices) {
        batch.written_slices[image].insert(slice);
    }
    for (const auto& use : prepared.images) {
        if ((use.access & VK_ACCESS_SHADER_WRITE_BIT) && use.image->levels == 1 && use.image->layers == 1) {
            written.insert(use.image);
        }
    }
    std::array<VkDescriptorImageInfo, kMaxwellSampledSlots> descriptors{};
    std::array<ImageAllocation*, kMaxwellSampledSlots> sampled_images{};
    constexpr std::array wrap{VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_REPEAT,
        VK_SAMPLER_ADDRESS_MODE_MAX_ENUM, VK_SAMPLER_ADDRESS_MODE_MAX_ENUM,
        VK_SAMPLER_ADDRESS_MODE_MAX_ENUM, VK_SAMPLER_ADDRESS_MODE_MAX_ENUM,
        VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
    const auto set_texture = [&](unsigned slot, ImageAllocation& image, VkImageView view,
                                 const auto& binding) -> Status {
        // Compute TEXS and TLDS on these views use level zero.
        VkSamplerCreateInfo sampler{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        sampler.magFilter = binding.mag_filter ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        sampler.minFilter = binding.min_filter % 2 ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        sampler.addressModeU = wrap[binding.wrap[0]];
        sampler.addressModeV = wrap[binding.wrap[1]];
        sampler.addressModeW = wrap[binding.wrap[2]];
        VkSampler handle = VK_NULL_HANDLE;
        BIWA_RETURN_IF_ERROR(VkCheck(vk.CreateSampler(device, &sampler, nullptr, &handle), "create compute sampler"));
        batch.samplers.push_back(handle);
        descriptors[slot] = {handle, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        sampled_images[slot] = &image;
        return {};
    };
    for (unsigned i = 0; i < descriptors.size(); ++i) {
        if (dispatch.shader->sampled_3d[i]) {
            const auto& volume = dispatch.volumes[i];
            if (!volume || volume->min_filter > 5 || volume->mag_filter > 1 ||
                std::ranges::any_of(volume->wrap, [&](auto mode) {
                    return mode >= wrap.size() || wrap[mode] == VK_SAMPLER_ADDRESS_MODE_MAX_ENUM;
                })) {
                return Failf(Errc::kUnsupported, "unsupported compute volume sampler at slot {}", i);
            }
            const auto it = images.find(volume->texture);
            if (it == images.end() || it->second.type != VK_IMAGE_TYPE_3D || !it->second.initialized) {
                return Failf(Errc::kUnsupported, "compute slot {} reads uninitialized volume", i);
            }
            auto& image = it->second;
            const auto view = View(image, {image.format, VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1, VK_IMAGE_VIEW_TYPE_3D});
            if (!view) return std::unexpected(view.error());
            BIWA_RETURN_IF_ERROR(set_texture(i, image, *view, *volume));
            continue;
        }
        if (dispatch.shader->sampled_2d[i]) {
            const auto& colors = dispatch.color_samples;
            const auto color = std::ranges::find(colors, i, &FrameSampledTexture::slot);
            if (color != colors.end()) {
                if (color->first_level >= color->levels || !color->level_count ||
                    color->level_count > color->levels - color->first_level || color->layer >= color->layers ||
                    color->layer_count != 1 || color->min_filter > 5 || color->mag_filter > 1 ||
                    color->anisotropy > 1.f || color->depth || color->compare_func ||
                    std::ranges::any_of(color->wrap, [&](auto mode) {
                        return mode >= wrap.size() || wrap[mode] == VK_SAMPLER_ADDRESS_MODE_MAX_ENUM;
                    })) {
                    return Failf(Errc::kUnsupported, "unsupported compute color sampler at slot {}", i);
                }
                const auto format = ColorFormat(color->view_format);
                const auto allocation = TargetImage(color->texture, color->extent, ColorFormat(color->format), format,
                                                    false, color->levels, color->layers);
                if (!allocation) return std::unexpected(allocation.error());
                auto* image = allocation->image;
                if (std::ranges::find(prepared.images, image, &PreparedDispatch::ImageUse::image) != prepared.images.end()) {
                    return Fail(Errc::kUnsupported, "compute color sample aliases a storage image");
                }
                const auto prior = batch.written_slices.find(image);
                BIWA_RETURN_IF_ERROR(UploadSampled(*image, *color, written.contains(image),
                    prior == batch.written_slices.end() ? nullptr : &prior->second));
                auto view = View(*image, {format, VK_IMAGE_ASPECT_COLOR_BIT, color->first_level, color->level_count,
                                          color->layer, 1, VK_IMAGE_VIEW_TYPE_2D, color->swizzle, true});
                if (!view) return std::unexpected(view.error());
                if (color->mag_filter || color->min_filter % 2) {
                    VkFormatProperties props{};
                    vk.GetPhysicalDeviceFormatProperties(choice.device, format, &props);
                    if (!(props.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT)) {
                        return Fail(Errc::kUnsupported, "compute color format lacks linear sampling");
                    }
                }
                BIWA_RETURN_IF_ERROR(set_texture(i, *image, *view, *color));
                continue;
            }
            const auto& depth = dispatch.depth_samples[i];
            if (!depth || dispatch.shader->cubes[i] || std::ranges::any_of(depth->wrap, [&](auto mode) {
                    return mode >= wrap.size() || wrap[mode] == VK_SAMPLER_ADDRESS_MODE_MAX_ENUM;
                })) {
                return Failf(Errc::kUnsupported, "unsupported compute depth sampler at slot {}", i);
            }
            const auto allocation = TargetImage(depth->texture, depth->extent, kDepthFormat, kDepthFormat, true);
            if (!allocation) return std::unexpected(allocation.error());
            auto* image = allocation->image;
            if (!image->initialized && !written.contains(image)) {
                return Failf(Errc::kUnsupported, "compute slot {} reads uninitialized depth", i);
            }
            auto view = View(*image, {kDepthFormat, VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1, VK_IMAGE_VIEW_TYPE_2D});
            if (!view) return std::unexpected(view.error());
            VkSamplerCreateInfo sampler{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
            sampler.addressModeU = wrap[depth->wrap[0]];
            sampler.addressModeV = wrap[depth->wrap[1]];
            sampler.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            VkSampler handle = VK_NULL_HANDLE;
            BIWA_RETURN_IF_ERROR(VkCheck(vk.CreateSampler(device, &sampler, nullptr, &handle), "create depth sampler"));
            batch.samplers.push_back(handle);
            descriptors[i] = {handle, *view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            sampled_images[i] = image;
            continue;
        }
        if (!dispatch.shader->cubes[i]) {
            continue;
        }
        const auto& cube = dispatch.cubes[i];
        if (!cube || !cube->level_count || cube->first_level + cube->level_count > cube->levels ||
            cube->first_layer + 6 > cube->layers || cube->extent.width != cube->extent.height ||
            cube->min_filter > 5 || cube->mag_filter > 1 ||
            std::ranges::any_of(cube->wrap, [&](auto v) { return v >= wrap.size() || wrap[v] == VK_SAMPLER_ADDRESS_MODE_MAX_ENUM; }) ||
            !std::isfinite(cube->min_lod) || !std::isfinite(cube->max_lod) || !std::isfinite(cube->bias)) {
            return Failf(Errc::kUnsupported, "compute cube texture slot {} has no supported texture and sampler binding", i);
        }
        const auto texture = TargetImage(cube->texture, cube->extent, ColorFormat(cube->format),
            ColorFormat(cube->view_format), false, cube->levels, cube->layers);
        if (!texture) {
            return std::unexpected(texture.error());
        }
        auto* image = texture->image;
        const auto in_batch = batch.written_slices.find(image);
        if (cube->load) {
            FrameSampledTexture source{.slot = i, .texture = cube->texture, .format = cube->format,
                .first_level = cube->first_level, .level_count = cube->level_count, .load = cube->load};
            for (unsigned face = 0; face < 6; ++face) {
                source.layer = cube->first_layer + face;
                BIWA_RETURN_IF_ERROR(UploadSampled(*image, source, false,
                    in_batch == batch.written_slices.end() ? nullptr : &in_batch->second));
            }
        }
        for (unsigned level = cube->first_level; level < cube->first_level + cube->level_count; ++level) {
            for (unsigned layer = cube->first_layer; layer < cube->first_layer + 6; ++layer) {
                if (!image->initialized_slices.contains({level, layer}) &&
                    (in_batch == batch.written_slices.end() || !in_batch->second.contains({level, layer}))) {
                    return Failf(Errc::kUnsupported, "compute cube texture slot {} has an uninitialized mip {} face {}",
                                 i, level, layer - cube->first_layer);
                }
            }
        }
        const auto storage = std::ranges::find(prepared.images, image, &PreparedDispatch::ImageUse::image);
        const auto layout = storage == prepared.images.end() ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
        if (storage != prepared.images.end()) {
            for (unsigned slot = 0; slot < dispatch.images.size(); ++slot) {
                const auto& bound = dispatch.images[slot];
                if (dispatch.shader->images[slot].write && bound && bound->texture == cube->texture &&
                    bound->layer >= cube->first_layer && bound->layer < cube->first_layer + 6 &&
                    bound->level >= cube->first_level && bound->level < cube->first_level + cube->level_count) {
                    return Fail(Errc::kUnsupported, "compute dispatch samples a writable cube subresource");
                }
            }
            storage->access |= VK_ACCESS_SHADER_READ_BIT;
        }
        const auto view = View(*image, {ColorFormat(cube->view_format), VK_IMAGE_ASPECT_COLOR_BIT, cube->first_level,
                                       cube->level_count, cube->first_layer, 6, VK_IMAGE_VIEW_TYPE_CUBE});
        if (!view) {
            return std::unexpected(view.error());
        }
        VkSamplerCreateInfo sampler{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        sampler.magFilter = cube->mag_filter ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        sampler.minFilter = cube->min_filter % 2 ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        sampler.mipmapMode = cube->min_filter >= 4 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
        sampler.addressModeU = wrap[cube->wrap[0]];
        sampler.addressModeV = wrap[cube->wrap[1]];
        sampler.addressModeW = wrap[cube->wrap[2]];
        sampler.mipLodBias = std::clamp(cube->bias, -limits.maxSamplerLodBias, limits.maxSamplerLodBias);
        sampler.minLod = std::max(0.f, cube->min_lod);
        sampler.maxLod = cube->min_filter >= 2 ? std::max(sampler.minLod, cube->max_lod) : sampler.minLod;
        VkSampler handle = VK_NULL_HANDLE;
        BIWA_RETURN_IF_ERROR(VkCheck(vk.CreateSampler(device, &sampler, nullptr, &handle), "create compute cube sampler"));
        batch.samplers.push_back(handle);
        descriptors[i] = {handle, *view, layout};
        sampled_images[i] = image;
    }
    for (auto* image : sampled_images) {
        if (image) {
            if (std::ranges::find(prepared.images, image, &PreparedDispatch::ImageUse::image) == prepared.images.end()) {
                prepared.images.push_back({image, VK_ACCESS_SHADER_READ_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL});
            }
        }
    }
    const auto pipeline = ComputeProgram(dispatch.shader);
    if (!pipeline) {
        return std::unexpected(pipeline.error());
    }
    prepared.pipeline = *pipeline;
    const VkDescriptorSetAllocateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, batch.pool,
                                           1, &prepared.pipeline->descriptors};
    BIWA_RETURN_IF_ERROR(VkCheck(vk.AllocateDescriptorSets(device, &info, &prepared.set), "allocate compute descriptors"));
    auto buffers = batch.spans.at(&dispatch);
    std::array<VkWriteDescriptorSet, 2 + kMaxwellImageSlots + kMaxwellBufferSlots + kMaxwellSampledSlots> writes{};
    std::array<VkDescriptorBufferInfo, kMaxwellBufferSlots> storage{};
    unsigned count = 0;
    for (unsigned i = 0; i < buffers.size(); ++i) {
        if (buffers[i].range) {
            buffers[i].buffer = batch.uniforms.buffer;
            writes[count++] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, prepared.set,
                i ? kMaxwellComputeIndexedBinding : kMaxwellComputeConstantsBinding, 0, 1,
                VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &buffers[i], nullptr};
        }
    }
    for (unsigned i = 0; i < views.size(); ++i) {
        if (views[i].imageView) {
            writes[count++] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, prepared.set,
                kMaxwellStorageImageBinding + i, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &views[i], nullptr, nullptr};
        }
    }
    for (unsigned i = 0; i < descriptors.size(); ++i) {
        if (descriptors[i].imageView) {
            writes[count++] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, prepared.set,
                kMaxwellSampledImageBinding + i, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &descriptors[i], nullptr, nullptr};
        }
    }
    for (unsigned i = 0; i < storage.size(); ++i) {
        if (dispatch.shader->buffers[i].used()) {
            storage[i] = batch.Buffer(dispatch.buffers[i]);
            writes[count++] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, prepared.set,
                kMaxwellStorageBufferBinding + i, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &storage[i], nullptr};
        }
    }
    vk.UpdateDescriptorSets(device, count, writes.data(), 0, nullptr);
    return prepared;
}

void VulkanFrame::Impl::RecordDispatch(const FrameDispatch& command, const PreparedDispatch& prepared) {
    for (const auto& use : prepared.images) {
        UseImage(*use.image, use.layout, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, use.access);
    }
    vk.CmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, prepared.pipeline->handle);
    vk.CmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, prepared.pipeline->layout, 0,
                             1, &prepared.set, 0, nullptr);
    vk.CmdDispatch(commands, command.groups[0], command.groups[1], command.groups[2]);
}

Status VulkanFrame::Impl::UploadUniforms(std::span<const FrameCommand> work, std::span<const FrameDraw> draws) {
    if (!std::ranges::any_of(draws, ReadsUniforms)) {
        return {};
    }
    constexpr auto driver_bytes = kGraphicsDriverWords * sizeof(std::uint32_t);
    VkDeviceSize range = driver_bytes;
    bool uses_indexed = false;
    for (const auto& draw : draws) {
        for (const auto& words : draw.uniform_words) {
            range = std::max<VkDeviceSize>(range, driver_bytes + std::span(words).size_bytes());
        }
        uses_indexed |= std::ranges::any_of(draw.shaders, [](const auto& shader) {
            return shader && !shader->indexed_uniform_slots.empty();
        });
    }
    const VkDeviceSize slot_range = uses_indexed ? kMaxwellUniformBytes : range;
    if (std::max(range, slot_range) > limits.maxUniformBufferRange) {
        return Fail(Errc::kUnsupported, "shader constants exceed the Vulkan uniform buffer range");
    }
    const auto alignment = limits.minUniformBufferOffsetAlignment;
    const auto align = [alignment](VkDeviceSize bytes) { return ((bytes + alignment - 1) / alignment) * alignment; };
    driver_stride = align(range);
    const auto per_draw = driver_stride * kShaderStages.size();
    if (draws.size() > UINT32_MAX / per_draw) {
        return Fail(Errc::kInvalidArgument, "shader constant offsets exceed the Vulkan dynamic offset range");
    }
    auto bytes = draws.size() * per_draw;
    indexed_offsets.assign(draws.size(), {});
    if (uses_indexed) {
        const auto stride = align(slot_range);
        if (bytes > UINT32_MAX - stride) {
            return Fail(Errc::kInvalidArgument, "indexed uniform data exceeds the Vulkan dynamic offset range");
        }
        const auto empty_slot = static_cast<std::uint32_t>(bytes);
        bytes += stride;
        for (std::size_t i = 0; i < draws.size(); ++i) {
            for (std::size_t stage = 0; stage < kIndexedBindings; ++stage) {
                auto& offset = indexed_offsets[i][stage];
                offset = empty_slot;
                if (!draws[i].indexed_uniforms[stage].empty()) {
                    if (bytes > UINT32_MAX - stride) {
                        return Fail(Errc::kInvalidArgument, "indexed uniform data exceeds the Vulkan dynamic offset range");
                    }
                    offset = static_cast<std::uint32_t>(bytes);
                    bytes += stride;
                }
            }
        }
    }
    if (!driver_set) {
        const VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, kDriverBindings};
        VkDescriptorPoolCreateInfo pool_info{};
        pool_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        pool_info.maxSets = 1;
        pool_info.poolSizeCount = 1;
        pool_info.pPoolSizes = &size;
        BIWA_RETURN_IF_ERROR(VkCheck(vk.CreateDescriptorPool(device, &pool_info, nullptr, &driver_pool),
                                     "create driver constant descriptor pool"));
        VkDescriptorSetAllocateInfo allocate{};
        allocate.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        allocate.descriptorPool = driver_pool;
        allocate.descriptorSetCount = 1;
        allocate.pSetLayouts = &driver_layout;
        BIWA_RETURN_IF_ERROR(VkCheck(vk.AllocateDescriptorSets(device, &allocate, &driver_set),
                                     "allocate driver constant descriptor set"));
    }
    const bool needs_buffer = driver_buffer.size < bytes;
    if (needs_buffer) {
        ReleaseBuffer(driver_buffer);
        previous_uniforms.clear();
        BIWA_RETURN_IF_ERROR(CreateBuffer(driver_buffer, std::max<VkDeviceSize>(bytes, 4096),
                                         VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                                         VK_MEMORY_PROPERTY_HOST_COHERENT_BIT));
    }
    if (needs_buffer || driver_range != range || indexed_range != slot_range) {
        const VkDescriptorBufferInfo buffers[]{{driver_buffer.buffer, 0, range}, {driver_buffer.buffer, 0, slot_range}};
        std::array<VkWriteDescriptorSet, kDriverBindings> writes{};
        for (std::uint32_t i = 0; i < writes.size(); ++i) {
            auto& write = writes[i];
            write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            write.dstSet = driver_set;
            write.dstBinding = i;
            write.descriptorCount = 1;
            write.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
            write.pBufferInfo = &buffers[i >= kShaderStages.size()];
        }
        vk.UpdateDescriptorSets(device, writes.size(), writes.data(), 0, nullptr);
        driver_range = range;
        indexed_range = slot_range;
    }
    std::vector<std::byte> values(bytes);
    for (const auto& command : work) {
        const auto* pass = std::get_if<FramePass>(&command);
        if (!pass) {
            continue;
        }
        for (std::size_t i = pass->first_draw; i < pass->first_draw + pass->draw_count; ++i) {
            const auto& draw = draws[i];
            const DriverConstants constants{draw.base_instance, pass->extent.height, draw.first_vertex, draw.alpha_ref};
            for (std::size_t stage = 0; stage < draw.shaders.size(); ++stage) {
                if (draw.shaders[stage]) {
                    auto* destination = values.data() + i * per_draw + stage * driver_stride;
                    std::memcpy(destination, &constants, sizeof(constants));
                    for (unsigned slot = 0; slot < kMaxwellStorageSlots; ++slot) {
                        if (!draw.shaders[stage]->graphics_storage[slot]) continue;
                        const auto& buffer = draw.storage[stage][slot];
                        const auto align = std::max<VkDeviceSize>(4, limits.minStorageBufferOffsetAlignment);
                        const std::uint32_t descriptor[]{static_cast<std::uint32_t>(buffer.address),
                            static_cast<std::uint32_t>(buffer.address >> 32), static_cast<std::uint32_t>(buffer.bytes.size()),
                            static_cast<std::uint32_t>(buffer.address % align / 4)};
                        std::memcpy(destination + sizeof(constants) + slot * sizeof(descriptor), descriptor, sizeof(descriptor));
                    }
                    const auto words = std::span(draw.uniform_words[stage]);
                    if (!words.empty()) {
                        std::memcpy(destination + driver_bytes, words.data(), words.size_bytes());
                    }
                    for (auto binding = stage; binding < kIndexedBindings; binding += kShaderStages.size()) {
                        const auto& indexed = draw.indexed_uniforms[binding];
                        if (!indexed.empty()) {
                            std::memcpy(values.data() + indexed_offsets[i][binding], indexed.data(), indexed.size());
                        }
                    }
                }
            }
        }
    }
    if (previous_uniforms == values) {
        stats.buffer_bytes_reused += values.size();
        return {};
    }
    BIWA_RETURN_IF_ERROR(WriteBuffer(driver_buffer, values));
    if (values.size() <= kShadowLimit) previous_uniforms = std::move(values);
    else previous_uniforms.clear();
    return {};
}

struct VulkanFrame::Impl::DrawBatch {
    explicit DrawBatch(Impl& owner) : owner(owner) {}
    ~DrawBatch() {
        if (pool) {
            owner.vk.DestroyDescriptorPool(owner.device, pool, nullptr);
        }
        for (const auto& [key, sampler] : samplers) {
            owner.vk.DestroySampler(owner.device, sampler, nullptr);
        }
        for (auto& [target, snapshot] : snapshots) owner.ReleaseImage(snapshot);
    }

    Status Prepare(std::span<const FrameDraw> draws) {
        std::uint64_t images = 0, buffers = 0, sets = 0;
        for (const auto& draw : draws) {
            const auto before = images + buffers;
            images += draw.sampled[0].size() + draw.sampled[1].size();
            for (const auto& shader : draw.shaders) {
                if (shader) buffers += shader->graphics_storage.count();
            }
            sets += before != images + buffers;
        }
        if (!sets) return {};
        if (images + buffers > UINT32_MAX) {
            return Fail(Errc::kInvalidArgument, "too many graphics descriptors in a submission");
        }
        std::array<VkDescriptorPoolSize, 2> sizes{};
        std::uint32_t count = 0;
        if (images) sizes[count++] = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, static_cast<std::uint32_t>(images)};
        if (buffers) sizes[count++] = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, static_cast<std::uint32_t>(buffers)};
        const VkDescriptorPoolCreateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0,
                                              static_cast<std::uint32_t>(sets), count, sizes.data()};
        return VkCheck(owner.vk.CreateDescriptorPool(owner.device, &info, nullptr, &pool),
                       "create graphics texture descriptor pool");
    }

    Impl& owner;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    using SamplerKey = std::tuple<std::uint8_t, std::uint8_t, std::array<std::uint8_t, 3>,
                                  float, float, float, float, VkBorderColor, std::uint8_t>;
    std::map<SamplerKey, VkSampler> samplers;
    std::map<ImageAllocation*, ImageAllocation> snapshots;
};

Result<const DrawTextureLayout*> VulkanFrame::Impl::DrawLayout(const FrameDraw& draw) {
    std::array<std::uint32_t, 4> key{};
    std::size_t storage_count = 0;
    std::vector<VkDescriptorSetLayoutBinding> bindings;
    for (unsigned stage = 0; stage < draw.shaders.size(); ++stage) {
        if (!draw.shaders[stage]) {
            continue;
        }
        const auto storage = draw.shaders[stage]->graphics_storage;
        if (storage.count() > limits.maxPerStageDescriptorStorageBuffers) {
            return Fail(Errc::kUnsupported, "graphics SSBOs exceed per-stage Vulkan limits");
        }
        storage_count += storage.count();
        key[stage + 2] = static_cast<std::uint32_t>(storage.to_ulong());
        for (unsigned slot = 0; slot < storage.size(); ++slot) {
            if (storage[slot]) {
                bindings.push_back({kGraphicsStorageBinding + stage * kMaxwellStorageSlots + slot,
                                    VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, kShaderStages[stage], nullptr});
            }
        }
        const auto mask = draw.shaders[stage]->GraphicsTextures();
        if (mask.count() > std::min(limits.maxPerStageDescriptorSamplers, limits.maxPerStageDescriptorSampledImages)) {
            return Fail(Errc::kUnsupported, "graphics texture bindings exceed per-stage Vulkan limits");
        }
        key[stage] = static_cast<std::uint32_t>(mask.to_ulong());
        for (unsigned slot = 0; slot < mask.size(); ++slot) {
            if (mask[slot]) {
                bindings.push_back({stage * kMaxwellSampledSlots + slot, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                    1, kShaderStages[stage], nullptr});
            }
        }
    }
    if (bindings.empty()) {
        return nullptr;
    }
    if (storage_count > limits.maxDescriptorSetStorageBuffers ||
        bindings.size() - storage_count > std::min(limits.maxDescriptorSetSamplers, limits.maxDescriptorSetSampledImages)) {
        return Fail(Errc::kUnsupported, "graphics texture bindings exceed aggregate Vulkan limits");
    }
    const auto [it, inserted] = texture_layouts.try_emplace(key);
    auto& layout = it->second;
    if (inserted) {
        const VkDescriptorSetLayoutCreateInfo set{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0,
                                                  static_cast<std::uint32_t>(bindings.size()), bindings.data()};
        auto status = VkCheck(vk.CreateDescriptorSetLayout(device, &set, nullptr, &layout.descriptors),
                              "create graphics texture binding layout");
        if (status) {
            const VkDescriptorSetLayout sets[]{driver_layout, layout.descriptors};
            const VkPipelineLayoutCreateInfo info{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 2, sets, 0, nullptr};
            status = VkCheck(vk.CreatePipelineLayout(device, &info, nullptr, &layout.pipeline),
                             "create sampled graphics pipeline layout");
        }
        if (!status) {
            if (layout.descriptors) {
                vk.DestroyDescriptorSetLayout(device, layout.descriptors, nullptr);
            }
            texture_layouts.erase(it);
            return std::unexpected(status.error());
        }
    }
    return &layout;
}

Status VulkanFrame::Impl::UploadSampled(ImageAllocation& image, const FrameSampledTexture& binding, bool base_written,
                                       const std::set<std::pair<std::uint32_t, std::uint32_t>>* slices_written) {
    std::vector<std::byte> bytes;
    std::vector<VkBufferImageCopy> copies;
    const auto compressed = CompressedBytes(image.format);
    const auto* astc = FindAstc(binding.format);
    const auto block = !compressed ? FrameExtent{1, 1} : astc ? astc->block : FrameExtent{4, 4};
    const auto element = compressed ? compressed : ColorTexelBytes(image.format);
    for (auto level = binding.first_level; level < binding.first_level + binding.level_count; ++level) {
        const auto slice = std::pair{level, binding.layer};
        if ((level == 0 && binding.layer == 0 && (base_written || image.initialized)) ||
            image.initialized_slices.contains(slice) || (slices_written && slices_written->contains(slice))) {
            continue;
        }
        if (!binding.load) {
            return Failf(Errc::kInvalidArgument, "sampled texture {} mip {} layer {} has no pixels", binding.texture,
                         level, binding.layer);
        }
        auto mip = binding.load(level, binding.layer);
        if (!mip) {
            return std::unexpected(std::move(mip.error()));
        }
        const auto width = std::max(1u, image.extent.width >> level);
        const auto height = std::max(1u, image.extent.height >> level);
        if (astc && !compressed) {
            mip = DecodeAstc(*mip, width, height, *astc);
            if (!mip) {
                return std::unexpected(std::move(mip.error()));
            }
        }
        const auto expected = std::uint64_t{(width + block.width - 1) / block.width} *
                              ((height + block.height - 1) / block.height) * element;
        if (mip->size() != expected) {
            return Fail(Errc::kInvalidArgument, "sampled texture upload has an incorrect mip byte count");
        }
        const auto offset = (bytes.size() + std::max(4u, element) - 1) & ~(std::size_t{std::max(4u, element)} - 1);
        bytes.resize(offset);
        bytes.insert(bytes.end(), mip->begin(), mip->end());
        copies.push_back({offset, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, level, binding.layer, 1}, {}, {width, height, 1}});
    }
    if (copies.empty()) {
        return {};
    }
    BufferAllocation staging;
    const auto upload = [&]() -> Status {
        BIWA_RETURN_IF_ERROR(CreateBuffer(staging, bytes.size(), VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, VK_MEMORY_PROPERTY_HOST_COHERENT_BIT));
        BIWA_RETURN_IF_ERROR(WriteBuffer(staging, bytes));
        BIWA_RETURN_IF_ERROR(BeginCommands());
        UseImage(image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        vk.CmdCopyBufferToImage(commands, staging.buffer, image.image, image.layout,
                                static_cast<std::uint32_t>(copies.size()), copies.data());
        return EndAndSubmit();
    };
    auto status = upload();
    if (!status) {
        vk.DeviceWaitIdle(device);
    } else {
        for (const auto& copy : copies) {
            image.initialized_slices.emplace(copy.imageSubresource.mipLevel, binding.layer);
            image.initialized |= copy.imageSubresource.mipLevel == 0 && binding.layer == 0;
        }
    }
    ReleaseBuffer(staging);
    return status;
}

Result<VkDescriptorSet> VulkanFrame::Impl::PrepareSampled(
    const FrameDraw& draw, const DrawTextureLayout& layout, DrawBatch& batch, ColorImages targets,
    ImageAllocation* depth, bool clear, bool prior_draw, bool read_depth, PreparedDraw& prepared,
    const std::set<ImageAllocation*>& written, const ComputeBatch& compute,
    std::map<ImageAllocation*, VkPipelineStageFlags>& sample_uses) {
    constexpr std::array wrap{VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_REPEAT,
        VK_SAMPLER_ADDRESS_MODE_MAX_ENUM, VK_SAMPLER_ADDRESS_MODE_MAX_ENUM,
        VK_SAMPLER_ADDRESS_MODE_MAX_ENUM, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER,
        VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
    std::array<VkDescriptorImageInfo, 2 * kMaxwellSampledSlots> descriptors{};
    std::array<VkDescriptorBufferInfo, 2 * kMaxwellStorageSlots> buffers{};
    std::vector<VkWriteDescriptorSet> writes;
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (!batch.pool) {
        return Fail(Errc::kInvalidArgument, "draw has no sampled descriptors");
    }
    const VkDescriptorSetAllocateInfo allocate{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr,
                                                batch.pool, 1, &layout.descriptors};
    BIWA_RETURN_IF_ERROR(VkCheck(vk.AllocateDescriptorSets(device, &allocate, &set), "allocate graphics texture descriptors"));
    for (unsigned stage = 0; stage < draw.sampled.size(); ++stage) {
        if (!draw.shaders[stage]) {
            continue;
        }
        for (unsigned slot = 0; slot < kMaxwellStorageSlots; ++slot) {
            if (!draw.shaders[stage]->graphics_storage[slot]) continue;
            const auto index = stage * kMaxwellStorageSlots + slot;
            buffers[index] = compute.Buffer(draw.storage[stage][slot]);
            writes.push_back({VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, kGraphicsStorageBinding + index,
                              0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &buffers[index], nullptr});
        }
        const auto mask = draw.shaders[stage]->GraphicsTextures();
        for (unsigned slot = 0; slot < mask.size(); ++slot) {
            if (!mask[slot]) {
                continue;
            }
            const auto& bindings = draw.sampled[stage];
            const auto it = std::ranges::find(bindings, slot, &FrameSampledTexture::slot);
            if (it == bindings.end()) {
                return Failf(Errc::kInvalidArgument, "graphics stage {} texture slot {} is unbound", stage, slot);
            }
            const auto& bound = *it;
            const bool arrayed = draw.shaders[stage]->sampled_2d_array[slot];
            const bool shadow = draw.shaders[stage]->depth_compare_2d_array[slot];
            const bool cube = draw.shaders[stage]->cubes[slot];
            if ((bound.stencil && (!bound.depth || shadow)) || shadow != bool(bound.compare_func) || bound.compare_func > 8 || (shadow && !bound.depth) ||
                ((cube || arrayed) && bound.depth) || !bound.layer_count ||
                (!arrayed && bound.layer_count != (cube ? 6u : 1u))) {
                return Fail(Errc::kUnsupported, "unsupported texture layer count or comparison mode");
            }
            auto format = bound.depth ? kDepthFormat : ColorFormat(bound.view_format);
            auto base = bound.depth ? kDepthFormat : ColorFormat(bound.format);
            if (!CompatibleSampledView(base, format)) {
                return Fail(Errc::kUnsupported, "incompatible sampled image view format");
            }
            if (const auto* astc = FindAstc(bound.format); astc && !astc_ldr_supported) {
                // Preserve the transfer function when sampling the decoded bytes.
                base = format = astc->srgb ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
            }
            auto allocation = TargetImage(bound.texture, bound.extent, base, format, false, bound.levels, bound.layers);
            if (!allocation) {
                return std::unexpected(allocation.error());
            }
            auto& image = *allocation->image;
            const bool feedback = &image == targets[0] || &image == targets[1] || &image == depth;
            if (feedback && (cube || arrayed || bound.layer || bound.first_level || bound.level_count != 1)) {
                return Fail(Errc::kUnsupported, "attachment feedback requires a 2D view of layer and level zero");
            }
            if (bound.layer >= image.layers || bound.layer_count > image.layers - bound.layer ||
                bound.first_level >= image.levels || !bound.level_count ||
                bound.level_count > image.levels - bound.first_level ||
                bound.min_filter > 5 || bound.mag_filter > 1 ||
                std::ranges::any_of(bound.wrap, [&](auto v) { return v >= wrap.size() || wrap[v] == VK_SAMPLER_ADDRESS_MODE_MAX_ENUM; }) ||
                !std::isfinite(bound.min_lod) || !std::isfinite(bound.max_lod) || !std::isfinite(bound.bias) ||
                !std::isfinite(bound.anisotropy)) {
                return Failf(Errc::kUnsupported, "graphics texture slot {} has unsupported view or sampler", slot);
            }
            VkFormatProperties features{};
            vk.GetPhysicalDeviceFormatProperties(choice.device, format, &features);
            const auto required = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                (!shadow && !bound.stencil && (bound.mag_filter || bound.min_filter % 2 || bound.min_filter >= 4 || bound.anisotropy > 1.f)
                     ? VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT : 0);
            if ((features.optimalTilingFeatures & required) != static_cast<VkFormatFeatureFlags>(required)) {
                return Failf(Errc::kUnsupported, "graphics texture slot {} has unsupported format/filter combination "
                             "(format {}, min {}, mag {}, anisotropy {})", slot, static_cast<int>(format),
                             bound.min_filter, bound.mag_filter, bound.anisotropy);
            }
            if (bound.depth) {
                if (bound.layer || bound.first_level || bound.level_count != 1 ||
                    (!image.initialized && !written.contains(&image) && !(feedback && prior_draw))) {
                    return Fail(Errc::kUnsupported, "depth sample requires initialized depth at level and layer zero");
                }
            } else {
                const auto prior = compute.written_slices.find(&image);
                auto source = bound;
                for (unsigned layer = 0; layer < bound.layer_count; ++layer) {
                    source.layer = bound.layer + layer;
                    BIWA_RETURN_IF_ERROR(UploadSampled(image, source,
                        written.contains(&image) || (&image == targets[0] && clear) || (feedback && prior_draw),
                        prior != compute.written_slices.end() ? &prior->second : nullptr));
                }
            }
            const auto type = cube ? VK_IMAGE_VIEW_TYPE_CUBE :
                              (shadow || arrayed) ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
            const auto stages = stage == 0 ? VK_PIPELINE_STAGE_VERTEX_SHADER_BIT : VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
            auto* sampled = &image;
            const auto aspect = bound.stencil ? VK_IMAGE_ASPECT_STENCIL_BIT :
                                bound.depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
            const bool in_place = read_depth && &image == depth;
            if (feedback && !in_place) {
                // All descriptors for this draw see the same pre-draw contents.
                // The next feedback draw reuses the allocation after a read barrier.
                const auto [it, inserted] = batch.snapshots.try_emplace(&image);
                sampled = &it->second;
                if (inserted) BIWA_RETURN_IF_ERROR(CreateTargetImage(*sampled, bound.extent, base));
                auto& snapshot = bound.depth ? prepared.depth : &image == targets[1] ? prepared.second : prepared.color;
                snapshot.image = sampled;
                snapshot.stages |= stages;
                snapshot.aspects |= aspect;
            } else if (in_place) {
                prepared.depth_sampling |= stages;
            } else {
                sample_uses[sampled] |= stages;
            }
            const auto view = View(*sampled, {format, aspect,
                bound.first_level, bound.level_count, bound.layer, bound.layer_count, type, bound.swizzle, true});
            if (!view) {
                return std::unexpected(view.error());
            }
            VkSamplerCreateInfo sampler{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
            if (shadow) {
                sampler.compareEnable = VK_TRUE;
                sampler.compareOp = static_cast<VkCompareOp>(bound.compare_func - 1);
            }
            // Stencil samples are integers. NVN fetches ignore the filter,
            // but Vulkan still validates the sampler paired with the view.
            sampler.magFilter = !bound.stencil && bound.mag_filter ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
            sampler.minFilter = !bound.stencil && bound.min_filter % 2 ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
            sampler.mipmapMode = !bound.stencil && bound.min_filter >= 4 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
            sampler.addressModeU = wrap[bound.wrap[0]];
            sampler.addressModeV = wrap[bound.wrap[1]];
            sampler.addressModeW = wrap[bound.wrap[2]];
            if (std::ranges::find(bound.wrap, 5) != bound.wrap.end()) {
                if (bound.border == FrameClearColor{0, 0, 0, 1}) {
                    sampler.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
                } else if (bound.border == FrameClearColor{1, 1, 1, 1}) {
                    sampler.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
                } else if (bound.border != FrameClearColor{}) {
                    return Fail(Errc::kUnsupported, "custom graphics texture border color is unsupported");
                }
            }
            sampler.mipLodBias = std::clamp(bound.bias, -limits.maxSamplerLodBias, limits.maxSamplerLodBias);
            sampler.minLod = std::max(0.f, bound.min_lod);
            sampler.maxLod = bound.min_filter >= 2 ? std::max(sampler.minLod, bound.max_lod) : sampler.minLod;
            if (bound.stencil) {
                sampler.borderColor = sampler.borderColor == VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE ? VK_BORDER_COLOR_INT_OPAQUE_WHITE :
                    sampler.borderColor == VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK ? VK_BORDER_COLOR_INT_OPAQUE_BLACK :
                    VK_BORDER_COLOR_INT_TRANSPARENT_BLACK;
            }
            if (!bound.stencil && bound.anisotropy > 1.f) {
                if (!anisotropy_supported) {
                    return Fail(Errc::kUnsupported, "Vulkan device lacks graphics sampler anisotropy");
                }
                sampler.anisotropyEnable = VK_TRUE;
                sampler.maxAnisotropy = std::min(bound.anisotropy, limits.maxSamplerAnisotropy);
            }
            const DrawBatch::SamplerKey key{bound.min_filter, bound.mag_filter, bound.wrap, sampler.mipLodBias,
                sampler.minLod, sampler.maxLod, sampler.maxAnisotropy, sampler.borderColor, bound.compare_func};
            const auto [cached, inserted] = batch.samplers.try_emplace(key, VK_NULL_HANDLE);
            if (inserted) {
                auto created = VkCheck(vk.CreateSampler(device, &sampler, nullptr, &cached->second),
                                       "create sampled graphics sampler");
                if (!created) {
                    batch.samplers.erase(cached);
                    return std::unexpected(created.error());
                }
            }
            const auto index = stage * kMaxwellSampledSlots + slot;
            descriptors[index] = {cached->second, *view, in_place ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                                                                  : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            writes.push_back({VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, index, 0, 1,
                              VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &descriptors[index], nullptr, nullptr});
        }
    }
    vk.UpdateDescriptorSets(device, static_cast<std::uint32_t>(writes.size()), writes.data(), 0, nullptr);
    return set;
}

static bool MayWriteDepthStencil(const FrameRasterState& raster) {
    return (raster.depth_test && raster.depth_write) || raster.stencil_test;
}

Result<std::vector<PreparedDraw>> VulkanFrame::Impl::PrepareDraws(
    std::span<const FrameDraw> draws, ColorFormats formats, VkFormat depth_format, DrawBatch& batch,
    ColorImages targets, ImageAllocation* depth, bool clear, const std::set<ImageAllocation*>& written, const ComputeBatch& compute,
    std::map<ImageAllocation*, VkPipelineStageFlags>& sample_uses) {
    std::vector<PreparedDraw> prepared;
    if (draws.empty()) {
        return prepared;
    }
    if (!pipeline_layout) {
        BIWA_RETURN_IF_ERROR(CreateDrawLayout());
    }
    prepared.reserve(draws.size());
    std::erase_if(pipelines, [&](const DrawPipeline& pipeline) {
        if (pipeline.programmable &&
            std::ranges::any_of(pipeline.shaders, [](const auto& shader) { return shader.expired(); })) {
            vk.DestroyPipeline(device, pipeline.handle, nullptr);
            return true;
        }
        return false;
    });
    for (const auto& draw : draws) {
        if (draw.shaders[1] && draw.shaders[1]->uses_subgroup && !fragment_subgroup_supported) {
            return Fail(Errc::kUnsupported, "fragment shader needs ballot and shuffle with at most 32 lanes");
        }
        const auto resources = DrawLayout(draw);
        if (!resources) {
            return std::unexpected(resources.error());
        }
        PreparedDraw result{};
        result.layout = *resources ? (*resources)->pipeline : pipeline_layout;
        if (*resources) {
            const bool read_depth = depth && !MayWriteDepthStencil(draw.raster) &&
                (!prepared.empty() || depth->initialized || written.contains(depth));
            const auto set = PrepareSampled(draw, **resources, batch, targets, depth, clear, !prepared.empty(), read_depth,
                                            result, written, compute, sample_uses);
            if (!set) {
                return std::unexpected(set.error());
            }
            result.textures = *set;
        }
        const bool programmable = draw.shaders[0] != nullptr;
        const auto it = std::ranges::find_if(pipelines, [&](const DrawPipeline& pipeline) {
            return pipeline.enabled_attrib_mask == draw.layout.EnabledAttribMask() &&
                   pipeline.layout == draw.layout && pipeline.color == draw.color && pipeline.formats == formats &&
                   pipeline.second_color == draw.second_color &&
                   pipeline.depth_format == depth_format && pipeline.programmable == programmable && pipeline.depth_clamp == draw.raster.depth_clamp &&
                   pipeline.sample_enabled == draw.raster.sample_enabled &&
                   (!programmable ||
                    (pipeline.zero_to_one_depth == draw.zero_to_one_depth &&
                     pipeline.shaders[0].lock() == draw.shaders[0] && pipeline.shaders[1].lock() == draw.shaders[1]));
        });
        if (it != pipelines.end()) {
            result.pipeline = it->handle;
            prepared.push_back(result);
            continue;
        }
        // Reserve the slot before creating the Vulkan object so allocation failure cannot leak it.
        pipelines.emplace_back();
        const auto pipeline = CreateDrawPipeline(draw, formats, depth_format, result.layout);
        if (!pipeline) {
            pipelines.pop_back();
            return std::unexpected(pipeline.error());
        }
        pipelines.back() = {*pipeline, draw.layout, draw.layout.EnabledAttribMask(), draw.color, draw.second_color, formats,
                            depth_format, programmable, draw.zero_to_one_depth,
                            draw.raster.depth_clamp, draw.raster.sample_enabled,
                            {draw.shaders[0], draw.shaders[1]}};
        result.pipeline = *pipeline;
        prepared.push_back(result);
    }
    return prepared;
}

Result<VkPipeline> VulkanFrame::Impl::CreateDrawPipeline(const FrameDraw& draw, ColorFormats formats, VkFormat depth_format,
                                                         VkPipelineLayout layout) {
    if (formats[1] != VK_FORMAT_UNDEFINED && draw.color != draw.second_color && !independent_blend_supported) {
        return Fail(Errc::kUnsupported, "different blend states on two color attachments require independentBlend");
    }
    const bool programmable = draw.shaders[0] != nullptr;
    const auto vert = Shader(programmable ? std::span<const std::uint32_t>(draw.shaders[0]->spirv) : kPositionColorVertex);
    if (!vert) {
        return std::unexpected(vert.error());
    }
    // The built-in fragment shader only writes color. Guest shaders may discard.
    const bool has_fragment = programmable || formats[0] != VK_FORMAT_UNDEFINED;
    const auto frag = has_fragment
        ? Shader(programmable ? std::span<const std::uint32_t>(draw.shaders[1]->spirv) : kPositionColorFragment)
        : Result<VkShaderModule>{VK_NULL_HANDLE};
    if (!frag) {
        vk.DestroyShaderModule(device, *vert, nullptr);
        return std::unexpected(frag.error());
    }
    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = *vert;
    stages[0].pName = "main";
    stages[1] = stages[0];
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = *frag;
    const VkBool32 depth_mode = draw.zero_to_one_depth;
    const VkSpecializationMapEntry depth_entry{kMaxwellZeroToOneDepthSpecId, 0, sizeof(depth_mode)};
    const VkSpecializationInfo depth{1, &depth_entry, sizeof(depth_mode), &depth_mode};
    if (programmable) {
        stages[0].pSpecializationInfo = &depth;
    }

    VkPipelineVertexInputStateCreateInfo vertex_input{};
    vertex_input.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    std::array<VkVertexInputBindingDescription, 16> bindings{};
    std::array<VkVertexInputAttributeDescription, 16> attributes{};
    for (unsigned i = 0; i < bindings.size(); ++i) {
        const auto& binding = draw.layout.bindings[i];
        if (binding.end) {
            bindings[vertex_input.vertexBindingDescriptionCount++] = {
                i, binding.stride, binding.divisor ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX};
        }
        if (programmable && draw.shaders[0]->inputs[i] != VertexClass::kDisabled) {
            const auto& a = draw.layout.attributes[i];
            attributes[vertex_input.vertexAttributeDescriptionCount++] = {i, a.stream, VertexFormat(a.format), a.offset};
        }
    }
    if (!programmable) {
        attributes[0] = {0, 0, VK_FORMAT_R32G32_SFLOAT, 0};
        attributes[1] = {1, 0, VK_FORMAT_R8G8B8A8_UNORM, offsetof(DrawVertex, color)};
        vertex_input.vertexAttributeDescriptionCount = 2;
    }
    vertex_input.pVertexBindingDescriptions = bindings.data();
    vertex_input.pVertexAttributeDescriptions = attributes.data();
    VkPipelineInputAssemblyStateCreateInfo assembly{};
    assembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo viewport{};
    viewport.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    viewport.viewportCount = 1;
    viewport.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo raster{};
    raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.depthClampEnable = draw.raster.depth_clamp;
    raster.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo samples{};
    samples.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    samples.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    const VkSampleMask sample_mask = draw.raster.sample_enabled ? 1 : 0;
    samples.pSampleMask = &sample_mask;

    const auto attachment = [](const FrameColorState& color) {
        VkPipelineColorBlendAttachmentState state{};
        state.colorWriteMask = color.write_mask;
        state.blendEnable = color.blend_enable;
        if (color.blend_enable) {
            state.srcColorBlendFactor = BlendFactor(color.factors[0]);
            state.dstColorBlendFactor = BlendFactor(color.factors[1]);
            state.srcAlphaBlendFactor = BlendFactor(color.factors[2]);
            state.dstAlphaBlendFactor = BlendFactor(color.factors[3]);
            state.colorBlendOp = static_cast<VkBlendOp>(color.equations[0] - 1);
            state.alphaBlendOp = static_cast<VkBlendOp>(color.equations[1] - 1);
        }
        return state;
    };
    const std::array attachments{attachment(draw.color), attachment(draw.second_color)};
    VkPipelineColorBlendStateCreateInfo blend{};
    blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    blend.attachmentCount = formats[1] != VK_FORMAT_UNDEFINED ? 2 : formats[0] != VK_FORMAT_UNDEFINED ? 1 : 0;
    blend.pAttachments = attachments.data();
    VkPipelineDepthStencilStateCreateInfo depth_stencil{};
    depth_stencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    depth_stencil.front.compareMask = depth_stencil.back.compareMask = UINT32_MAX;
    depth_stencil.front.writeMask = depth_stencil.back.writeMask = UINT32_MAX;
    constexpr VkDynamicState states[]{
        VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE,
        VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
        VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP,
        VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
        VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
        VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE, VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE,
    };
    VkPipelineDynamicStateCreateInfo dynamic{};
    dynamic.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dynamic.dynamicStateCount = std::size(states);
    dynamic.pDynamicStates = states;
    VkPipelineRenderingCreateInfo rendering{};
    rendering.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    rendering.colorAttachmentCount = blend.attachmentCount;
    rendering.pColorAttachmentFormats = formats.data();
    rendering.depthAttachmentFormat = depth_format;
    rendering.stencilAttachmentFormat = depth_format;

    VkGraphicsPipelineCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    info.pNext = &rendering;
    info.stageCount = has_fragment ? 2 : 1;
    info.pStages = stages;
    info.pVertexInputState = &vertex_input;
    info.pInputAssemblyState = &assembly;
    info.pViewportState = &viewport;
    info.pRasterizationState = &raster;
    info.pMultisampleState = &samples;
    info.pDepthStencilState = &depth_stencil;
    info.pColorBlendState = &blend;
    info.pDynamicState = &dynamic;
    info.layout = layout;
    VkPipeline pipeline = VK_NULL_HANDLE;
    const auto result = TimePipeline([&] {
        return vk.CreateGraphicsPipelines(device, pipeline_cache, 1, &info, nullptr, &pipeline);
    });
    vk.DestroyShaderModule(device, *frag, nullptr);
    vk.DestroyShaderModule(device, *vert, nullptr);
    BIWA_RETURN_IF_ERROR(VkCheck(result, "vkCreateGraphicsPipelines"));
    return pipeline;
}

void VulkanFrame::Impl::RecordDraws(const FrameAttachment& target, const FrameAttachment& second,
                     const VkRenderingAttachmentInfo* depth,
                                    const std::optional<FrameClearColor>& clear,
                                    std::span<const FrameDraw> draws, std::span<const PreparedDraw> draw_pipelines,
                                    std::size_t first_draw, bool undefined) const {
    std::array<VkRenderingAttachmentInfo, 2> attachments{};
    auto& attachment = attachments[0];
    attachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    attachment.imageView = target.view;
    attachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    attachment.loadOp = clear ? VK_ATTACHMENT_LOAD_OP_CLEAR :
                        undefined ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_LOAD;
    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    if (clear) {
        std::ranges::copy(*clear, attachment.clearValue.color.float32);
    }
    if (second.view) {
        // Slot one clears are recorded separately, so preserve prior writes.
        attachments[1] = attachment;
        attachments[1].imageView = second.view;
        attachments[1].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    }
    VkRenderingInfo render{};
    render.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    render.renderArea.extent = target.extent;
    render.layerCount = 1;
    render.colorAttachmentCount = second.view ? 2 : target.view ? 1 : 0;
    render.pColorAttachments = attachments.data();
    render.pDepthAttachment = depth;
    render.pStencilAttachment = depth;
    ++render_stats.passes;
    vk.CmdBeginRendering(commands, &render);

    for (std::size_t i = 0; i < draws.size(); ++i) {
        const auto& draw = draws[i];
        const auto& raster = draw.raster;
        vk.CmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, draw_pipelines[i].pipeline);
        const auto viewport = DrawViewport(raster, target.extent);
        const auto scissor = DrawScissor(raster, target.extent);
        vk.CmdSetViewport(commands, 0, 1, &viewport);
        vk.CmdSetScissor(commands, 0, 1, &scissor);
        vk.CmdSetBlendConstants(commands, draw.blend_constants.data());
        vk.CmdSetCullMode(commands, raster.cull_face);
        vk.CmdSetFrontFace(commands, raster.counter_clockwise ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE);
        vk.CmdSetPrimitiveTopology(commands, kTriangleTopologies[raster.primitive - 4]);
        vk.CmdSetRasterizerDiscardEnable(commands, raster.rasterizer_discard);
        vk.CmdSetDepthTestEnable(commands, raster.depth_test);
        const auto bias = raster.depth_bias.value_or(FrameDepthBias{});
        vk.CmdSetDepthBiasEnable(commands, raster.depth_bias.has_value());
        vk.CmdSetDepthBias(commands, bias.units, bias.clamp, bias.factor);
        vk.CmdSetDepthWriteEnable(commands, raster.depth_test && raster.depth_write);
        vk.CmdSetDepthCompareOp(commands, static_cast<VkCompareOp>(raster.depth_compare - 1));
        vk.CmdSetStencilTestEnable(commands, raster.stencil_test);
        for (std::uint32_t face = 0; face < raster.stencil.size(); ++face) {
            const auto stencil = raster.stencil[face];
            const VkStencilFaceFlags flags = 1u << face;
            const auto& values = raster.stencil_values[face];
            vk.CmdSetStencilCompareMask(commands, flags, values.compare_mask);
            vk.CmdSetStencilWriteMask(commands, flags, values.write_mask);
            vk.CmdSetStencilReference(commands, flags, values.reference);
            vk.CmdSetStencilOp(commands, flags, static_cast<VkStencilOp>(((stencil >> 4) & 15) - 1),
                               static_cast<VkStencilOp>(((stencil >> 12) & 15) - 1),
                               static_cast<VkStencilOp>(((stencil >> 8) & 15) - 1),
                               static_cast<VkCompareOp>((stencil & 15) - 1));
        }
        if (draw_pipelines[i].textures) {
            vk.CmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, draw_pipelines[i].layout, 1, 1,
                                     &draw_pipelines[i].textures, 0, nullptr);
        }
        if (ReadsUniforms(draw)) {
            const auto draw_index = first_draw + i;
            const auto offset = (draw_index * kShaderStages.size()) * driver_stride;
            std::array<std::uint32_t, kDriverBindings> offsets{static_cast<std::uint32_t>(offset),
                                                              static_cast<std::uint32_t>(offset + driver_stride)};
            std::ranges::copy(indexed_offsets[draw_index], offsets.begin() + kShaderStages.size());
            vk.CmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, draw_pipelines[i].layout,
                                     0, 1, &driver_set, offsets.size(), offsets.data());
        }
        for (unsigned slot = 0; slot < draw.layout.bindings.size(); ++slot) {
            if (!draw.layout.bindings[slot].end) continue;
            const VkDeviceSize offset = draw.vertex_offsets[slot];
            vk.CmdBindVertexBuffers(commands, slot, 1, &vertex_buffer.buffer, &offset);
        }
        if (draw.indices) {
            const auto& indices = *draw.indices;
            const auto type = indices.index_size == 2 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
            vk.CmdBindIndexBuffer(commands, vertex_buffer.buffer, indices.offset, type);
            vk.CmdDrawIndexed(commands, indices.count, draw.instance_count, 0, indices.base_vertex, draw.base_instance);
        } else {
            vk.CmdDraw(commands, draw.vertex_count, draw.instance_count, 0, draw.base_instance);
        }
    }
    vk.CmdEndRendering(commands);
}

VkRenderingAttachmentInfo VulkanFrame::Impl::UseDepth(const FrameAttachment& target, VkPipelineStageFlags sampling) {
    auto& image = *target.image;
    const auto load = image.layout == VK_IMAGE_LAYOUT_UNDEFINED ? VK_ATTACHMENT_LOAD_OP_DONT_CARE :
                                                                VK_ATTACHMENT_LOAD_OP_LOAD;
    const auto layout = sampling ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                                 : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    UseImage(image, layout, sampling | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
             VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                 (sampling ? VK_ACCESS_SHADER_READ_BIT : VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT));
    VkRenderingAttachmentInfo attachment{};
    attachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    attachment.imageView = target.view;
    attachment.imageLayout = image.layout;
    attachment.loadOp = load;
    // NONE guarantees no store access races the shader reads.
    attachment.storeOp = sampling ? VK_ATTACHMENT_STORE_OP_NONE : VK_ATTACHMENT_STORE_OP_STORE;
    return attachment;
}

void VulkanFrame::Impl::ClearDepth(const FrameAttachment& target, const FrameDepthClear& clear) {
    FrameRasterState state{.scissor = clear.scissor};
    const auto scissor = DrawScissor(state, target.extent);
    if (scissor.extent.width == 0 || scissor.extent.height == 0) {
        return;
    }
    const auto attachment = UseDepth(target);
    VkRenderingInfo render{};
    render.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    render.renderArea.extent = target.extent;
    render.layerCount = 1;
    render.pDepthAttachment = &attachment;
    render.pStencilAttachment = &attachment;
    ++render_stats.passes;
    vk.CmdBeginRendering(commands, &render);
    VkClearAttachment value{};
    value.aspectMask = (clear.depth ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) |
                       (clear.stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
    value.clearValue.depthStencil = {clear.depth.value_or(1.f), clear.stencil.value_or(0)};
    VkClearRect rect{scissor, 0, 1};
    vk.CmdClearAttachments(commands, 1, &value, 1, &rect);
    vk.CmdEndRendering(commands);
}

void VulkanFrame::Impl::Transition(VkImage target, VkImageLayout before, VkImageLayout after,
                                   VkPipelineStageFlags before_stage, VkPipelineStageFlags after_stage,
                                   VkAccessFlags before_access, VkAccessFlags after_access, VkImageAspectFlags aspect,
                                   std::uint32_t levels, std::uint32_t layers) const {
    VkImageMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.srcAccessMask = before_access;
    barrier.dstAccessMask = after_access;
    barrier.oldLayout = before;
    barrier.newLayout = after;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = target;
    barrier.subresourceRange = {aspect, 0, levels, 0, layers};
    ++render_stats.barriers;
    vk.CmdPipelineBarrier(commands, before_stage, after_stage, 0, 0, nullptr, 0, nullptr, 1, &barrier);
}

void VulkanFrame::Impl::UseImage(ImageAllocation& target, VkImageLayout layout, VkPipelineStageFlags stage,
                                 VkAccessFlags access, bool guest_upload) {
    constexpr auto writes = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                            VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                            VK_ACCESS_MEMORY_WRITE_BIT;
    // Repeated reads in the same layout are already visible within the
    // previous destination scope. Retain its full scope for the next writer.
    if (!(access & writes) && !(target.access & writes) && target.layout == layout &&
        !(stage & ~target.stage) && !(access & ~target.access)) {
        ++render_stats.reused_reads;
        return;
    }
    if (!guest_upload && (access & writes)) ForgetUploads(target);
    Transition(target.image, target.layout, layout, target.stage, stage, target.access, access,
               target.aspect, target.levels, target.layers);
    target.layout = layout;
    target.stage = stage;
    target.access = access;
}

Status VulkanFrame::Impl::BeginCommands() {
    BIWA_RETURN_IF_ERROR(VkCheck(vk.ResetCommandPool(device, pool, 0), "vkResetCommandPool"));
    VkCommandBufferBeginInfo begin{};
    begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    BIWA_RETURN_IF_ERROR(VkCheck(vk.BeginCommandBuffer(commands, &begin), "vkBeginCommandBuffer"));
    return {};
}

Status VulkanFrame::Impl::EndAndSubmit() {
    BIWA_RETURN_IF_ERROR(VkCheck(vk.EndCommandBuffer(commands), "vkEndCommandBuffer"));
    return Submit();
}

void VulkanFrame::Impl::CopyVertices(std::size_t vertex_bytes) const {
    const VkBufferCopy copy{0, 0, vertex_bytes};
    vk.CmdCopyBuffer(commands, vertex_upload.buffer, vertex_buffer.buffer, 1, &copy);
    VkBufferMemoryBarrier ready{};
    ready.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    ready.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    ready.dstAccessMask = VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_INDEX_READ_BIT;
    ready.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    ready.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    ready.buffer = vertex_buffer.buffer;
    ready.size = copy.size;
    ++render_stats.barriers;
    vk.CmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_VERTEX_INPUT_BIT,
                          0, 0, nullptr, 1, &ready, 0, nullptr);
}

Status VulkanFrame::Impl::PrepareBlitSource(const ImageAllocation& image, VkFormat format) {
    if (format == image.format) return {};
    BIWA_RETURN_IF_ERROR(PrepareOutput(encoded_image, {image.extent.width, image.extent.height}, format));
    if (!(encoded_image.features & VK_FORMAT_FEATURE_BLIT_SRC_BIT)) {
        return Fail(Errc::kUnsupported, "display format cannot be used as a blit source");
    }
    return {};
}

void VulkanFrame::Impl::RecordBlit(const ImageAllocation& source, VkFormat format, VkExtent2D extent,
                                   VkImage present_image) {
    if (format != source.format) {
        // A same-size copy preserves encoded bytes. Blit between matching
        // transfer functions to avoid an extra sRGB encode or decode.
        UseImage(encoded_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
                 VK_ACCESS_TRANSFER_WRITE_BIT);
        const VkImageSubresourceLayers layer{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        const VkImageCopy copy{layer, {}, layer, {}, {source.extent.width, source.extent.height, 1}};
        vk.CmdCopyImage(commands, source.image, source.layout, encoded_image.image, encoded_image.layout, 1, &copy);
        UseImage(encoded_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
                 VK_ACCESS_TRANSFER_READ_BIT);
    }
    const auto& image = format == source.format ? source : encoded_image;
    const auto [x, y, w, h] = FitDisplay(extent.width, extent.height);
    if (w != int(extent.width) || h != int(extent.height)) {
        const VkClearColorValue black{{0.f, 0.f, 0.f, 1.f}};
        vk.CmdClearColorImage(commands, present_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &kColorRange);
        Transition(present_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                   VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    }
    VkImageBlit blit{};
    blit.srcSubresource = blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.srcOffsets[1] = {static_cast<std::int32_t>(image.extent.width),
                          static_cast<std::int32_t>(image.extent.height), 1};
    blit.dstOffsets[0] = {x, y, 0};
    blit.dstOffsets[1] = {x + w, y + h, 1};
    vk.CmdBlitImage(commands, image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, present_image,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
                    image.features & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
}

Status VulkanFrame::Impl::PrepareReadback(VkExtent2D extent) {
    constexpr auto sample_bytes = 2 * sizeof(Rgba8);
    const auto pixels = std::uint64_t{extent.width} * extent.height;
    if (!dump_frames.empty() && pixels > (std::numeric_limits<std::size_t>::max() - sample_bytes) / sizeof(Rgba8)) {
        return Fail(Errc::kInvalidArgument, "frame dump size overflows");
    }
    const auto size = sample_bytes + (dump_frames.empty() ? 0 : pixels * sizeof(Rgba8));
    return EnsureReadback(size);
}

Status VulkanFrame::Impl::EnsureReadback(VkDeviceSize size) {
    if (readback.size >= size) {
        return {};
    }
    ReleaseBuffer(readback);
    return CreateBuffer(readback, size, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
}

void VulkanFrame::Impl::RecordReadback(const ImageAllocation& image) const {
    VkBufferImageCopy copies[3]{};
    copies[0].imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copies[0].imageOffset = {static_cast<std::int32_t>(image.extent.width / 2),
                             static_cast<std::int32_t>(image.extent.height / 2), 0};
    copies[0].imageExtent = {1, 1, 1};
    copies[1] = copies[0];
    copies[1].bufferOffset = sizeof(Rgba8);
    copies[1].imageOffset = {0, 0, 0};
    copies[2].imageSubresource = copies[0].imageSubresource;
    copies[2].bufferOffset = 2 * sizeof(Rgba8);
    copies[2].imageExtent = {image.extent.width, image.extent.height, 1};
    CopyToReadback(image, std::span(copies).first(dump_frames.empty() ? 2 : 3));
}

void VulkanFrame::Impl::CopyToReadback(const ImageAllocation& image, std::span<const VkBufferImageCopy> copies) const {
    vk.CmdCopyImageToBuffer(commands, image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback.buffer,
                           static_cast<std::uint32_t>(copies.size()), copies.data());
    VkBufferMemoryBarrier host{};
    host.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    host.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    host.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    host.buffer = readback.buffer;
    host.size = VK_WHOLE_SIZE;
    ++render_stats.barriers;
    vk.CmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0,
                          0, nullptr, 1, &host, 0, nullptr);
}

Status VulkanFrame::Impl::Submit() {
    BIWA_RETURN_IF_ERROR(VkCheck(vk.ResetFences(device, 1, &fence), "vkResetFences"));
    VkSubmitInfo submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &commands;
    BIWA_RETURN_IF_ERROR(VkCheck(vk.QueueSubmit(queue, 1, &submit, fence), "vkQueueSubmit"));
    return VkCheck(vk.WaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX), "wait for the Vulkan frame");
}

Result<const void*> VulkanFrame::Impl::MapReadback() {
    void* mapped = nullptr;
    BIWA_RETURN_IF_ERROR(
        VkCheck(vk.MapMemory(device, readback.memory, 0, VK_WHOLE_SIZE, 0, &mapped), "vkMapMemory"));
    if (!readback.coherent) {
        VkMappedMemoryRange range{};
        range.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
        range.memory = readback.memory;
        range.size = VK_WHOLE_SIZE;
        const auto invalidate = VkCheck(vk.InvalidateMappedMemoryRanges(device, 1, &range),
                                        "vkInvalidateMappedMemoryRanges");
        if (!invalidate) {
            vk.UnmapMemory(device, readback.memory);
            return std::unexpected(invalidate.error());
        }
    }
    return mapped;
}

Result<std::vector<std::byte>> VulkanFrame::Impl::ReadTexture(const FrameCopyRegion& source) {
    const auto it = images.find(source.texture);
    if (it == images.end() || !it->second.initialized || !source.color_format ||
        it->second.format != ColorFormat(*source.color_format) || CompressedBytes(it->second.format)) {
        return Fail(Errc::kInvalidArgument, "readback requires a rendered uncompressed color texture");
    }
    auto& image = it->second;
    const auto [w, h] = source.size;
    if (!w || !h || source.x >= image.extent.width || w > image.extent.width - source.x ||
        source.y >= image.extent.height || h > image.extent.height - source.y) {
        return Fail(Errc::kInvalidArgument, "texture readback region exceeds the image");
    }
    std::vector<std::byte> bytes(std::size_t{w} * h * ColorTexelBytes(image.format));
    BIWA_RETURN_IF_ERROR(EnsureReadback(bytes.size()));
    BIWA_RETURN_IF_ERROR(BeginCommands());
    UseImage(image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageOffset = {static_cast<std::int32_t>(source.x), static_cast<std::int32_t>(source.y), 0};
    copy.imageExtent = {w, h, 1};
    CopyToReadback(image, std::span(&copy, 1));
    BIWA_RETURN_IF_ERROR(EndAndSubmit());
    auto mapped = MapReadback();
    if (!mapped) return std::unexpected(mapped.error());
    std::memcpy(bytes.data(), *mapped, bytes.size());
    vk.UnmapMemory(device, readback.memory);
    return bytes;
}

Result<FramePixels> VulkanFrame::Impl::ReadPixels(VkExtent2D extent) {
    auto mapping = MapReadback();
    if (!mapping) return std::unexpected(mapping.error());
    const auto* mapped = *mapping;
    FramePixels pixels{};
    static_assert(sizeof(pixels) == 2 * sizeof(Rgba8));
    std::memcpy(&pixels, mapped, sizeof(pixels));
    Status dumped;
    if (!dump_frames.empty()) {
        const auto* frame = static_cast<const Rgba8*>(mapped) + 2;
        // Unmap before propagating a file error or an exception.
        try {
            dumped = DumpFrame(extent, {frame, std::size_t{extent.width} * extent.height});
        } catch (...) {
            vk.UnmapMemory(device, readback.memory);
            throw;
        }
    }
    vk.UnmapMemory(device, readback.memory);
    BIWA_RETURN_IF_ERROR(dumped);
    return pixels;
}

Status VulkanFrame::Impl::DumpFrame(VkExtent2D extent, std::span<const Rgba8> pixels) {
    ++frame_number;
    if (std::ranges::none_of(pixels, [](const auto& p) { return p[0] || p[1] || p[2]; })) {
        previous_dump.clear();
        return {};
    }
    const auto header = std::format("P6\n{} {}\n255\n", extent.width, extent.height);
    dump_payload.resize(header.size() + pixels.size() * 3);
    std::memcpy(dump_payload.data(), header.data(), header.size());
    auto* out = dump_payload.data() + header.size();
    for (const auto& pixel : pixels) {
        std::memcpy(out, pixel.data(), 3);
        out += 3;
    }
    if (dump_payload == previous_dump) {
        return {};
    }
    const auto path = dump_frames / std::format("frame-{:08}.ppm", frame_number);
    BIWA_RETURN_IF_ERROR(WriteFileAtomic(path, dump_payload));
    dump_payload.swap(previous_dump);
    return {};
}

#ifdef _WIN32
void VulkanFrame::Impl::DestroyDisplay(Display& display) {
    if (display.swapchain) {
        vk.DestroySwapchainKHR(device, display.swapchain, nullptr);
    }
    if (display.surface) {
        vk.DestroySurfaceKHR(instance, display.surface, nullptr);
    }
}

Status VulkanFrame::Impl::CreateSurface(Display& display) {
    display.close = close;
    display.fastmem = fastmem;
    const HINSTANCE module = GetModuleHandleW(nullptr);
    BIWA_RETURN_IF_ERROR(display.Start(module));
    VkWin32SurfaceCreateInfoKHR info{};
    info.sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR;
    info.hinstance = module;
    info.hwnd = display.window;
    return VkCheck(vk.CreateWin32SurfaceKHR(instance, &info, nullptr, &display.surface), "vkCreateWin32SurfaceKHR");
}

Status VulkanFrame::Impl::CreateSwapchain(Display& display, VkFormat backing, std::uint32_t count) {
    VkBool32 supported = VK_FALSE;
    BIWA_RETURN_IF_ERROR(VkCheck(vk.GetPhysicalDeviceSurfaceSupportKHR(choice.device, choice.family, display.surface,
                                                                    &supported),
                                 "vkGetPhysicalDeviceSurfaceSupportKHR"));
    VkFormatProperties source{};
    vk.GetPhysicalDeviceFormatProperties(choice.device, backing, &source);
    if (!supported || !(source.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT)) {
        return Fail(Errc::kUnsupported, "the Vulkan device cannot present this frame target");
    }
    const auto formats = List<VkSurfaceFormatKHR>(
        [&](auto* size, auto* data) { return vk.GetPhysicalDeviceSurfaceFormatsKHR(choice.device, display.surface, size, data); },
        "vkGetPhysicalDeviceSurfaceFormatsKHR");
    if (!formats) {
        return std::unexpected(formats.error());
    }
    std::array preferred{VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM,
                                   VK_FORMAT_B8G8R8A8_SRGB, VK_FORMAT_R8G8B8A8_SRGB};
    if (backing == VK_FORMAT_R8G8B8A8_SRGB) std::rotate(preferred.begin(), preferred.begin() + 2, preferred.end());
    std::optional<VkSurfaceFormatKHR> selected;
    for (const auto format : preferred) {
        const auto it = std::ranges::find_if(*formats, [&](const VkSurfaceFormatKHR& candidate) {
            if (candidate.colorSpace != VK_COLOR_SPACE_SRGB_NONLINEAR_KHR || candidate.format != format) {
                return false;
            }
            VkFormatProperties properties{};
            vk.GetPhysicalDeviceFormatProperties(choice.device, format, &properties);
            return (properties.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT) != 0;
        });
        if (it != formats->end()) {
            selected = *it;
            break;
        }
    }
    if (!selected) {
        return Fail(Errc::kUnsupported, "the Win32 surface has no supported RGBA or BGRA format");
    }

    // The presented bytes are already encoded. Pair like transfer functions
    // on both sides of the blit, including on UNORM-only desktop surfaces.
    display.blit_source = (selected->format == VK_FORMAT_B8G8R8A8_SRGB || selected->format == VK_FORMAT_R8G8B8A8_SRGB)
                              ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
    VkSurfaceCapabilitiesKHR caps{};
    BIWA_RETURN_IF_ERROR(VkCheck(vk.GetPhysicalDeviceSurfaceCapabilitiesKHR(choice.device, display.surface, &caps),
                                 "vkGetPhysicalDeviceSurfaceCapabilitiesKHR"));
    if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        return Fail(Errc::kUnsupported, "the Win32 surface does not support copying to the swapchain");
    }
    VkExtent2D extent = caps.currentExtent;
    if (extent.width == UINT32_MAX) {
        RECT client{};
        if (!GetClientRect(display.window, &client)) {
            return Failf(Errc::kIo, "GetClientRect failed (Win32 error {})", GetLastError());
        }
        if (client.right <= client.left || client.bottom <= client.top) return {};
        extent.width = std::clamp(static_cast<std::uint32_t>(std::max<LONG>(0, client.right - client.left)),
                                  caps.minImageExtent.width, caps.maxImageExtent.width);
        extent.height = std::clamp(static_cast<std::uint32_t>(std::max<LONG>(0, client.bottom - client.top)),
                                   caps.minImageExtent.height, caps.maxImageExtent.height);
    }
    if (extent.width == 0 || extent.height == 0) {
        return {};  // Retry once the surface is drawable again.
    }
    constexpr std::array alpha_modes{VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
                                     VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
                                     VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR, VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR};
    const auto alpha = std::ranges::find_if(alpha_modes, [&](auto mode) { return caps.supportedCompositeAlpha & mode; });
    if (alpha == alpha_modes.end()) {
        return Fail(Errc::kUnsupported, "the Win32 surface has no supported composite alpha mode");
    }

    VkSwapchainCreateInfoKHR info{};
    info.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    info.surface = display.surface;
    info.minImageCount = std::max({caps.minImageCount, count, 2u});
    if (caps.maxImageCount != 0) {
        info.minImageCount = std::min(info.minImageCount, caps.maxImageCount);
    }
    info.imageFormat = selected->format;
    info.imageColorSpace = selected->colorSpace;
    info.imageExtent = extent;
    info.imageArrayLayers = 1;
    info.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    info.preTransform = caps.currentTransform;
    info.compositeAlpha = *alpha;
    info.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    if (!display.pacer.interval) {
        const auto modes = List<VkPresentModeKHR>([&](auto* size, auto* data) {
            return vk.GetPhysicalDeviceSurfacePresentModesKHR(choice.device, display.surface, size, data);
        }, "vkGetPhysicalDeviceSurfacePresentModesKHR");
        if (!modes) return std::unexpected(modes.error());
        for (auto mode : {VK_PRESENT_MODE_IMMEDIATE_KHR, VK_PRESENT_MODE_MAILBOX_KHR}) {
            if (std::ranges::find(*modes, mode) != modes->end()) {
                info.presentMode = mode;
                break;
            }
        }
    }
    info.clipped = VK_TRUE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    const auto created = vk.CreateSwapchainKHR(device, &info, nullptr, &swapchain);
    if (created == VK_ERROR_OUT_OF_DATE_KHR) return {};
    BIWA_RETURN_IF_ERROR(VkCheck(created, "vkCreateSwapchainKHR"));
    display.swapchain = swapchain;
    auto images = List<VkImage>(
        [&](auto* size, auto* data) { return vk.GetSwapchainImagesKHR(device, display.swapchain, size, data); },
        "vkGetSwapchainImagesKHR");
    if (!images) {
        return std::unexpected(std::move(images).error());
    }
    if (images->empty()) {
        return Fail(Errc::kIo, "vkGetSwapchainImagesKHR returned no images");
    }
    display.images = std::move(*images);
    display.extent = extent;
    return {};
}

Result<std::optional<std::uint32_t>> VulkanFrame::Impl::Acquire(Display& display) {
    std::uint32_t index = 0;
    BIWA_RETURN_IF_ERROR(VkCheck(vk.ResetFences(device, 1, &fence), "vkResetFences"));
    const auto result = vk.AcquireNextImageKHR(device, display.swapchain, UINT64_C(100'000'000),
                                               VK_NULL_HANDLE, fence, &index);
    if (result == VK_ERROR_OUT_OF_DATE_KHR) {
        display.outdated = true;
        return std::nullopt;  // No image acquired, so the fence will not signal.
    }
    if (result == VK_TIMEOUT || result == VK_NOT_READY) return std::nullopt;
    if (result == VK_SUBOPTIMAL_KHR) {
        display.outdated = true;  // Consume the acquired image before retiring the swapchain.
    } else {
        BIWA_RETURN_IF_ERROR(VkCheck(result, "vkAcquireNextImageKHR"));
    }
    BIWA_RETURN_IF_ERROR(VkCheck(vk.WaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX),
                                 "wait for swapchain image acquisition"));
    return index;
}

Status VulkanFrame::Impl::Present(Display& display, std::uint32_t index) {
    VkPresentInfoKHR present{};
    present.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    present.swapchainCount = 1;
    present.pSwapchains = &display.swapchain;
    present.pImageIndices = &index;
    const auto result = vk.QueuePresentKHR(queue, &present);
    if (result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR) ++display.presented;
    if (result == VK_ERROR_OUT_OF_DATE_KHR) {
        display.outdated = true;
        return {};
    }
    if (result == VK_SUBOPTIMAL_KHR) {
        display.outdated = true;
        return {};
    }
    return VkCheck(result, "vkQueuePresentKHR");
}
#endif

VulkanFrame::VulkanFrame(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
VulkanFrame::VulkanFrame(VulkanFrame&&) noexcept = default;
VulkanFrame& VulkanFrame::operator=(VulkanFrame&&) noexcept = default;
VulkanFrame::~VulkanFrame() = default;

Result<VulkanFrame> VulkanFrame::Create(FrameMode mode, FrameExtent extent, FramePipeline pipeline,
                                        std::uint32_t preferred_images, FrameColorFormat format, std::filesystem::path dump_frames) {
    if (extent.width == 0 || extent.height == 0) {
        return Fail(Errc::kInvalidArgument, "a Vulkan frame must have a nonzero extent");
    }
    auto impl = std::make_unique<Impl>(mode, extent, pipeline, preferred_images, format, std::move(dump_frames));
    BIWA_RETURN_IF_ERROR(impl->Initialize());
    return VulkanFrame(std::move(impl));
}

Status VulkanFrame::Impl::ValidateDraws(FrameExtent extent, bool has_depth, std::span<const std::byte> vertices,
                                         std::span<const FrameDraw> draws) const {
    for (const auto& draw : draws) {
        const bool programmable = draw.shaders[0] != nullptr;
        const auto& raster = draw.raster;
        const auto viewport = DrawViewport(raster, {extent.width, extent.height});
        if (raster.depth_clamp && !depth_clamp_supported) {
            return Fail(Errc::kUnsupported, "Vulkan device does not support depth clamp");
        }
        if (raster.depth_bias) {
            const auto bias = *raster.depth_bias;
            if (!std::isfinite(bias.factor) || !std::isfinite(bias.units) || !std::isfinite(bias.clamp) ||
                (bias.clamp != 0.f && !bias_clamp_supported)) {
                return Fail(Errc::kUnsupported, "invalid depth bias or unavailable Vulkan depth bias clamp");
            }
        }
        if (raster.cull_face > 3 || raster.primitive < 4 || raster.primitive > 6 ||
            raster.depth_compare < 1 || raster.depth_compare > 8 || (!has_depth && (raster.depth_test || raster.stencil_test)) ||
            !std::ranges::all_of(raster.depth_range, [](float z) { return z >= 0.f && z <= 1.f; }) ||
            !std::isfinite(viewport.x) || !std::isfinite(viewport.y) ||
            !std::isfinite(viewport.width) || !std::isfinite(viewport.height) ||
            viewport.width <= 0 || viewport.height <= 0 || viewport.width > limits.maxViewportDimensions[0] ||
            viewport.height > limits.maxViewportDimensions[1] ||
            viewport.x < limits.viewportBoundsRange[0] || viewport.x + viewport.width > limits.viewportBoundsRange[1] ||
            viewport.y < limits.viewportBoundsRange[0] || viewport.y + viewport.height > limits.viewportBoundsRange[1]) {
            return Fail(Errc::kInvalidArgument, "invalid raster state for the Vulkan color target");
        }
        for (auto stencil : raster.stencil) {
            for (unsigned shift = 0; shift < 16; shift += 4) {
                const auto operation = (stencil >> shift) & 15;
                if (operation < 1 || operation > 8) {
                    return Fail(Errc::kInvalidArgument, "invalid Vulkan stencil state");
                }
            }
        }
        for (const auto& color : {draw.color, draw.second_color}) {
            if (color.write_mask > 15 ||
                (color.blend_enable &&
                 (!std::ranges::all_of(color.factors, IsSupportedBlendFactor) ||
                  !std::ranges::all_of(color.equations, [](auto op) { return op >= 1 && op <= 5; })))) {
                return Fail(Errc::kInvalidArgument, "invalid Vulkan blend state");
            }
        }
        if (draw.indices) {
            const auto& indices = *draw.indices;
            if ((indices.index_size != 2 && indices.index_size != 4) || indices.count == 0 ||
                indices.offset % indices.index_size || indices.offset > vertices.size() ||
                indices.count > (vertices.size() - indices.offset) / indices.index_size) {
                return Fail(Errc::kInvalidArgument, "invalid Vulkan index upload range");
            }
        }
        if (programmable != (draw.shaders[1] != nullptr) ||
            (programmable && (draw.shaders[0]->stage != ShaderStage::kVertex ||
                              draw.shaders[1]->stage != ShaderStage::kFragment)) ||
            !draw.vertex_count || !draw.instance_count || vertices.size() % 4) {
            return Fail(Errc::kInvalidArgument, "invalid Vulkan shaders or vertex count");
        }
        if (programmable && draw.shaders[0]->clip_distance && !clip_distance_supported) {
            return Fail(Errc::kUnsupported, "device lacks shaderClipDistance for Maxwell clip output");
        }
        if (!programmable && (draw.layout.bindings[0].end != sizeof(DrawVertex) ||
                              draw.layout.bindings[0].stride != sizeof(DrawVertex) || draw.layout.bindings[0].divisor)) {
            return Fail(Errc::kInvalidArgument, "invalid built-in vertex layout");
        }
        for (unsigned slot = 0; slot < draw.layout.bindings.size(); ++slot) {
            const auto binding = draw.layout.bindings[slot];
            if (!binding.end) continue;
            const auto offset = draw.vertex_offsets[slot];
            if (slot >= limits.maxVertexInputBindings || binding.divisor > 1 ||
                binding.stride > limits.maxVertexInputBindingStride || offset % 4 || offset > vertices.size() ||
                binding.Size(draw.vertex_count, draw.base_instance, draw.instance_count) > vertices.size() - offset) {
                return Failf(Errc::kInvalidArgument, "invalid Vulkan vertex binding {}", slot);
            }
        }
        for (unsigned i = 0; programmable && i < draw.layout.attributes.size(); ++i) {
            const auto type = draw.shaders[0]->inputs[i];
            if (type == VertexClass::kDisabled) continue;
            const auto& a = draw.layout.attributes[i];
            if (type != a.Class() || a.stream >= draw.layout.bindings.size() ||
                i >= limits.maxVertexInputAttributes || a.offset > limits.maxVertexInputAttributeOffset ||
                a.offset + a.Bytes() > draw.layout.bindings[a.stream].end || a.offset % a.Alignment() ||
                draw.layout.bindings[a.stream].stride % a.Alignment()) {
                return Failf(Errc::kInvalidArgument, "incompatible Vulkan vertex location {}", i);
            }
            VkFormatProperties features{};
            vk.GetPhysicalDeviceFormatProperties(choice.device, VertexFormat(a.format), &features);
            if (!(features.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT)) {
                return Failf(Errc::kUnsupported, "device cannot fetch vertex format {:#x} at location {}", a.format, i);
            }
        }
        for (std::size_t i = 0; i < draw.shaders.size(); ++i) {
            const auto expected = draw.shaders[i] ? draw.shaders[i]->uniform_words.size() : 0;
            const auto banks = draw.shaders[i] ? draw.shaders[i]->indexed_uniform_slots.size() : 0;
            if (draw.uniform_words[i].size() != expected || banks > kGraphicsIndexedBanks) {
                return Fail(Errc::kInvalidArgument, "draw uniforms do not match the shader's reflected bindings");
            }
            for (unsigned bank = 0; bank < kGraphicsIndexedBanks; ++bank) {
                const auto bytes = draw.indexed_uniforms[bank * kShaderStages.size() + i].size();
                if (bytes > kMaxwellUniformBytes || (bytes && bank >= banks)) {
                    return Fail(Errc::kInvalidArgument, "indexed draw uniforms do not match the shader's bindings");
                }
            }
        }
        if (programmable) {
            BIWA_RETURN_IF_ERROR(ValidateMaxwellVaryings(*draw.shaders[0], *draw.shaders[1]));
        }
    }
    return {};
}

struct VulkanFrame::Impl::BlitBatch {
    explicit BlitBatch(Impl& owner, std::span<const FrameCommand> work) : owner(owner), work(work) {}
    ~BlitBatch() {
        if (pool) {
            owner.vk.DestroyDescriptorPool(owner.device, pool, nullptr);
        }
    }

    Result<VkDescriptorSet> Allocate() {
        if (!pool) {
            const auto copies = std::ranges::count_if(work, [](const FrameCommand& command) {
                return std::holds_alternative<FrameCopy>(command);
            });
            if (static_cast<std::uint64_t>(copies) > UINT32_MAX) {
                return Fail(Errc::kInvalidArgument, "too many copies in a Vulkan submission");
            }
            const auto count = static_cast<std::uint32_t>(copies);
            const VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, count};
            const VkDescriptorPoolCreateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, count, 1, &size};
            BIWA_RETURN_IF_ERROR(VkCheck(owner.vk.CreateDescriptorPool(owner.device, &info, nullptr, &pool),
                                        "create shader blit descriptor pool"));
        }
        const VkDescriptorSetAllocateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr,
                                               pool, 1, &owner.blit_descriptor_layout};
        VkDescriptorSet set = VK_NULL_HANDLE;
        BIWA_RETURN_IF_ERROR(VkCheck(owner.vk.AllocateDescriptorSets(owner.device, &info, &set),
                                    "allocate shader blit descriptor"));
        return set;
    }

    Impl& owner;
    std::span<const FrameCommand> work;
    VkDescriptorPool pool = VK_NULL_HANDLE;
};

Status VulkanFrame::Impl::CreateBlitLayout() {
    if (blit_pipeline_layout) {
        return {};
    }
    const VkDescriptorSetLayoutBinding sampler{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
                                               VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    const VkDescriptorSetLayoutCreateInfo descriptors{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0,
                                                       1, &sampler};
    BIWA_RETURN_IF_ERROR(VkCheck(vk.CreateDescriptorSetLayout(device, &descriptors, nullptr, &blit_descriptor_layout),
                                "create shader blit descriptor layout"));
    const VkPushConstantRange constants{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(BlitConstants)};
    const VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0,
                                            1, &blit_descriptor_layout, 1, &constants};
    return VkCheck(vk.CreatePipelineLayout(device, &layout, nullptr, &blit_pipeline_layout), "create shader blit layout");
}

Result<VkPipeline> VulkanFrame::Impl::BlitPipeline(VkFormat format) {
    if (const auto cached = blit_pipelines.find(format); cached != blit_pipelines.end()) {
        return cached->second;
    }
    BIWA_RETURN_IF_ERROR(CreateBlitLayout());
    auto vertex = Shader(kBlitVertex);
    if (!vertex) {
        return std::unexpected(vertex.error());
    }
    auto fragment = Shader(kBlitFragment);
    if (!fragment) {
        vk.DestroyShaderModule(device, *vertex, nullptr);
        return std::unexpected(fragment.error());
    }
    const std::array stages{
        VkPipelineShaderStageCreateInfo{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
                                       VK_SHADER_STAGE_VERTEX_BIT, *vertex, "main", nullptr},
        VkPipelineShaderStageCreateInfo{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
                                       VK_SHADER_STAGE_FRAGMENT_BIT, *fragment, "main", nullptr},
    };
    const VkPipelineVertexInputStateCreateInfo input{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    const VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                          nullptr, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_FALSE};
    VkPipelineViewportStateCreateInfo viewport{};
    viewport.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    viewport.viewportCount = viewport.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo raster{};
    raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.lineWidth = 1.0f;
    const VkPipelineMultisampleStateCreateInfo samples{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                                      nullptr, 0, VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState attachment{};
    attachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo blend{};
    blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    blend.attachmentCount = 1;
    blend.pAttachments = &attachment;
    constexpr std::array states{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    const VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, nullptr, 0,
                                                    static_cast<std::uint32_t>(states.size()), states.data()};
    VkPipelineRenderingCreateInfo rendering{};
    rendering.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachmentFormats = &format;
    VkGraphicsPipelineCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    info.pNext = &rendering;
    info.stageCount = stages.size();
    info.pStages = stages.data();
    info.pVertexInputState = &input;
    info.pInputAssemblyState = &assembly;
    info.pViewportState = &viewport;
    info.pRasterizationState = &raster;
    info.pMultisampleState = &samples;
    info.pColorBlendState = &blend;
    info.pDynamicState = &dynamic;
    info.layout = blit_pipeline_layout;
    VkPipeline pipeline = VK_NULL_HANDLE;
    auto created = VkCheck(TimePipeline([&] {
        return vk.CreateGraphicsPipelines(device, pipeline_cache, 1, &info, nullptr, &pipeline);
    }), "create shader blit pipeline");
    vk.DestroyShaderModule(device, *fragment, nullptr);
    vk.DestroyShaderModule(device, *vertex, nullptr);
    BIWA_RETURN_IF_ERROR(created);
    blit_pipelines.emplace(format, pipeline);
    return pipeline;
}

Result<VkSampler> VulkanFrame::Impl::BlitSampler(bool linear) {
    auto& sampler = blit_samplers[linear];
    if (!sampler) {
        VkSamplerCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        info.minFilter = info.magFilter = linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        info.addressModeU = info.addressModeV = info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        BIWA_RETURN_IF_ERROR(VkCheck(vk.CreateSampler(device, &info, nullptr, &sampler), "create shader blit sampler"));
    }
    return sampler;
}

Result<PreparedBlit> VulkanFrame::Impl::PrepareBlit(ImageAllocation& source, ImageAllocation& destination,
                                                    const FrameCopy& copy, BlitBatch& batch) {
    if (source.aspect != VK_IMAGE_ASPECT_COLOR_BIT || destination.aspect != VK_IMAGE_ASPECT_COLOR_BIT ||
        !(source.usage & VK_IMAGE_USAGE_SAMPLED_BIT) || !(destination.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) {
        return Failf(Errc::kUnsupported,
            "Vulkan device cannot blit with {} filtering from format {} ({}x{}, features {:#x}) "
            "to format {} ({}x{}, features {:#x}). Shader fallback requires a sampled color source and renderable color destination",
            copy.linear ? "linear" : "nearest", static_cast<int>(source.format),
            copy.source.size.width, copy.source.size.height, source.features,
            static_cast<int>(destination.format), copy.destination.size.width, copy.destination.size.height,
            destination.features);
    }
    const auto& target = copy.destination;
    if (target.extent.width > limits.maxFramebufferWidth || target.extent.height > limits.maxFramebufferHeight ||
        target.size.width > limits.maxViewportDimensions[0] || target.size.height > limits.maxViewportDimensions[1] ||
        static_cast<float>(target.x + target.size.width) > limits.viewportBoundsRange[1] ||
        static_cast<float>(target.y + target.size.height) > limits.viewportBoundsRange[1]) {
        return Fail(Errc::kUnsupported, "shader blit rectangle exceeds the device framebuffer or viewport limits");
    }
    const bool manual = copy.linear && !(source.features & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT);
    const auto pipeline = BlitPipeline(destination.format);
    if (!pipeline) {
        return std::unexpected(pipeline.error());
    }
    const auto sampling = BlitSampler(copy.linear && !manual);
    if (!sampling) {
        return std::unexpected(sampling.error());
    }
    const auto from = View(source, {source.format});
    if (!from) {
        return std::unexpected(from.error());
    }
    const auto to = View(destination, {destination.format});
    if (!to) {
        return std::unexpected(to.error());
    }
    const auto set = batch.Allocate();
    if (!set) {
        return std::unexpected(set.error());
    }
    const VkDescriptorImageInfo image{*sampling, *from, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, *set, 0, 0, 1,
                                     VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &image, nullptr, nullptr};
    vk.UpdateDescriptorSets(device, 1, &write, 0, nullptr);
    return PreparedBlit{&source, {&destination, *to, destination.extent}, *pipeline, *set, manual};
}

void VulkanFrame::Impl::RecordShaderBlit(const PreparedBlit& prepared, const FrameCopy& copy) {
    const auto& src = copy.source;
    const auto& dst = copy.destination;
    const bool full = dst.x == 0 && dst.y == 0 && dst.size == dst.extent;
    auto& source = *prepared.source;
    auto& destination = *prepared.destination.image;
    UseImage(source, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
             VK_ACCESS_SHADER_READ_BIT);
    UseImage(destination, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
             VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | (full ? 0 : VK_ACCESS_COLOR_ATTACHMENT_READ_BIT));

    VkRenderingAttachmentInfo color{};
    color.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    color.imageView = prepared.destination.view;
    color.imageLayout = destination.layout;
    color.loadOp = full ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_LOAD;
    color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo rendering{};
    rendering.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    rendering.renderArea.extent = destination.extent;
    rendering.layerCount = 1;
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachments = &color;
    ++render_stats.passes;
    vk.CmdBeginRendering(commands, &rendering);

    const VkViewport viewport{static_cast<float>(dst.x), static_cast<float>(dst.y),
                              static_cast<float>(dst.size.width), static_cast<float>(dst.size.height), 0.0f, 1.0f};
    const VkRect2D scissor{{static_cast<std::int32_t>(dst.x), static_cast<std::int32_t>(dst.y)},
                           {dst.size.width, dst.size.height}};
    vk.CmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, prepared.pipeline);
    vk.CmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, blit_pipeline_layout, 0, 1, &prepared.set, 0, nullptr);
    vk.CmdSetViewport(commands, 0, 1, &viewport);
    vk.CmdSetScissor(commands, 0, 1, &scissor);
    BlitConstants push{{static_cast<float>(src.x) / src.extent.width,
                        static_cast<float>(src.y) / src.extent.height,
                        static_cast<float>(src.x + src.size.width) / src.extent.width,
                        static_cast<float>(src.y + src.size.height) / src.extent.height}, prepared.manual_linear};
    if (copy.flip_x) {
        std::swap(push.uv_bounds[0], push.uv_bounds[2]);
    }
    if (copy.flip_y) {
        std::swap(push.uv_bounds[1], push.uv_bounds[3]);
    }
    vk.CmdPushConstants(commands, blit_pipeline_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push), &push);
    vk.CmdDraw(commands, 3, 1, 0, 0);
    vk.CmdEndRendering(commands);
}

Status VulkanFrame::Impl::DrawCommands(std::span<const FrameCommand> work, std::span<const std::byte> vertices,
                                     std::span<const FrameDraw> draws, std::vector<FrameBufferData>* writes) {
    struct PreparedPass {
        FrameAttachment target, second;
        std::optional<FrameAttachment> depth;
        std::vector<PreparedDraw> pipelines;
        bool preserve_contents;
        std::map<ImageAllocation*, VkPipelineStageFlags> sample_uses;
    };
    struct PreparedCopy {
        ImageAllocation* source;
        ImageAllocation* destination;
    };
    std::vector<std::variant<PreparedPass, PreparedCopy, PreparedBlit, FrameAttachment, FrameBarrier, PreparedDispatch>> prepared;
    prepared.reserve(work.size());
    std::set<ImageAllocation*> written;
    ComputeBatch compute(*this);
    BlitBatch blit(*this, work);
    DrawBatch graphics(*this);
    BIWA_RETURN_IF_ERROR(compute.Prepare(work, draws));
    BIWA_RETURN_IF_ERROR(graphics.Prepare(draws));
    if (!compute.dirty_ranges.empty() && !writes) {
        return Fail(Errc::kInvalidArgument, "compute storage writes require a readback destination");
    }
    for (const auto& command : work) {
        if (std::holds_alternative<FrameBarrier>(command)) {
            prepared.emplace_back(FrameBarrier{});
            continue;
        }
        if (const auto* dispatch = std::get_if<FrameDispatch>(&command)) {
            auto job = PrepareDispatch(*dispatch, compute, written);
            if (!job) {
                return std::unexpected(std::move(job.error()));
            }
            prepared.emplace_back(std::move(*job));
            continue;
        }
        if (const auto* copy = std::get_if<FrameCopy>(&command)) {
            const auto valid = [](const FrameCopyRegion& region) {
                return region.size.width && region.size.height &&
                       region.x <= region.extent.width && region.size.width <= region.extent.width - region.x &&
                       region.y <= region.extent.height && region.size.height <= region.extent.height - region.y;
            };
            if (copy->source.texture == copy->destination.texture || !valid(copy->source) || !valid(copy->destination)) {
                return Fail(Errc::kInvalidArgument, "invalid Vulkan texture copy region");
            }
            const auto from_format = copy->source.color_format ? ColorFormat(*copy->source.color_format) : kDepthFormat;
            const auto to_format = copy->destination.color_format ? ColorFormat(*copy->destination.color_format)
                                                                 : kDepthFormat;
            if ((from_format == kDepthFormat || to_format == kDepthFormat) &&
                (from_format != to_format || copy->linear)) {
                return Fail(Errc::kUnsupported, "Vulkan depth/stencil copies require matching formats and nearest filtering");
            }
            const auto source = TargetImage(copy->source.texture, copy->source.extent, from_format, from_format, false);
            if (!source) {
                return std::unexpected(source.error());
            }
            const auto destination = TargetImage(copy->destination.texture, copy->destination.extent,
                                                 to_format, to_format, false);
            if (!destination) {
                return std::unexpected(destination.error());
            }
            if (!source->image->initialized && !written.contains(source->image)) {
                return Fail(Errc::kUnsupported, "texture copy source has no rendered contents");
            }
            const auto source_features = VK_FORMAT_FEATURE_BLIT_SRC_BIT |
                (copy->linear ? VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT : 0);
            if (ExactCopy(*copy, from_format, to_format) ||
                ((source->image->features & source_features) == source_features &&
                 (destination->image->features & VK_FORMAT_FEATURE_BLIT_DST_BIT))) {
                prepared.emplace_back(PreparedCopy{source->image, destination->image});
            } else {
                auto fallback = PrepareBlit(*source->image, *destination->image, *copy, blit);
                if (!fallback) {
                    return std::unexpected(fallback.error());
                }
                prepared.emplace_back(*fallback);
            }
            written.insert(destination->image);
            continue;
        }
        if (const auto* clear = std::get_if<FrameDepthClear>(&command)) {
            if ((!clear->depth && !clear->stencil) || (clear->depth && !(*clear->depth >= 0.f && *clear->depth <= 1.f))) {
                return Fail(Errc::kInvalidArgument, "invalid Vulkan depth/stencil clear");
            }
            const auto target = TargetImage(clear->target.texture, clear->target.extent, kDepthFormat, kDepthFormat, true);
            if (!target) {
                return std::unexpected(target.error());
            }
            written.insert(target->image);
            prepared.emplace_back(*target);
            continue;
        }
        const auto& pass = std::get<FramePass>(command);
        if (pass.first_draw > draws.size() || pass.draw_count > draws.size() - pass.first_draw ||
            (!pass.clear && !pass.draw_count) || (!pass.texture && pass.clear)) {
            return Fail(Errc::kInvalidArgument, "invalid Vulkan render pass draw range");
        }
        if (!pass.texture && !pass.depth &&
            (!pass.extent.width || !pass.extent.height || pass.extent.width > limits.maxFramebufferWidth ||
             pass.extent.height > limits.maxFramebufferHeight || !(limits.framebufferNoAttachmentsSampleCounts & VK_SAMPLE_COUNT_1_BIT))) {
            return Fail(Errc::kUnsupported, "invalid zero-RT render area or unsupported single-sample rasterization");
        }
        const auto format = pass.texture ? ColorFormat(pass.format) : VK_FORMAT_UNDEFINED;
        const auto view_format = pass.texture ? ColorFormat(pass.view_format) : VK_FORMAT_UNDEFINED;
        const bool use_view = pass.draw_count != 0 || view_format != format;
        if ((pass.texture && format == VK_FORMAT_UNDEFINED) ||
            (view_format != format && (std::ranges::find(kColorFormats, format) == kColorFormats.end() ||
                                       std::ranges::find(kColorFormats, view_format) == kColorFormats.end()))) {
            return Fail(Errc::kUnsupported, "incompatible Vulkan color attachment format");
        }
        if (use_view && !draw_enabled) {
            return Fail(Errc::kUnsupported, "the Vulkan frame target has no draw pipeline");
        }
        const auto pass_draws = draws.subspan(pass.first_draw, pass.draw_count);
        std::optional<FrameAttachment> depth;
        if (pass.depth) {
            if (pass.depth->extent != pass.extent || pass.depth->texture == pass.texture) {
                return Fail(Errc::kInvalidArgument, "invalid Vulkan depth attachment for the render pass");
            }
            auto target = TargetImage(pass.depth->texture, pass.depth->extent, kDepthFormat, kDepthFormat, true);
            if (!target) {
                return std::unexpected(target.error());
            }
            depth = *target;
        }
        BIWA_RETURN_IF_ERROR(ValidateDraws(pass.extent, depth.has_value(), vertices, pass_draws));
        FrameAttachment target{nullptr, VK_NULL_HANDLE, {pass.extent.width, pass.extent.height}};
        if (pass.texture) {
            auto color = TargetImage(*pass.texture, pass.extent, format, view_format, use_view);
            if (!color) {
                return std::unexpected(color.error());
            }
            target = *color;
        }
        FrameAttachment second{};
        ColorFormats formats{view_format, VK_FORMAT_UNDEFINED};
        if (pass.second) {
            const auto& slot = *pass.second;
            if (!pass.texture || !pass.draw_count || slot.texture == pass.texture ||
                (pass.depth && pass.depth->texture == slot.texture)) {
                return Fail(Errc::kInvalidArgument, "invalid second Vulkan color attachment");
            }
            formats[1] = ColorFormat(slot.view_format);
            const auto base = ColorFormat(slot.format);
            if (base == VK_FORMAT_UNDEFINED || (base != formats[1] &&
                (std::ranges::find(kColorFormats, base) == kColorFormats.end() ||
                 std::ranges::find(kColorFormats, formats[1]) == kColorFormats.end()))) {
                return Fail(Errc::kUnsupported, "incompatible second Vulkan color attachment format");
            }
            auto color = TargetImage(slot.texture, pass.extent, base, formats[1], true);
            if (!color) return std::unexpected(color.error());
            second = *color;
        }
        std::map<ImageAllocation*, VkPipelineStageFlags> sample_uses;
        auto draw_pipelines = PrepareDraws(pass_draws, formats, depth ? kDepthFormat : VK_FORMAT_UNDEFINED,
                                          graphics, {target.image, second.image}, depth ? depth->image : nullptr, pass.clear.has_value(),
                                          written, compute, sample_uses);
        if (!draw_pipelines) {
            return std::unexpected(draw_pipelines.error());
        }
        if (depth) written.insert(depth->image);
        const bool preserve_contents = target.image && (target.image->initialized || written.contains(target.image));
        if (target.image) {
            written.insert(target.image);
        }
        if (second.image) written.insert(second.image);
        prepared.emplace_back(PreparedPass{target, second, depth, std::move(*draw_pipelines), preserve_contents,
                                            std::move(sample_uses)});
    }
    if (prepared.empty()) {
        return {};
    }
    const bool copy_vertices = !draws.empty() && !vertices.empty() &&
                               !std::ranges::equal(previous_vertices, vertices);
    if (copy_vertices) BIWA_RETURN_IF_ERROR(UploadVertices(vertices));
    else if (!draws.empty()) stats.buffer_bytes_reused += vertices.size();
    BIWA_RETURN_IF_ERROR(UploadUniforms(work, draws));
    BIWA_RETURN_IF_ERROR(BeginCommands());
    if (copy_vertices) CopyVertices(vertices.size());
    for (std::size_t i = 0; i < prepared.size(); ++i) {
        if (std::holds_alternative<FrameBarrier>(prepared[i])) {
            const VkMemoryBarrier memory_barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr,
                                                  VK_ACCESS_MEMORY_WRITE_BIT,
                                                  VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
            ++render_stats.barriers;
            vk.CmdPipelineBarrier(commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                  0, 1, &memory_barrier, 0, nullptr, 0, nullptr);
            continue;
        }
        if (const auto* copy = std::get_if<PreparedCopy>(&prepared[i])) {
            CopyImage(*copy->source, *copy->destination, std::get<FrameCopy>(work[i]));
            continue;
        }
        if (const auto* fallback = std::get_if<PreparedBlit>(&prepared[i])) {
            RecordShaderBlit(*fallback, std::get<FrameCopy>(work[i]));
            continue;
        }
        if (const auto* dispatch = std::get_if<PreparedDispatch>(&prepared[i])) {
            const auto& command = std::get<FrameDispatch>(work[i]);
            RecordDispatch(command, *dispatch);
            for (unsigned slot = 0; slot < command.buffers.size(); ++slot) {
                const auto access = command.shader->buffers[slot];
                if (access.used()) {
                    const auto& range = command.buffers[slot];
                    const VkAccessFlags source = (access.read ? VK_ACCESS_SHADER_READ_BIT : 0) |
                                                 (access.write ? VK_ACCESS_SHADER_WRITE_BIT : 0);
                    compute.Barrier(range.address, range.bytes.size(), source,
                        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT |
                        VK_ACCESS_INDEX_READ_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_UNIFORM_READ_BIT,
                        VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
                }
            }
            continue;
        }
        if (const auto* depth = std::get_if<FrameAttachment>(&prepared[i])) {
            ClearDepth(*depth, std::get<FrameDepthClear>(work[i]));
            continue;
        }
        const auto& pass = std::get<PreparedPass>(prepared[i]);
        const auto& desc = std::get<FramePass>(work[i]);
        if (pass.target.view || !desc.texture) {
            for (const auto& [source, stages] : pass.sample_uses) {
                UseImage(*source, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, stages, VK_ACCESS_SHADER_READ_BIT);
            }
            const auto pass_draws = draws.subspan(desc.first_draw, desc.draw_count);
            const auto pipelines = std::span(pass.pipelines);
            auto clear = desc.clear;
            bool discard = !pass.preserve_contents;
            std::size_t first = 0;
            VkPipelineStageFlags depth_sampling = 0;
            bool depth_writes = false;
            const auto render_until = [&](std::size_t end) {
                if (depth_sampling) ++render_stats.depth_reads;
                for (auto* image : {pass.target.image, pass.second.image}) {
                    if (image) UseImage(*image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                             VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
                }
                const auto depth = pass.depth ? std::optional(UseDepth(*pass.depth, depth_sampling)) : std::nullopt;
                RecordDraws(pass.target, pass.second, depth ? &*depth : nullptr, clear, pass_draws.subspan(first, end - first),
                            pipelines.subspan(first, end - first), desc.first_draw + first, discard);
                clear.reset();
                discard = false;
                first = end;
                depth_sampling = 0;
                depth_writes = false;
            };
            const auto copy_attachment = [&](ImageAllocation& source, PreparedDraw::Snapshot use) {
                if (use.aspects & kDepthAspect) ++render_stats.depth_copies;
                else ++render_stats.color_copies;
                auto& snapshot = *use.image;
                UseImage(source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_ACCESS_TRANSFER_READ_BIT);
                UseImage(snapshot, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_ACCESS_TRANSFER_WRITE_BIT);
                // Depth and stencil views can share one snapshot in a draw.
                std::array<VkImageCopy, 2> regions{};
                std::uint32_t count = 0;
                for (const auto aspect : {VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_ASPECT_STENCIL_BIT}) {
                    if (!(use.aspects & aspect)) continue;
                    const VkImageSubresourceLayers layer{aspect, 0, 0, 1};
                    regions[count++] = {layer, {}, layer, {}, {source.extent.width, source.extent.height, 1}};
                }
                vk.CmdCopyImage(commands, source.image, source.layout, snapshot.image, snapshot.layout, count, regions.data());
                UseImage(snapshot, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, use.stages, VK_ACCESS_SHADER_READ_BIT);
            };
            for (std::size_t index = 0; index < pipelines.size(); ++index) {
                const auto& draw = pipelines[index];
                // A writable prefix need not force a separate copy for every later
                // depth reader. Split only at a layout conflict or a feedback copy.
                const bool writes = MayWriteDepthStencil(pass_draws[index].raster);
                const bool conflict = (depth_writes && draw.depth_sampling) || (depth_sampling && writes);
                const bool snapshot = draw.color.image || draw.second.image || draw.depth.image;
                if (conflict || (snapshot && (index != first || clear))) render_until(index);
                depth_sampling |= draw.depth_sampling;
                depth_writes |= writes;
                if (draw.color.image) copy_attachment(*pass.target.image, draw.color);
                if (draw.second.image) copy_attachment(*pass.second.image, draw.second);
                if (draw.depth.image) copy_attachment(*pass.depth->image, draw.depth);
            }
            render_until(pipelines.size());
            // Make fragment atomics visible to subsequent passes and dispatches.
            if (!compute.dirty_ranges.empty() && std::ranges::any_of(pass_draws, [&](const FrameDraw& draw) {
                    if (!desc.texture && !desc.depth) return draw.WritesStorage();
                    return std::ranges::any_of(draw.shaders, [](const auto& s) { return s && s->graphics_storage.any(); });
                })) {
                const VkMemoryBarrier storage{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_SHADER_WRITE_BIT,
                                              VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT};
                ++render_stats.barriers;
                vk.CmdPipelineBarrier(commands, VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                      VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &storage, 0, nullptr, 0, nullptr);
            }
        } else {
            auto& image = *pass.target.image;
            UseImage(image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
                     VK_ACCESS_TRANSFER_WRITE_BIT);
            VkClearColorValue value{};
            std::ranges::copy(*desc.clear, value.float32);
            vk.CmdClearColorImage(commands, image.image, image.layout, &value, 1, &kColorRange);
        }
    }
    for (const auto& [begin, end] : compute.dirty_ranges) {
        compute.Barrier(begin, end - begin, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT,
                        VK_PIPELINE_STAGE_HOST_BIT);
    }
    if (auto submitted = EndAndSubmit(); !submitted) {
        vk.DeviceWaitIdle(device);
        return submitted;
    }
    if (copy_vertices) {
        previous_vertices.clear();
        if (vertices.size() <= kShadowLimit) previous_vertices.assign(vertices.begin(), vertices.end());
    }
    BIWA_RETURN_IF_ERROR(compute.Readback(writes));
    for (auto* image : written) {
        image->initialized = true;
    }
    for (auto& [image, slices] : compute.written_slices) {
        image->initialized_slices.merge(slices);
    }
    return {};
}

void VulkanFrame::Impl::CopyImage(ImageAllocation& source, ImageAllocation& destination, const FrameCopy& copy) {
    UseImage(source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    UseImage(destination, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
             VK_ACCESS_TRANSFER_WRITE_BIT);
    const VkOffset3D from{static_cast<std::int32_t>(copy.source.x), static_cast<std::int32_t>(copy.source.y), 0};
    const VkOffset3D to{static_cast<std::int32_t>(copy.destination.x), static_cast<std::int32_t>(copy.destination.y), 0};
    const bool exact = ExactCopy(copy, source.format, destination.format);
    for (const auto aspect : {VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_ASPECT_STENCIL_BIT}) {
        if (!(source.aspect & aspect)) {
            continue;
        }
        const VkImageSubresourceLayers layers{aspect, 0, 0, 1};
        if (exact) {
            const VkImageCopy region{layers, from, layers, to, {copy.source.size.width, copy.source.size.height, 1}};
            vk.CmdCopyImage(commands, source.image, source.layout, destination.image, destination.layout, 1, &region);
            continue;
        }
        VkImageBlit region{
            layers, {from, {from.x + static_cast<std::int32_t>(copy.source.size.width),
                            from.y + static_cast<std::int32_t>(copy.source.size.height), 1}},
            layers, {to, {to.x + static_cast<std::int32_t>(copy.destination.size.width),
                          to.y + static_cast<std::int32_t>(copy.destination.size.height), 1}},
        };
        if (copy.flip_x) {
            std::swap(region.srcOffsets[0].x, region.srcOffsets[1].x);
        }
        if (copy.flip_y) {
            std::swap(region.srcOffsets[0].y, region.srcOffsets[1].y);
        }
        vk.CmdBlitImage(commands, source.image, source.layout, destination.image, destination.layout, 1, &region,
                        copy.linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
    }
}

Status VulkanFrame::Impl::PrepareOutput(ImageAllocation& output, FrameExtent extent, VkFormat format) {
    if (output.image && output.extent.width == extent.width && output.extent.height == extent.height &&
        output.format == format) return {};
    ReleaseImage(output);
    output = {};
    return CreateTargetImage(output, extent, format);
}

void VulkanFrame::Impl::RecordOutput(ImageAllocation& source, FrameRect crop, bool lower_left, bool cropped) {
    UseImage(source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    if (!cropped && !lower_left) return;
    const VkImageSubresourceLayers layer{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    // Isolate the source rectangle so linear sampling clamps to its edges.
    // Row zero is still the guest origin here, even for lower-left windows.
    if (cropped) {
        UseImage(crop_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        const VkImageCopy region{layer, {crop.x, crop.y, 0}, layer, {}, {crop.width, crop.height, 1}};
        vk.CmdCopyImage(commands, source.image, source.layout, crop_image.image, crop_image.layout, 1, &region);
        UseImage(crop_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    }
    auto& input = cropped ? crop_image : source;
    const auto width = source.extent.width, height = source.extent.height;
    auto w = width, h = height;
    if (std::uint64_t{width} * crop.height > std::uint64_t{height} * crop.width) {
        w = std::max(1u, static_cast<unsigned>(std::uint64_t{height} * crop.width / crop.height));
    } else {
        h = std::max(1u, static_cast<unsigned>(std::uint64_t{width} * crop.height / crop.width));
    }
    const auto x = (width - w) / 2, y = (height - h) / 2;
    if (w != width || h != height) {
        UseImage(output_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        const VkClearColorValue black{{0.f, 0.f, 0.f, 1.f}};
        vk.CmdClearColorImage(commands, output_image.image, output_image.layout, &black, 1, &kColorRange);
    }
    UseImage(output_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkImageBlit blit{};
    blit.srcSubresource = blit.dstSubresource = layer;
    blit.srcOffsets[0].y = lower_left ? static_cast<int>(crop.height) : 0;
    blit.srcOffsets[1] = {static_cast<int>(crop.width), lower_left ? 0 : static_cast<int>(crop.height), 1};
    blit.dstOffsets[0] = {static_cast<int>(x), static_cast<int>(y), 0};
    blit.dstOffsets[1] = {static_cast<int>(x + w), static_cast<int>(y + h), 1};
    vk.CmdBlitImage(commands, input.image, input.layout, output_image.image, output_image.layout, 1, &blit,
                    cropped ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
    UseImage(output_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
}

Result<std::optional<FramePixels>> VulkanFrame::Impl::PresentTexture(std::uint64_t key, std::uint64_t window,
                                                                     std::uint32_t count, FramePresentation presentation) {
    const auto it = images.find(key);
    if (it == images.end() || !it->second.initialized ||
        std::ranges::find(kColorFormats, it->second.format) == kColorFormats.end()) {
        return Fail(Errc::kInvalidArgument, "presentation requires a rendered RGBA8 image");
    }
    auto& source = it->second;
    const auto [width, height] = source.extent;
    const auto crop = presentation.crop.value_or(FrameRect{0, 0, width, height});
    if (crop.x < 0 || crop.y < 0 || !crop.width || !crop.height ||
        std::uint64_t(crop.x) + crop.width > width || std::uint64_t(crop.y) + crop.height > height) {
        return Fail(Errc::kInvalidArgument, "invalid presentation rectangle");
    }
    const bool cropped = crop.width != width || crop.height != height;
    const bool transform = cropped || presentation.lower_left;
    if (transform) {
        const VkFormatFeatureFlags required = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT |
            (cropped ? VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT : 0);
        if ((source.features & required) != required) return Fail(Errc::kUnsupported, "unsupported presentation blit");
        BIWA_RETURN_IF_ERROR(PrepareOutput(output_image, {width, height}, source.format));
        if (cropped) BIWA_RETURN_IF_ERROR(PrepareOutput(crop_image, {crop.width, crop.height}, source.format));
    }
    auto& image = transform ? output_image : source;
#ifdef _WIN32
    if (mode == FrameMode::kWindow) {
        if (initial_window) {
            // Re-key the loading window without moving its HWND user data.
            auto node = displays.extract(0);
            node.key() = window;
            displays.insert(std::move(node));
            initial_window = false;
        }
        const auto [where, created] = displays.try_emplace(window);
        auto& display = where->second;
        if (created) {
            BIWA_RETURN_IF_ERROR(CreateSurface(display));
        }
        last_display = window;
        // Positive intervals all use FIFO. Only crossing zero can change
        // the swapchain mode, using the same retirement path as a resize.
        if ((display.pacer.interval == 0) != (presentation.present_interval == 0)) display.outdated.store(true);
        const auto deadline = display.pacer.Schedule(std::chrono::steady_clock::now(), presentation.present_interval);
        if (presentation.present_interval) std::this_thread::sleep_until(deadline);
        if (display.closed.load() || IsIconic(display.window)) return std::nullopt;
        RECT client{};
        if (!GetClientRect(display.window, &client)) return Fail(Errc::kIo, "cannot query Win32 client extent");
        if (client.right <= client.left || client.bottom <= client.top) return std::nullopt;
        if (display.outdated.exchange(false) && display.swapchain) {
            BIWA_RETURN_IF_ERROR(VkCheck(vk.DeviceWaitIdle(device), "wait for retired swapchain"));
            vk.DestroySwapchainKHR(device, display.swapchain, nullptr);
            display.swapchain = VK_NULL_HANDLE;
            display.images.clear();
        }
        if (!display.swapchain) {
            BIWA_RETURN_IF_ERROR(CreateSwapchain(display, image.format, count));
            if (!display.swapchain) return std::nullopt;
        }
        BIWA_RETURN_IF_ERROR(PrepareBlitSource(image, display.blit_source));
        if (!dump_frames.empty()) {
            BIWA_RETURN_IF_ERROR(PrepareReadback(image.extent));
        }
        const auto index = Acquire(display);
        if (!index) {
            return std::unexpected(index.error());
        }
        if (!*index) return std::nullopt;
        BIWA_RETURN_IF_ERROR(BeginCommands());
        RecordOutput(source, crop, presentation.lower_left, cropped);
        const auto target = display.images[**index];
        Transition(target, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
        RecordBlit(image, display.blit_source, display.extent, target);
        Transition(target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                   VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                   VK_ACCESS_TRANSFER_WRITE_BIT, 0);
        if (!dump_frames.empty()) {
            RecordReadback(image);
        }
        BIWA_RETURN_IF_ERROR(EndAndSubmit());
        BIWA_RETURN_IF_ERROR(Present(display, **index));
        if (!dump_frames.empty()) {
            BIWA_RETURN_IF_ERROR(ReadPixels(image.extent));
        }
        return std::nullopt;
    }
#else
    (void)window;
    (void)count;
#endif
    const bool preview = mode == FrameMode::kDisplayReadback;
    if (preview) {
        const auto format = ColorFormat(default_format);
        if (std::ranges::find(kColorFormats, format) == kColorFormats.end()) {
            return Fail(Errc::kInvalidArgument, "display readback requires an RGBA8 target");
        }
        BIWA_RETURN_IF_ERROR(PrepareOutput(display_image, default_extent, format));
        BIWA_RETURN_IF_ERROR(PrepareBlitSource(image, format));
    }
    auto& output = preview ? display_image : image;
    BIWA_RETURN_IF_ERROR(PrepareReadback(output.extent));
    BIWA_RETURN_IF_ERROR(BeginCommands());
    RecordOutput(source, crop, presentation.lower_left, cropped);
    if (preview) {
        UseImage(output, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        RecordBlit(image, output.format, output.extent, output.image);
        UseImage(output, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    }
    RecordReadback(output);
    BIWA_RETURN_IF_ERROR(EndAndSubmit());
    return ReadPixels(output.extent).transform([](FramePixels pixels) { return std::optional(pixels); });
}

Result<std::optional<Rgba8>> VulkanFrame::Clear(const Rgba8& color) {
    return Render(color, {}).transform([](const std::optional<FramePixels>& pixels) -> std::optional<Rgba8> {
        return pixels ? std::optional(pixels->center) : std::nullopt;
    });
}

Result<std::optional<FramePixels>> VulkanFrame::Render(const Rgba8& background,
                                                       std::span<const DrawTriangle> triangles) {
    if (triangles.size() > UINT32_MAX / 3) {
        return Fail(Errc::kInvalidArgument, "too many vertices in the frame");
    }
    FrameDraw draw{.vertex_count = static_cast<std::uint32_t>(triangles.size() * 3)};
    draw.layout.bindings[0] = {sizeof(DrawVertex), 0, sizeof(DrawVertex)};
    const auto draws = triangles.empty() ? std::span<const FrameDraw>{} : std::span(&draw, 1);
    return RenderTexture(0, impl_ ? impl_->default_extent : FrameExtent{}, background, std::as_bytes(triangles), draws,
                         impl_ ? impl_->default_format : FrameColorFormat::kRgba8);
}

Result<std::optional<FramePixels>> VulkanFrame::RenderTexture(std::uint64_t texture, FrameExtent extent,
                                                             const Rgba8& background,
                                                             std::span<const std::byte> vertices,
                                                             std::span<const FrameDraw> draws, FrameColorFormat format,
                                                             std::optional<FrameColorFormat> view_format) {
    if (!impl_) {
        return Fail(Errc::kInvalidArgument, "the Vulkan frame target is closed");
    }
    FrameClearColor clear{};
    std::ranges::transform(background, clear.begin(), [](std::uint8_t byte) { return byte / 255.f; });
    const auto count = impl_->preferred_images;
    const FrameCommand command = FramePass{texture, extent, format, view_format.value_or(format), clear, 0, draws.size()};
    BIWA_RETURN_IF_ERROR(SubmitCommands(std::span(&command, 1), vertices, draws));
    return PresentTexture(texture, 0, count);
}

Status VulkanFrame::SubmitCommands(std::span<const FrameCommand> commands, std::span<const std::byte> vertices,
                                  std::span<const FrameDraw> draws, std::vector<FrameBufferData>* writes) {
    if (!impl_) {
        return Fail(Errc::kInvalidArgument, "the Vulkan renderer is closed");
    }
    auto result = impl_->DrawCommands(commands, vertices, draws, writes);
    if (!result) {
        impl_.reset();
    }
    return result;
}

Result<std::vector<std::byte>> VulkanFrame::ReadTexture(const FrameCopyRegion& source) {
    if (!impl_) return Fail(Errc::kInvalidArgument, "the Vulkan renderer is closed");
    auto result = impl_->ReadTexture(source);
    if (!result) impl_.reset();
    return result;
}

Status VulkanFrame::UploadTexture(const FrameCopyRegion& destination, std::span<const std::byte> bytes) {
    if (!impl_) return Fail(Errc::kInvalidArgument, "the Vulkan renderer is closed");
    auto result = impl_->UploadTexture(destination, bytes);
    if (!result) impl_.reset();
    return result;
}

Status VulkanFrame::UploadCube(std::uint64_t texture, FrameExtent extent, FrameColorFormat format,
                               std::uint32_t levels, std::uint32_t layers, std::uint32_t level,
                               std::uint32_t first_layer, std::uint32_t count, std::span<const std::byte> rgba8) {
    if (!impl_) {
        return Fail(Errc::kInvalidArgument, "the Vulkan renderer is closed");
    }
    auto result = impl_->UploadCube(texture, extent, format, levels, layers, level, first_layer, count, rgba8);
    if (!result) {
        impl_.reset();
    }
    return result;
}

Status VulkanFrame::UploadVolume(std::uint64_t texture, FrameExtent extent, std::uint32_t depth,
                                 std::span<const std::byte> rgba8) {
    if (!impl_) {
        return Fail(Errc::kInvalidArgument, "the Vulkan renderer is closed");
    }
    auto result = impl_->UploadVolume(texture, extent, depth, rgba8);
    if (!result) {
        impl_.reset();
    }
    return result;
}

Result<std::optional<FramePixels>> VulkanFrame::PresentTexture(std::uint64_t texture, std::uint64_t window,
                                                              std::uint32_t count, FramePresentation presentation) {
    if (!impl_) {
        return Fail(Errc::kInvalidArgument, "the Vulkan renderer is closed");
    }
    auto result = impl_->PresentTexture(texture, window, count, presentation);
    if (!result) {
        // A failed acquisition or submit may leave an image owned by the device.
        impl_.reset();
    }
    return result;
}

void VulkanFrame::ReleaseTexture(std::uint64_t texture) {
    if (impl_) {
        impl_->ReleaseTexture(texture);
    }
}

void VulkanFrame::ReleaseWindow(std::uint64_t window) {
#ifdef _WIN32
    if (impl_) {
        const auto it = impl_->displays.find(window);
        if (it != impl_->displays.end()) {
            impl_->vk.DeviceWaitIdle(impl_->device);
            impl_->DestroyDisplay(it->second);
            impl_->displays.erase(it);
        }
    }
#else
    (void)window;
#endif
}

Status VulkanFrame::StartWindow(bool fastmem, std::stop_source close) {
#ifdef _WIN32
    if (!impl_ || impl_->mode != FrameMode::kWindow || !impl_->displays.empty()) {
        return Fail(Errc::kInvalidArgument, "cannot open the loading window");
    }
    impl_->fastmem = fastmem;
    impl_->close = std::move(close);
    BIWA_RETURN_IF_ERROR(impl_->CreateSurface(impl_->displays[0]));
    impl_->initial_window = true;
    return {};
#else
    return Fail(Errc::kUnsupported, "windowed presentation requires Win32");
#endif
}

std::optional<BiwaPadState> VulkanFrame::PollWindow([[maybe_unused]] const InputConfig& config) const {
#ifdef _WIN32
    if (!impl_ || !impl_->displays.contains(impl_->last_display)) return std::nullopt;
    auto& display = impl_->displays.at(impl_->last_display);
    if (display.closed.load()) return std::nullopt;
    if (GetForegroundWindow() != display.window || IsIconic(display.window)) return BiwaPadState{};

    // XInput is optional. Load only the system copy and keep it for the
    // process lifetime. Polling each frame also handles controller hotplug.
    static const auto get_state = []() -> decltype(&XInputGetState) {
        const auto library = LoadLibraryExW(L"xinput1_4.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        return library ? reinterpret_cast<decltype(&XInputGetState)>(GetProcAddress(library, "XInputGetState")) : nullptr;
    }();
    PlayerInput input{};
    bool connected = false;
    XINPUT_STATE state{};
    for (DWORD i = 0; get_state && i < XUSER_MAX_COUNT; ++i) {
        if (get_state(i, &state) != ERROR_SUCCESS) continue;
        connected = true;
        const auto& pad = state.Gamepad;
        input = {pad.wButtons, pad.bLeftTrigger, pad.bRightTrigger,
                 {pad.sThumbLX, pad.sThumbLY, pad.sThumbRX, pad.sThumbRY}};
        break;
    }
    bool keyboard = false;
    const auto sample = MapPlayerInput(true, input, [&](int key) {
        const bool down = display.keys[key].load();
        keyboard |= down;
        return down;
    }, config);
    if (keyboard || !connected) display.xinput = false;
    else if (sample.buttons || std::ranges::any_of(sample.sticks, [](int axis) { return axis != 0; })) display.xinput = true;
    return sample;
#else
    return std::nullopt;
#endif
}

void VulkanFrame::WaitForClose() {
#ifdef _WIN32
    if (impl_ && impl_->displays.contains(impl_->last_display)) {
        impl_->displays.at(impl_->last_display).closed.wait(false);
    }
#endif
}

}  // namespace biwa::graphics
