// SPDX-License-Identifier: GPL-3.0-or-later

#include "biwa/graphics/nvn.h"
#include "biwa/graphics/maxwell.h"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <set>
#include <sstream>
#include <cstring>
#include <deque>
#include <format>
#include <iterator>
#include <limits>
#include <new>
#include <type_traits>
#include <utility>
#include <vector>

#include "astc_formats.h"
#include "block_linear.h"
#include "player.h"
#include "biwa/runtime/display.h"
#include "biwa/runtime/mem_access.h"

namespace biwa::graphics {
namespace {

constexpr std::uint32_t kRgbaMask = 0xf;
constexpr std::uint32_t kTexture2D = 1;
constexpr std::uint32_t kTexture3D = 2;
constexpr std::uint32_t kTexture2DArray = 4;
constexpr std::uint32_t kTextureCube = 8;
constexpr std::uint32_t kTextureCubeArray = 9;

constexpr bool IsLayered(std::uint32_t target) {
    return target == kTexture2DArray || target == kTextureCube || target == kTextureCubeArray;
}
constexpr std::uint32_t kR8UnormFormat = 0x01;
constexpr std::uint32_t kR32FloatFormat = 0x0a;
constexpr std::uint32_t kRg8UnormFormat = 0x0d;
constexpr std::uint32_t kRg8SnormFormat = 0x0e;
constexpr std::uint32_t kRgba8Format = 0x25;
constexpr std::uint32_t kRgba32FloatFormat = 0x2e;
constexpr std::uint32_t kDepth24Stencil8Format = 0x35;
constexpr std::uint32_t kRgba8SrgbFormat = 0x38;
constexpr std::uint32_t kRgb565UnormFormat = 0x3c;
constexpr std::uint32_t kR11G11B10FloatFormat = 0x3f;
constexpr std::uint32_t kBc1RgbaUnorm = 0x42;
constexpr std::uint32_t kBc3Unorm = 0x44;
constexpr std::uint32_t kBc1RgbaSrgb = 0x46;
constexpr std::uint32_t kBc3Srgb = 0x48;
constexpr std::uint32_t kBc4Unorm = 0x49;
constexpr std::uint32_t kBc5Unorm = 0x4b;
constexpr std::uint32_t kBc5Snorm = 0x4c;
constexpr std::uint32_t kBc7Unorm = 0x4d;
constexpr std::uint32_t kBc7Srgb = 0x4e;
constexpr std::uint32_t kTextureDisplay = 0x01;
constexpr std::uint32_t kTextureVideoDecode = 0x02;
constexpr std::uint32_t kTextureImage = 0x04;
constexpr std::uint32_t kTextureCompressible = 0x08;
constexpr std::uint32_t kTextureLinear = 0x10;
constexpr std::uint32_t kTextureLinearRenderTarget = 0x40;
constexpr std::uint32_t kTextureMinimalLayout = 0x200;
constexpr std::uint32_t kMaxPresentInterval = 5;
constexpr std::uint32_t kMaxTextureExtent = 16384;
constexpr std::uint32_t kMaxTextureLayers = 2048;
constexpr std::uint32_t kTriangles = 4;
constexpr std::uint32_t kTriangleFan = 6;
constexpr std::uint32_t kCpuNoAccess = 0x01;
constexpr std::uint32_t kGpuNoAccess = 0x08;
constexpr std::uint32_t kCpuAccessMask = 0x07;
constexpr std::uint32_t kGpuAccessMask = 0x38;
constexpr std::uint32_t kShaderCodePool = 0x40;
constexpr std::uint32_t kCompressiblePool = 0x80;  // Vulkan chooses the compression of backend images.
constexpr std::uint32_t kTextureIdBits = 20;
constexpr std::uint32_t kSamplerIdBits = 12;
constexpr std::uint32_t kMaxTextureDescriptors = 1u << kTextureIdBits;
constexpr std::uint32_t kNvnComputeStage = 5;
constexpr std::uint32_t kMaxSamplerDescriptors = 1u << kSamplerIdBits;
constexpr std::uint32_t kDescriptorSize = 32;
constexpr std::uint32_t kReservedDescriptors = 256;
constexpr std::uint64_t kPoolPage = 4096;
constexpr std::uint32_t kCommandMemoryAlignment = 4;
constexpr std::uint32_t kControlMemoryAlignment = 8;
constexpr std::size_t kUnimplementedSlots = 4096;
constexpr std::size_t kShaderCacheBytes = 32 * 1024 * 1024;
using CounterData = std::array<std::uint64_t, 2>;
constexpr std::uint32_t kCounterAlignment = 16;
constexpr std::uint32_t kUniformBufferAlignment = 256;

// NVNdeviceInfo is a guest ABI enum. Report Switch limits for sizing and
// allocation queries, while advertising only implemented optional features.
constexpr std::uint32_t kZCullAlignment = 32;
constexpr auto kDeviceIntegers = [] {
    std::array<std::optional<std::uint32_t>, 0x62> values{};
    values[0x00] = 53;                  // API major version
    values[0x01] = 312;                 // API minor version
    values[0x02] = 14;                  // Uniform buffer bindings per stage
    values[0x03] = kMaxwellUniformBytes;
    values[0x04] = kUniformBufferAlignment;
    values[0x05] = 8;                   // Color buffer bindings
    values[0x06] = 16;                  // Vertex buffer bindings
    values[0x07] = 4;                   // Transform feedback buffer bindings
    values[0x08] = 16;                  // Shader storage buffer bindings per stage
    values[0x09] = 32;                  // Texture bindings per stage
    values[0x0a] = kCounterAlignment;
    values[0x0b] = 4;                   // Transform feedback buffer alignment
    values[0x0c] = 4;                   // Transform feedback control alignment
    values[0x0d] = 4;                   // Indirect draw alignment
    values[0x0e] = 16;                  // Vertex attributes
    values[0x0f] = kDescriptorSize;      // Texture descriptor size
    values[0x10] = kDescriptorSize;      // Sampler descriptor size
    values[0x11] = kReservedDescriptors; // Reserved texture descriptors
    values[0x12] = kReservedDescriptors; // Reserved sampler descriptors
    values[0x13] = kCommandMemoryAlignment;
    values[0x14] = kControlMemoryAlignment;
    values[0x15] = 512;                 // Minimum command buffer command memory
    values[0x16] = 256;                 // Minimum command buffer control memory
    values[0x17] = 2;                   // Minimum shader scratch scale factor
    values[0x18] = 256;                 // Recommended shader scratch scale factor
    values[0x19] = kPoolPage;           // Shader scratch memory alignment
    values[0x1a] = 128 * 1024;          // Shader scratch memory allocation granularity
    values[0x1b] = 16;                  // Maximum texture anisotropy
    values[0x24] = kMaxTextureDescriptors;
    values[0x25] = kMaxSamplerDescriptors;
    values[0x26] = 16;                  // Maximum viewports
    values[0x27] = kPoolPage;           // Memory pool texture object page alignment
    values[0x2c] = 15;                  // Maximum texture levels
    values[0x2d] = kMaxTextureLayers;                // Maximum texture layers
    values[0x35] = 4;                   // Indirect dispatch alignment
    values[0x36] = kZCullAlignment;     // ZCull save/restore alignment
    values[0x37] = 128;                 // Minimum compute shader scratch scale factor
    values[0x38] = 32;                  // Linear texture stride alignment
    values[0x39] = 128;                 // Linear render target stride alignment
    values[0x3a] = 64 * 1024;           // Memory pool page size
    values[0x3c] = 4;                   // Uniform buffer update alignment
    values[0x3d] = kMaxTextureExtent;
    values[0x4e] = 1024;                // Shader code memory pool padding
    values[0x50] = 4096;                // Queue command memory granularity
    values[0x51] = 64 * 1024;           // Minimum queue command memory
    values[0x52] = 64 * 1024;           // Default queue command memory
    values[0x53] = 256;                 // Queue compute memory granularity
    values[0x54] = 16 * 1024;           // Minimum queue compute memory
    values[0x55] = 256 * 1024;          // Default queue compute memory
    values[0x56] = 4096;                // Minimum queue command flush threshold
    values[0x58] = 4;                   // Maximum textures per window
    values[0x59] = 2;                   // Minimum textures per window
    values[0x5b] = 4096;                // Minimum queue control memory
    values[0x5c] = 16 * 1024;           // Default queue control memory
    values[0x5d] = 4096;                // Queue control memory granularity
    values[0x28] = 0;                   // Min/max filtering
    values[0x29] = 0;                   // Standalone stencil format
    values[0x2a] = 0;                   // ASTC formats
    values[0x32] = 0;                   // Conservative rasterization
    values[0x3b] = 0;                   // Zero-filled unmapped virtual pool pages
    values[0x42] = 0;                   // Pass-through geometry shaders
    values[0x43] = 0;                   // Viewport swizzle
    values[0x44] = 0;                   // Sparse tiled packaged textures
    values[0x45] = 0;                   // Advanced blend modes
    values[0x47] = 0;                   // DrawTexture
    values[0x48] = 0;                   // Target-independent rasterization
    values[0x49] = 0;                   // Fragment coverage to color
    values[0x4a] = 0;                   // Post-depth coverage
    values[0x4b] = 0;                   // Images using texture handles
    values[0x4c] = 0;                   // Sample locations
    values[0x57] = 0;                   // Fragment shader interlock
    values[0x5a] = 0;                   // Debug layer
    values[0x61] = 0;                   // Event reduction operations
    return values;
}();

constexpr bool IsRgba8(std::uint32_t format) {
    return format == kRgba8Format || format == kRgba8SrgbFormat;
}

constexpr bool IsColorTarget(std::uint32_t format) {
    return IsRgba8(format) || format == kR11G11B10FloatFormat || format == kR8UnormFormat ||
           format == kRg8UnormFormat || format == kRg8SnormFormat || format == kRgb565UnormFormat ||
           format == kR32FloatFormat || format == kRgba32FloatFormat;
}

constexpr bool CompatibleColorView(std::uint32_t format, std::uint32_t view) {
    return IsColorTarget(format) && (format == view || (IsRgba8(format) && IsRgba8(view)));
}

constexpr unsigned CompressedBytes(std::uint32_t format) {
    if (FindAstc(format)) return 16;
    switch (format) {
        case kBc1RgbaUnorm:
        case kBc1RgbaSrgb:
        case kBc4Unorm: return 8;
        case kBc3Unorm:
        case kBc3Srgb:
        case kBc5Unorm:
        case kBc5Snorm:
        case kBc7Unorm:
        case kBc7Srgb: return 16;
        default: return 0;
    }
}

constexpr unsigned TexelBytes(std::uint32_t format) {
    switch (format) {
        case kR8UnormFormat: return 1;
        case kRg8UnormFormat:
        case kRg8SnormFormat:
        case kRgb565UnormFormat: return 2;
        case kRgba8Format:
        case kRgba8SrgbFormat:
        case kR11G11B10FloatFormat:
        case kDepth24Stencil8Format:
        case kR32FloatFormat: return 4;
        case kRgba32FloatFormat: return 16;
        default: return 0;
    }
}

constexpr FrameColorFormat ColorFormat(std::uint32_t format) {
    if (const auto* astc = FindAstc(format)) return astc->format;
    switch (format) {
        case kBc1RgbaUnorm: return FrameColorFormat::kBc1Unorm;
        case kBc1RgbaSrgb: return FrameColorFormat::kBc1Srgb;
        case kRg8SnormFormat: return FrameColorFormat::kRg8Snorm;
        case kBc3Unorm: return FrameColorFormat::kBc3Unorm;
        case kBc3Srgb: return FrameColorFormat::kBc3Srgb;
        case kBc4Unorm: return FrameColorFormat::kBc4Unorm;
        case kBc5Unorm: return FrameColorFormat::kBc5Unorm;
        case kBc5Snorm: return FrameColorFormat::kBc5Snorm;
        case kBc7Unorm: return FrameColorFormat::kBc7Unorm;
        case kBc7Srgb: return FrameColorFormat::kBc7Srgb;
    }
    if (format == kRgba32FloatFormat) {
        return FrameColorFormat::kRgba32Float;
    }
    if (format == kR32FloatFormat) {
        return FrameColorFormat::kR32Float;
    }
    if (format == kR8UnormFormat) {
        return FrameColorFormat::kR8Unorm;
    }
    if (format == kRg8UnormFormat) {
        return FrameColorFormat::kRg8Unorm;
    }
    if (format == kRgb565UnormFormat) {
        return FrameColorFormat::kRgb565Unorm;
    }
    if (format == kR11G11B10FloatFormat) {
        return FrameColorFormat::kR11G11B10Float;
    }
    return format == kRgba8SrgbFormat ? FrameColorFormat::kRgba8Srgb : FrameColorFormat::kRgba8;
}

constexpr FrameExtent BlockExtent(std::uint32_t format) {
    if (const auto* astc = FindAstc(format)) return astc->block;
    return CompressedBytes(format) ? FrameExtent{4, 4} : FrameExtent{1, 1};
}

constexpr unsigned Blocks(unsigned pixels, unsigned extent) {
    return (pixels + extent - 1) / extent;
}

constexpr MaxwellImageFormat StorageImageFormat(std::uint32_t format) {
    switch (format) {
        case kRgba8Format: return MaxwellImageFormat::kRgba8Unorm;
        case kRgba32FloatFormat: return MaxwellImageFormat::kRgba32Float;
        case kR32FloatFormat: return MaxwellImageFormat::kR32Float;
        case kR8UnormFormat: return MaxwellImageFormat::kR8Unorm;
        default: return MaxwellImageFormat::kUnbound;
    }
}

constexpr std::uint64_t AlignUp(std::uint64_t value, std::uint64_t alignment) {
    return (value + alignment - 1) & ~(alignment - 1);
}

constexpr std::uint32_t VolumeBlockDepth(std::uint32_t depth) {
    return std::min(16u, std::bit_floor(depth + depth / 2));
}

bool Overlaps(std::uint64_t left, std::uint64_t left_size, std::uint64_t right, std::uint64_t right_size) {
    if (left_size == 0 || right_size == 0) {
        return false;
    }
    return left <= right ? right - left < left_size : left - right < right_size;
}

std::uint32_t W(const BiwaCpu& cpu, unsigned reg) {
    return static_cast<std::uint32_t>(cpu.x[reg]);
}

template <typename T>
bool ReadGuest(BiwaNsoContext& context, std::uint64_t address, T& out) {
    return context.read && context.read(context.state, address, &out, sizeof(out));
}

template <typename T>
bool WriteGuest(BiwaNsoContext& context, std::uint64_t address, const T& data) {
    return context.write && context.write(context.state, address, &data, sizeof(data));
}

bool Probe(BiwaNsoContext& context, std::uint64_t address, std::size_t size, bool writable) {
    return context.probe && context.probe(context.state, address, size, writable);
}

BiwaNsoResult MemoryFault(BiwaNsoContext& context, std::uint64_t address) {
    context.fault_address = address;
    return BIWA_NSO_MEMORY_FAULT;
}

constexpr std::array<std::string_view, 26> kControls{
    "A", "B", "X", "Y", "LS", "RS", "L", "R", "ZL", "ZR", "Plus", "Minus", "Left", "Up", "Right", "Down",
    "LLeft", "LDown", "RLeft", "RDown", "LRight", "LUp", "RRight", "RUp", "LeftDeadzone", "RightDeadzone"};

}  // namespace

Result<InputConfig> ReadInputConfig(std::istream& input) {
    InputConfig config;
    std::array<bool, kControls.size()> seen{};
    std::size_t number = 0;
    std::string line;
    while (std::getline(input, line)) {
        ++number;
        std::istringstream row(line.substr(0, line.find('#')));
        std::string name, value, extra;
        if (!(row >> name)) continue;
        const auto it = std::ranges::find(kControls, name);
        const auto slot = static_cast<std::size_t>(it - kControls.begin());
        if (it == kControls.end() || seen[slot] || !(row >> value) || row >> extra)
            return Failf(Errc::kInvalidArgument, "controls line {} needs a unique control and one value", number);
        seen[slot] = true;
        const auto decimal = [](std::string_view text) {
            int n = -1;
            const auto end = text.data() + text.size();
            const auto [ptr, ec] = std::from_chars(text.data(), end, n);
            return ec == std::errc{} && ptr == end ? n : -1;
        };
        if (slot >= config.keys.size()) {
            const int dead = decimal(value);
            if (dead < 0 || dead >= 32767)
                return Failf(Errc::kInvalidArgument, "controls line {} needs a deadzone in [0,32766]", number);
            config.deadzones[slot - config.keys.size()] = dead;
            continue;
        }
        constexpr std::pair<std::string_view, int> named[]{
            {"None", 0}, {"Enter", 13}, {"Backspace", 8}, {"Space", 32}, {"Tab", 9},
            {"Left", 37}, {"Up", 38}, {"Right", 39}, {"Down", 40}};
        int key = -1;
        if (value.size() == 1 && ((value[0] >= 'A' && value[0] <= 'Z') || (value[0] >= '0' && value[0] <= '9')))
            key = value[0];
        else if (value.starts_with("VK")) key = decimal(std::string_view(value).substr(2));
        else for (const auto& [label, code] : named) if (label == value) key = code;
        if (key < 0 || key > 254 || (!key && value != "None"))
            return Failf(Errc::kInvalidArgument, "controls line {} has invalid key '{}'", number, value);
        config.keys[slot] = static_cast<std::uint8_t>(key);
    }
    if (input.bad() || !std::ranges::any_of(seen, [](bool set) { return set; }))
        return Fail(Errc::kInvalidArgument, "empty or unreadable controls file");
    return config;
}

Result<std::vector<ScriptedInput>> ReadInputScript(std::istream& input) {
    constexpr auto buttons = std::span(kControls).first<16>();
    std::vector<ScriptedInput> script;
    std::string line;
    std::size_t number = 0;
    while (std::getline(input, line)) {
        ++number;
        std::istringstream row(line.substr(0, line.find('#')));
        row >> std::ws;
        if (row.eof()) continue;
        ScriptedInput event{};
        std::string names;
        if (row.peek() == '-' || !(row >> event.frame >> names) || !event.frame ||
            (!script.empty() && event.frame <= script.back().frame)) {
            return Failf(Errc::kInvalidArgument, "input line {} needs an increasing positive frame and buttons", number);
        }
        if (names != "-") {
            std::string_view remaining = names;
            for (;;) {
                const auto end = remaining.find('+');
                const auto button = remaining.substr(0, end);
                const auto it = std::ranges::find(buttons, button);
                if (it == buttons.end()) return Failf(Errc::kInvalidArgument, "input line {} unknown button '{}'", number, button);
                event.pad.buttons |= 1u << (it - buttons.begin());
                if (end == std::string_view::npos) break;
                remaining.remove_prefix(end + 1);
            }
        }
        row >> std::ws;
        if (!row.eof()) {
            for (auto& axis : event.pad.sticks) {
                if (!(row >> axis) || axis < -32767 || axis > 32767) {
                    return Failf(Errc::kInvalidArgument, "input line {} expects LX LY RX RY in [-32767,32767]", number);
                }
            }
            row >> std::ws;
            if (!row.eof()) return Failf(Errc::kInvalidArgument, "input line {} has trailing data", number);
        }
        AddStickButtons(event.pad);
        script.push_back(event);
    }
    if (input.bad() || script.empty()) return Fail(Errc::kInvalidArgument, "empty or unreadable input script");
    return script;
}

void NvnFrame::SetPlayback(std::vector<ScriptedInput> script, std::size_t frame_limit) {
    script_ = std::move(script);
    next_input_ = 0;
    frame_limit_ = frame_limit;
}

NvnFrame::NvnFrame(FrameMode mode, FramePipeline pipeline, std::filesystem::path dump_frames)
    : mode_(mode), pipeline_(pipeline), dump_frames_(std::move(dump_frames)) {}

void NvnFrame::SetOptionalComputeCube(OptionalComputeCube policy) {
    const std::lock_guard lock(mutex_);
    optional_compute_cube_ = policy;
}

template <NvnFrame::Handler handler>
BiwaNsoResult NvnFrame::Invoke(BiwaCpu* cpu, BiwaNsoContext* context) {
    auto* self = static_cast<NvnFrame*>(context->port_data);
    if (!self) {
        return BIWA_NSO_HOST_CALLBACK_FAILED;
    }
    const std::lock_guard lock(self->mutex_);
    BiwaNsoResult result = BIWA_NSO_HOST_CALLBACK_FAILED;
    try {
        result = (self->*handler)(*cpu, *context);
    } catch (const std::bad_alloc&) {
        self->failure_.emplace(Errc::kIo, "NVN graphics allocation failed");
    }
    if (context->trace_nvn && (result != BIWA_NSO_OK ||
                               (context->trace_nvn_calls && handler != &NvnFrame::GetProcAddress))) {
        const auto procedures = Procedures();
        if (cpu->pc >= context->thunk_base) {
            const auto offset = cpu->pc - context->thunk_base;
            const auto slot = offset / 4;
            if (offset % 4 == 0 && slot < procedures.size() && procedures[slot].invoke == &Invoke<handler>) {
                self->TraceCall(*cpu, *context, procedures[slot].name.data(), result);
            }
        }
    }
    return result;
}

void NvnFrame::TraceCall(const BiwaCpu& cpu, BiwaNsoContext& context, const char* name, BiwaNsoResult result) const {
    if (result == BIWA_NSO_OK || result == BIWA_NSO_WINDOW_CLOSED) {
        context.trace_nvn(&cpu, &context, name, nullptr, false);
    } else if (result == BIWA_NSO_MEMORY_FAULT) {
        const auto issue = std::format("guest memory fault at {:#x}", context.fault_address);
        context.trace_nvn(&cpu, &context, name, issue.c_str(), false);
    } else {
        context.trace_nvn(&cpu, &context, name, failure_ ? failure_->message().c_str() : "graphics callback failed", false);
    }
}

std::span<const NvnFrame::Procedure> NvnFrame::Procedures() {
    static constexpr Procedure entries[] = {
        {"nvnDeviceGetProcAddress", Invoke<&NvnFrame::GetProcAddress>},
        {"nvnDeviceBuilderSetDefaults", Invoke<&NvnFrame::SetDefaults<Object::kDevice>>},
        {"nvnDeviceBuilderSetFlags", Invoke<&NvnFrame::SetBuilderFields<Object::kDevice, &Builder::flags>>},
        {"nvnDeviceInitialize", Invoke<&NvnFrame::Initialize<Object::kDevice>>},
        {"nvnDeviceFinalize", Invoke<&NvnFrame::Finalize<Object::kDevice>>},
        {"nvnDeviceGetInteger", Invoke<&NvnFrame::GetDeviceInteger>},
        {"nvnDeviceSetWindowOriginMode", Invoke<&NvnFrame::WindowOrigin<true>>},
        {"nvnDeviceGetWindowOriginMode", Invoke<&NvnFrame::WindowOrigin<false>>},
        {"nvnWindowSetCrop", Invoke<&NvnFrame::WindowCrop<true>>},
        {"nvnWindowGetCrop", Invoke<&NvnFrame::WindowCrop<false>>},
        {"nvnDeviceSetDepthMode", Invoke<&NvnFrame::SetDepthMode>},
        {"nvnDeviceGetTextureHandle", Invoke<&NvnFrame::TextureHandle>},
        {"nvnDeviceGetImageHandle", Invoke<&NvnFrame::ImageHandle>},
        {"nvnDeviceFinalizeCommandHandle", Invoke<&NvnFrame::FinalizeHandle>},
        {"nvnQueueBuilderSetDefaults", Invoke<&NvnFrame::SetDefaults<Object::kQueue>>},
        {"nvnQueueBuilderSetDevice", Invoke<&NvnFrame::SetDevice<Object::kQueue>>},
        {"nvnQueueBuilderSetCommandMemorySize", Invoke<&NvnFrame::SetQueueSize<&QueueBuilder::command_memory_size>>},
        {"nvnQueueBuilderSetControlMemorySize", Invoke<&NvnFrame::SetQueueSize<&QueueBuilder::control_memory_size>>},
        {"nvnQueueBuilderSetCommandFlushThreshold", Invoke<&NvnFrame::SetQueueSize<&QueueBuilder::flush_threshold>>},
        {"nvnQueueInitialize", Invoke<&NvnFrame::Initialize<Object::kQueue>>},
        {"nvnQueueFinalize", Invoke<&NvnFrame::Finalize<Object::kQueue>>},
        {"nvnQueueFinish", Invoke<&NvnFrame::QueueFinish>},
        {"nvnSyncInitialize", Invoke<&NvnFrame::Initialize<Object::kSync>>},
        {"nvnSyncFinalize", Invoke<&NvnFrame::Finalize<Object::kSync>>},
        {"nvnSyncWait", Invoke<&NvnFrame::SyncWait>},
        {"nvnQueueFenceSync", Invoke<&NvnFrame::QueueFenceSync>},
        {"nvnQueueWaitSync", Invoke<&NvnFrame::QueueWaitSync>},
        {"nvnMemoryPoolBuilderSetDefaults", Invoke<&NvnFrame::SetDefaults<Object::kPool>>},
        {"nvnMemoryPoolBuilderSetDevice", Invoke<&NvnFrame::SetDevice<Object::kPool>>},
        {"nvnMemoryPoolBuilderSetStorage",
         Invoke<&NvnFrame::SetBuilderFields<Object::kPool, &Builder::storage, &Builder::byte_count_or_offset>>},
        {"nvnMemoryPoolBuilderSetFlags", Invoke<&NvnFrame::SetBuilderFields<Object::kPool, &Builder::flags>>},
        {"nvnMemoryPoolInitialize", Invoke<&NvnFrame::Initialize<Object::kPool>>},
        {"nvnMemoryPoolSetDebugLabel", Invoke<&NvnFrame::LabelObject<Object::kPool>>},
        {"nvnMemoryPoolMap", Invoke<&NvnFrame::MapPool>},
        {"nvnMemoryPoolGetBufferAddress", Invoke<&NvnFrame::PoolAddress>},
        {"nvnMemoryPoolGetSize", Invoke<&NvnFrame::PoolSize>},
        {"nvnMemoryPoolGetFlags", Invoke<&NvnFrame::PoolFlags>},
        {"nvnMemoryPoolFinalize", Invoke<&NvnFrame::Finalize<Object::kPool>>},
        {"nvnTexturePoolInitialize", Invoke<&NvnFrame::Initialize<Object::kTexturePool>>},
        {"nvnTexturePoolFinalize", Invoke<&NvnFrame::Finalize<Object::kTexturePool>>},
        {"nvnTexturePoolRegisterTexture", Invoke<&NvnFrame::RegisterTexture<false>>},
        {"nvnTexturePoolRegisterImage", Invoke<&NvnFrame::RegisterTexture<true>>},
        {"nvnSamplerPoolInitialize", Invoke<&NvnFrame::Initialize<Object::kSamplerPool>>},
        {"nvnSamplerPoolFinalize", Invoke<&NvnFrame::Finalize<Object::kSamplerPool>>},
        {"nvnSamplerPoolRegisterSampler", Invoke<&NvnFrame::RegisterSampler>},
        {"nvnSamplerBuilderSetDefaults", Invoke<&NvnFrame::SetDefaults<Object::kSampler>>},
        {"nvnSamplerBuilderSetDevice", Invoke<&NvnFrame::SetDevice<Object::kSampler>>},
        {"nvnSamplerBuilderSetMinMagFilter",
         Invoke<&NvnFrame::SetSamplerFields<&SamplerState::min_filter, &SamplerState::mag_filter>>},
        {"nvnSamplerBuilderSetWrapMode",
         Invoke<&NvnFrame::SetSamplerFields<&SamplerState::wrap_s, &SamplerState::wrap_t, &SamplerState::wrap_r>>},
        {"nvnSamplerBuilderSetLodClamp",
         Invoke<&NvnFrame::SetSamplerFields<&SamplerState::lod_min, &SamplerState::lod_max>>},
        {"nvnSamplerBuilderSetLodBias", Invoke<&NvnFrame::SetSamplerFields<&SamplerState::lod_bias>>},
        {"nvnSamplerBuilderSetCompare",
         Invoke<&NvnFrame::SetSamplerFields<&SamplerState::compare_mode, &SamplerState::compare_func>>},
        {"nvnSamplerBuilderSetBorderColor", Invoke<&NvnFrame::SetSamplerBorder>},
        {"nvnSamplerBuilderSetMaxAnisotropy", Invoke<&NvnFrame::SetSamplerFields<&SamplerState::max_anisotropy>>},
        {"nvnSamplerBuilderSetReductionFilter", Invoke<&NvnFrame::SetSamplerFields<&SamplerState::reduction>>},
        {"nvnSamplerInitialize", Invoke<&NvnFrame::Initialize<Object::kSampler>>},
        {"nvnSamplerFinalize", Invoke<&NvnFrame::Finalize<Object::kSampler>>},
        {"nvnSamplerSetDebugLabel", Invoke<&NvnFrame::LabelObject<Object::kSampler>>},
        {"nvnBufferBuilderSetDefaults", Invoke<&NvnFrame::SetDefaults<Object::kBuffer>>},
        {"nvnBufferBuilderSetDevice", Invoke<&NvnFrame::SetDevice<Object::kBuffer>>},
        {"nvnBufferBuilderSetStorage",
         Invoke<&NvnFrame::SetBuilderFields<Object::kBuffer, &Builder::storage, &Builder::byte_count_or_offset,
                                             &Builder::byte_count>>},
        {"nvnBufferInitialize", Invoke<&NvnFrame::Initialize<Object::kBuffer>>},
        {"nvnBufferSetDebugLabel", Invoke<&NvnFrame::LabelObject<Object::kBuffer>>},
        {"nvnBufferFinalize", Invoke<&NvnFrame::Finalize<Object::kBuffer>>},
        {"nvnBufferMap", Invoke<&NvnFrame::MapBuffer>},
        {"nvnBufferGetAddress", Invoke<&NvnFrame::BufferAddress>},
        {"nvnTextureBuilderSetDefaults", Invoke<&NvnFrame::SetDefaults<Object::kTexture>>},
        {"nvnTextureBuilderSetDevice", Invoke<&NvnFrame::SetDevice<Object::kTexture>>},
        {"nvnTextureBuilderSetTarget", Invoke<&NvnFrame::SetBuilderFields<Object::kTexture, &Builder::target>>},
        {"nvnTextureBuilderSetFlags", Invoke<&NvnFrame::SetBuilderFields<Object::kTexture, &Builder::flags>>},
        {"nvnTextureBuilderGetFlags", Invoke<&NvnFrame::TextureBuilderFlags>},
        {"nvnTextureBuilderSetFormat", Invoke<&NvnFrame::SetBuilderFields<Object::kTexture, &Builder::format>>},
        {"nvnTextureBuilderSetWidth", Invoke<&NvnFrame::SetBuilderFields<Object::kTexture, &Builder::width>>},
        {"nvnTextureBuilderSetHeight", Invoke<&NvnFrame::SetBuilderFields<Object::kTexture, &Builder::height>>},
        {"nvnTextureBuilderSetDepth", Invoke<&NvnFrame::SetTextureField<&TextureBuilder::depth>>},
        {"nvnTextureBuilderSetLevels", Invoke<&NvnFrame::SetTextureField<&TextureBuilder::levels>>},
        {"nvnTextureBuilderSetSamples", Invoke<&NvnFrame::SetTextureField<&TextureBuilder::samples>>},
        {"nvnTextureBuilderSetStride", Invoke<&NvnFrame::SetTextureField<&TextureBuilder::stride, true>>},
        {"nvnTextureBuilderSetSize2D",
         Invoke<&NvnFrame::SetBuilderFields<Object::kTexture, &Builder::width, &Builder::height>>},
        {"nvnTextureBuilderSetStorage",
         Invoke<&NvnFrame::SetBuilderFields<Object::kTexture, &Builder::storage, &Builder::byte_count_or_offset>>},
        {"nvnTextureBuilderSetPackagedTextureLayout", Invoke<&NvnFrame::SetPackagedTextureLayout>},
        {"nvnTextureBuilderGetStorageAlignment", Invoke<&NvnFrame::TextureStorage<true>>},
        {"nvnTextureBuilderGetStorageSize", Invoke<&NvnFrame::TextureStorage<false>>},
        {"nvnTextureViewSetDefaults", Invoke<&NvnFrame::StateDefaults<TextureView>>},
        {"nvnTextureViewSetLevels", Invoke<&NvnFrame::TextureViewRange<true, true>>},
        {"nvnTextureViewSetLayers", Invoke<&NvnFrame::TextureViewRange<true, false>>},
        {"nvnTextureViewGetLevels", Invoke<&NvnFrame::TextureViewRange<false, true>>},
        {"nvnTextureViewGetLayers", Invoke<&NvnFrame::TextureViewRange<false, false>>},
        {"nvnTextureViewSetFormat", Invoke<&NvnFrame::SetTextureViewField<&TextureView::format>>},
        {"nvnTextureViewSetSwizzle", Invoke<&NvnFrame::SetTextureViewSwizzle>},
        {"nvnTextureViewSetDepthStencilMode",
         Invoke<&NvnFrame::SetTextureViewField<&TextureView::depth_stencil_mode>>},
        {"nvnTextureViewSetTarget", Invoke<&NvnFrame::SetTextureViewField<&TextureView::target>>},
        {"nvnTextureViewGetTarget", Invoke<&NvnFrame::GetTextureViewTarget>},
        {"nvnTextureInitialize", Invoke<&NvnFrame::Initialize<Object::kTexture>>},
        {"nvnTextureFinalize", Invoke<&NvnFrame::Finalize<Object::kTexture>>},
        {"nvnTextureWriteTexels", Invoke<&NvnFrame::VolumeTexels<false>>},
        {"nvnTextureFlushTexels", Invoke<&NvnFrame::VolumeTexels<true>>},
        {"nvnTextureGetWidth", Invoke<&NvnFrame::GetTextureField<&TextureBuilder::width>>},
        {"nvnTextureGetHeight", Invoke<&NvnFrame::GetTextureField<&TextureBuilder::height>>},
        {"nvnTextureGetNvRmSurfaceNVX", Invoke<&NvnFrame::GetNvRmSurface>},
        {"nvnTextureGetZCullStorageSize", Invoke<&NvnFrame::GetZCullStorageSize>},
        {"nvnTextureGetDepth", Invoke<&NvnFrame::GetTextureField<&TextureBuilder::depth>>},
        {"nvnTextureGetTarget", Invoke<&NvnFrame::GetTextureField<&TextureBuilder::target>>},
        {"nvnTextureGetFormat", Invoke<&NvnFrame::GetTextureField<&TextureBuilder::format>>},
        {"nvnTextureGetLevels", Invoke<&NvnFrame::GetTextureField<&TextureBuilder::levels>>},
        {"nvnTextureGetSamples", Invoke<&NvnFrame::GetTextureField<&TextureBuilder::samples>>},
        {"nvnTextureGetFlags", Invoke<&NvnFrame::GetTextureField<&TextureBuilder::flags>>},
        {"nvnWindowBuilderSetDefaults", Invoke<&NvnFrame::SetDefaults<Object::kWindow>>},
        {"nvnWindowBuilderSetDevice", Invoke<&NvnFrame::SetDevice<Object::kWindow>>},
        {"nvnWindowBuilderSetNativeWindow", Invoke<&NvnFrame::WindowNativeWindow>},
        {"nvnWindowBuilderSetPresentInterval", Invoke<&NvnFrame::WindowPresentInterval>},
        {"nvnWindowBuilderSetTextures", Invoke<&NvnFrame::WindowTextures>},
        {"nvnWindowInitialize", Invoke<&NvnFrame::Initialize<Object::kWindow>>},
        {"nvnWindowFinalize", Invoke<&NvnFrame::Finalize<Object::kWindow>>},
        {"nvnWindowSetPresentInterval", Invoke<&NvnFrame::SetWindowPresentInterval>},
        {"nvnWindowGetPresentInterval", Invoke<&NvnFrame::GetWindowPresentInterval>},
        {"nvnCommandBufferInitialize", Invoke<&NvnFrame::Initialize<Object::kCommandBuffer>>},
        {"nvnCommandBufferFinalize", Invoke<&NvnFrame::Finalize<Object::kCommandBuffer>>},
        {"nvnCommandBufferSetMemoryCallback",
         Invoke<&NvnFrame::SetCommandBufferField<&CommandBuffer::memory_callback>>},
        {"nvnCommandBufferSetMemoryCallbackData",
         Invoke<&NvnFrame::SetCommandBufferField<&CommandBuffer::memory_callback_data>>},
        {"nvnCommandBufferAddCommandMemory", Invoke<&NvnFrame::AddCommandBufferMemory<true>>},
        {"nvnCommandBufferAddControlMemory", Invoke<&NvnFrame::AddCommandBufferMemory<false>>},
        {"nvnProgramInitialize", Invoke<&NvnFrame::Initialize<Object::kProgram>>},
        {"nvnProgramFinalize", Invoke<&NvnFrame::Finalize<Object::kProgram>>},
        {"nvnProgramSetShaders", Invoke<&NvnFrame::SetShaders<false>>},
        {"nvnProgramSetShadersExt", Invoke<&NvnFrame::SetShaders<true>>},
        {"nvnQueueAcquireTexture", Invoke<&NvnFrame::AcquireTexture<true>>},
        {"nvnWindowAcquireTexture", Invoke<&NvnFrame::AcquireTexture<false>>},
        {"nvnCommandBufferBeginRecording", Invoke<&NvnFrame::BeginRecording>},
        {"nvnCommandBufferPushDebugGroup", Invoke<&NvnFrame::RecordDebugAnnotation>},
        {"nvnCommandBufferPushDebugGroupDynamic", Invoke<&NvnFrame::RecordDebugAnnotation>},
        {"nvnCommandBufferPushDebugGroupStatic", Invoke<&NvnFrame::RecordDebugAnnotation>},
        {"nvnCommandBufferPopDebugGroup", Invoke<&NvnFrame::RecordDebugAnnotation>},
        {"nvnCommandBufferPopDebugGroupId", Invoke<&NvnFrame::RecordDebugAnnotation>},
        {"nvnCommandBufferInsertDebugMarker", Invoke<&NvnFrame::RecordDebugAnnotation>},
        {"nvnCommandBufferInsertDebugMarkerDynamic", Invoke<&NvnFrame::RecordDebugAnnotation>},
        {"nvnCommandBufferInsertDebugMarkerStatic", Invoke<&NvnFrame::RecordDebugAnnotation>},
        {"nvnCommandBufferSetShaderScratchMemory", Invoke<&NvnFrame::SetShaderScratchMemory>},
        {"nvnCommandBufferBarrier", Invoke<&NvnFrame::Barrier>},
        {"nvnCommandBufferReportCounter", Invoke<&NvnFrame::ReportCounter>},
        {"nvnCommandBufferSetTexturePool",
         Invoke<&NvnFrame::SetDescriptorPool<Object::kTexturePool, &CommandBuffer::texture_pool>>},
        {"nvnCommandBufferSetSamplerPool",
         Invoke<&NvnFrame::SetDescriptorPool<Object::kSamplerPool, &CommandBuffer::sampler_pool>>},
        {"nvnCommandBufferSetRenderTargets", Invoke<&NvnFrame::SetRenderTargets>},
        {"nvnCommandBufferSaveZCullData", Invoke<&NvnFrame::RecordZCullTransfer>},
        {"nvnCommandBufferRestoreZCullData", Invoke<&NvnFrame::RecordZCullTransfer>},
        {"nvnCommandBufferClearColor", Invoke<&NvnFrame::ClearColor>},
        {"nvnCommandBufferClearDepthStencil", Invoke<&NvnFrame::ClearDepthStencil>},
        {"nvnCommandBufferClearTexture", Invoke<&NvnFrame::ClearTexture>},
        {"nvnCommandBufferSetCopyRowStride", Invoke<&NvnFrame::SetCopyStride<true>>},
        {"nvnCommandBufferSetCopyImageStride", Invoke<&NvnFrame::SetCopyStride<false>>},
        {"nvnCommandBufferCopyTextureToBuffer", Invoke<&NvnFrame::CopyTextureBuffer<false>>},
        {"nvnCommandBufferCopyBufferToTexture", Invoke<&NvnFrame::CopyTextureBuffer<true>>},
        {"nvnCommandBufferCopyTextureToTexture", Invoke<&NvnFrame::CopyTextureToTexture>},
        {"nvnCommandBufferSetViewport", Invoke<&NvnFrame::SetViewport<false>>},
        {"nvnCommandBufferSetViewports", Invoke<&NvnFrame::SetViewport<true>>},
        {"nvnCommandBufferSetStencilValueMask", Invoke<&NvnFrame::SetStencilValue<&FrameStencilValues::compare_mask>>},
        {"nvnCommandBufferSetStencilMask", Invoke<&NvnFrame::SetStencilValue<&FrameStencilValues::write_mask>>},
        {"nvnCommandBufferSetStencilRef", Invoke<&NvnFrame::SetStencilValue<&FrameStencilValues::reference>>},
        {"nvnCommandBufferSetPolygonOffsetClamp", Invoke<&NvnFrame::SetPolygonOffsetClamp>},
        {"nvnCommandBufferSetDepthClamp", Invoke<&NvnFrame::SetRasterControl<&CommandBuffer::depth_clamp>>},
        {"nvnCommandBufferSetRasterizerDiscard",
         Invoke<&NvnFrame::SetRasterControl<&CommandBuffer::rasterizer_discard>>},
        {"nvnCommandBufferSetSampleMask", Invoke<&NvnFrame::SetRasterControl<&CommandBuffer::sample_enabled>>},
        {"nvnCommandBufferSetDepthBounds", Invoke<&NvnFrame::SetDepthBounds>},
        {"nvnCommandBufferSetDepthRange", Invoke<&NvnFrame::SetDepthRange<false>>},
        {"nvnCommandBufferSetDepthRanges", Invoke<&NvnFrame::SetDepthRange<true>>},
        {"nvnCommandBufferSetScissor", Invoke<&NvnFrame::SetScissor<false>>},
        {"nvnCommandBufferSetScissors", Invoke<&NvnFrame::SetScissor<true>>},
        {"nvnCommandBufferBindVertexBuffer", Invoke<&NvnFrame::BindVertexBuffer<false>>},
        {"nvnCommandBufferBindVertexBuffers", Invoke<&NvnFrame::BindVertexBuffer<true>>},
        {"nvnCommandBufferBindUniformBuffer", Invoke<&NvnFrame::BindUniformBuffer>},
        {"nvnCommandBufferBindProgram", Invoke<&NvnFrame::BindProgram>},
        {"nvnCommandBufferBindImage", Invoke<&NvnFrame::BindImage>},
        {"nvnCommandBufferBindTexture", Invoke<&NvnFrame::BindTexture<false>>},
        {"nvnCommandBufferBindTextures", Invoke<&NvnFrame::BindTexture<true>>},
        {"nvnCommandBufferBindStorageBuffer", Invoke<&NvnFrame::BindStorageBuffer>},
        {"nvnCommandBufferDispatchCompute", Invoke<&NvnFrame::RecordDispatch>},
        {"nvnCommandBufferBindVertexAttribState",
         Invoke<&NvnFrame::BindVertexState<VertexAttribState, &Recording::attribs>>},
        {"nvnCommandBufferBindVertexStreamState",
         Invoke<&NvnFrame::BindVertexState<VertexStreamState, &Recording::streams>>},
        {"nvnCommandBufferDrawArrays", Invoke<&NvnFrame::RecordDraw<DrawKind::kArrays>>},
        {"nvnCommandBufferDrawArraysInstanced", Invoke<&NvnFrame::RecordDraw<DrawKind::kArraysInstanced>>},
        {"nvnCommandBufferDrawElementsBaseVertex", Invoke<&NvnFrame::RecordDraw<DrawKind::kElementsBaseVertex>>},
        {"nvnCommandBufferDrawElementsIndirect", Invoke<&NvnFrame::RecordDraw<DrawKind::kElementsIndirect>>},
        {"nvnCommandBufferDrawElementsInstanced", Invoke<&NvnFrame::RecordDraw<DrawKind::kElementsInstanced>>},
        {"nvnCommandBufferUpdateUniformBuffer", Invoke<&NvnFrame::UpdateUniformBuffer>},
        {"nvnCommandBufferCallCommands", Invoke<&NvnFrame::CallCommands>},
        {"nvnCommandBufferEndRecording", Invoke<&NvnFrame::EndRecording>},
        {"nvnQueueSubmitCommands", Invoke<&NvnFrame::SubmitCommands>},
        {"nvnQueuePresentTexture", Invoke<&NvnFrame::PresentTexture>},
        {"nvnChannelMaskStateSetDefaults", Invoke<&NvnFrame::StateDefaults<ChannelMaskState>>},
        {"nvnChannelMaskStateSetChannelMask", Invoke<&NvnFrame::SetChannelMask>},
        {"nvnCommandBufferBindChannelMaskState", Invoke<&NvnFrame::BindState<ChannelMaskState, &CommandBuffer::channels>>},
        {"nvnPolygonStateSetDefaults", Invoke<&NvnFrame::StateDefaults<PolygonState>>},
        {"nvnPolygonStateSetCullFace", Invoke<&NvnFrame::SetStateFields<PolygonState, 0, &PolygonState::cull_face>>},
        {"nvnPolygonStateSetFrontFace", Invoke<&NvnFrame::SetStateFields<PolygonState, 0, &PolygonState::front_face>>},
        {"nvnPolygonStateSetPolygonMode", Invoke<&NvnFrame::SetStateFields<PolygonState, 0, &PolygonState::mode>>},
        {"nvnPolygonStateSetPolygonOffsetEnables",
         Invoke<&NvnFrame::SetStateFields<PolygonState, 0, &PolygonState::offset_enables>>},
        {"nvnCommandBufferBindPolygonState", Invoke<&NvnFrame::BindState<PolygonState, &CommandBuffer::polygon>>},
        {"nvnBlendStateSetDefaults", Invoke<&NvnFrame::StateDefaults<BlendState>>},
        {"nvnBlendStateSetBlendTarget", Invoke<&NvnFrame::SetStateFields<BlendState, 0, &BlendState::target>>},
        {"nvnBlendStateSetBlendFunc",
         Invoke<&NvnFrame::SetStateFields<BlendState, 0, &BlendState::src_color, &BlendState::dst_color,
                                          &BlendState::src_alpha, &BlendState::dst_alpha>>},
        {"nvnBlendStateSetBlendEquation",
         Invoke<&NvnFrame::SetStateFields<BlendState, 0, &BlendState::color_op, &BlendState::alpha_op>>},
        {"nvnDepthStencilStateSetDefaults", Invoke<&NvnFrame::StateDefaults<DepthStencilState>>},
        {"nvnDepthStencilStateSetDepthTestEnable",
         Invoke<&NvnFrame::SetStateFields<DepthStencilState, 0, &DepthStencilState::depth_test>>},
        {"nvnDepthStencilStateSetDepthWriteEnable",
         Invoke<&NvnFrame::SetStateFields<DepthStencilState, 0, &DepthStencilState::depth_write>>},
        {"nvnDepthStencilStateSetDepthFunc",
         Invoke<&NvnFrame::SetStateFields<DepthStencilState, 0, &DepthStencilState::depth_func>>},
        {"nvnDepthStencilStateSetStencilTestEnable",
         Invoke<&NvnFrame::SetStateFields<DepthStencilState, 0, &DepthStencilState::stencil_test>>},
        {"nvnDepthStencilStateSetStencilFunc", Invoke<&NvnFrame::SetStencil<false>>},
        {"nvnDepthStencilStateSetStencilOp", Invoke<&NvnFrame::SetStencil<true>>},
        {"nvnCommandBufferBindDepthStencilState",
         Invoke<&NvnFrame::BindState<DepthStencilState, &CommandBuffer::depth_stencil>>},
        {"nvnMultisampleStateSetDefaults", Invoke<&NvnFrame::StateDefaults<MultisampleState>>},
        {"nvnMultisampleStateSetMultisampleEnable", Invoke<&NvnFrame::SetMultisampleEnable<1>>},
        {"nvnMultisampleStateSetAlphaToCoverageEnable", Invoke<&NvnFrame::SetMultisampleEnable<2>>},
        {"nvnMultisampleStateSetAlphaToCoverageDither", Invoke<&NvnFrame::SetMultisampleEnable<4>>},
        {"nvnMultisampleStateSetSamples",
         Invoke<&NvnFrame::SetStateFields<MultisampleState, 0, &MultisampleState::samples>>},
        {"nvnMultisampleStateSetRasterSamples",
         Invoke<&NvnFrame::SetStateFields<MultisampleState, 0, &MultisampleState::raster_samples>>},
        {"nvnCommandBufferBindMultisampleState",
         Invoke<&NvnFrame::BindState<MultisampleState, &CommandBuffer::multisample>>},
        {"nvnColorStateSetLogicOp", Invoke<&NvnFrame::SetStateFields<ColorState, 0, &ColorState::logic_op>>},
        {"nvnColorStateSetAlphaTest", Invoke<&NvnFrame::SetStateFields<ColorState, 0, &ColorState::alpha_test>>},
        {"nvnCommandBufferBindColorState", Invoke<&NvnFrame::BindState<ColorState, &CommandBuffer::color>>},
        {"nvnCommandBufferSetAlphaRef", Invoke<&NvnFrame::SetAlphaRef>},
        {"nvnCommandBufferSetBlendColor", Invoke<&NvnFrame::SetBlendColor>},
        {"nvnCommandBufferBindBlendState", Invoke<&NvnFrame::BindBlendState>},
        {"nvnColorStateSetDefaults", Invoke<&NvnFrame::StateDefaults<ColorState>>},
        {"nvnColorStateSetBlendEnable", Invoke<&NvnFrame::SetBlendEnable>},
        {"nvnColorStateGetBlendEnable", Invoke<&NvnFrame::GetBlendEnable>},
        {"nvnVertexAttribStateSetDefaults", Invoke<&NvnFrame::StateDefaults<VertexAttribState>>},
        {"nvnVertexAttribStateSetFormat",
         Invoke<&NvnFrame::SetStateFields<VertexAttribState, 1u << 2, &VertexAttribState::format,
                                         &VertexAttribState::offset>>},
        {"nvnVertexAttribStateSetStreamIndex",
         Invoke<&NvnFrame::SetStateFields<VertexAttribState, 0, &VertexAttribState::stream>>},
        {"nvnVertexStreamStateSetDefaults", Invoke<&NvnFrame::StateDefaults<VertexStreamState>>},
        {"nvnVertexStreamStateSetStride",
         Invoke<&NvnFrame::SetStateFields<VertexStreamState, 1u << 1, &VertexStreamState::stride>>},
        {"nvnVertexStreamStateSetDivisor",
         Invoke<&NvnFrame::SetStateFields<VertexStreamState, 0, &VertexStreamState::divisor>>},
    };
    return entries;
}

std::span<const BiwaGuestThunk> NvnFrame::Thunks() {
    static const auto slots = [] {
        const auto entries = Procedures();
        // The dispatcher maps this whole table at boot. Unknown procedures get stable,
        // per-launch guest addresses within the reserved tail.
        std::vector<BiwaGuestThunk> table(entries.size() + kUnimplementedSlots, UnimplementedProcedure);
        std::ranges::transform(entries, table.begin(), &Procedure::invoke);
        return table;
    }();
    return slots;
}

BiwaNsoResult NvnFrame::Bootstrap(BiwaCpu* cpu, BiwaNsoContext* context) {
    auto* self = static_cast<NvnFrame*>(context->port_data);
    if (!self) {
        return BIWA_NSO_HOST_CALLBACK_FAILED;
    }
    const std::lock_guard lock(self->mutex_);
    const auto result = self->Lookup(*cpu, *context, cpu->x[0], true);
    if (context->trace_nvn && result != BIWA_NSO_OK) {
        self->TraceCall(*cpu, *context, "nvnBootstrapLoader", result);
    }
    return result;
}

BiwaNsoResult NvnFrame::Lookup(BiwaCpu& cpu, BiwaNsoContext& context, std::uint64_t address, bool bootstrap) {
    const auto slots = Thunks();
    if (context.thunks != slots.data() || context.thunk_count != slots.size()) {
        return Stop("NVN lookup", "procedure slots are unavailable");
    }

    std::array<char, 128> name;
    for (std::size_t i = 0; i < name.size(); ++i) {
        if (i > UINT64_MAX - address) {
            return MemoryFault(context, UINT64_MAX);
        }
        if (!ReadGuest(context, address + i, name[i])) {
            return MemoryFault(context, address + i);
        }
        if (name[i] == '\0') {
            const std::string_view procedure(name.data(), i);
            const auto procedures = bootstrap ? Procedures().first(1) : Procedures();
            const auto it = std::ranges::find(procedures, procedure, &Procedure::name);
            const bool missing = it == procedures.end();
            const char* reason = missing ? "procedure is unavailable" : nullptr;
            cpu.x[0] = 0;
            if (!missing) {
                cpu.x[0] = context.thunk_base + 4 * (it - procedures.begin());
            } else if (!bootstrap && procedure.starts_with("nvn") && procedure.size() > 3) {
                const auto& names = unimplemented_procedures_;
                const auto found = std::ranges::find(names, procedure);
                const auto index = static_cast<std::size_t>(found - names.begin());
                if (index == names.size()) {
                    if (index == kUnimplementedSlots) {
                        return Stop(procedure, "diagnostic procedure slots exhausted");
                    }
                    unimplemented_procedures_.emplace_back(procedure);
                }
                cpu.x[0] = context.thunk_base + 4 * (procedures.size() + index);
                reason = "returned a diagnostic thunk for an unimplemented procedure";
            }
            if (context.trace_nvn && (context.trace_nvn_calls || (missing && cpu.x[0] == 0))) {
                context.trace_nvn(&cpu, &context, name.data(), reason, true);
            }
            return BIWA_NSO_OK;
        }
    }
    return Stop("NVN lookup", "procedure name is too long");
}

BiwaNsoResult NvnFrame::UnimplementedProcedure(BiwaCpu* cpu, BiwaNsoContext* context) {
    auto* self = static_cast<NvnFrame*>(context->port_data);
    if (!self) {
        return BIWA_NSO_HOST_CALLBACK_FAILED;
    }
    const std::lock_guard lock(self->mutex_);
    const auto base = context->thunk_base + 4 * Procedures().size();
    if (cpu->pc < base || (cpu->pc - base) % 4 || (cpu->pc - base) / 4 >= self->unimplemented_procedures_.size()) {
        return BIWA_NSO_MISSING_BLOCK;
    }
    const auto& name = self->unimplemented_procedures_[(cpu->pc - base) / 4];
    try {
        self->failure_.emplace(Errc::kUnsupported, std::format("[nvn] {} is not implemented", name));
    } catch (const std::bad_alloc&) {
        self->failure_.emplace(Errc::kIo, "NVN graphics allocation failed");
    }
    if (context->trace_nvn) {
        self->TraceCall(*cpu, *context, name.c_str(), BIWA_NSO_HOST_CALLBACK_FAILED);
    }
    return BIWA_NSO_HOST_CALLBACK_FAILED;
}

BiwaNsoResult NvnFrame::GetProcAddress(BiwaCpu& cpu, BiwaNsoContext& context) {
    if (cpu.x[0] != 0 && !IsObject(Object::kDevice, cpu.x[0])) {
        return Stop("nvnDeviceGetProcAddress", "unknown device");
    }
    return Lookup(cpu, context, cpu.x[1], false);
}

template <bool set>
BiwaNsoResult NvnFrame::WindowOrigin(BiwaCpu& cpu, BiwaNsoContext&) {
    auto* object = FindObject(Object::kDevice, cpu.x[0]);
    constexpr auto name = set ? "nvnDeviceSetWindowOriginMode" : "nvnDeviceGetWindowOriginMode";
    if (!object) return Stop(name, "unknown device");
    auto& device = std::get<Device>(object->state);
    if constexpr (set) {
        if (W(cpu, 1) > 1) return Stop(name, "invalid window origin");
        device.upper_left = W(cpu, 1) == 1;
    } else {
        cpu.x[0] = device.upper_left;
    }
    return BIWA_NSO_OK;
}

template <bool set>
BiwaNsoResult NvnFrame::WindowCrop(BiwaCpu& cpu, BiwaNsoContext& context) {
    auto* object = FindObject(Object::kWindow, cpu.x[0]);
    constexpr auto name = set ? "nvnWindowSetCrop" : "nvnWindowGetCrop";
    if (!object) return Stop(name, "unknown window");
    auto& window = std::get<Window>(object->state);
    if constexpr (set) {
        const auto x = W(cpu, 1), y = W(cpu, 2), w = W(cpu, 3), h = W(cpu, 4);
        if (!(x | y | w | h)) {
            window.explicit_crop.reset();
            return BIWA_NSO_OK;
        }
        if (!w || !h || x >= window.extent.width || y >= window.extent.height ||
            w > window.extent.width - x || h > window.extent.height - y) {
            return Stop(name, "crop outside window texture");
        }
        window.explicit_crop = FrameRect{static_cast<std::int32_t>(x), static_cast<std::int32_t>(y), w, h};
    } else {
        static_assert(sizeof(FrameRect) == 16);
        if (!WriteGuest(context, cpu.x[1], window.Crop(context))) return MemoryFault(context, cpu.x[1]);
    }
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::SetDepthMode(BiwaCpu& cpu, BiwaNsoContext&) {
    auto* device = FindObject(Object::kDevice, cpu.x[0]);
    if (!device) {
        return Stop("nvnDeviceSetDepthMode", "unknown device");
    }
    const auto mode = W(cpu, 1);
    if (mode > 1) {
        return Stop("nvnDeviceSetDepthMode", "invalid clip depth mode");
    }
    std::get<Device>(device->state).zero_to_one_depth = mode == 1;
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::GetDeviceInteger(BiwaCpu& cpu, BiwaNsoContext& context) {
    if (cpu.x[0] != 0 && !IsObject(Object::kDevice, cpu.x[0])) {
        return Stop("nvnDeviceGetInteger", "unknown device");
    }
    const auto property = W(cpu, 1);
    if (property >= kDeviceIntegers.size() || !kDeviceIntegers[property]) {
        return Stop("nvnDeviceGetInteger", std::format("unsupported property {:#x}", property));
    }
    return WriteGuest(context, cpu.x[2], *kDeviceIntegers[property])
        ? BIWA_NSO_OK : MemoryFault(context, cpu.x[2]);
}

const NvnFrame::ObjectLayout& NvnFrame::Layout(Object kind) {
    // Opaque guest storage sizes for the Switch ABI covered by this renderer.
    static constexpr ObjectLayout layouts[] = {
        {0x3000, 0x40, "device"},
        {0x2000, 0x40, "queue"},
        {0x100, 0x40, "memory pool"},
        {0xc0, 0x80, "texture"},
        {0x180, 0x40, "window"},
        {0xa0, 0, "command buffer"},
        {0x30, 0x40, "buffer"},
        {0xc0, 0, "program"},
        {0x40, 0, "sync"},
        {0x20, 0, "texture pool"},
        {0x20, 0, "sampler pool"},
        {0x30, 0x40, "sampler"},
    };
    static_assert(std::size(layouts) == static_cast<std::size_t>(Object::kCount));
    return layouts[static_cast<std::size_t>(kind)];
}

std::uint64_t NvnFrame::BuilderTag(Object kind) {
    return UINT64_C(0x424957415f4e5600) | (1 + static_cast<std::uint64_t>(kind));
}

NvnFrame::Builder NvnFrame::DefaultBuilder(Object kind) {
    if (kind == Object::kTexture) {
        const TextureBuilder texture{.tag = BuilderTag(kind), .target = kTexture2D, .depth = 1, .levels = 1};
        return std::bit_cast<Builder>(texture);
    }
    if (kind == Object::kWindow) {
        const WindowBuilder window{.tag = BuilderTag(kind), .present_interval = 1};
        return std::bit_cast<Builder>(window);
    }
    if (kind == Object::kSampler) {
        const SamplerBuilder sampler{.tag = BuilderTag(kind),
                                     .state = {.lod_min = -1000, .lod_max = 1000, .max_anisotropy = 1,
                                               .min_filter = 4, .mag_filter = 1, .compare_func = 2}};
        return std::bit_cast<Builder>(sampler);
    }
    return {.tag = BuilderTag(kind)};
}

const NvnFrame::Resource* NvnFrame::FindObject(Object kind, std::uint64_t address) const {
    const auto object = objects_.find(address);
    return object != objects_.end() && object->second.kind == kind ? &object->second : nullptr;
}

NvnFrame::Resource* NvnFrame::FindObject(Object kind, std::uint64_t address) {
    return const_cast<Resource*>(std::as_const(*this).FindObject(kind, address));
}

bool NvnFrame::IsObject(Object kind, std::uint64_t address) const {
    return FindObject(kind, address) != nullptr;
}

bool NvnFrame::OverlapsObjects(std::uint64_t address, std::uint64_t size) const {
    // Live opaque objects have disjoint spans. Only the neighboring allocations can overlap.
    const auto next = objects_.lower_bound(address);
    if (next != objects_.end() && Overlaps(address, size, next->first, Layout(next->second.kind).size)) {
        return true;
    }
    if (next != objects_.begin()) {
        const auto previous = std::prev(next);
        return Overlaps(address, size, previous->first, Layout(previous->second.kind).size);
    }
    return false;
}

bool NvnFrame::OverlapsPoolStorage(std::uint64_t address, std::uint64_t size) const {
    return std::ranges::any_of(objects_, [&](const auto& item) {
        const auto& resource = item.second;
        return resource.kind == Object::kPool && Overlaps(address, size, resource.builder.storage,
                                                           resource.builder.byte_count_or_offset);
    });
}

BiwaNsoResult NvnFrame::ReadBuilder(BiwaNsoContext& context, Object kind, std::uint64_t address,
                                    Builder& builder, bool allow_uninitialized, bool* initialized) {
    const auto& layout = Layout(kind);
    if (address == 0 || address % alignof(Builder) != 0 ||
        !Probe(context, address, layout.builder_size, false) || !ReadGuest(context, address, builder)) {
        return MemoryFault(context, address);
    }
    const bool tagged = builder.tag == BuilderTag(kind);
    if (initialized) {
        *initialized = tagged;
    }
    if (!tagged) {
        if (!allow_uninitialized) {
            return Stop(layout.name, "builder has not been initialized");
        }
        builder = DefaultBuilder(kind);
    }
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::WriteBuilder(BiwaNsoContext& context, Object kind, std::uint64_t address, const Builder& builder,
                                    const PackagedTextureLayout* packaged) {
    const auto& layout = Layout(kind);
    if (OverlapsObjects(address, layout.builder_size) || OverlapsPoolStorage(address, layout.builder_size)) {
        return Stop(layout.name, "builder overlaps an active object or pool");
    }
    if (!Probe(context, address, layout.builder_size, true) ||
        !(packaged ? WriteGuest(context, address, TextureBuilderStorage{builder, *packaged})
                   : WriteGuest(context, address, builder))) {
        return MemoryFault(context, address);
    }
    return BIWA_NSO_OK;
}

template <NvnFrame::Object kind>
BiwaNsoResult NvnFrame::SetDefaults(BiwaCpu& cpu, BiwaNsoContext& context) {
    Builder previous;
    const auto read = ReadBuilder(context, kind, cpu.x[0], previous, true);
    if (read != BIWA_NSO_OK) {
        return read;
    }
    auto builder = DefaultBuilder(kind);
    builder.device = previous.device;
    const PackagedTextureLayout empty{};
    return WriteBuilder(context, kind, cpu.x[0], builder, kind == Object::kTexture ? &empty : nullptr);
}

template <NvnFrame::Object kind>
BiwaNsoResult NvnFrame::SetDevice(BiwaCpu& cpu, BiwaNsoContext& context) {
    if (!IsObject(Object::kDevice, cpu.x[1])) {
        return Stop(Layout(kind).name, "builder requires an initialized device");
    }
    Builder builder;
    bool initialized;
    const auto read = ReadBuilder(context, kind, cpu.x[0], builder, true, &initialized);
    if (read != BIWA_NSO_OK) {
        return read;
    }
    builder.device = cpu.x[1];
    const PackagedTextureLayout empty{};
    return WriteBuilder(context, kind, cpu.x[0], builder, kind == Object::kTexture && !initialized ? &empty : nullptr);
}

template <NvnFrame::Object kind, auto... fields>
BiwaNsoResult NvnFrame::SetBuilderFields(BiwaCpu& cpu, BiwaNsoContext& context) {
    Builder builder;
    const auto read = ReadBuilder(context, kind, cpu.x[0], builder);
    if (read != BIWA_NSO_OK) {
        return read;
    }
    // x0 holds the builder pointer. Write the remaining arguments in register order.
    unsigned reg = 1;
    ((builder.*fields = static_cast<std::remove_reference_t<decltype(builder.*fields)>>(cpu.x[reg++])), ...);
    return WriteBuilder(context, kind, cpu.x[0], builder);
}

template <std::uint64_t NvnFrame::QueueBuilder::*field>
BiwaNsoResult NvnFrame::SetQueueSize(BiwaCpu& cpu, BiwaNsoContext& context) {
    Builder builder;
    const auto read = ReadBuilder(context, Object::kQueue, cpu.x[0], builder);
    if (read != BIWA_NSO_OK) {
        return read;
    }
    auto queue = std::bit_cast<QueueBuilder>(builder);
    queue.*field = cpu.x[1];
    return WriteBuilder(context, Object::kQueue, cpu.x[0], std::bit_cast<Builder>(queue));
}

template <auto field, bool wide>
BiwaNsoResult NvnFrame::SetTextureField(BiwaCpu& cpu, BiwaNsoContext& context) {
    Builder builder;
    const auto read = ReadBuilder(context, Object::kTexture, cpu.x[0], builder);
    if (read != BIWA_NSO_OK) {
        return read;
    }
    auto texture = std::bit_cast<TextureBuilder>(builder);
    using Field = std::remove_reference_t<decltype(texture.*field)>;
    const auto value = wide ? cpu.x[1] : W(cpu, 1);
    if (value > std::numeric_limits<Field>::max()) {
        return Stop("NVN texture builder", "value exceeds the supported range");
    }
    texture.*field = static_cast<Field>(value);
    return WriteBuilder(context, Object::kTexture, cpu.x[0], std::bit_cast<Builder>(texture));
}

template <auto... fields>
BiwaNsoResult NvnFrame::SetSamplerFields(BiwaCpu& cpu, BiwaNsoContext& context) {
    Builder builder;
    const auto result = ReadBuilder(context, Object::kSampler, cpu.x[0], builder);
    if (result != BIWA_NSO_OK) {
        return result;
    }
    auto sampler = std::bit_cast<SamplerBuilder>(builder);
    unsigned scalar_reg = 1;
    unsigned vector_reg = 0;
    const auto set = [&](auto& field) {
        using Field = std::remove_reference_t<decltype(field)>;
        if constexpr (std::is_same_v<Field, float>) {
            std::memcpy(&field, cpu.v[vector_reg++], sizeof(field));
            return std::isfinite(field);
        } else {
            const auto value = W(cpu, scalar_reg++);
            field = static_cast<Field>(value);
            return value <= std::numeric_limits<Field>::max();
        }
    };
    if (!(set(sampler.state.*fields) && ...)) {
        return Stop("NVN sampler builder", "invalid state value");
    }
    return WriteBuilder(context, Object::kSampler, cpu.x[0], std::bit_cast<Builder>(sampler));
}

BiwaNsoResult NvnFrame::SetSamplerBorder(BiwaCpu& cpu, BiwaNsoContext& context) {
    Builder builder;
    const auto result = ReadBuilder(context, Object::kSampler, cpu.x[0], builder);
    if (result != BIWA_NSO_OK) {
        return result;
    }
    auto sampler = std::bit_cast<SamplerBuilder>(builder);
    if (!ReadGuest(context, cpu.x[1], sampler.state.border)) {
        return MemoryFault(context, cpu.x[1]);
    }
    return WriteBuilder(context, Object::kSampler, cpu.x[0], std::bit_cast<Builder>(sampler));
}

template <NvnFrame::Object kind>
BiwaNsoResult NvnFrame::Initialize(BiwaCpu& cpu, BiwaNsoContext& context) {
    const auto address = cpu.x[0];
    const auto& layout = Layout(kind);
    if (address == 0 || address % alignof(Builder) != 0 || !Probe(context, address, layout.size, true)) {
        return MemoryFault(context, address);
    }
    const auto reject = [&cpu] {
        cpu.x[0] = 0;
        return BIWA_NSO_OK;
    };
    if (OverlapsObjects(address, layout.size) || OverlapsPoolStorage(address, layout.size)) {
        return reject();
    }

    constexpr bool descriptor_pool = kind == Object::kTexturePool || kind == Object::kSamplerPool;
    Builder builder{};
    if constexpr (kind == Object::kCommandBuffer || kind == Object::kProgram || kind == Object::kSync) {
        builder.device = cpu.x[1];
    } else if constexpr (descriptor_pool) {
        const auto* pool = FindObject(Object::kPool, cpu.x[1]);
        const auto offset = cpu.x[2];
        const auto count = W(cpu, 3);
        constexpr auto max_count = kind == Object::kTexturePool ? kMaxTextureDescriptors : kMaxSamplerDescriptors;
        if (!pool || (pool->builder.flags & kGpuNoAccess) || offset % kDescriptorSize != 0 ||
            offset > pool->builder.byte_count_or_offset || count == 0 || count > max_count ||
            count > (pool->builder.byte_count_or_offset - offset) / kDescriptorSize) {
            return reject();
        }
        builder.device = pool->builder.device;
        builder.storage = cpu.x[1];
        builder.byte_count_or_offset = offset;
        builder.byte_count = count;
    } else {
        if (Overlaps(address, layout.size, cpu.x[1], layout.builder_size)) {
            return reject();
        }
        const auto read = ReadBuilder(context, kind, cpu.x[1], builder);
        if (read != BIWA_NSO_OK) {
            return read;
        }
    }
    if constexpr (kind == Object::kDevice) {
        if (builder.flags != 0) {
            return reject();
        }
    } else {
        if (!IsObject(Object::kDevice, builder.device)) {
            return reject();
        }
    }

    Resource object{kind, builder, {}};
    if constexpr (kind == Object::kDevice) {
        object.state.emplace<Device>();
    }
    if constexpr (kind == Object::kQueue) {
        object.state = std::make_shared<QueueBindings>();
    }
    if constexpr (kind == Object::kTexturePool) {
        object.state.emplace<TextureDescriptorPool>();
    }
    if constexpr (kind == Object::kSamplerPool) {
        object.state.emplace<SamplerDescriptorPool>();
    }
    if constexpr (kind == Object::kSampler) {
        object.state = std::bit_cast<SamplerBuilder>(builder).state;
    }
    if constexpr (kind == Object::kPool) {
        const auto size = builder.byte_count_or_offset;
        if ((builder.flags & ~(kCpuAccessMask | kGpuAccessMask | kShaderCodePool | kCompressiblePool)) != 0 ||
            !std::has_single_bit(builder.flags & kCpuAccessMask) ||
            !std::has_single_bit(builder.flags & kGpuAccessMask) ||
            builder.storage == 0 || builder.storage % kPoolPage != 0 || size > UINT64_MAX - builder.storage ||
            size == 0 || size % kPoolPage != 0 || size > std::numeric_limits<std::size_t>::max() ||
            OverlapsObjects(builder.storage, size) || OverlapsPoolStorage(builder.storage, size) ||
            Overlaps(builder.storage, size, address, layout.size)) {
            return reject();
        }
        if (!Probe(context, builder.storage, static_cast<std::size_t>(size), false) ||
            !Probe(context, builder.storage, static_cast<std::size_t>(size), true)) {
            return MemoryFault(context, builder.storage);
        }
    }
    if constexpr (kind == Object::kBuffer || kind == Object::kTexture) {
        const auto* pool = FindObject(Object::kPool, builder.storage);
        const auto offset = builder.byte_count_or_offset;
        if (!pool || pool->builder.device != builder.device || (pool->builder.flags & kGpuNoAccess) ||
            offset > pool->builder.byte_count_or_offset) {
            return reject();
        }
        const auto available = pool->builder.byte_count_or_offset - offset;
        if constexpr (kind == Object::kBuffer) {
            if (builder.byte_count == 0 || builder.byte_count > available) {
                return reject();
            }
        } else {
            const auto texture = std::bit_cast<TextureBuilder>(builder);
            PackagedTextureLayout packaged{};
            if (!ReadGuest(context, cpu.x[1] + sizeof(Builder), packaged)) {
                return MemoryFault(context, cpu.x[1] + sizeof(Builder));
            }
            const auto layout = GuestTextureLayout(texture, packaged);
            if (!layout) {
                return Stop("nvnTextureInitialize",
                            std::format("unsupported texture target {:#x}, format {:#x}, flags {:#x}, {} x {} x {}, "
                                        "{} levels, {} samples, packaged layout {:#x}", texture.target, texture.format,
                                        texture.flags, texture.width, texture.height, texture.depth, texture.levels,
                                        texture.samples, packaged.bits));
            }
            if ((texture.levels != 1 && texture.target == kTexture3D) ||
                offset % layout->alignment || layout->size > available ||
                ((texture.flags & kTextureCompressible) && !(pool->builder.flags & kCompressiblePool))) {
                return reject();
            }
            if (next_texture_id_ == 0) {
                return Stop("nvnTextureInitialize", "texture IDs exhausted");
            }
            object.state = std::make_shared<Texture>(Texture{next_texture_id_++, {texture.width, texture.height},
                texture.format, packaged, texture.target, texture.levels,
                texture.target == kTextureCube ? 6u : IsLayered(texture.target) ? texture.depth : 1u,
                {}, false, texture, (pool->builder.flags & kCpuNoAccess) == 0});
        }
    }
    if constexpr (kind == Object::kWindow) {
        const auto window = std::bit_cast<WindowBuilder>(builder);
        if (window.count == 0 || window.count > window.textures.size() || window.present_interval > kMaxPresentInterval) {
            return reject();
        }
        auto& state = object.state.emplace<Window>();
        state.id = next_window_id_++;
        FrameExtent extent{};
        std::uint32_t format = 0;
        for (const auto texture : std::span(window.textures).first(window.count)) {
            const auto* image = FindObject(Object::kTexture, texture);
            if (!image || image->builder.device != builder.device || !IsRgba8(image->builder.format) ||
                std::bit_cast<TextureBuilder>(image->builder).target != kTexture2D || std::ranges::find(state.textures, texture) != state.textures.end()) {
                return reject();
            }
            const FrameExtent size{image->builder.width, image->builder.height};
            if (!state.textures.empty() && (extent != size || format != image->builder.format)) {
                return reject();
            }
            extent = size;
            format = image->builder.format;
            state.textures.push_back(texture);
        }
        state.extent = extent;
        state.native = window.native_window != 0;
        state.default_crop = {0, 0, extent.width, extent.height};
        // Native handheld windows may use an oversized swapchain allocation.
        // Start with the VI producer size until the guest supplies an explicit crop.
        if (window.native_window && extent.width > runtime::kHandheldWidth &&
            std::uint64_t{extent.width} * runtime::kHandheldHeight ==
                std::uint64_t{extent.height} * runtime::kHandheldWidth) {
            state.default_crop = {0, 0, runtime::kHandheldWidth, runtime::kHandheldHeight};
        }
    }
    if constexpr (kind == Object::kCommandBuffer) {
        object.state.emplace<CommandBuffer>();
    }
    if constexpr (kind == Object::kProgram) {
        object.state.emplace<ProgramStages>();
    }
    if constexpr (kind == Object::kSync) {
        object.state.emplace<Sync>();
    }

    objects_.emplace(address, std::move(object));
    cpu.x[0] = 1;
    return BIWA_NSO_OK;
}

bool NvnFrame::Recording::References(Object kind, std::uint64_t address) const {
    if (kind == Object::kDevice) {
        return device == address;
    }
    if (kind == Object::kBuffer && (std::ranges::find(vertices, address, &VertexRange::buffer) != vertices.end() ||
        std::ranges::any_of(uniforms, [&](const StageUniforms& stage) {
            return std::ranges::find(stage, address, &UniformRange::buffer) != stage.end();
        }))) {
        return true;
    }
    return std::ranges::any_of(commands, [&](const Command& entry) {
        return std::visit([&](const auto& command) {
            if constexpr (std::is_same_v<std::decay_t<decltype(command)>, DrawRange>) {
                if (kind == Object::kPool) {
                    return std::ranges::any_of(command.sampled, [&](const auto& stage) {
                        return std::ranges::any_of(stage, [&](const auto& binding) {
                            return binding.texture && binding.texture->builder.storage == address;
                        });
                    });
                }
                return kind == Object::kBuffer &&
                    (std::ranges::find(command.vertices, address, &VertexRange::buffer) != command.vertices.end() ||
                     (command.indices && (command.indices->buffer == address || command.indices->argument_buffer == address)) ||
                     std::ranges::any_of(command.uniforms, [&](const StageUniforms& stage) {
                         return std::ranges::find(stage, address, &UniformRange::buffer) != stage.end();
                     }));
            } else if constexpr (std::is_same_v<std::decay_t<decltype(command)>, DispatchRange>) {
                return kind == Object::kBuffer &&
                    std::ranges::find(command.uniforms, address, &UniformRange::buffer) != command.uniforms.end();
            } else if constexpr (std::is_same_v<std::decay_t<decltype(command)>, StorageBind>) {
                return kind == Object::kPool && command.range.pool == address;
            } else if constexpr (std::is_same_v<std::decay_t<decltype(command)>, DescriptorPoolBind>) {
                return command.kind == kind && command.address == address;
            } else if constexpr (requires { command.buffer; }) {
                return kind == Object::kBuffer && command.buffer == address;
            } else if constexpr (requires { command.pool; }) {
                return kind == Object::kPool && command.pool == address;
            }
            return false;
        }, entry);
    });
}

bool NvnFrame::InUse(Object kind, std::uint64_t address) const {
    for (const auto& [other, resource] : objects_) {
        if ((kind == Object::kDevice && resource.builder.device == address) ||
            (kind == Object::kPool && (resource.kind == Object::kBuffer || resource.kind == Object::kTexture ||
                                     resource.kind == Object::kTexturePool || resource.kind == Object::kSamplerPool) &&
             resource.builder.storage == address)) {
            return true;
        }
        if (const auto* window = std::get_if<Window>(&resource.state)) {
            if ((kind == Object::kWindow && other == address && window->acquired) ||
                (kind == Object::kQueue && window->acquiring_queue == address) ||
                (kind == Object::kTexture && std::ranges::find(window->textures, address) != window->textures.end())) {
                return true;
            }
        }
        if (const auto* state = std::get_if<CommandBuffer>(&resource.state); state && state->recording) {
            if ((kind == Object::kTexturePool && state->texture_pool == address) ||
                (kind == Object::kSamplerPool && state->sampler_pool == address) ||
                (kind == Object::kCommandBuffer && other == address) ||
                state->recording->References(kind, address)) {
                return true;
            }
        }
    }
    return std::ranges::any_of(recordings_, [&](const auto& item) { return item.second.References(kind, address); });
}

template <NvnFrame::Object kind>
BiwaNsoResult NvnFrame::Finalize(BiwaCpu& cpu, BiwaNsoContext&) {
    const auto address = cpu.x[0];
    auto* object = FindObject(kind, address);
    if (!object || InUse(kind, address)) {
        if (object && !object->debug_label.empty()) {
            return Stop(Layout(kind).name, std::format("cannot finalize referenced object '{}'", object->debug_label));
        }
        return Stop(Layout(kind).name, "cannot finalize an unknown or referenced object");
    }
    if constexpr (kind == Object::kPool) {
        for (const auto& [handle, allocation] : nvmap_objects_) {
            if (allocation.owner_pool != address) continue;
            if (allocation.imports || std::ranges::any_of(driver_files_, [&](const auto& file) {
                return std::ranges::any_of(file.second.mappings, [&](const auto& mapping) {
                    return mapping.second.handle == handle;
                });
            })) return Stop("nvnMemoryPoolFinalize", "video pool still referenced by media client");
        }
        std::erase_if(nvmap_objects_, [&](const auto& item) { return item.second.owner_pool == address; });
    }
    if constexpr (kind == Object::kWindow) {
        const auto id = std::get<Window>(object->state).id;
        if (id == last_window_) {
            // Keep the last presented native window visible until the launcher closes it.
            last_window_retired_ = true;
        } else if (renderer_) {
            renderer_->ReleaseWindow(id);
        }
    }
    if constexpr (kind == Object::kTexture) {
        const auto& texture = std::get<std::shared_ptr<Texture>>(object->state);
        retired_textures_.emplace(texture->id, texture);
    }
    if constexpr (kind == Object::kPool || kind == Object::kBuffer ||
                  kind == Object::kTexturePool || kind == Object::kSamplerPool) {
        // Submitted bindings are weak. A new object at this address must not
        // reactivate a range belonging to the old allocation.
        for (auto& [id, resource] : objects_) {
            if (resource.kind != Object::kQueue) continue;
            auto& bindings = *std::get<std::shared_ptr<QueueBindings>>(resource.state);
            if constexpr (kind == Object::kBuffer) {
                for (auto& stage : bindings.uniforms) {
                    for (auto& range : stage) {
                        if (range.buffer == address) range = {};
                    }
                }
            } else if constexpr (kind == Object::kPool) {
                for (auto& stage : bindings.storage) {
                    for (auto& range : stage) {
                        if (range.pool == address) range = {};
                    }
                }
            } else {
                auto& pool = kind == Object::kTexturePool ? bindings.texture_pool : bindings.sampler_pool;
                if (pool == address) pool = 0;
            }
        }
    }
    objects_.erase(address);
    CollectRetiredTextures();
    return BIWA_NSO_OK;
}

void NvnFrame::CollectRetiredTextures() {
    // VulkanFrame waits for its fence before returning from submission. Command recordings
    // can still own a target after the guest finalizes or reuses its opaque texture storage.
    std::erase_if(retired_textures_, [&](const auto& entry) {
        const auto& [id, reference] = entry;
        if (!reference.expired()) {
            return false;
        }
        if (renderer_) {
            renderer_->ReleaseTexture(id);
        }
        return true;
    });
}

template <NvnFrame::Object kind>
BiwaNsoResult NvnFrame::LabelObject(BiwaCpu& cpu, BiwaNsoContext& context) {
    auto* object = FindObject(kind, cpu.x[0]);
    if (!object) {
        return Stop(Layout(kind).name, "cannot label an unknown object");
    }
    std::string label;
    const auto address = cpu.x[1];
    if (address != 0) {
        for (std::uint64_t i = 0; i < 255; ++i) {
            char byte;
            if (i > UINT64_MAX - address || !ReadGuest(context, address + i, byte)) {
                return MemoryFault(context, i > UINT64_MAX - address ? UINT64_MAX : address + i);
            }
            if (byte == '\0') {
                break;
            }
            label.push_back(byte);
        }
    }
    object->debug_label = std::move(label);
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::MapPool(BiwaCpu& cpu, BiwaNsoContext&) {
    const auto* pool = FindObject(Object::kPool, cpu.x[0]);
    if (!pool) {
        return Stop("nvnMemoryPoolMap", "unknown pool");
    }
    cpu.x[0] = (pool->builder.flags & kCpuNoAccess) ? 0 : pool->builder.storage;
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::PoolAddress(BiwaCpu& cpu, BiwaNsoContext&) {
    const auto* pool = FindObject(Object::kPool, cpu.x[0]);
    if (!pool) {
        return Stop("nvnMemoryPoolGetBufferAddress", "unknown pool");
    }
    cpu.x[0] = (pool->builder.flags & kGpuNoAccess) ? 0 : pool->builder.storage;
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::PoolSize(BiwaCpu& cpu, BiwaNsoContext&) {
    const auto* pool = FindObject(Object::kPool, cpu.x[0]);
    if (!pool) {
        return Stop("nvnMemoryPoolGetSize", "unknown pool");
    }
    cpu.x[0] = pool->builder.byte_count_or_offset;
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::PoolFlags(BiwaCpu& cpu, BiwaNsoContext&) {
    const auto* pool = FindObject(Object::kPool, cpu.x[0]);
    if (!pool) {
        return Stop("nvnMemoryPoolGetFlags", "unknown pool");
    }
    cpu.x[0] = pool->builder.flags;
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::MapBuffer(BiwaCpu& cpu, BiwaNsoContext&) {
    const auto* buffer = FindObject(Object::kBuffer, cpu.x[0]);
    const auto* pool = buffer ? FindObject(Object::kPool, buffer->builder.storage) : nullptr;
    if (!pool) {
        return Stop("nvnBufferMap", "unknown buffer");
    }
    cpu.x[0] = (pool->builder.flags & kCpuNoAccess) ? 0 : BufferBase(buffer->builder);
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::BufferAddress(BiwaCpu& cpu, BiwaNsoContext&) {
    const auto* buffer = FindObject(Object::kBuffer, cpu.x[0]);
    if (!buffer) {
        return Stop("nvnBufferGetAddress", "unknown buffer");
    }
    cpu.x[0] = BufferBase(buffer->builder);
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::WindowTextures(BiwaCpu& cpu, BiwaNsoContext& context) {
    Builder builder;
    const auto read = ReadBuilder(context, Object::kWindow, cpu.x[0], builder);
    if (read != BIWA_NSO_OK) {
        return read;
    }
    auto window = std::bit_cast<WindowBuilder>(builder);
    window.count = W(cpu, 1);
    if (window.count == 0 || window.count > window.textures.size()) {
        return Stop("nvnWindowBuilderSetTextures", "expected between one and five textures");
    }
    window.textures.fill(0);
    if (!biwa_checked_read(&context, cpu.x[2], window.textures.data(), window.count * sizeof(std::uint64_t))) {
        return MemoryFault(context, cpu.x[2]);
    }
    return WriteBuilder(context, Object::kWindow, cpu.x[0], std::bit_cast<Builder>(window));
}

BiwaNsoResult NvnFrame::WindowNativeWindow(BiwaCpu& cpu, BiwaNsoContext& context) {
    Builder builder;
    const auto read = ReadBuilder(context, Object::kWindow, cpu.x[0], builder);
    if (read != BIWA_NSO_OK) {
        return read;
    }
    auto window = std::bit_cast<WindowBuilder>(builder);
    // This token belongs to the guest window service. Presentation uses the host's own window.
    window.native_window = cpu.x[1];
    return WriteBuilder(context, Object::kWindow, cpu.x[0], std::bit_cast<Builder>(window));
}

BiwaNsoResult NvnFrame::WindowPresentInterval(BiwaCpu& cpu, BiwaNsoContext& context) {
    Builder builder;
    const auto read = ReadBuilder(context, Object::kWindow, cpu.x[0], builder);
    if (read != BIWA_NSO_OK) {
        return read;
    }
    if (W(cpu, 1) > kMaxPresentInterval) {
        return Stop("nvnWindowBuilderSetPresentInterval", "present interval outside 0..5");
    }
    auto window = std::bit_cast<WindowBuilder>(builder);
    window.present_interval = W(cpu, 1);
    return WriteBuilder(context, Object::kWindow, cpu.x[0], std::bit_cast<Builder>(window));
}

BiwaNsoResult NvnFrame::TextureHandle(BiwaCpu& cpu, BiwaNsoContext&) {
    const auto texture = W(cpu, 1);
    const auto sampler = W(cpu, 2);
    if (!IsObject(Object::kDevice, cpu.x[0]) || texture >= kMaxTextureDescriptors || sampler >= kMaxSamplerDescriptors) {
        return Stop("nvnDeviceGetTextureHandle", "invalid device or descriptor index");
    }
    cpu.x[0] = (std::uint64_t{sampler} << kTextureIdBits) | texture;
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::ImageHandle(BiwaCpu& cpu, BiwaNsoContext&) {
    if (!IsObject(Object::kDevice, cpu.x[0]) || W(cpu, 1) >= kMaxTextureDescriptors) {
        return Stop("nvnDeviceGetImageHandle", "invalid device or image descriptor index");
    }
    cpu.x[0] = W(cpu, 1);
    return BIWA_NSO_OK;
}

template <bool storage>
BiwaNsoResult NvnFrame::RegisterTexture(BiwaCpu& cpu, BiwaNsoContext& context) {
    constexpr std::string_view name = storage ? "nvnTexturePoolRegisterImage" : "nvnTexturePoolRegisterTexture";
    auto* pool = FindObject(Object::kTexturePool, cpu.x[0]);
    const auto index = W(cpu, 1);
    const auto* image = FindObject(Object::kTexture, cpu.x[2]);
    if (!pool || !image || pool->builder.device != image->builder.device ||
        index < kReservedDescriptors || index >= pool->builder.byte_count) {
        return Stop(name, "invalid descriptor index, pool, or texture");
    }
    auto view = TextureView::Defaults();
    if (cpu.x[3] && !ReadGuest(context, cpu.x[3], view)) {
        return MemoryFault(context, cpu.x[3]);
    }
    const auto texture = std::bit_cast<TextureBuilder>(image->builder);
    const auto layers = texture.target == kTextureCube ? 6u : texture.depth;
    if (view.first_level >= texture.levels || view.first_layer >= layers) {
        return Stop(name,
                    std::format("view target {:#x} levels {}/{} layers {}/{} exceeds texture target {:#x}, "
                                "{} levels, {} layers",
                                view.target, view.first_level, view.levels, view.first_layer, view.layers,
                                texture.target, texture.levels, layers));
    }
    // The descriptor can only address the backing texture's remaining levels and layers.
    const auto remaining_levels = texture.levels - view.first_level;
    const auto remaining_layers = layers - view.first_layer;
    const auto requested_levels = (view.range_overrides & 1) ? view.levels : remaining_levels;
    const auto requested_layers = (view.range_overrides & 2) ? view.layers : remaining_layers;
    view.levels = storage ? 1 : std::min<std::uint32_t>(requested_levels, remaining_levels);
    view.layers = std::min<std::uint32_t>(requested_layers, remaining_layers);
    auto& descriptors = std::get<TextureDescriptorPool>(pool->state);
    descriptors.insert_or_assign(index, TextureDescriptor{std::get<std::shared_ptr<Texture>>(image->state), view});
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::RegisterSampler(BiwaCpu& cpu, BiwaNsoContext&) {
    auto* pool = FindObject(Object::kSamplerPool, cpu.x[0]);
    const auto index = W(cpu, 1);
    const auto* sampler = FindObject(Object::kSampler, cpu.x[2]);
    if (!pool || !sampler || pool->builder.device != sampler->builder.device ||
        index < kReservedDescriptors || index >= pool->builder.byte_count) {
        return Stop("nvnSamplerPoolRegisterSampler", "invalid descriptor index, pool, or sampler");
    }
    auto& descriptors = std::get<SamplerDescriptorPool>(pool->state);
    descriptors.insert_or_assign(index, std::get<SamplerState>(sampler->state));
    return BIWA_NSO_OK;
}

std::optional<NvnFrame::TextureLayout> NvnFrame::GuestTextureLayout(const TextureBuilder& texture,
                                                                 const PackagedTextureLayout& packaged) {
    // The saved-game path allocates a single-level block-linear RGBA8
    // image with the video usage bit. This describes storage only.
    constexpr auto flags = kTextureDisplay | kTextureVideoDecode | kTextureImage | kTextureCompressible |
                           kTextureLinear | kTextureLinearRenderTarget | kTextureMinimalLayout;
    if ((texture.flags & kTextureVideoDecode) &&
        (texture.flags != (kTextureVideoDecode | kTextureImage) || texture.target != kTexture2D ||
         !IsRgba8(texture.format) || texture.levels != 1 || texture.samples || packaged.present)) {
        return std::nullopt;
    }
    const auto compressed_block_bytes = CompressedBytes(texture.format);
    const bool compressed = compressed_block_bytes != 0;
    const auto bytes_per_texel = TexelBytes(texture.format);
    const bool layered = IsLayered(texture.target);
    const bool volume = texture.target == kTexture3D;
    const auto layers = texture.target == kTextureCube ? 6u : texture.depth;
    const bool cube = texture.target == kTextureCube || texture.target == kTextureCubeArray;
    const auto mip_extent = std::max({texture.width, texture.height, volume ? texture.depth : 1u});
    if ((texture.target != kTexture2D && !layered && !volume) || (!bytes_per_texel && !compressed) ||
        (texture.flags & ~flags) || texture.width == 0 || texture.width > kMaxTextureExtent ||
        texture.height == 0 || texture.height > kMaxTextureExtent || texture.depth == 0 ||
        texture.depth > ((layered || volume) ? kMaxTextureLayers : 1u) ||
        (cube && (texture.width != texture.height || layers % 6)) ||
        ((layered || volume) && (texture.flags & kTextureDisplay)) ||
        texture.samples > 1 ||
        texture.levels == 0 || texture.levels > std::bit_width(mip_extent)) {
        return std::nullopt;
    }
    const bool big_page = (texture.flags & (kTextureDisplay | kTextureCompressible)) != 0;
    if (texture.flags & (kTextureLinear | kTextureLinearRenderTarget)) {
        if (texture.levels != 1 || layered || volume || !bytes_per_texel || packaged.present) {
            return std::nullopt;
        }
        const auto pitch_alignment = (texture.flags & kTextureLinearRenderTarget) ? 128u : 32u;
        const std::uint64_t alignment = big_page ? 65536 : pitch_alignment;
        const auto pitch = texture.stride ? texture.stride : AlignUp(bytes_per_texel * texture.width, pitch_alignment);
        if (pitch < bytes_per_texel * texture.width || pitch % pitch_alignment != 0) {
            return std::nullopt;
        }
        return TextureLayout{AlignUp(pitch * texture.height, alignment), alignment};
    }

    // Tegra X1 GOBs span 64 bytes and eight rows. Mips use progressively shorter block heights.
    constexpr std::uint64_t gob_width = 64;
    constexpr std::uint64_t gob_rows = 8;
    constexpr std::uint64_t gob_bytes = gob_width * gob_rows;
    const auto pixels_per_block = BlockExtent(texture.format);
    const auto bytes_per_block = compressed ? compressed_block_bytes : bytes_per_texel;
    const auto base_rows = Blocks(texture.height, pixels_per_block.height);
    const auto base_gobs = std::max(1u, base_rows * 3 / (2 * static_cast<unsigned>(gob_rows)));
    const auto packaged_height = static_cast<unsigned>(packaged.bits & 15);
    const auto packaged_depth = static_cast<unsigned>((packaged.bits >> 4) & 15);
    if (packaged.present && ((packaged.bits & 0xff00) || packaged_height > 4 || packaged_depth > 4 ||
                            (!volume && packaged_depth != 0))) {
        return std::nullopt;
    }
    // The default 3D layout stacks slices instead of grouping GOB rows.
    const auto base_block_height = packaged.present ? 1u << packaged_height
                                 : volume ? 1u : std::min(16u, std::bit_floor(base_gobs));
    const auto base_block_depth = packaged.present ? 1u << packaged_depth
                                : volume ? VolumeBlockDepth(texture.depth) : 1u;
    std::uint64_t size = 0;
    std::uint64_t minimal_size = 0;
    TextureLayout result{};
    const bool minimal = (texture.flags & kTextureMinimalLayout) && !packaged.present;
    for (std::uint32_t level = 0; level < texture.levels; ++level) {
        const auto row_bytes = bytes_per_block * Blocks(std::max(1u, texture.width >> level), pixels_per_block.width);
        const auto rows = Blocks(std::max(1u, texture.height >> level), pixels_per_block.height);
        const auto rows_in_gobs = AlignUp(rows, gob_rows) / gob_rows;
        const auto block_height = std::min<std::uint64_t>(base_block_height, std::bit_ceil(rows_in_gobs));
        const auto slices = volume ? std::max(1u, texture.depth >> level) : 1u;
        const auto block_depth = std::min(base_block_depth, std::bit_ceil(slices));
        const auto padded_row_bytes = AlignUp(row_bytes, gob_width);
        const auto mip_size = padded_row_bytes * AlignUp(rows, gob_rows * block_height) * AlignUp(slices, block_depth);
        const auto minimal_mip_size = padded_row_bytes * AlignUp(rows, gob_rows) * slices;
        result.mips[level] = {minimal ? minimal_size : size, minimal ? minimal_mip_size : mip_size,
                              minimal ? 1 : block_height};
        size += mip_size;
        minimal_size += minimal_mip_size;
    }
    const auto alignment = big_page ? 65536 : gob_bytes;
    if (layered) {
        const auto first_mip_height = std::bit_ceil(AlignUp(base_rows, gob_rows) / gob_rows);
        const auto block_bytes = gob_bytes * std::min<std::uint64_t>(base_block_height, first_mip_height);
        size = AlignUp(size, block_bytes);
    }
    result.alignment = alignment;
    result.layer_stride = minimal ? minimal_size : size;
    result.size = AlignUp(result.layer_stride * (layered ? layers : 1u), alignment);
    return result;
}

template <bool alignment>
BiwaNsoResult NvnFrame::TextureStorage(BiwaCpu& cpu, BiwaNsoContext& context) {
    Builder builder;
    const auto read = ReadBuilder(context, Object::kTexture, cpu.x[0], builder);
    if (read != BIWA_NSO_OK) {
        return read;
    }
    const auto texture = std::bit_cast<TextureBuilder>(builder);
    PackagedTextureLayout packaged{};
    if (!ReadGuest(context, cpu.x[0] + sizeof(Builder), packaged)) {
        return MemoryFault(context, cpu.x[0] + sizeof(Builder));
    }
    const auto layout = GuestTextureLayout(texture, packaged);
    if (!layout) {
        return Stop(alignment ? "nvnTextureBuilderGetStorageAlignment" : "nvnTextureBuilderGetStorageSize",
                    std::format("unsupported texture target {:#x}, format {:#x}, flags {:#x}, {} x {} x {}, "
                                "{} levels, {} samples, packaged layout {:#x}", texture.target, texture.format,
                                texture.flags, texture.width, texture.height, texture.depth, texture.levels,
                                texture.samples, packaged.bits));
    }
    cpu.x[0] = alignment ? layout->alignment : layout->size;
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::GetNvRmSurface(BiwaCpu& cpu, BiwaNsoContext& context) {
    constexpr auto name = "nvnTextureGetNvRmSurfaceNVX";
    const auto* image = FindObject(Object::kTexture, cpu.x[0]);
    if (!image || cpu.x[1]) return Stop(name, "expected a texture without a view");
    const auto& texture = *std::get<std::shared_ptr<Texture>>(image->state);
    const auto& t = texture.builder;
    const auto* pool = FindObject(Object::kPool, t.storage);
    const auto layout = GuestTextureLayout(t, texture.packaged);
    if (!pool || !layout || !(t.flags & kTextureVideoDecode) || pool->builder.byte_count_or_offset > UINT32_MAX)
        return Stop(name, std::format("unsupported NvRm surface {}x{} format={:#x} flags={:#x}",
                                      t.width, t.height, t.format, t.flags));
    const auto out = cpu.x[2];
    // NvRmSurfaceRec is 0x58 bytes. The NvMap handle refers to the pool,
    // with a separate byte offset for the image. Never export a host pointer.
    struct Surface {
        std::uint32_t width, height;
        std::uint64_t color;
        std::uint32_t layout, pitch, handle, offset, kind, block_height_log2, scan, second_field;
        std::uint64_t flags, size;
        std::uint32_t compression[6];
    };
    static_assert(sizeof(Surface) == 0x58);
    if (!Probe(context, out, sizeof(Surface), true)) return MemoryFault(context, out);
    auto entry = std::ranges::find_if(nvmap_objects_, [&](const auto& item) {
        return item.second.owner_pool == t.storage;
    });
    const bool create = entry == nvmap_objects_.end();
    if (create) {
        if (!next_nvmap_handle_) return Stop(name, "NvMap handles exhausted");
        entry = nvmap_objects_.emplace(next_nvmap_handle_++, NvMapObject{
            static_cast<std::uint32_t>(pool->builder.byte_count_or_offset), pool->builder.storage, t.storage}).first;
    }
    const Surface surface{
        t.width, t.height, t.format == kRgba8SrgbFormat ? 0x0200532120ULL : 0x0100532120ULL,
        3, static_cast<std::uint32_t>(AlignUp(t.width * 4, 64)), entry->first,
        static_cast<std::uint32_t>(t.offset), 0xfe,
        static_cast<std::uint32_t>(std::countr_zero(layout->mips[0].gob_height)), 0, 0, 0, layout->size, {}};
    if (!WriteGuest(context, out, surface)) {
        if (create) nvmap_objects_.erase(entry);
        return MemoryFault(context, out);
    }
    cpu.x[0] = 1;
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::GetZCullStorageSize(BiwaCpu& cpu, BiwaNsoContext&) {
    const auto* image = FindObject(Object::kTexture, cpu.x[0]);
    if (!image) {
        return Stop("nvnTextureGetZCullStorageSize", "invalid texture");
    }
    const auto texture = std::bit_cast<TextureBuilder>(image->builder);
    // Tegra reserves 32 bytes per 32 x 32 depth tile and 224 bytes for headers.
    const auto tiles = std::uint64_t{(texture.width + 31) / 32} * ((texture.height + 31) / 32) * texture.depth;
    cpu.x[0] = texture.format == kDepth24Stencil8Format ? tiles * 32 + 224 : 0;
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::SetPackagedTextureLayout(BiwaCpu& cpu, BiwaNsoContext& context) {
    Builder builder;
    const auto result = ReadBuilder(context, Object::kTexture, cpu.x[0], builder);
    if (result != BIWA_NSO_OK) {
        return result;
    }
    PackagedTextureLayout packaged{.present = cpu.x[1] != 0};
    if (packaged.present && !ReadGuest(context, cpu.x[1], packaged.bits)) {
        return MemoryFault(context, cpu.x[1]);
    }
    return WriteBuilder(context, Object::kTexture, cpu.x[0], builder, &packaged);
}

BiwaNsoResult NvnFrame::TextureBuilderFlags(BiwaCpu& cpu, BiwaNsoContext& context) {
    Builder builder;
    const auto result = ReadBuilder(context, Object::kTexture, cpu.x[0], builder);
    if (result == BIWA_NSO_OK) {
        cpu.x[0] = builder.flags;
    }
    return result;
}

template <auto field>
BiwaNsoResult NvnFrame::GetTextureField(BiwaCpu& cpu, BiwaNsoContext&) {
    const auto* texture = FindObject(Object::kTexture, cpu.x[0]);
    if (!texture) {
        return Stop("NVN texture query", "unknown texture");
    }
    cpu.x[0] = std::bit_cast<TextureBuilder>(texture->builder).*field;
    return BIWA_NSO_OK;
}

template <bool set, bool levels>
BiwaNsoResult NvnFrame::TextureViewRange(BiwaCpu& cpu, BiwaNsoContext& context) {
    TextureView view;
    if (!ReadGuest(context, cpu.x[0], view)) {
        return MemoryFault(context, cpu.x[0]);
    }
    auto& first = levels ? view.first_level : view.first_layer;
    auto& count = levels ? view.levels : view.layers;
    constexpr auto bit = levels ? 1u : 2u;
    if constexpr (set) {
        if (W(cpu, 1) > UINT16_MAX || W(cpu, 2) > UINT16_MAX) {
            return Stop("NVN texture view", "invalid view range");
        }
        first = W(cpu, 1);
        count = W(cpu, 2);
        view.range_overrides |= bit;
        return WriteGuest(context, cpu.x[0], view) ? BIWA_NSO_OK : MemoryFault(context, cpu.x[0]);
    }
    const bool specified = (view.range_overrides & bit) != 0;
    if (specified && cpu.x[1] && !WriteGuest(context, cpu.x[1], std::uint32_t{first})) {
        return MemoryFault(context, cpu.x[1]);
    }
    if (specified && cpu.x[2] && !WriteGuest(context, cpu.x[2], std::uint32_t{count})) {
        return MemoryFault(context, cpu.x[2]);
    }
    cpu.x[0] = specified;
    return BIWA_NSO_OK;
}

template <auto field>
BiwaNsoResult NvnFrame::SetTextureViewField(BiwaCpu& cpu, BiwaNsoContext& context) {
    TextureView view;
    using Field = std::remove_reference_t<decltype(view.*field)>;
    if (W(cpu, 1) > std::numeric_limits<Field>::max()) {
        return Stop("NVN texture view", "invalid view property");
    }
    if (!ReadGuest(context, cpu.x[0], view)) {
        return MemoryFault(context, cpu.x[0]);
    }
    view.*field = static_cast<Field>(W(cpu, 1));
    return WriteGuest(context, cpu.x[0], view) ? BIWA_NSO_OK : MemoryFault(context, cpu.x[0]);
}

BiwaNsoResult NvnFrame::GetTextureViewTarget(BiwaCpu& cpu, BiwaNsoContext& context) {
    TextureView view;
    if (!ReadGuest(context, cpu.x[0], view)) {
        return MemoryFault(context, cpu.x[0]);
    }
    const bool specified = view.target != TextureView::kInheritTarget;
    if (specified && cpu.x[1] && !WriteGuest(context, cpu.x[1], std::uint32_t{view.target})) {
        return MemoryFault(context, cpu.x[1]);
    }
    cpu.x[0] = specified;
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::SetTextureViewSwizzle(BiwaCpu& cpu, BiwaNsoContext& context) {
    TextureView view;
    if (!ReadGuest(context, cpu.x[0], view)) {
        return MemoryFault(context, cpu.x[0]);
    }
    std::uint32_t swizzle = 0;
    for (unsigned i = 0; i < 4; ++i) {
        const auto component = W(cpu, i + 1);
        if (component > 5) {
            return Stop("nvnTextureViewSetSwizzle", "invalid swizzle component");
        }
        swizzle |= component << (i * 3);
    }
    view.swizzle = swizzle;
    return WriteGuest(context, cpu.x[0], view) ? BIWA_NSO_OK : MemoryFault(context, cpu.x[0]);
}

template <typename State>
BiwaNsoResult NvnFrame::StateDefaults(BiwaCpu& cpu, BiwaNsoContext& context) {
    State state{};
    if constexpr (requires { State::Defaults(); }) {
        state = State::Defaults();
    }
    return WriteGuest(context, cpu.x[0], state) ? BIWA_NSO_OK : MemoryFault(context, cpu.x[0]);
}

template <typename State, unsigned wide_arguments, auto... fields>
BiwaNsoResult NvnFrame::SetStateFields(BiwaCpu& cpu, BiwaNsoContext& context) {
    State state;
    if (!ReadGuest(context, cpu.x[0], state)) {
        return MemoryFault(context, cpu.x[0]);
    }
    // The AArch64 caller supplies ptrdiff_t in Xn and enum/int arguments in Wn.
    const auto argument = [&](unsigned index) { return (wide_arguments & (1u << index)) ? cpu.x[index] : W(cpu, index); };
    unsigned reg = 1;
    if (((argument(reg++) > std::numeric_limits<std::remove_reference_t<decltype(state.*fields)>>::max()) || ...)) {
        return Stop("NVN state", "value exceeds the supported range");
    }
    reg = 1;
    ((state.*fields = static_cast<std::remove_reference_t<decltype(state.*fields)>>(argument(reg++))), ...);
    return WriteGuest(context, cpu.x[0], state) ? BIWA_NSO_OK : MemoryFault(context, cpu.x[0]);
}

template <typename State, State NvnFrame::CommandBuffer::*field>
BiwaNsoResult NvnFrame::BindState(BiwaCpu& cpu, BiwaNsoContext& context) {
    auto* commands = ActiveCommands(cpu.x[0]);
    if (!commands) {
        return Stop("NVN state binding", "command buffer is not recording");
    }
    State state;
    if (!ReadGuest(context, cpu.x[1], state)) {
        return MemoryFault(context, cpu.x[1]);
    }
    commands->*field = state;
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::SetAlphaRef(BiwaCpu& cpu, BiwaNsoContext&) {
    auto* state = ActiveCommands(cpu.x[0]);
    float value;
    std::memcpy(&value, cpu.v[0], sizeof(value));
    if (!state || !std::isfinite(value)) {
        return Stop("nvnCommandBufferSetAlphaRef", "expected a finite reference during recording");
    }
    state->alpha_ref = value;
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::SetBlendColor(BiwaCpu& cpu, BiwaNsoContext& context) {
    auto* state = ActiveCommands(cpu.x[0]);
    if (!state) {
        return Stop("nvnCommandBufferSetBlendColor", "expected an active recording");
    }
    FrameClearColor color;
    if (!ReadGuest(context, cpu.x[1], color)) {
        return MemoryFault(context, cpu.x[1]);
    }
    if (!std::ranges::all_of(color, [](float value) { return std::isfinite(value); })) {
        return Stop("nvnCommandBufferSetBlendColor", "non-finite blend constant");
    }
    state->blend_constants = color;
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::BindBlendState(BiwaCpu& cpu, BiwaNsoContext& context) {
    auto* commands = ActiveCommands(cpu.x[0]);
    if (!commands) {
        return Stop("nvnCommandBufferBindBlendState", "command buffer is not recording");
    }
    BlendState state;
    if (!ReadGuest(context, cpu.x[1], state)) {
        return MemoryFault(context, cpu.x[1]);
    }
    if (state.target >= commands->blends.size()) {
        return Stop("nvnCommandBufferBindBlendState", "invalid color target index");
    }
    commands->blends[state.target] = state;
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::SetChannelMask(BiwaCpu& cpu, BiwaNsoContext& context) {
    const auto target = W(cpu, 1);
    if (target >= 8) {
        return Stop("nvnChannelMaskStateSetChannelMask", "invalid color target index");
    }
    ChannelMaskState state;
    if (!ReadGuest(context, cpu.x[0], state)) {
        return MemoryFault(context, cpu.x[0]);
    }
    std::uint32_t channels = 0;
    for (unsigned i = 0; i < 4; ++i) {
        channels |= static_cast<std::uint32_t>(W(cpu, i + 2) != 0) << i;
    }
    const auto shift = target * 4;
    state.rgba = (state.rgba & ~(0xfu << shift)) | (channels << shift);
    return WriteGuest(context, cpu.x[0], state) ? BIWA_NSO_OK : MemoryFault(context, cpu.x[0]);
}

template <bool ops>
BiwaNsoResult NvnFrame::SetStencil(BiwaCpu& cpu, BiwaNsoContext& context) {
    const auto faces = W(cpu, 1);
    const auto first = W(cpu, 2);
    if (faces > 3 || first < 1 || first > 8 ||
        (ops && (W(cpu, 3) < 1 || W(cpu, 3) > 8 || W(cpu, 4) < 1 || W(cpu, 4) > 8))) {
        return Stop("NVN stencil state", "invalid face, compare function, or stencil operation");
    }
    DepthStencilState state;
    if (!ReadGuest(context, cpu.x[0], state)) {
        return MemoryFault(context, cpu.x[0]);
    }
    for (std::size_t i = 0; i < state.stencil.size(); ++i) {
        if (faces & (1u << i)) {
            if constexpr (ops) {
                state.stencil[i] = (state.stencil[i] & 0xf) | (first << 4) | (W(cpu, 3) << 8) | (W(cpu, 4) << 12);
            } else {
                state.stencil[i] = (state.stencil[i] & 0xfff0) | first;
            }
        }
    }
    return WriteGuest(context, cpu.x[0], state) ? BIWA_NSO_OK : MemoryFault(context, cpu.x[0]);
}

template <std::uint32_t bit>
BiwaNsoResult NvnFrame::SetMultisampleEnable(BiwaCpu& cpu, BiwaNsoContext& context) {
    MultisampleState state;
    if (!ReadGuest(context, cpu.x[0], state)) {
        return MemoryFault(context, cpu.x[0]);
    }
    state.enables = W(cpu, 1) ? state.enables | bit : state.enables & ~bit;
    return WriteGuest(context, cpu.x[0], state) ? BIWA_NSO_OK : MemoryFault(context, cpu.x[0]);
}

template <typename State, std::array<State, 16> NvnFrame::Recording::*field>
BiwaNsoResult NvnFrame::BindVertexState(BiwaCpu& cpu, BiwaNsoContext& context) {
    auto* state = ActiveCommands(cpu.x[0]);
    const auto count = W(cpu, 1);
    std::array<State, 16> values{};
    if (!state || count > values.size()) {
        return Stop("NVN vertex state", "invalid entry count or recording state");
    }
    if (count != 0 && !biwa_checked_read(&context, cpu.x[2], values.data(), count * sizeof(State))) {
        return MemoryFault(context, cpu.x[2]);
    }
    auto& recording = *state->recording;
    recording.*field = values;
    if constexpr (std::is_same_v<State, VertexAttribState>) {
        recording.attrib_bind = {next_attrib_bind_++, count};
        if (context.trace_nvn && context.trace_nvn_calls) {
            std::string formats;
            for (unsigned i = 0; i < count; ++i) formats += std::format("{:02x}", values[i].format);
            const auto message = std::format("Biwa vertex bind {} cmd={:#x} count={} formats={}",
                recording.attrib_bind.serial, cpu.x[0], count, formats);
            context.trace_nvn(&cpu, &context, message.c_str(), nullptr, false);
        }
    } else {
        recording.has_streams = true;
    }
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::SetBlendEnable(BiwaCpu& cpu, BiwaNsoContext& context) {
    const auto target = W(cpu, 1);
    if (target >= 8) {
        return Stop("nvnColorStateSetBlendEnable", "invalid render-target index");
    }
    ColorState state;
    if (!ReadGuest(context, cpu.x[0], state)) {
        return MemoryFault(context, cpu.x[0]);
    }
    const auto bit = 1u << target;
    state.blend_enable = W(cpu, 2) != 0 ? state.blend_enable | bit : state.blend_enable & ~bit;
    return WriteGuest(context, cpu.x[0], state) ? BIWA_NSO_OK : MemoryFault(context, cpu.x[0]);
}

BiwaNsoResult NvnFrame::GetBlendEnable(BiwaCpu& cpu, BiwaNsoContext& context) {
    const auto target = W(cpu, 1);
    if (target >= 8) {
        return Stop("nvnColorStateGetBlendEnable", "invalid render-target index");
    }
    ColorState state;
    if (!ReadGuest(context, cpu.x[0], state)) {
        return MemoryFault(context, cpu.x[0]);
    }
    cpu.x[0] = (state.blend_enable >> target) & 1u;
    return BIWA_NSO_OK;
}

Result<std::shared_ptr<const MaxwellShader>> NvnFrame::CachedShader(const ShaderSource& source,
    const std::array<MaxwellImageFormat, kMaxwellImageSlots>& formats, VertexClasses inputs,
    std::span<const MaxwellSelector> selectors, std::uint16_t enabled_attrib_mask, std::uint32_t vertex_output_slots,
    bool export_color, unsigned alpha_test, std::uint32_t stencil_slots) {
    Sha256 key;
    key.Update(std::as_bytes(std::span(source.digest)));
    const std::array layout{static_cast<unsigned>(source.code_size), unsigned(source.compute.has_value()),
                            unsigned(export_color), alpha_test};
    key.Update(std::as_bytes(std::span(layout)));
    key.Update(std::as_bytes(std::span(formats)));
    key.Update(std::as_bytes(std::span(inputs)));
    key.Update(std::as_bytes(std::span(&enabled_attrib_mask, 1)));
    key.Update(std::as_bytes(std::span(&vertex_output_slots, 1)));
    for (const auto& selector : selectors) {
        const std::array item{selector.word.slot, selector.word.offset, selector.value};
        key.Update(std::as_bytes(std::span(item)));
    }
    // Keep ordinary shader keys stable. A selector is three words, so this
    // extra word cannot alias a different number of selectors.
    if (stencil_slots) key.Update(std::as_bytes(std::span(&stencil_slots, 1)));
    const auto digest = key.Finish();
    if (const auto it = shader_cache_.find(digest); it != shader_cache_.end()) {
        it->second.last_use = ++shader_use_;
        return it->second.shader;
    }
    const auto image = std::span(source.image);
    const auto code = image.first(source.code_size);
    const auto constants = image.subspan(source.code_size);
    std::optional<MaxwellShader> result;
    if (!cache_root_.empty()) {
        BIWA_RETURN_IF_ERROR(OpenRenderer());
        result = renderer_->LoadShader(digest);
    }
    if (!result) {
        auto translated = source.compute ? TranslateMaxwellCompute(code, *source.compute, formats, constants)
                                         : TranslateMaxwell(code, constants, inputs, selectors,
                                                            enabled_attrib_mask, vertex_output_slots, export_color, alpha_test, stencil_slots);
        if (!translated) return std::unexpected(std::move(translated).error());
        if (!cache_root_.empty()) renderer_->SaveShader(digest, *translated);
        result = std::move(*translated);
    }
    std::shared_ptr<const MaxwellShader> shader = std::make_shared<MaxwellShader>(std::move(*result));
    const auto bytes = shader->spirv.size() * sizeof(std::uint32_t);
    if (bytes <= kShaderCacheBytes) {
        while (shader_cache_bytes_ > kShaderCacheBytes - bytes) {
            const auto oldest = std::ranges::min_element(shader_cache_, {}, [](const auto& entry) {
                return entry.second.last_use;
            });
            shader_cache_bytes_ -= oldest->second.shader->spirv.size() * sizeof(std::uint32_t);
            shader_cache_.erase(oldest);
        }
        shader_cache_.emplace(digest, CachedStage{shader, ++shader_use_});
        shader_cache_bytes_ += bytes;
    }
    return shader;
}

template <bool extended>
BiwaNsoResult NvnFrame::SetShaders(BiwaCpu& cpu, BiwaNsoContext& context) {
    constexpr std::string_view operation = extended ? "nvnProgramSetShadersExt" : "nvnProgramSetShaders";
    auto* program = FindObject(Object::kProgram, cpu.x[0]);
    const auto count = W(cpu, 1);
    ProgramStages sources{};
    if (!program || count == 0 || count > kComputeStage) {
        return Stop(operation, "expected a graphics stage pair or a single stage on a live program");
    }
    struct ShaderData {
        std::uint64_t data;
        std::uint64_t control;
    };
    static_assert(sizeof(ShaderData) == 16);
    constexpr std::size_t stage_stride = sizeof(ShaderData) + (extended ? sizeof(std::uint64_t) : 0);
    std::array<std::byte, stage_stride * std::tuple_size_v<ProgramStages>> stages{};
    if (!biwa_checked_read(&context, cpu.x[2], stages.data(), count * stage_stride)) {
        return MemoryFault(context, cpu.x[2]);
    }

    constexpr std::size_t sph_offset = 0x30;
    constexpr std::size_t min_code_size = sph_offset + kMaxwellHeaderSize + 16;
    constexpr std::size_t max_code_size = 1024 * 1024;
    for (std::size_t i = 0; i < count; ++i) {
        ShaderData stage;
        const auto* record = stages.data() + i * stage_stride;
        std::memcpy(&stage, record, sizeof(stage));
        if constexpr (extended) {
            std::uint64_t extension;
            std::memcpy(&extension, record + sizeof(stage), sizeof(extension));
            if (extension) {
                return Stop(operation, std::format("unsupported shader stage {} extension {:#x}", i, extension));
            }
        }
        std::array<std::uint32_t, 0x708 / 4> control{};
        if (!ReadGuest(context, stage.control, control)) {
            return MemoryFault(context, stage.control);
        }
        const auto size = control[0x704 / 4];
        const auto embedded_constants = control[0x700 / 4];
        const auto code_end = embedded_constants == 0 ? size : embedded_constants;
        if (control[0] != 0x98761234 || control[1] == 0xc9 || control[0x20 / 4] < sizeof(control) ||
            stage.data % 8 || size > max_code_size || code_end > size || code_end < min_code_size || code_end % 8) {
            return Stop(operation, std::format("invalid Switch Maxwell stage {}: control magic {:#x}, version {:#x}, "
                                               "header span {:#x}, code address {:#x}, size {:#x}, constants {:#x}",
                                               i, control[0], control[1], control[0x20 / 4], stage.data, size,
                                               embedded_constants));
        }
        const auto pool = std::ranges::find_if(objects_, [&](const auto& item) {
            const auto& resource = item.second;
            const auto& builder = resource.builder;
            return resource.kind == Object::kPool && builder.device == program->builder.device &&
                   (builder.flags & kShaderCodePool) && !(builder.flags & kGpuNoAccess) &&
                   stage.data >= builder.storage && stage.data - builder.storage <= builder.byte_count_or_offset &&
                   size <= builder.byte_count_or_offset - (stage.data - builder.storage);
        });
        if (pool == objects_.end()) {
            return Stop(operation, "shader code lies outside the device's shader pools");
        }
        std::vector<std::byte> image(size);
        if (!biwa_checked_read(&context, stage.data, image.data(), image.size())) {
            return MemoryFault(context, stage.data);
        }
        std::uint32_t magic;
        std::memcpy(&magic, image.data(), sizeof(magic));
        std::size_t slot = kComputeStage;
        std::size_t offset = sph_offset;
        std::optional<MaxwellComputeLayout> compute;
        if (magic == 0x12345678) {
            const auto code = std::span(image).subspan(offset, code_end - offset);
            auto shader_stage = ReadMaxwellStage(code);
            if (!shader_stage) {
                failure_ = std::move(shader_stage.error()).WithContext(operation);
                return BIWA_NSO_HOST_CALLBACK_FAILED;
            }
            slot = static_cast<std::size_t>(*shader_stage);
        } else if (magic == 0x12345679) {
            offset = 0x100;  // Compute code has no graphics SPH.
            constexpr std::uint64_t launch_offset = 0x748;
            std::array<std::uint32_t, 4> launch;
            if (count != 1 || code_end < offset + 16 || control[0x20 / 4] < launch_offset + sizeof(launch)) {
                return Stop(operation, "invalid Switch compute stage or code span");
            }
            if (!ReadGuest(context, stage.control + launch_offset, launch)) {
                return MemoryFault(context, stage.control + launch_offset);
            }
            compute = MaxwellComputeLayout{{launch[0], launch[1], launch[2]}, launch[3]};
        } else {
            return Stop(operation, std::format("stage {} at {:#x} has unknown shader magic {:#x}", i, stage.data, magic));
        }
        auto& destination = sources[slot];
        if (destination) {
            return Stop(operation, "duplicate graphics shader stage");
        }
        Sha256 hash;
        hash.Update(std::as_bytes(std::span(&code_end, 1)));
        if (compute) {
            hash.Update(std::as_bytes(std::span(compute->local_size)));
            hash.Update(std::as_bytes(std::span(&compute->shared_bytes, 1)));
        }
        hash.Update(std::span(image).subspan(offset));
        image.erase(image.begin(), image.begin() + offset);
        destination = std::make_shared<ShaderSource>(ShaderSource{hash.Finish(), code_end - offset, std::move(image), compute});
    }
    // Command recordings retain the immutable snapshots. Translate only when a draw is submitted.
    std::get<ProgramStages>(program->state) = std::move(sources);
    cpu.x[0] = 1;
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::BindProgram(BiwaCpu& cpu, BiwaNsoContext&) {
    auto* state = ActiveCommands(cpu.x[0]);
    const auto stages = W(cpu, 2);
    constexpr std::uint32_t graphics = 0x03;
    constexpr std::uint32_t all_graphics = 0x1f;
    constexpr std::uint32_t compute = 0x20;
    if (!state || ((stages & ~(graphics | compute)) && (stages & all_graphics) != all_graphics) ||
        (stages & ~(all_graphics | compute))) {
        return Stop("nvnCommandBufferBindProgram", "unsupported shader stage mask or recording state");
    }
    ProgramStages shaders{};
    if (cpu.x[1] != 0) {
        const auto* program = FindObject(Object::kProgram, cpu.x[1]);
        if (!program || program->builder.device != state->recording->device) {
            return Stop("nvnCommandBufferBindProgram", "unknown program or wrong device");
        }
        shaders = std::get<ProgramStages>(program->state);
    }
    for (std::size_t i = 0; i < kComputeStage; ++i) {
        if (stages & (1u << i)) {
            state->recording->shader_writes[i] = true;
            state->recording->shaders[i] = std::move(shaders[i]);
        }
    }
    if (stages & compute) {
        state->recording->shader_writes[kComputeStage] = true;
        state->recording->shaders[kComputeStage] = std::move(shaders[kComputeStage]);
    }
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::BindImage(BiwaCpu& cpu, BiwaNsoContext&) {
    auto* state = ActiveCommands(cpu.x[0]);
    const auto slot = W(cpu, 2);
    if (!state || W(cpu, 1) != kNvnComputeStage || slot >= kMaxwellImageSlots || cpu.x[3] >= kMaxTextureDescriptors) {
        return Stop("nvnCommandBufferBindImage", "invalid recording, compute stage, storage image slot, or handle");
    }
    state->compute_images[slot] = W(cpu, 3);
    return BIWA_NSO_OK;
}

template <bool many>
BiwaNsoResult NvnFrame::BindTexture(BiwaCpu& cpu, BiwaNsoContext& context) {
    constexpr auto name = many ? "nvnCommandBufferBindTextures" : "nvnCommandBufferBindTexture";
    auto* state = ActiveCommands(cpu.x[0]);
    const auto stage = W(cpu, 1);
    const auto first = W(cpu, 2);
    const auto count = many ? W(cpu, 3) : 1;
    if (!state || stage >= kNvnShaderStages || first > kMaxwellSampledSlots || count > kMaxwellSampledSlots - first) {
        return Stop(name, std::format("invalid recording or stage {} sampling slots {}/{}", stage, first, count));
    }
    std::array<std::uint64_t, kMaxwellSampledSlots> handles{};
    if constexpr (many) {
        if (count && !biwa_checked_read(&context, cpu.x[4], handles.data(), count * sizeof(handles[0]))) {
            return MemoryFault(context, cpu.x[4]);
        }
    } else {
        handles[0] = cpu.x[3];
    }
    if (std::ranges::any_of(std::span(handles).first(count), [](auto handle) { return handle > UINT32_MAX; })) {
        return Stop(name, "texture handle exceeds the 20-bit texture and 12-bit sampler fields");
    }
    if (!count) return BIWA_NSO_OK;
    // Retain locally resolved descriptors and replay writes in command order.
    TextureBind bind{stage, first, {}};
    bind.handles.reserve(count);
    auto& bindings = state->sampled_textures[stage];
    for (unsigned i = 0; i < count; ++i) {
        bind.handles.push_back(static_cast<std::uint32_t>(handles[i]));
        bindings[first + i] = bind.handles.back();
    }
    state->recording->commands.emplace_back(std::move(bind));
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::BindStorageBuffer(BiwaCpu& cpu, BiwaNsoContext&) {
    constexpr auto name = "nvnCommandBufferBindStorageBuffer";
    auto* state = ActiveCommands(cpu.x[0]);
    const auto stage = W(cpu, 1);
    const auto slot = W(cpu, 2);
    const auto address = cpu.x[3];
    const auto size = cpu.x[4];
    if (!state || stage >= kNvnShaderStages || slot >= kMaxwellStorageSlots || size > UINT32_MAX ||
        (size && (address % 32 || size % 4))) {
        return Stop(name, "invalid stage, slot, alignment, or storage range");
    }
    // Resolve in execution order. A called list may consume an inherited
    // binding before changing it for a later draw in its caller.
    if (!size) {
        state->recording->commands.emplace_back(StorageBind{stage, slot, {}});
        return BIWA_NSO_OK;
    }
    for (const auto& [id, resource] : objects_) {
        const auto& pool = resource.builder;
        if (resource.kind == Object::kPool && pool.device == state->recording->device &&
            !(pool.flags & kGpuNoAccess) && address >= pool.storage &&
            address - pool.storage < pool.byte_count_or_offset &&
            size <= pool.byte_count_or_offset - (address - pool.storage)) {
            state->recording->commands.emplace_back(StorageBind{stage, slot,
                {id, address - pool.storage, static_cast<std::uint32_t>(size)}});
            return BIWA_NSO_OK;
        }
    }
    return Stop(name, std::format("storage range {:#x}+{:#x} lies outside a live GPU pool", address, size));
}

BiwaNsoResult NvnFrame::RecordDispatch(BiwaCpu& cpu, BiwaNsoContext&) {
    auto* state = ActiveCommands(cpu.x[0]);
    if (!state || !state->recording->shaders[kComputeStage]) {
        return Stop("nvnCommandBufferDispatchCompute", "expected an active recording and a bound compute stage");
    }
    const std::array groups{W(cpu, 1), W(cpu, 2), W(cpu, 3)};
    if (std::ranges::find(groups, 0) != groups.end()) {
        return BIWA_NSO_OK;
    }
    DispatchRange dispatch{.groups = groups, .shader = state->recording->shaders[kComputeStage],
                           .uniforms = state->recording->uniforms[kNvnComputeStage],
                           .texture_handles = state->sampled_textures[kNvnComputeStage]};
    for (unsigned slot = 0; slot < dispatch.images.size(); ++slot) {
        dispatch.images[slot].handle = state->compute_images[slot];
    }
    ResolveCompute(dispatch, FindObject(Object::kTexturePool, state->texture_pool),
                   FindObject(Object::kSamplerPool, state->sampler_pool));
    state->recording->commands.emplace_back(std::move(dispatch));
    return BIWA_NSO_OK;
}

void NvnFrame::ResolveCompute(DispatchRange& dispatch, const Resource* pool, const Resource* sampler_pool) const {
    if (pool) {
        const auto& descriptors = std::get<TextureDescriptorPool>(pool->state);
        for (std::size_t slot = 0; slot < dispatch.images.size(); ++slot) {
            auto& binding = dispatch.images[slot];
            if (binding.view) continue;
            const auto descriptor = descriptors.find(binding.handle);
            if (descriptor == descriptors.end()) {
                continue;
            }
            const auto& view = descriptor->second.view;
            auto texture = descriptor->second.texture.lock();
            if (!texture || view.first_level >= texture->levels || view.first_layer >= texture->layers ||
                view.layers > 1 || view.depth_stencil_mode || view.swizzle != TextureView::kIdentitySwizzle) {
                continue;
            }
            const auto target = view.target == TextureView::kInheritTarget ? texture->target : view.target;
            if (target != kTexture2D || (texture->target != kTexture2D && !IsLayered(texture->target)) ||
                (IsLayered(texture->target) && view.layers != 1)) {
                continue;
            }
            const auto format = view.format ? view.format : texture->format;
            if (!CompatibleColorView(texture->format, format)) {
                continue;
            }
            binding.format = StorageImageFormat(format);
            // NVN writable image bindings address the view's first level.
            binding.view = FrameStorageImage{texture->id, texture->extent, ColorFormat(texture->format), ColorFormat(format),
                texture->levels, texture->layers, view.first_level, view.first_layer};
            binding.texture = std::move(texture);
        }
    }
    if (pool && sampler_pool) {
        const auto& descriptors = std::get<TextureDescriptorPool>(pool->state);
        const auto& samplers = std::get<SamplerDescriptorPool>(sampler_pool->state);
        for (std::size_t slot = 0; slot < dispatch.cubes.size(); ++slot) {
            if (dispatch.cubes[slot] || dispatch.volumes[slot] || dispatch.depth_samples[slot] ||
                !dispatch.texture_handles[slot] || std::ranges::find(dispatch.color_samples, slot, &SampledBinding::slot) != dispatch.color_samples.end()) {
                continue;
            }
            const auto handle = *dispatch.texture_handles[slot];
            const auto descriptor = descriptors.find(handle & (kMaxTextureDescriptors - 1));
            const auto sampler = samplers.find(handle >> kTextureIdBits);
            if (descriptor == descriptors.end() || sampler == samplers.end()) {
                continue;
            }
            auto texture = descriptor->second.texture.lock();
            const auto& view = descriptor->second.view;
            const auto& state = sampler->second;
            if (texture && texture->target == kTexture2D && texture->format != kDepth24Stencil8Format &&
                (view.target == TextureView::kInheritTarget || view.target == kTexture2D) &&
                view.layers == 1 && !view.depth_stencil_mode && !state.compare_mode && !state.reduction) {
                dispatch.color_samples.push_back({static_cast<unsigned>(slot), handle, std::move(texture), view, state});
                continue;
            }
            if (texture && texture->target == kTexture3D && texture->format == kRgba8Format &&
                (view.target == TextureView::kInheritTarget || view.target == kTexture3D) &&
                (!view.format || view.format == texture->format) && view.swizzle == TextureView::kIdentitySwizzle &&
                !view.first_level && texture->levels == 1 && !view.first_layer && !state.compare_mode &&
                !state.reduction && state.max_anisotropy <= 1.f) {
                dispatch.volumes[slot] = FrameVolumeSample{texture->id, {state.wrap_s, state.wrap_t, state.wrap_r},
                                                           state.min_filter, state.mag_filter};
                continue;
            }
            if (texture && texture->format == kDepth24Stencil8Format && texture->target == kTexture2D &&
                (view.target == TextureView::kInheritTarget || view.target == kTexture2D) &&
                (!view.format || view.format == texture->format) && !view.depth_stencil_mode &&
                view.swizzle == TextureView::kIdentitySwizzle && !view.first_layer && view.layers == 1 &&
                !view.first_level && view.levels == 1 && texture->levels == 1 && !state.compare_mode &&
                !state.reduction && state.min_filter <= 4 && state.min_filter % 2 == 0 &&
                !state.mag_filter && state.max_anisotropy <= 1.f) {
                dispatch.depth_samples[slot] = FrameDepthSample{texture->id, texture->extent, {state.wrap_s, state.wrap_t}};
                continue;
            }
            if (!texture || view.layers != 6 || view.swizzle != TextureView::kIdentitySwizzle ||
                view.depth_stencil_mode || (view.target != kTextureCube &&
                    !(view.target == TextureView::kInheritTarget && texture->target == kTextureCube))) {
                continue;
            }
            const auto format = view.format ? view.format : texture->format;
            const auto bc1 = [](auto f) { return f == kBc1RgbaUnorm || f == kBc1RgbaSrgb; };
            if ((!CompatibleColorView(texture->format, format) && !(bc1(texture->format) && bc1(format))) ||
                state.compare_mode || state.reduction ||
                state.max_anisotropy > 1.f) {
                continue;
            }
            const FrameCube cube{texture->id, texture->extent, ColorFormat(texture->format), ColorFormat(format),
                texture->levels, texture->layers, view.first_level, view.levels, view.first_layer,
                {state.wrap_s, state.wrap_t, state.wrap_r}, state.min_filter, state.mag_filter,
                state.lod_min, state.lod_max, state.lod_bias};
            dispatch.cubes[slot] = SampledCube{std::move(texture), cube};
        }
    }
}

BiwaNsoResult NvnFrame::FinalizeHandle(BiwaCpu& cpu, BiwaNsoContext&) {
    const auto recording = recordings_.find(cpu.x[1]);
    if (!IsObject(Object::kDevice, cpu.x[0]) || recording == recordings_.end() ||
        recording->second.device != cpu.x[0]) {
        return Stop("nvnDeviceFinalizeCommandHandle", "unknown device or command handle");
    }
    recordings_.erase(recording);
    CollectRetiredTextures();
    return BIWA_NSO_OK;
}

std::uint64_t NvnFrame::BufferBase(const Builder& buffer) const {
    return objects_.at(buffer.storage).builder.storage + buffer.byte_count_or_offset;
}

std::uint64_t NvnFrame::FindBuffer(std::uint64_t device, std::uint64_t address, std::uint64_t size) const {
    for (const auto& [object, resource] : objects_) {
        if (resource.kind == Object::kBuffer && resource.builder.device == device) {
            const auto base = BufferBase(resource.builder);
            if (address >= base && address - base <= resource.builder.byte_count &&
                size <= resource.builder.byte_count - (address - base)) {
                return object;
            }
        }
    }
    return 0;
}

NvnFrame::CommandBuffer* NvnFrame::ActiveCommands(std::uint64_t address) {
    auto* object = FindObject(Object::kCommandBuffer, address);
    if (!object) {
        return nullptr;
    }
    auto& state = std::get<CommandBuffer>(object->state);
    return state.recording ? &state : nullptr;
}

template <bool with_queue>
BiwaNsoResult NvnFrame::AcquireTexture(BiwaCpu& cpu, BiwaNsoContext& context) {
    auto* object = FindObject(Object::kWindow, cpu.x[with_queue ? 1 : 0]);
    auto* dependency = FindObject(with_queue ? Object::kQueue : Object::kSync, cpu.x[with_queue ? 0 : 1]);
    if (!object || !dependency || dependency->builder.device != object->builder.device) {
        return Stop(with_queue ? "nvnQueueAcquireTexture" : "nvnWindowAcquireTexture",
                    "unknown or incompatible window, queue, or sync object");
    }
    auto& window = std::get<Window>(object->state);
    if (window.acquired) {
        cpu.x[0] = 1;
        return BIWA_NSO_OK;
    }
    const auto index = window.next_texture;
    const auto address = cpu.x[2];
    if (!WriteGuest(context, address, index)) {
        return MemoryFault(context, address);
    }
    window.active_texture = index;
    window.acquired = true;
    if constexpr (with_queue) {
        window.acquiring_queue = cpu.x[0];
    } else {
        // Each previous presentation completed rendering before returning. Acquire immediately owns this texture.
        std::get<Sync>(dependency->state).signaled = true;
    }
    cpu.x[0] = 0;
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::QueueFinish(BiwaCpu& cpu, BiwaNsoContext&) {
    if (!IsObject(Object::kQueue, cpu.x[0])) {
        return Stop("nvnQueueFinish", "unknown queue");
    }
    // Submission waits for its Vulkan fence and applies its guest-memory writes before returning.
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::SetWindowPresentInterval(BiwaCpu& cpu, BiwaNsoContext&) {
    auto* window = FindObject(Object::kWindow, cpu.x[0]);
    if (!window || W(cpu, 1) > kMaxPresentInterval) {
        return Stop("nvnWindowSetPresentInterval", "unknown window or present interval outside 0..5");
    }
    auto settings = std::bit_cast<WindowBuilder>(window->builder);
    settings.present_interval = W(cpu, 1);
    window->builder = std::bit_cast<Builder>(settings);
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::GetWindowPresentInterval(BiwaCpu& cpu, BiwaNsoContext&) {
    const auto* window = FindObject(Object::kWindow, cpu.x[0]);
    if (!window) {
        return Stop("nvnWindowGetPresentInterval", "unknown window");
    }
    cpu.x[0] = std::bit_cast<WindowBuilder>(window->builder).present_interval;
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::QueueFenceSync(BiwaCpu& cpu, BiwaNsoContext&) {
    const auto* queue = FindObject(Object::kQueue, cpu.x[0]);
    auto* fence = FindObject(Object::kSync, cpu.x[1]);
    if (!queue || !fence || queue->builder.device != fence->builder.device || W(cpu, 2) > 1 || W(cpu, 3) > 1) {
        return Stop("nvnQueueFenceSync", "invalid queue, sync, condition, or flags");
    }
    // Submission waits for the Vulkan fence before returning.
    std::get<Sync>(fence->state).signaled = true;
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::QueueWaitSync(BiwaCpu& cpu, BiwaNsoContext&) {
    const auto* queue = FindObject(Object::kQueue, cpu.x[0]);
    const auto* fence = FindObject(Object::kSync, cpu.x[1]);
    if (!queue || !fence || queue->builder.device != fence->builder.device) {
        return Stop("nvnQueueWaitSync", "unknown or incompatible queue and sync object");
    }
    cpu.x[0] = std::get<Sync>(fence->state).signaled;
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::SyncWait(BiwaCpu& cpu, BiwaNsoContext&) {
    const auto* fence = FindObject(Object::kSync, cpu.x[0]);
    if (!fence) {
        return Stop("nvnSyncWait", "unknown sync object");
    }
    constexpr auto already_signaled = 0u;
    constexpr auto timeout_expired = 2u;
    cpu.x[0] = std::get<Sync>(fence->state).signaled ? already_signaled : timeout_expired;
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::BeginRecording(BiwaCpu& cpu, BiwaNsoContext&) {
    auto* object = FindObject(Object::kCommandBuffer, cpu.x[0]);
    if (!object || std::get<CommandBuffer>(object->state).recording) {
        return Stop("nvnCommandBufferBeginRecording", "command buffer unavailable");
    }
    auto& state = std::get<CommandBuffer>(object->state);
    state.blends.fill(BlendState::Defaults());
    state.compute_images = {};
    state.sampled_textures = {};
    state.recording.emplace(Recording{.device = object->builder.device});
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::RecordDebugAnnotation(BiwaCpu& cpu, BiwaNsoContext&) {
    // Debug annotations have no effect on the commands submitted to Vulkan.
    return ActiveCommands(cpu.x[0]) ? BIWA_NSO_OK : Stop("NVN debug annotation", "expected an active recording");
}

BiwaNsoResult NvnFrame::RecordZCullTransfer(BiwaCpu& cpu, BiwaNsoContext&) {
    const auto* commands = ActiveCommands(cpu.x[0]);
    const auto address = cpu.x[1];
    const auto size = cpu.x[2];
    if (!commands || (size && (address % kZCullAlignment ||
                              !FindBuffer(commands->recording->device, address, size)))) {
        return Stop("NVN ZCull transfer", "invalid recording or buffer range");
    }
    // ZCull transfers preserve Tegra's culling metadata. Vulkan manages it with the depth image.
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::SetShaderScratchMemory(BiwaCpu& cpu, BiwaNsoContext&) {
    constexpr std::string_view name = "nvnCommandBufferSetShaderScratchMemory";
    const auto* commands = ActiveCommands(cpu.x[0]);
    if (!commands) {
        return Stop(name, "expected an active recording");
    }
    const auto* pool = FindObject(Object::kPool, cpu.x[1]);
    const auto offset = cpu.x[2];
    const auto size = cpu.x[3];
    if (!pool || pool->builder.device != commands->recording->device || (pool->builder.flags & kGpuNoAccess) ||
        offset % kPoolPage || offset > pool->builder.byte_count_or_offset ||
        size > pool->builder.byte_count_or_offset - offset) {
        return Stop(name, "invalid shader scratch memory-pool range");
    }
    // The translated stages use Vulkan-managed registers and have no guest scratch accesses.
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::Barrier(BiwaCpu& cpu, BiwaNsoContext&) {
    auto* commands = ActiveCommands(cpu.x[0]);
    const auto flags = W(cpu, 1);
    constexpr std::uint32_t supported = 0x01 | 0x02 | 0x10 | 0x20 | 0x40;
    if (!commands || (flags & ~supported)) {
        return Stop("nvnCommandBufferBarrier", std::format("unsupported barrier flags {:#x} or recording state", flags));
    }
    if (flags) {
        commands->recording->commands.emplace_back(FrameBarrier{});
    }
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::ReportCounter(BiwaCpu& cpu, BiwaNsoContext& context) {
    constexpr std::string_view name = "nvnCommandBufferReportCounter";
    auto* commands = ActiveCommands(cpu.x[0]);
    const auto address = cpu.x[2];
    if (!commands || W(cpu, 1) != 0 || address % kCounterAlignment || !context.read_counter) {
        return Stop(name, "expected an aligned timestamp destination during recording");
    }
    const auto pool = std::ranges::find_if(objects_, [&](const auto& item) {
        const auto& resource = item.second;
        const auto& builder = resource.builder;
        return resource.kind == Object::kPool && builder.device == commands->recording->device &&
               !(builder.flags & kGpuNoAccess) && address >= builder.storage &&
               address - builder.storage <= builder.byte_count_or_offset &&
               sizeof(CounterData) <= builder.byte_count_or_offset - (address - builder.storage);
    });
    if (pool == objects_.end()) {
        return Stop(name, "timestamp destination is outside the device's pools");
    }
    commands->recording->commands.emplace_back(TimestampReport{pool->first, address});
    return BIWA_NSO_OK;
}

template <NvnFrame::Object kind, std::uint64_t NvnFrame::CommandBuffer::*field>
BiwaNsoResult NvnFrame::SetDescriptorPool(BiwaCpu& cpu, BiwaNsoContext&) {
    constexpr auto name = kind == Object::kTexturePool ? "nvnCommandBufferSetTexturePool" :
                                                         "nvnCommandBufferSetSamplerPool";
    auto* commands = ActiveCommands(cpu.x[0]);
    if (!commands) {
        return Stop(name, "expected an active recording");
    }
    if (cpu.x[1]) {
        const auto* pool = FindObject(kind, cpu.x[1]);
        if (!pool || pool->builder.device != commands->recording->device) {
            return Stop(name, "unknown descriptor pool or wrong device");
        }
    }
    commands->*field = cpu.x[1];
    commands->recording->commands.emplace_back(DescriptorPoolBind{kind, cpu.x[1]});
    return BIWA_NSO_OK;
}

template <std::uint64_t NvnFrame::CommandBuffer::*field>
BiwaNsoResult NvnFrame::SetCommandBufferField(BiwaCpu& cpu, BiwaNsoContext&) {
    auto* object = FindObject(Object::kCommandBuffer, cpu.x[0]);
    if (!object) {
        return Stop("NVN command buffer", "unknown command buffer");
    }
    std::get<CommandBuffer>(object->state).*field = cpu.x[1];
    return BIWA_NSO_OK;
}

template <bool command>
BiwaNsoResult NvnFrame::AddCommandBufferMemory(BiwaCpu& cpu, BiwaNsoContext& context) {
    const auto* object = FindObject(Object::kCommandBuffer, cpu.x[0]);
    constexpr auto operation = command ? "nvnCommandBufferAddCommandMemory" : "nvnCommandBufferAddControlMemory";
    constexpr auto alignment = command ? kCommandMemoryAlignment : kControlMemoryAlignment;
    if (!object) {
        return Stop(operation, "unknown command buffer");
    }
    const auto size = cpu.x[command ? 3 : 2];
    auto address = cpu.x[1];
    if constexpr (command) {
        const auto* pool = FindObject(Object::kPool, cpu.x[1]);
        const auto offset = cpu.x[2];
        if (!pool || pool->builder.device != object->builder.device || (pool->builder.flags & kGpuNoAccess) ||
            offset > pool->builder.byte_count_or_offset || size > pool->builder.byte_count_or_offset - offset) {
            return Stop(operation, "invalid command memory-pool range");
        }
        address = pool->builder.storage + offset;
    }
    if (size == 0 || size > std::numeric_limits<std::size_t>::max() || address % alignment) {
        return Stop(operation, "invalid or unaligned command-buffer memory");
    }
    // Guest backing remains valid under the API contract. Host recordings own their command data.
    return Probe(context, address, static_cast<std::size_t>(size), true) ? BIWA_NSO_OK : MemoryFault(context, address);
}

BiwaNsoResult NvnFrame::SetRenderTargets(BiwaCpu& cpu, BiwaNsoContext& context) {
    constexpr auto name = "nvnCommandBufferSetRenderTargets";
    auto* state = ActiveCommands(cpu.x[0]);
    const auto count = W(cpu, 1);
    if (!state || count > 2 || (cpu.x[5] && !cpu.x[4])) {
        return Stop(name, std::format("unsupported attachments: {} color slots, depth texture {:#x}, depth view {:#x}",
                                      count, cpu.x[4], cpu.x[5]));
    }
    const auto valid_view = [](const TextureView& view) {
        return view.first_level == 0 && view.levels <= 1 && view.first_layer == 0 && view.layers <= 1 &&
               view.swizzle == TextureView::kIdentitySwizzle && view.depth_stencil_mode == 0 &&
               (view.target == TextureView::kInheritTarget || view.target == kTexture2D);
    };

    std::shared_ptr<Texture> depth;
    std::array<std::shared_ptr<Texture>, 2> colors;
    std::array<FrameColorFormat, 2> formats{FrameColorFormat::kRgba8, FrameColorFormat::kRgba8};
    for (unsigned slot = 0; slot < count; ++slot) {
        std::uint64_t texture, view_address = 0;
        const auto offset = slot * sizeof(std::uint64_t);
        if (!ReadGuest(context, cpu.x[2] + offset, texture)) {
            return MemoryFault(context, cpu.x[2] + offset);
        }
        if (cpu.x[3] && !ReadGuest(context, cpu.x[3] + offset, view_address)) {
            return MemoryFault(context, cpu.x[3] + offset);
        }
        if (texture) {
            auto view = TextureView::Defaults();
            if (view_address && !ReadGuest(context, view_address, view)) {
                return MemoryFault(context, view_address);
            }
            const auto* image = FindObject(Object::kTexture, texture);
            if (!image || image->builder.device != state->recording->device ||
                std::bit_cast<TextureBuilder>(image->builder).target != kTexture2D || !valid_view(view) ||
                !CompatibleColorView(image->builder.format, view.format ? view.format : image->builder.format)) {
                return Stop(name, "unknown color texture or unsupported view");
            }
            colors[slot] = std::get<std::shared_ptr<Texture>>(image->state);
            formats[slot] = ColorFormat(view.format ? view.format : colors[slot]->format);
            if (slot && (!colors[0] || colors[0] == colors[slot] || colors[0]->extent != colors[slot]->extent)) {
                return Stop(name, "expected two distinct color attachments with matching extents");
            }
        } else if (view_address) {
            return Stop(name, "color view requires a texture");
        }
    }
    if (cpu.x[4]) {
        auto view = TextureView::Defaults();
        if (cpu.x[5] && !ReadGuest(context, cpu.x[5], view)) {
            return MemoryFault(context, cpu.x[5]);
        }
        const auto* image = FindObject(Object::kTexture, cpu.x[4]);
        if (!image || image->builder.device != state->recording->device ||
            std::bit_cast<TextureBuilder>(image->builder).target != kTexture2D ||
            image->builder.format != kDepth24Stencil8Format ||
            (view.format && view.format != kDepth24Stencil8Format) || !valid_view(view)) {
            return Stop(name, std::format("unsupported depth texture format {:#x} or view format {:#x}, "
                                          "depth/stencil mode {:#x}", image ? image->builder.format : 0,
                                          view.format, view.depth_stencil_mode));
        }
        depth = std::get<std::shared_ptr<Texture>>(image->state);
        if (colors[0] && colors[0]->extent != depth->extent) {
            return Stop(name, "color and depth attachment extents differ");
        }
    }
    state->recording->targets = {true, std::move(colors[0]), std::move(depth), std::move(colors[1]),
                                 formats[1], formats[0]};
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::ClearColor(BiwaCpu& cpu, BiwaNsoContext& context) {
    auto* state = ActiveCommands(cpu.x[0]);
    const auto slot = W(cpu, 1);
    constexpr auto name = "nvnCommandBufferClearColor";
    if (!state || slot > 1) return Stop(name, "invalid recording state or color slot");
    const auto& targets = state->recording->targets;
    const auto& texture = slot ? targets.second_texture : targets.texture;
    if (!texture) return Stop(name, "missing color target");
    return RecordColorClear(context, *state->recording, texture, slot ? targets.second_format : targets.format,
                            cpu.x[2], W(cpu, 3), name);
}

BiwaNsoResult NvnFrame::ClearDepthStencil(BiwaCpu& cpu, BiwaNsoContext&) {
    constexpr auto name = "nvnCommandBufferClearDepthStencil";
    auto* state = ActiveCommands(cpu.x[0]);
    if (!state || !state->recording->targets.depth_texture) {
        return Stop(name, "expected a depth-stencil attachment during recording");
    }
    const auto& depth_texture = state->recording->targets.depth_texture;
    FrameDepthClear clear{{depth_texture->id, depth_texture->extent}};
    if (W(cpu, 1) & 0xff) {
        float depth;
        std::memcpy(&depth, cpu.v[0], sizeof(depth));
        if (!(depth >= 0.f && depth <= 1.f)) {
            return Stop(name, "invalid depth clear value");
        }
        clear.depth = depth;
    }
    const auto mask = W(cpu, 3) & 0xff;
    if (mask == 0xff) {
        clear.stencil = static_cast<std::uint8_t>(W(cpu, 2));
    } else if (mask != 0) {
        return Stop(name, "partial stencil write masks are unsupported for clears");
    }
    if (clear.depth || clear.stencil) {
        clear.scissor = state->recording->scissor;
        state->recording->commands.emplace_back(ClearDepthTarget{depth_texture, clear});
    }
    return BIWA_NSO_OK;
}

void NvnFrame::ResolveSampled(SampledBinding& binding, const Resource* texture_pool,
                              const Resource* sampler_pool) const {
    if (!texture_pool || !sampler_pool) {
        return;
    }
    const auto& textures = std::get<TextureDescriptorPool>(texture_pool->state);
    const auto& samplers = std::get<SamplerDescriptorPool>(sampler_pool->state);
    const auto texture = textures.find(binding.handle & (kMaxTextureDescriptors - 1));
    const auto sampler = samplers.find(binding.handle >> kTextureIdBits);
    if (texture != textures.end() && sampler != samplers.end()) {
        binding.texture = texture->second.texture.lock();
        binding.view = texture->second.view;
        binding.sampler = sampler->second;
    }
}

Result<FrameSampledTexture> NvnFrame::SampledTexture(const SampledBinding& binding, BiwaNsoContext& context) {
    const auto& texture = *binding.texture;
    const auto& view = binding.view;
    const auto target = view.target == TextureView::kInheritTarget ? texture.target : view.target;
    const auto format = view.format ? view.format : texture.format;
    const auto& sampler = binding.sampler;
    const auto bc1 = [](auto f) { return f == kBc1RgbaUnorm || f == kBc1RgbaSrgb; };
    const auto bc3 = [](auto f) { return f == kBc3Unorm || f == kBc3Srgb; };
    const auto bc7 = [](auto f) { return f == kBc7Unorm || f == kBc7Srgb; };
    const bool depth = texture.format == kDepth24Stencil8Format && format == texture.format;
    const bool raw_depth = depth && target == kTexture2D && view.layers == 1 && !sampler.compare_mode;
    const bool shadow = depth &&
        (target == kTexture2DArray || target == kTexture2D) && view.swizzle == TextureView::kIdentitySwizzle &&
        sampler.compare_mode == 1 && sampler.compare_func >= 1 && sampler.compare_func <= 8;
    const bool cube = target == kTextureCube && view.layers == 6 && texture.extent.width == texture.extent.height;
    const bool color = (cube || target == kTexture2DArray || (target == kTexture2D && view.layers == 1)) && !sampler.compare_mode &&
        (CompatibleColorView(texture.format, format) || (format == texture.format && CompressedBytes(format)) ||
         (bc1(texture.format) && bc1(format)) || (bc3(texture.format) && bc3(format)) ||
         (bc7(texture.format) && bc7(format)));
    if ((!raw_depth && !shadow && !color) || (texture.target != kTexture2D && !IsLayered(texture.target)) ||
        !view.layers || !view.levels || (view.depth_stencil_mode && (!raw_depth || view.depth_stencil_mode != 1)) ||
        sampler.reduction) {
        return Failf(Errc::kUnsupported, "sampled slot {} has unsupported format {:#x}, view {:#x}, target {:#x}, "
                     "{} layers, depth mode {}, compare {}, reduction {}", binding.slot, texture.format, format,
                     target, view.layers, view.depth_stencil_mode, sampler.compare_mode, sampler.reduction);
    }
    return FrameSampledTexture{binding.slot, texture.id, texture.extent, ColorFormat(texture.format), ColorFormat(format),
        texture.levels, texture.layers, view.first_level, view.levels, view.first_layer, view.swizzle,
        {sampler.wrap_s, sampler.wrap_t, sampler.wrap_r}, sampler.min_filter, sampler.mag_filter,
        sampler.lod_min, sampler.lod_max, sampler.lod_bias, sampler.max_anisotropy, sampler.border,
        [this, keep = binding.texture, &context](auto level, auto layer) {
            return SampledTexels(*keep, context, level, layer);
        }, view.layers, static_cast<std::uint8_t>(shadow ? sampler.compare_func : 0), depth, view.depth_stencil_mode == 1};
}

Result<std::vector<std::byte>> NvnFrame::SampledTexels(const Texture& texture, BiwaNsoContext& context,
                                                       std::uint32_t level, std::uint32_t layer) {
    const auto& builder = texture.builder;
    const auto* pool = FindObject(Object::kPool, builder.storage);
    // Packaged allocations can be backed by pre-populated bytes even when the
    // pool does not expose a CPU mapping. Vulkan has already excluded GPU-written slices.
    if (!pool || ((pool->builder.flags & kCpuNoAccess) && !texture.packaged.present)) {
        return Failf(Errc::kUnsupported, "sampled texture {} mip {} layer {} has no initialized contents "
                     "(format {:#x}, {}x{}, pool flags {:#x}, packaged {})", texture.id, level, layer,
                     texture.format, texture.extent.width, texture.extent.height,
                     pool ? pool->builder.flags : 0, texture.packaged.present);
    }
    const auto layout = GuestTextureLayout(builder, texture.packaged);
    if (!layout || level >= texture.levels || layer >= texture.layers) {
        return Fail(Errc::kCorrupt, "sampled texture layout has invalid subresources");
    }
    const auto block_bytes = CompressedBytes(builder.format);
    const auto block_extent = BlockExtent(builder.format);
    const auto element = block_bytes ? block_bytes : TexelBytes(builder.format);
    const auto width = std::max(1u, texture.extent.width >> level);
    const auto height = std::max(1u, texture.extent.height >> level);
    const auto row_bytes = std::uint64_t{element} * Blocks(width, block_extent.width);
    const auto rows = Blocks(height, block_extent.height);
    const auto& mip = layout->mips[level];
    const bool linear = builder.flags & (kTextureLinear | kTextureLinearRenderTarget);
    const auto pitch = builder.stride ? builder.stride :
        AlignUp(row_bytes, builder.flags & kTextureLinearRenderTarget ? 128 : 32);
    const auto size = linear ? pitch * rows : mip.size;
    if (!size || size > 64 * 1024 * 1024) {
        return Fail(Errc::kUnsupported, "sampled texture mip exceeds the upload byte limit");
    }
    const auto address = pool->builder.storage + builder.offset + layer * layout->layer_stride + mip.offset;
    std::vector<std::byte> raw(static_cast<std::size_t>(size));
    if (!biwa_checked_read(&context, address, raw.data(), raw.size())) {
        return Failf(Errc::kIo, "cannot read sampled texture mip {} layer {} at guest address {:#x}", level, layer, address);
    }
    if (linear && pitch == row_bytes) return raw;
    std::vector<std::byte> bytes(static_cast<std::size_t>(row_bytes * rows));
    for (unsigned row = 0; row < rows; ++row) {
        if (linear) {
            std::memcpy(bytes.data() + row_bytes * row, raw.data() + pitch * row, row_bytes);
            continue;
        }
        for (std::uint64_t x = 0; x < row_bytes; x += element) {
            const auto offset = BlockLinearOffset(x, row, row_bytes, mip.gob_height);
            std::memcpy(bytes.data() + row_bytes * row + x, raw.data() + offset, element);
        }
    }
    return bytes;
}

Status NvnFrame::OpenRenderer() {
    if (!renderer_) {
        auto opened = VulkanFrame::Create(mode_, {}, FramePipeline::kProgrammable, 2, FrameColorFormat::kRgba8,
                                         dump_frames_);
        if (!opened) {
            return std::unexpected(std::move(opened).error());
        }
        renderer_.emplace(std::move(*opened));
        if (!cache_root_.empty()) renderer_->ConfigureCache(cache_root_);
    }
    return {};
}

Result<FrameCube> NvnFrame::ZeroCube() {
    // ID zero is reserved for the renderer. Guest texture IDs start at one.
    const FrameCube cube{0, {1, 1}, FrameColorFormat::kRgba8, FrameColorFormat::kRgba8,
        1, 6, 0, 1, 0, {7, 7, 7}, 0, 0, 0, 0, 0};
    if (!zero_cube_uploaded_) {
        constexpr std::array<Rgba8, 6> texels{};
        BIWA_RETURN_IF_ERROR(OpenRenderer());
        BIWA_RETURN_IF_ERROR(renderer_->UploadCube(cube.texture, cube.extent, cube.format, 1, 6, 0, 0, 6,
                                                   std::as_bytes(std::span(texels))));
        zero_cube_uploaded_ = true;
    }
    return cube;
}

template <bool flush>
BiwaNsoResult NvnFrame::CubeTexels(BiwaCpu& cpu, BiwaNsoContext& context, const Resource& resource) {
    constexpr auto name = flush ? "nvnTextureFlushTexels" : "nvnTextureWriteTexels";
    const auto builder = std::bit_cast<TextureBuilder>(resource.builder);
    const auto& texture = std::get<std::shared_ptr<Texture>>(resource.state);
    const auto* pool = FindObject(Object::kPool, builder.storage);
    auto view = TextureView::Defaults();
    if (cpu.x[1] && !ReadGuest(context, cpu.x[1], view)) {
        return MemoryFault(context, cpu.x[1]);
    }
    std::array<std::uint32_t, 6> region{};
    if (!ReadGuest(context, cpu.x[2], region)) {
        return MemoryFault(context, cpu.x[2]);
    }
    const auto [x, y, z, width, height, count] = region;
    const auto level = view.first_level;
    const auto first_face = std::uint64_t{view.first_layer} + z;
    const auto view_layers = (view.range_overrides & 2) ? view.layers : texture->layers;
    if (!pool || (pool->builder.flags & kCpuNoAccess) || !IsRgba8(builder.format) ||
        level >= texture->levels || (view.format && view.format != builder.format) ||
        x || y || width != std::max(1u, builder.width >> level) || height != width ||
        first_face >= texture->layers || !count || count > texture->layers - first_face ||
        z >= view_layers || count > view_layers - z || view.swizzle != TextureView::kIdentitySwizzle) {
        return Stop(name, "unsupported cube upload format or region, expected complete RGBA8 faces at one level");
    }
    const auto layout = GuestTextureLayout(builder, texture->packaged);
    if (!layout) {
        return Stop(name, "invalid cube texture storage");
    }
    const auto& mip = layout->mips[level];
    const auto linear_face_size = std::size_t{width} * height * sizeof(Rgba8);
    constexpr auto max_upload = 64 * 1024 * 1024;
    if (mip.size > max_upload || linear_face_size > max_upload / count) {
        return Stop(name, "cube transfer exceeds the supported upload size");
    }
    std::vector<std::byte> linear(linear_face_size * count);
    std::vector<std::byte> tiled(static_cast<std::size_t>(mip.size));
    if constexpr (!flush) {
        if (!biwa_checked_read(&context, cpu.x[3], linear.data(), linear.size())) {
            return MemoryFault(context, cpu.x[3]);
        }
    }
    const auto row_bytes = std::uint64_t{width} * sizeof(Rgba8);
    for (std::uint32_t layer = 0; layer < count; ++layer) {
        const auto address = pool->builder.storage + builder.offset + layout->layer_stride * (first_face + layer) + mip.offset;
        if (!biwa_checked_read(&context, address, tiled.data(), tiled.size())) {
            return MemoryFault(context, address);
        }
        for (std::uint64_t row = 0; row < height; ++row) {
            for (std::uint64_t column = 0; column < width; ++column) {
                const auto byte = column * sizeof(Rgba8);
                auto* ordered = linear.data() + ((layer * height + row) * width + column) * sizeof(Rgba8);
                auto* swizzled = tiled.data() + BlockLinearOffset(byte, row, row_bytes, mip.gob_height);
                std::memcpy(flush ? ordered : swizzled, flush ? swizzled : ordered, sizeof(Rgba8));
            }
        }
        if constexpr (!flush) {
            if (!biwa_checked_write(&context, address, tiled.data(), tiled.size())) {
                return MemoryFault(context, address);
            }
        }
    }
    if constexpr (flush) {
        auto status = OpenRenderer().and_then([&] {
            return renderer_->UploadCube(texture->id, texture->extent, ColorFormat(builder.format), texture->levels,
                                         texture->layers, level, first_face, count, linear);
        });
        if (!status) {
            failure_ = std::move(status.error()).WithContext(name);
            return BIWA_NSO_HOST_CALLBACK_FAILED;
        }
        texture->has_contents = true;
    }
    return BIWA_NSO_OK;
}

template <bool flush>
BiwaNsoResult NvnFrame::VolumeTexels(BiwaCpu& cpu, BiwaNsoContext& context) {
    constexpr auto name = flush ? "nvnTextureFlushTexels" : "nvnTextureWriteTexels";
    const auto* image = FindObject(Object::kTexture, cpu.x[0]);
    if (!image) {
        return Stop(name, "unknown texture");
    }
    const auto builder = std::bit_cast<TextureBuilder>(image->builder);
    if (builder.target == kTextureCube || builder.target == kTextureCubeArray) {
        return CubeTexels<flush>(cpu, context, *image);
    }
    const auto& texture = std::get<std::shared_ptr<Texture>>(image->state);
    const auto* pool = FindObject(Object::kPool, builder.storage);
    std::array<std::uint32_t, 6> region{};
    if (!ReadGuest(context, cpu.x[2], region)) {
        return MemoryFault(context, cpu.x[2]);
    }
    const std::array<std::uint32_t, 6> full{0, 0, 0, builder.width, builder.height, builder.depth};
    if (!pool || (pool->builder.flags & kCpuNoAccess) || builder.target != kTexture3D ||
        builder.format != kRgba8Format || builder.levels != 1 || builder.flags != kTextureImage ||
        texture->packaged.present || cpu.x[1] || region != full) {
        return Stop(name, std::format("unsupported view or region for target {:#x}, format {:#x}, flags {:#x}, "
                                      "region ({}, {}, {}) {} x {} x {}", builder.target, builder.format, builder.flags,
                                      region[0], region[1], region[2], region[3], region[4], region[5]));
    }
    const auto [width, height, depth] = std::array{builder.width, builder.height, builder.depth};
    const auto linear_size = std::uint64_t{width} * height * depth * sizeof(Rgba8);
    const auto layout = GuestTextureLayout(builder, {});
    constexpr auto max_upload = 64 * 1024 * 1024;
    if (!layout || layout->size > max_upload) {
        return Stop(name, "volume texel transfer exceeds the supported size");
    }
    const auto pool_address = pool->builder.storage + builder.offset;
    std::vector<std::byte> linear(static_cast<std::size_t>(linear_size));
    std::vector<std::byte> tiled(static_cast<std::size_t>(layout->size));
    if (!biwa_checked_read(&context, pool_address, tiled.data(), tiled.size())) {
        return MemoryFault(context, pool_address);
    }
    if constexpr (!flush) {
        if (!biwa_checked_read(&context, cpu.x[3], linear.data(), linear.size())) {
            return MemoryFault(context, cpu.x[3]);
        }
    }
    const std::size_t block_depth = std::min(VolumeBlockDepth(depth), std::bit_ceil(depth));
    const std::size_t block_bytes = 512 * block_depth;
    const auto columns = AlignUp(std::size_t{width} * sizeof(Rgba8), 64) / 64;
    const auto rows = AlignUp(height, 8) / 8;
    for (std::size_t slice = 0; slice < depth; ++slice) {
        for (std::size_t row = 0; row < height; ++row) {
            const auto block_row = ((slice / block_depth) * rows + row / 8) * columns * block_bytes;
            const auto gob_slice = (slice % block_depth) * 512;
            for (std::size_t column = 0; column < width; ++column) {
                const auto byte = column * sizeof(Rgba8);
                const auto in_gob = (byte % 64 / 32) * 256 + (row % 8 / 2) * 64 +
                                    (byte % 32 / 16) * 32 + (row % 2) * 16 + byte % 16;
                auto* ordered = linear.data() + ((slice * height + row) * width + column) * sizeof(Rgba8);
                auto* swizzled = tiled.data() + block_row + (byte / 64) * block_bytes + gob_slice + in_gob;
                std::memcpy(flush ? ordered : swizzled, flush ? swizzled : ordered, sizeof(Rgba8));
            }
        }
    }
    if constexpr (flush) {
        auto status = OpenRenderer().and_then([&] {
            return renderer_->UploadVolume(texture->id, texture->extent, depth, linear);
        });
        if (!status) {
            failure_ = std::move(status.error()).WithContext(name);
            return BIWA_NSO_HOST_CALLBACK_FAILED;
        }
        texture->has_contents = true;
    } else if (!biwa_checked_write(&context, pool_address, tiled.data(), tiled.size())) {
        return MemoryFault(context, pool_address);
    }
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::ClearTexture(BiwaCpu& cpu, BiwaNsoContext& context) {
    constexpr std::string_view name = "nvnCommandBufferClearTexture";
    auto* state = ActiveCommands(cpu.x[0]);
    const auto* image = FindObject(Object::kTexture, cpu.x[1]);
    if (!state || !image || image->builder.device != state->recording->device) {
        return Stop(name, "invalid texture or recording state");
    }
    auto view = TextureView::Defaults();
    if (cpu.x[2] && !ReadGuest(context, cpu.x[2], view)) {
        return MemoryFault(context, cpu.x[2]);
    }
    std::array<std::uint32_t, 6> region;
    if (!ReadGuest(context, cpu.x[3], region)) {
        return MemoryFault(context, cpu.x[3]);
    }
    const auto& texture = std::get<std::shared_ptr<Texture>>(image->state);
    const auto format = view.format ? view.format : texture->format;
    const std::array<std::uint32_t, 6> full{0, 0, 0, texture->extent.width, texture->extent.height, 1};
    if (std::bit_cast<TextureBuilder>(image->builder).target != kTexture2D ||
        !CompatibleColorView(texture->format, format) || region != full ||
        view.first_level || view.levels > 1 || view.first_layer || view.layers > 1 ||
        view.swizzle != TextureView::kIdentitySwizzle || view.depth_stencil_mode ||
        (view.target != TextureView::kInheritTarget && view.target != kTexture2D)) {
        return Stop(name, std::format("unsupported format {:#x}, view format {:#x}, "
                                     "region ({}, {}, {}) {} x {} x {} on a {} x {} texture",
                                     texture->format, format, region[0], region[1], region[2], region[3],
                                     region[4], region[5], texture->extent.width, texture->extent.height));
    }
    return RecordColorClear(context, *state->recording, texture, ColorFormat(format), cpu.x[4], W(cpu, 5), name);
}

template <bool row>
BiwaNsoResult NvnFrame::SetCopyStride(BiwaCpu& cpu, BiwaNsoContext&) {
    auto* commands = ActiveCommands(cpu.x[0]);
    if (!commands || cpu.x[1] > UINT32_MAX) {
        return Stop(row ? "nvnCommandBufferSetCopyRowStride" : "nvnCommandBufferSetCopyImageStride",
                    "expected a recording and a nonnegative 32-bit byte stride");
    }
    (row ? commands->copy_row_stride : commands->copy_image_stride) = cpu.x[1];
    return BIWA_NSO_OK;
}

template<bool upload>
BiwaNsoResult NvnFrame::CopyTextureBuffer(BiwaCpu& cpu, BiwaNsoContext& context) {
    constexpr std::string_view name = upload ? "nvnCommandBufferCopyBufferToTexture" : "nvnCommandBufferCopyTextureToBuffer";
    constexpr unsigned index = upload ? 2 : 1;
    auto* commands = ActiveCommands(cpu.x[0]);
    const auto* object = FindObject(Object::kTexture, cpu.x[index]);
    if (!commands || !object || object->builder.device != commands->recording->device || W(cpu, 5)) {
        return Stop(name, "invalid recording, texture, device or copy flags");
    }
    auto view = TextureView::Defaults();
    if (cpu.x[index + 1] && !ReadGuest(context, cpu.x[index + 1], view)) return MemoryFault(context, cpu.x[index + 1]);
    std::array<std::uint32_t, 6> region;
    if (!ReadGuest(context, cpu.x[index + 2], region)) return MemoryFault(context, cpu.x[index + 2]);
    const auto& texture = std::get<std::shared_ptr<Texture>>(object->state);
    const auto [x, y, z, width, height, depth] = region;
    if (texture->target != kTexture2D || (upload && texture->levels != 1) || !IsColorTarget(texture->format) ||
        (view.format && !CompatibleColorView(texture->format, view.format)) ||
        view.first_level || view.levels > 1 || view.first_layer || view.layers > 1 ||
        view.swizzle != TextureView::kIdentitySwizzle || view.depth_stencil_mode ||
        (view.target != TextureView::kInheritTarget && view.target != kTexture2D) ||
        z || depth != 1 || !width || !height || x >= texture->extent.width || width > texture->extent.width - x ||
        y >= texture->extent.height || height > texture->extent.height - y) {
        return Stop(name, std::format("unsupported texture transfer format {:#x}, target {}, mip {}/{}, layer {}, "
                                      "({}, {}, {}) {} x {} x {}", texture->format, texture->target, view.first_level, texture->levels,
                                      view.first_layer, x, y, z, width, height, depth));
    }
    const auto row_bytes = std::uint64_t{width} * TexelBytes(texture->format);
    const auto pitch = commands->copy_row_stride ? commands->copy_row_stride : row_bytes;
    if (pitch < row_bytes || pitch > UINT32_MAX) return Stop(name, "invalid row stride");
    const auto bytes = (height - 1) * pitch + row_bytes;
    if (commands->copy_image_stride && commands->copy_image_stride < bytes) {
        return Stop(name, "image stride is smaller than the copy region");
    }
    const auto address = cpu.x[upload ? 1 : 4];
    const auto pool = std::ranges::find_if(objects_, [&](const auto& item) {
        const auto& resource = item.second;
        const auto& builder = resource.builder;
        return resource.kind == Object::kPool && builder.device == commands->recording->device &&
               !(builder.flags & kGpuNoAccess) && address >= builder.storage &&
               address - builder.storage <= builder.byte_count_or_offset &&
               bytes <= builder.byte_count_or_offset - (address - builder.storage);
    });
    if (pool == objects_.end()) return Stop(name, "buffer is outside the device's GPU-accessible pools");
    FrameCopyRegion area{texture->id, texture->extent, ColorFormat(texture->format), x, y, {width, height}};
    commands->recording->commands.emplace_back(
        TextureTransfer{texture, area, pool->first, address, pitch, row_bytes, upload});
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::CopyTextureToTexture(BiwaCpu& cpu, BiwaNsoContext& context) {
    constexpr std::string_view name = "nvnCommandBufferCopyTextureToTexture";
    auto* commands = ActiveCommands(cpu.x[0]);
    const auto flags = W(cpu, 7);
    constexpr unsigned linear = 1, mirror_x = 4, mirror_y = 8;
    if (!commands) return Stop(name, "no active recording");
    if (flags & ~(linear | mirror_x | mirror_y))
        return Stop(name, std::format("unsupported 2D texture copy flags {:#x}", flags));
    if (cpu.x[1] == cpu.x[4]) return Stop(name, "aliased textures");
    // Explicit NVN copy mirroring affects only the specified subrectangle.
    // Presentation origin is independent of texture storage and copies.
    FrameCopy copy{.linear = (flags & linear) != 0,
                   .flip_x = (flags & mirror_x) != 0, .flip_y = (flags & mirror_y) != 0};
    std::array<std::shared_ptr<Texture>, 2> textures;
    std::array regions{&copy.source, &copy.destination};
    for (unsigned i = 0; i < regions.size(); ++i) {
        const auto b = 1 + 3 * i;
        const auto* object = FindObject(Object::kTexture, cpu.x[b]);
        if (!object || object->builder.device != commands->recording->device) {
            return Stop(name, "unknown texture or wrong device");
        }
        auto view = TextureView::Defaults();
        if (cpu.x[b + 1] && !ReadGuest(context, cpu.x[b + 1], view)) {
            return MemoryFault(context, cpu.x[b + 1]);
        }
        std::array<std::uint32_t, 6> region;
        if (!ReadGuest(context, cpu.x[b + 2], region)) {
            return MemoryFault(context, cpu.x[b + 2]);
        }
        const auto& texture = std::get<std::shared_ptr<Texture>>(object->state);
        const auto [x, y, z, width, height, depth] = region;
        const bool depth_stencil = texture->format == kDepth24Stencil8Format;
        if (std::bit_cast<TextureBuilder>(object->builder).target != kTexture2D ||
            (!depth_stencil && !IsColorTarget(texture->format)) || (view.format && view.format != texture->format) ||
            view.first_level || view.levels > 1 || view.first_layer || view.layers > 1 ||
            view.swizzle != TextureView::kIdentitySwizzle || view.depth_stencil_mode ||
            (view.target != TextureView::kInheritTarget && view.target != kTexture2D) || z || depth != 1 || !width || !height ||
            x > texture->extent.width || width > texture->extent.width - x ||
            y > texture->extent.height || height > texture->extent.height - y) {
            return Stop(name, std::format("unsupported {} view or region, format {:#x}, ({}, {}, {}) {} x {} x {}",
                                         i == 0 ? "source" : "destination", texture->format, x, y, z, width,
                                         height, depth));
        }
        textures[i] = texture;
        const auto color = depth_stencil ? std::nullopt : std::optional(ColorFormat(texture->format));
        *regions[i] = {texture->id, texture->extent, color, x, y, {width, height}};
    }
    if (copy.source.color_format.has_value() != copy.destination.color_format.has_value() ||
        (!copy.source.color_format && copy.linear)) {
        return Stop(name, "depth/stencil copies require matching formats and nearest filtering");
    }
    commands->recording->commands.emplace_back(CopyTextures{std::move(textures[0]), std::move(textures[1]), copy});
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::RecordColorClear(BiwaNsoContext& context, Recording& recording, std::shared_ptr<Texture> texture,
                                        FrameColorFormat format, std::uint64_t address, std::uint32_t mask,
                                        std::string_view operation) {
    if (mask & ~kRgbaMask) {
        return Stop(operation, "invalid color mask");
    }
    std::array<float, 4> values;
    static_assert(sizeof(values) == 16);
    if (!ReadGuest(context, address, values)) {
        return MemoryFault(context, address);
    }
    Clear command{.mask = mask};
    const bool unorm = format == FrameColorFormat::kRgba8 || format == FrameColorFormat::kRgba8Srgb ||
                       format == FrameColorFormat::kR8Unorm;
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (!std::isfinite(values[i])) {
            return Stop(operation, "non-finite RGBA component");
        }
        command.color[i] = unorm ? std::lround(std::clamp(values[i], 0.f, 1.f) * 255.f) / 255.f : values[i];
    }
    recording.commands.emplace_back(ClearTarget{std::move(texture), format, command});
    return BIWA_NSO_OK;
}

template <bool many>
BiwaNsoResult NvnFrame::BindVertexBuffer(BiwaCpu& cpu, BiwaNsoContext& context) {
    constexpr auto name = many ? "nvnCommandBufferBindVertexBuffers" : "nvnCommandBufferBindVertexBuffer";
    auto* state = ActiveCommands(cpu.x[0]);
    const auto first = W(cpu, 1);
    const auto count = many ? W(cpu, 2) : 1u;
    struct Range { std::uint64_t address, size; };
    std::array<Range, 16> ranges{};
    if (!state || first >= ranges.size() || count > ranges.size() - first) {
        return Stop(name, "invalid vertex stream range or recording state");
    }
    if constexpr (many) {
        if (count && !biwa_checked_read(&context, cpu.x[3], ranges.data(), count * sizeof(Range))) {
            return MemoryFault(context, cpu.x[3]);
        }
    } else {
        ranges[0] = {cpu.x[2], cpu.x[3]};
    }
    // Validate the entire batch before changing any binding.
    auto& recording = *state->recording;
    VertexRanges validated{};
    for (unsigned i = 0; i < count; ++i) {
        const auto [address, size] = ranges[i];
        if (!size) continue;
        const auto buffer = FindBuffer(recording.device, address, size);
        if (!address || !buffer) {
            return Stop(name, std::format("stream {} range {:#x}+{:#x} lies outside a live buffer",
                                          first + i, address, size));
        }
        validated[i] = {buffer, address, size};
    }
    for (unsigned i = 0; i < count; ++i) {
        recording.vertices[first + i] = validated[i];
        recording.vertex_writes[first + i] = true;
    }
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::BindUniformBuffer(BiwaCpu& cpu, BiwaNsoContext&) {
    constexpr auto name = "nvnCommandBufferBindUniformBuffer";
    auto* state = ActiveCommands(cpu.x[0]);
    const auto stage = W(cpu, 1);
    const auto slot = W(cpu, 2);
    const auto address = cpu.x[3];
    const auto size = cpu.x[4];
    if (!state || stage >= kNvnShaderStages || slot >= kMaxwellUniformSlots || size > kMaxwellUniformBytes) {
        return Stop(name, "invalid shader stage, slot, size, or recording state");
    }
    auto& range = state->recording->uniforms[stage][slot];
    if (size == 0) {
        range = UniformRange{.written = true};
        return BIWA_NSO_OK;
    }
    const auto buffer = FindBuffer(state->recording->device, address, size);
    if (!buffer || address % kUniformBufferAlignment) {
        return Stop(name, "uniform range is unaligned or lies outside a live buffer");
    }
    range = UniformRange{buffer, address, static_cast<std::uint32_t>(size), true};
    return BIWA_NSO_OK;
}

template <bool array>
BiwaNsoResult NvnFrame::SetViewport(BiwaCpu& cpu, BiwaNsoContext& context) {
    constexpr auto name = array ? "nvnCommandBufferSetViewports" : "nvnCommandBufferSetViewport";
    auto* state = ActiveCommands(cpu.x[0]);
    if (!state || (array && (W(cpu, 1) != 0 || W(cpu, 2) != 1))) {
        return Stop(name, "expected viewport zero during recording");
    }
    FrameViewport viewport{};
    if constexpr (array) {
        static_assert(sizeof(FrameViewport) == 16);
        if (!ReadGuest(context, cpu.x[3], viewport)) {
            return MemoryFault(context, cpu.x[3]);
        }
    } else {
        viewport = {static_cast<float>(std::bit_cast<std::int32_t>(W(cpu, 1))),
                    static_cast<float>(std::bit_cast<std::int32_t>(W(cpu, 2))),
                    static_cast<float>(std::bit_cast<std::int32_t>(W(cpu, 3))),
                    static_cast<float>(std::bit_cast<std::int32_t>(W(cpu, 4)))};
    }
    if (!std::isfinite(viewport.x) || !std::isfinite(viewport.y) ||
        !std::isfinite(viewport.width) || !std::isfinite(viewport.height) ||
        viewport.width < 0.f || viewport.height < 0.f) {
        return Stop(name, "invalid viewport");
    }
    state->recording->viewport = viewport;
    return BIWA_NSO_OK;
}

template <bool array>
BiwaNsoResult NvnFrame::SetScissor(BiwaCpu& cpu, BiwaNsoContext& context) {
    constexpr auto name = array ? "nvnCommandBufferSetScissors" : "nvnCommandBufferSetScissor";
    auto* state = ActiveCommands(cpu.x[0]);
    if (!state || (array && (W(cpu, 1) != 0 || W(cpu, 2) != 1))) {
        return Stop(name, "expected scissor zero during recording");
    }
    FrameRect scissor{};
    if constexpr (array) {
        static_assert(sizeof(FrameRect) == 16);
        if (!ReadGuest(context, cpu.x[3], scissor)) {
            return MemoryFault(context, cpu.x[3]);
        }
    } else {
        scissor = {std::bit_cast<std::int32_t>(W(cpu, 1)), std::bit_cast<std::int32_t>(W(cpu, 2)),
                   W(cpu, 3), W(cpu, 4)};
    }
    if (scissor.width > INT32_MAX || scissor.height > INT32_MAX) {
        return Stop(name, "invalid scissor extent");
    }
    state->recording->scissor = scissor;
    return BIWA_NSO_OK;
}

template <bool array>
BiwaNsoResult NvnFrame::SetDepthRange(BiwaCpu& cpu, BiwaNsoContext& context) {
    constexpr auto name = array ? "nvnCommandBufferSetDepthRanges" : "nvnCommandBufferSetDepthRange";
    auto* state = ActiveCommands(cpu.x[0]);
    if (!state || (array && (W(cpu, 1) != 0 || W(cpu, 2) != 1))) {
        return Stop(name, "expected depth range zero during recording");
    }
    std::array<float, 2> range;
    if constexpr (array) {
        if (!ReadGuest(context, cpu.x[3], range)) {
            return MemoryFault(context, cpu.x[3]);
        }
    } else {
        std::memcpy(&range[0], cpu.v[0], sizeof(float));
        std::memcpy(&range[1], cpu.v[1], sizeof(float));
    }
    if (!std::ranges::all_of(range, [](float value) { return value >= 0.f && value <= 1.f; })) {
        return Stop(name, "expected depth endpoints in [0, 1]");
    }
    state->depth_range = range;
    return BIWA_NSO_OK;
}

template <std::uint32_t FrameStencilValues::*field>
BiwaNsoResult NvnFrame::SetStencilValue(BiwaCpu& cpu, BiwaNsoContext&) {
    auto* state = ActiveCommands(cpu.x[0]);
    const auto faces = W(cpu, 1);
    if (!state || faces > 3) {
        return Stop("NVN stencil values", "invalid face mask or recording state");
    }
    for (std::size_t face = 0; face < state->stencil_values.size(); ++face) {
        if (faces & (1u << face)) {
            state->stencil_values[face].*field = W(cpu, 2) & 0xff;
        }
    }
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::SetDepthBounds(BiwaCpu& cpu, BiwaNsoContext&) {
    if (!ActiveCommands(cpu.x[0]) || W(cpu, 1) != 0) {
        return Stop("nvnCommandBufferSetDepthBounds", "expected disabled depth bounds during recording");
    }
    // Depth bounds testing is disabled in the Vulkan pipeline.
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::SetPolygonOffsetClamp(BiwaCpu& cpu, BiwaNsoContext&) {
    auto* state = ActiveCommands(cpu.x[0]);
    if (!state) {
        return Stop("nvnCommandBufferSetPolygonOffsetClamp", "expected an active recording");
    }
    std::array<float, 3> offset;
    for (std::size_t i = 0; i < offset.size(); ++i) {
        std::memcpy(&offset[i], cpu.v[i], sizeof(float));
    }
    if (!std::ranges::all_of(offset, [](float value) { return std::isfinite(value); })) {
        return Stop("nvnCommandBufferSetPolygonOffsetClamp", "non-finite depth bias");
    }
    state->polygon_offset = {offset[0], offset[1], offset[2]};
    return BIWA_NSO_OK;
}

template <bool NvnFrame::CommandBuffer::*field>
BiwaNsoResult NvnFrame::SetRasterControl(BiwaCpu& cpu, BiwaNsoContext&) {
    auto* state = ActiveCommands(cpu.x[0]);
    if (!state) {
        return Stop("NVN raster control", "expected an active recording");
    }
    if constexpr (field == &CommandBuffer::sample_enabled) {
        state->*field = (W(cpu, 1) & 1) != 0;  // Only 1x raster samples are supported.
    } else {
        state->*field = (W(cpu, 1) & 0xff) != 0;
    }
    return BIWA_NSO_OK;
}

template <NvnFrame::DrawKind kind>
BiwaNsoResult NvnFrame::RecordDraw(BiwaCpu& cpu, BiwaNsoContext&) {
    constexpr bool indirect = kind == DrawKind::kElementsIndirect;
    constexpr bool indexed = indirect || kind == DrawKind::kElementsBaseVertex || kind == DrawKind::kElementsInstanced;
    constexpr bool instanced = kind == DrawKind::kArraysInstanced || kind == DrawKind::kElementsInstanced;
    constexpr auto name = indirect ? "nvnCommandBufferDrawElementsIndirect" : indexed
        ? (instanced ? "nvnCommandBufferDrawElementsInstanced" : "nvnCommandBufferDrawElementsBaseVertex")
        : (instanced ? "nvnCommandBufferDrawArraysInstanced" : "nvnCommandBufferDrawArrays");
    auto* state = ActiveCommands(cpu.x[0]);
    const auto primitive = W(cpu, 1);
    const auto first = indexed ? 0u : W(cpu, 2);
    // Indirect draws supply the index address followed by a GPU argument address.
    // Validate the bindings now, then read the five argument words at submission.
    const auto count = indirect ? 0u : W(cpu, 3);
    // Indexed draws place the index address and signed vertex bias before the instance range.
    constexpr unsigned instance_arg = indexed ? 6 : 4;
    const auto base_instance = instanced ? W(cpu, instance_arg) : 0;
    const auto instance_count = instanced ? W(cpu, instance_arg + 1) : 1;
    if (!state ||
        primitive < kTriangles || primitive > kTriangleFan ||
        first > INT32_MAX || count > INT32_MAX || (primitive == kTriangles && count % 3 != 0) ||
        base_instance > INT32_MAX || instance_count > INT32_MAX) {
        return Stop(name, std::format("invalid draw (color {}, depth {}, vertex buffer {}, primitive {:#x}, "
                                      "first {}, count {}, base instance {}, instances {})",
                                      state && state->recording->targets.texture, state && state->recording->targets.depth_texture,
                                      state && state->recording->vertices[0].buffer,
                                      primitive, first, count, base_instance, instance_count));
    }
    if (!indirect && (count == 0 || instance_count == 0)) {
        return BIWA_NSO_OK;
    }
    auto& recording = *state->recording;
    FrameDraw draw{.vertex_count = count, .first_vertex = first,
                   .base_instance = base_instance, .instance_count = instance_count};
    const auto& device = objects_.at(recording.device);
    draw.zero_to_one_depth = std::get<Device>(device.state).zero_to_one_depth;
    const auto& polygon = state->polygon;
    const auto& depth_stencil = state->depth_stencil;
    const auto& multisample = state->multisample;
    if (!state->color.alpha_test || state->color.alpha_test > 8) return Stop(name, "invalid alpha test");
    draw.alpha_test = state->color.alpha_test;
    draw.alpha_ref = state->alpha_ref;
    if (polygon.mode != 2 || polygon.cull_face > 3 || polygon.front_face > 1 || (polygon.offset_enables & ~7u) ||
        state->color.logic_op != 3 || multisample.samples > 1 ||
        multisample.raster_samples > 1 || (multisample.enables & ~1u)) {
        return Stop(name, "unsupported polygon, color, or multisample state");
    }
    // Attachment-dependent tests are resolved after CallCommands inheritance.
    draw.raster = {.viewport = recording.viewport, .scissor = recording.scissor, .depth_range = state->depth_range,
                   .cull_face = polygon.cull_face,
                   .counter_clockwise = polygon.front_face == 1, .primitive = static_cast<std::uint8_t>(primitive),
                   .depth_clamp = state->depth_clamp, .rasterizer_discard = state->rasterizer_discard,
                   .sample_enabled = state->sample_enabled, .depth_test = depth_stencil.depth_test != 0,
                   .depth_write = depth_stencil.depth_write != 0, .depth_compare = depth_stencil.depth_func,
                   .stencil_test = depth_stencil.stencil_test != 0,
                   .stencil = depth_stencil.stencil, .stencil_values = state->stencil_values};
    if (polygon.offset_enables & 4u) {  // Fill mode.
        draw.raster.depth_bias = state->polygon_offset;
    }
    draw.blend_constants = state->blend_constants;
    for (unsigned slot = 0; slot < (recording.targets.second_texture || !recording.targets.written ? 2u : 1u); ++slot) {
        auto& color = slot ? draw.second_color : draw.color;
        color.write_mask = (state->channels.rgba >> (slot * 4)) & kRgbaMask;
        color.blend_enable = (state->color.blend_enable & (1u << slot)) != 0;
        if (!color.blend_enable) continue;
        const auto& blend = state->blends[slot];
        color.factors = {blend.src_color, blend.dst_color, blend.src_alpha, blend.dst_alpha};
        color.equations = {blend.color_op, blend.alpha_op};
        if (!std::ranges::all_of(color.factors, IsSupportedBlendFactor) ||
            !std::ranges::all_of(color.equations, [](auto op) { return op >= 1 && op <= 5; })) {
            return Stop(name, "unsupported blend factor or equation");
        }
    }
    // An unwritten Vulkan fragment output is undefined. Preserve slot one
    // when a single-output program runs with both attachments still bound.
    if (!recording.shaders[1] || recording.shaders[1]->code_size <= 0x48 ||
        recording.shaders[1]->image[0x48] != std::byte{0xff}) {
        draw.second_color = {.write_mask = 0};
    }
    if (recording.shaders[0] || recording.shaders[1]) {
        if (!recording.shaders[0] || !recording.shaders[1]) {
            return Stop(name, "expected a vertex/fragment pair");
        }
        for (unsigned i = 0; i < recording.attribs.size(); ++i) {
            const auto a = recording.attribs[i];
            if (!a.format) continue;
            const VertexAttribute attribute{a.format, a.stream, a.offset};
            const auto alignment = attribute.Alignment();
            if (!alignment || a.stream >= recording.streams.size()) {
                return Stop(name, std::format("unsupported vertex location {} format {:#x} stream {}",
                                              i, a.format, a.stream));
            }
            const auto stream = recording.streams[a.stream];
            auto& binding = draw.layout.bindings[a.stream];
            const auto end = a.offset + attribute.Bytes();
            if (stream.divisor > 1 || stream.stride > 2048 || stream.stride % alignment ||
                (recording.vertices[a.stream].address + a.offset) % alignment || a.offset % alignment) {
                return Stop(name, std::format("invalid vertex location {} stream {} stride {} offset {} divisor {}",
                                              i, a.stream, stream.stride, a.offset, stream.divisor));
            }
            draw.layout.attributes[i] = attribute;
            binding = {stream.stride, stream.divisor, std::max(binding.end, end)};
        }
    } else if (pipeline_ == FramePipeline::kPositionColor) {
        draw.layout.bindings[0] = {sizeof(DrawVertex), 0, sizeof(DrawVertex)};
    } else {
        return Stop(name, "no graphics program is bound");
    }
    VertexRanges vertices{};
    for (unsigned i = 0; i < vertices.size(); ++i) {
        const auto& binding = draw.layout.bindings[i];
        if (!binding.end) continue;
        const auto& range = recording.vertices[i];
        const auto offset = binding.divisor ? 0 : std::uint64_t{first} * binding.stride;
        const auto size = binding.Size(indexed ? 1 : count, base_instance, instance_count);
        if (!range.buffer || offset > range.size || size > range.size - offset || range.address % 4) {
            return Stop(name, std::format("vertex stream {} needs {} bytes at offset {}, bound {:#x}+{:#x}",
                                          i, size, offset, range.address, range.size));
        }
        vertices[i] = {range.buffer, range.address + offset, range.size - offset};
    }
    std::optional<IndexRange> indices;
    if constexpr (indexed) {
        const auto type = W(cpu, 2);
        const auto address = cpu.x[indirect ? 3 : 4];
        if (type != 1 && type != 2) {
            return Stop(name, std::format("unsupported index type {:#x}", type));
        }
        const std::uint8_t index_size = type == 1 ? 2 : 4;
        const auto buffer = FindBuffer(recording.device, address, std::uint64_t{count} * index_size);
        if (!buffer || address % index_size) {
            return Stop(name, "invalid index buffer range");
        }
        indices = IndexRange{buffer, address, count, std::bit_cast<std::int32_t>(W(cpu, 5)), index_size};
        if constexpr (indirect) {
            indices->argument_address = cpu.x[4];
            indices->argument_buffer = FindBuffer(recording.device, cpu.x[4], sizeof(IndexedArguments));
            if (!indices->argument_buffer || cpu.x[4] % 4) return Stop(name, "invalid indirect argument range");
        }
    }
    std::array<std::vector<SampledBinding>, 2> sampled;
    const auto* texture_pool = FindObject(Object::kTexturePool, state->texture_pool);
    const auto* sampler_pool = FindObject(Object::kSamplerPool, state->sampler_pool);
    for (unsigned stage = 0; stage < sampled.size(); ++stage) {
        const auto& handles = state->sampled_textures[stage];
        for (unsigned slot = 0; slot < handles.size(); ++slot) {
            if (handles[slot]) {
                auto& binding = sampled[stage].emplace_back(SampledBinding{slot, *handles[slot]});
                ResolveSampled(binding, texture_pool, sampler_pool);
            }
        }
    }
    recording.commands.emplace_back(DrawRange{
        recording.attrib_bind, recording.targets, vertices, indices, std::move(draw), recording.shaders,
        {recording.uniforms[0], recording.uniforms[1]}, std::move(sampled),
    });
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::UpdateUniformBuffer(BiwaCpu& cpu, BiwaNsoContext& context) {
    auto* state = ActiveCommands(cpu.x[0]);
    const auto address = cpu.x[1];
    const auto size = cpu.x[2];
    const auto offset = cpu.x[3];
    const auto length = cpu.x[4];
    if (!state || offset > INT64_MAX || offset > size || length > size - offset) {
        return Stop("nvnCommandBufferUpdateUniformBuffer", "invalid recording, offset, or size");
    }
    const auto buffer = FindBuffer(state->recording->device, address, size);
    if (!buffer) {
        return Stop("nvnCommandBufferUpdateUniformBuffer", "uniform range lies outside a live buffer");
    }
    if (length == 0) {
        return BIWA_NSO_OK;
    }
    if (!Probe(context, cpu.x[5], length, false)) {
        return MemoryFault(context, cpu.x[5]);
    }
    UniformUpdate update{buffer, address + offset, std::vector<std::byte>(length)};
    if (!biwa_checked_read(&context, cpu.x[5], update.data.data(), update.data.size())) {
        return MemoryFault(context, cpu.x[5]);
    }
    state->recording->commands.emplace_back(std::move(update));
    return BIWA_NSO_OK;
}

void NvnFrame::Clear::Apply(FrameClearColor& destination) const {
    for (std::size_t i = 0; i < color.size(); ++i) {
        if (mask & (1u << i)) {
            destination[i] = color[i];
        }
    }
}

BiwaNsoResult NvnFrame::EndRecording(BiwaCpu& cpu, BiwaNsoContext&) {
    auto* state = ActiveCommands(cpu.x[0]);
    if (!state || next_handle_ == 0) {
        return Stop("nvnCommandBufferEndRecording", "command buffer or handle unavailable");
    }
    recordings_.emplace(next_handle_, std::move(*state->recording));
    cpu.x[0] = next_handle_++;
    *state = CommandBuffer{.memory_callback = state->memory_callback, .memory_callback_data = state->memory_callback_data};
    CollectRetiredTextures();
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::ReadHandles(BiwaNsoContext& context, std::uint64_t device, std::uint64_t address,
                                    std::uint32_t count, std::vector<const Recording*>& out) {
    if (count > INT32_MAX) {
        return Stop("NVN command handles", "invalid count");
    }
    if (count == 0) {
        return BIWA_NSO_OK;
    }
    const auto bytes = std::size_t{count} * sizeof(std::uint64_t);
    if (!Probe(context, address, bytes, false)) {
        return MemoryFault(context, address);
    }
    std::vector<std::uint64_t> handles(count);
    if (!biwa_checked_read(&context, address, handles.data(), bytes)) {
        return MemoryFault(context, address);
    }
    for (const auto handle : handles) {
        const auto command = recordings_.find(handle);
        if (command == recordings_.end() || command->second.device != device) {
            return Stop("NVN command handles", "unknown handle or command from another device");
        }
        out.push_back(&command->second);
    }
    return BIWA_NSO_OK;
}

void NvnFrame::Recording::ApplyBindings(const Recording& source) {
    if (source.targets.written) targets = source.targets;
    if (source.viewport) viewport = source.viewport;
    if (source.scissor) scissor = source.scissor;
    for (unsigned i = 0; i < vertices.size(); ++i) {
        if (source.vertex_writes[i]) {
            vertices[i] = source.vertices[i];
            vertex_writes[i] = true;
        }
    }
    if (source.attrib_bind.serial) {
        attribs = source.attribs;
        attrib_bind = source.attrib_bind;
    }
    if (source.has_streams) {
        streams = source.streams;
        has_streams = true;
    }
    for (std::size_t i = 0; i < shaders.size(); ++i) {
        if (source.shader_writes[i]) {
            shaders[i] = source.shaders[i];
            shader_writes[i] = true;
        }
    }
    source.ApplyUniforms(uniforms);
}

void NvnFrame::Recording::ApplyUniforms(UniformBindings& target) const {
    for (std::size_t stage = 0; stage < uniforms.size(); ++stage) {
        for (std::size_t slot = 0; slot < uniforms[stage].size(); ++slot) {
            const auto& range = uniforms[stage][slot];
            if (range.written) target[stage][slot] = range;
        }
    }
}

void NvnFrame::InheritUniforms(StageUniforms& local, const StageUniforms& inherited) {
    for (std::size_t slot = 0; slot < local.size(); ++slot) {
        if (!local[slot].written) local[slot] = inherited[slot];
    }
}

BiwaNsoResult NvnFrame::CallCommands(BiwaCpu& cpu, BiwaNsoContext& context) {
    auto* state = ActiveCommands(cpu.x[0]);
    if (!state) {
        return Stop("nvnCommandBufferCallCommands", "command buffer is not recording");
    }
    std::vector<const Recording*> calls;
    const auto result = ReadHandles(context, state->recording->device, cpu.x[2], W(cpu, 1), calls);
    if (result != BIWA_NSO_OK) {
        return result;
    }
    std::vector<Command> captured;
    for (const auto* call : calls) {
        // Fill only untouched slots in this invocation's snapshots. The
        // callee's final writes take effect in the caller after these draws.
        const auto first = captured.size();
        captured.insert(captured.end(), call->commands.begin(), call->commands.end());
        const auto& parent = state->recording->uniforms;
        for (auto& command : std::span(captured).subspan(first)) {
            if (auto* draw = std::get_if<DrawRange>(&command)) {
                if (!draw->targets.written && state->recording->targets.written) {
                    draw->targets = state->recording->targets;
                    draw->inherited_targets = true;
                }
                auto& raster = draw->draw.raster;
                if (!raster.viewport) raster.viewport = state->recording->viewport;
                if (!raster.scissor) raster.scissor = state->recording->scissor;
                for (std::size_t i = 0; i < draw->uniforms.size(); ++i) InheritUniforms(draw->uniforms[i], parent[i]);
            } else if (auto* dispatch = std::get_if<DispatchRange>(&command)) {
                InheritUniforms(dispatch->uniforms, parent[kNvnComputeStage]);
            }
        }
        state->recording->ApplyBindings(*call);
        if (context.trace_nvn && context.trace_nvn_calls && call->attrib_bind.serial) {
            const auto message = std::format("Biwa vertex call cmd={:#x} inherited bind {}",
                                             cpu.x[0], call->attrib_bind.serial);
            context.trace_nvn(&cpu, &context, message.c_str(), nullptr, false);
        }
    }
    auto& commands = state->recording->commands;
    commands.insert(commands.end(), std::make_move_iterator(captured.begin()), std::make_move_iterator(captured.end()));
    return BIWA_NSO_OK;
}

BiwaNsoResult NvnFrame::SubmitCommands(BiwaCpu& cpu, BiwaNsoContext& context) {
    const auto* queue = FindObject(Object::kQueue, cpu.x[0]);
    if (!queue) {
        return Stop("nvnQueueSubmitCommands", "unknown queue");
    }
    std::vector<const Recording*> batch;
    const auto result = ReadHandles(context, queue->builder.device, cpu.x[2], W(cpu, 1), batch);
    if (result != BIWA_NSO_OK) {
        return result;
    }
    // Validate the complete batch and snapshot guest buffers before executing GPU work.
    std::map<Texture*, std::optional<KnownClear>> staged;
    std::set<Texture*> sampled_linear;
    std::vector<FrameCommand> work;
    std::vector<std::byte> vertices;
    std::vector<FrameDraw> draws;
    struct PendingWrite {
        std::uint64_t address;
        std::span<const std::byte> data;
    };
    std::vector<PendingWrite> updates;
    std::deque<CounterData> timestamps;
    struct AddressRange { std::uint64_t address; std::uint64_t size; };
    std::vector<AddressRange> storage_bound, storage_dirty;
    const auto overlaps = [](const auto& ranges, std::uint64_t address, std::uint64_t bytes) {
        return bytes && std::ranges::any_of(ranges, [&](const AddressRange& range) {
            return Overlaps(address, bytes, range.address, range.size);
        });
    };
    std::string target_notes;
    const auto submit = [&]() -> BiwaNsoResult {
        std::vector<FrameBufferData> writes;
        if (!work.empty()) {
            auto submitted = OpenRenderer().and_then([&] { return renderer_->SubmitCommands(work, vertices, draws, &writes); });
            if (!submitted) {
                failure_ = std::move(submitted).error();
                return BIWA_NSO_HOST_CALLBACK_FAILED;
            }
        }
        if (!target_notes.empty()) {
            *stats_output_ << target_notes << std::flush;
            target_notes.clear();
        }
        for (const auto& update : updates) {
            if (!biwa_checked_write(&context, update.address, update.data.data(), update.data.size())) {
                return MemoryFault(context, update.address);
            }
        }
        for (const auto& write : writes) {
            if (!biwa_checked_write(&context, write.address, write.bytes.data(), write.bytes.size())) {
                return MemoryFault(context, write.address);
            }
        }
        for (auto& [texture, color] : staged) {
            texture->uniform_color = color;
            texture->has_contents = true;
        }
        work.clear();
        vertices.clear();
        draws.clear();
        updates.clear();
        timestamps.clear();
        staged.clear();
        sampled_linear.clear();
        storage_bound.clear();
        storage_dirty.clear();
        return BIWA_NSO_OK;
    };
    const auto edit = [&](Texture& texture, FrameColorFormat view) -> std::optional<KnownClear>& {
        const auto [it, inserted] = staged.try_emplace(&texture, texture.uniform_color);
        if (inserted && !texture.has_contents) {
            it->second = KnownClear{{}, view};
        }
        return it->second;
    };
    const auto start_pass = [&](const Texture& texture, FrameColorFormat view,
                                std::optional<FrameClearColor> clear) -> FramePass& {
        return std::get<FramePass>(work.emplace_back(FramePass{texture.id, texture.extent, ColorFormat(texture.format),
                                                               view, clear, draws.size(), 0}));
    };
    const auto last_pass = [&]() { return work.empty() ? nullptr : std::get_if<FramePass>(&work.back()); };
    const auto snapshot = [&](std::uint64_t address, std::span<std::byte> output) {
        if (!biwa_checked_read(&context, address, output.data(), output.size())) {
            return false;
        }
        for (const auto& update : updates) {
            if (Overlaps(address, output.size(), update.address, update.data.size())) {
                const auto begin = std::max(address, update.address);
                const auto end = std::min(address + output.size(), update.address + update.data.size());
                std::memcpy(output.data() + (begin - address), update.data.data() + (begin - update.address),
                            end - begin);
            }
        }
        return true;
    };
    // Graphics handles are indices, not snapshots of the descriptor pair.
    // Resolve inherited handles against the pools current at the draw.
    auto& bindings = *std::get<std::shared_ptr<QueueBindings>>(queue->state);
    const Resource* texture_pool = FindObject(Object::kTexturePool, bindings.texture_pool);
    const Resource* sampler_pool = FindObject(Object::kSamplerPool, bindings.sampler_pool);
    std::array<CommandBuffer::TextureHandles, kNvnShaderStages> texture_handles{};
    std::ranges::copy(bindings.graphics_textures, texture_handles.begin());
    auto storage = bindings.storage;
    auto inherited = bindings.uniforms;
    RenderTargets batch_targets;
    std::optional<FrameViewport> batch_viewport;
    std::optional<FrameRect> batch_scissor;
    auto texture_address = bindings.texture_pool;
    auto sampler_address = bindings.sampler_pool;
    for (const auto* list : batch) {
        for (const auto& command : list->commands) {
            // A called recording inherits the pools installed by preceding GPU
            // commands, even when it was recorded without either pool.
            if (const auto* binding = std::get_if<DescriptorPoolBind>(&command)) {
                auto& pool = binding->kind == Object::kTexturePool ? texture_pool : sampler_pool;
                pool = FindObject(binding->kind, binding->address);
                auto& address = binding->kind == Object::kTexturePool ? texture_address : sampler_address;
                address = binding->address;
                continue;
            }
            if (const auto* bind = std::get_if<StorageBind>(&command)) {
                storage[bind->stage][bind->slot] = bind->range;
                continue;
            }
            if (const auto* bind = std::get_if<TextureBind>(&command)) {
                std::ranges::copy(bind->handles, texture_handles[bind->stage].begin() + bind->first);
                continue;
            }
            if (const auto* update = std::get_if<UniformUpdate>(&command)) {
                if (!Probe(context, update->address, update->data.size(), true)) {
                    return MemoryFault(context, update->address);
                }
                if (overlaps(storage_bound, update->address, update->data.size())) {
                    if (auto done = submit(); done != BIWA_NSO_OK) {
                        return done;
                    }
                }
                updates.push_back({update->address, update->data});
            } else if (const auto* report = std::get_if<TimestampReport>(&command)) {
                if (!Probe(context, report->address, sizeof(CounterData), true)) {
                    return MemoryFault(context, report->address);
                }
                if (overlaps(storage_bound, report->address, sizeof(CounterData))) {
                    if (auto done = submit(); done != BIWA_NSO_OK) {
                        return done;
                    }
                }
                // Map the guest's 19.2 MHz clock to the NVN counter's 614.4 MHz tick units.
                timestamps.push_back({0, context.read_counter(context.state) * 32});
                updates.push_back({report->address, std::as_bytes(std::span(timestamps.back()))});
            } else if (std::holds_alternative<FrameBarrier>(command)) {
                if (!work.empty() && !std::holds_alternative<FrameBarrier>(work.back())) {
                    work.emplace_back(FrameBarrier{});
                }
            } else if (const auto* transfer = std::get_if<TextureTransfer>(&command)) {
                if (!transfer->upload && !transfer->texture->has_contents && !staged.contains(transfer->texture.get())) {
                    return Stop("nvnQueueSubmitCommands", "texture readback source has no rendered contents");
                }
                const auto rows = transfer->region.size.height;
                const auto bytes = (rows - 1) * transfer->pitch + transfer->row_bytes;
                if (!Probe(context, transfer->address, bytes, !transfer->upload)) {
                    return MemoryFault(context, transfer->address);
                }
                // Make earlier GPU writes and buffer updates visible before reading either source.
                if (auto done = submit(); done != BIWA_NSO_OK) return done;
                if (transfer->upload) {
                    std::vector<std::byte> data(rows * transfer->row_bytes);
                    for (unsigned row = 0; row < rows; ++row) {
                        const auto address = transfer->address + row * transfer->pitch;
                        if (!biwa_checked_read(&context, address, data.data() + row * transfer->row_bytes,
                                               transfer->row_bytes)) {
                            return MemoryFault(context, address);
                        }
                    }
                    auto uploaded = OpenRenderer().and_then([&] {
                        return renderer_->UploadTexture(transfer->region, data);
                    });
                    if (!uploaded) {
                        failure_ = std::move(uploaded.error()).WithContext("nvnCommandBufferCopyBufferToTexture");
                        return BIWA_NSO_HOST_CALLBACK_FAILED;
                    }
                    transfer->texture->has_contents = true;
                    transfer->texture->uniform_color.reset();
                    continue;
                }
                auto data = renderer_->ReadTexture(transfer->region);
                if (!data) {
                    failure_ = std::move(data.error()).WithContext("nvnCommandBufferCopyTextureToBuffer");
                    return BIWA_NSO_HOST_CALLBACK_FAILED;
                }
                if (data->size() != rows * transfer->row_bytes) {
                    return Stop("nvnQueueSubmitCommands", "unexpected texture readback size");
                }
                for (unsigned row = 0; row < rows; ++row) {
                    const auto address = transfer->address + row * transfer->pitch;
                    if (!biwa_checked_write(&context, address, data->data() + row * transfer->row_bytes, transfer->row_bytes)) {
                        return MemoryFault(context, address);
                    }
                }
            } else if (const auto* copy = std::get_if<CopyTextures>(&command)) {
                if (const auto color = copy->copy.destination.color_format) {
                    if (!copy->source->has_contents && !staged.contains(copy->source.get())) {
                        return Stop("nvnQueueSubmitCommands", "texture copy source has no rendered contents");
                    }
                    edit(*copy->destination, *color).reset();
                }
                work.emplace_back(copy->copy);
            } else if (const auto* clear_depth = std::get_if<ClearDepthTarget>(&command)) {
                work.emplace_back(clear_depth->clear);
            } else if (const auto* recorded = std::get_if<DispatchRange>(&command)) {
                // Preserve descriptors captured locally, resolving missing inherited
                // bindings against the pools active at this invocation only.
                auto resolved = *recorded;
                InheritUniforms(resolved.uniforms, inherited[kNvnComputeStage]);
                for (unsigned slot = 0; slot < kMaxwellSampledSlots; ++slot) {
                    const auto handle = texture_handles[kNvnComputeStage][slot];
                    if (handle != resolved.texture_handles[slot]) {
                        resolved.texture_handles[slot] = handle;
                        resolved.cubes[slot].reset();
                        resolved.depth_samples[slot].reset();
                        resolved.volumes[slot].reset();
                        std::erase_if(resolved.color_samples, [slot](const auto& sample) { return sample.slot == slot; });
                    }
                }
                ResolveCompute(resolved, texture_pool, sampler_pool);
                const auto* dispatch = &resolved;
                std::array<MaxwellImageFormat, kMaxwellImageSlots> formats;
                std::ranges::transform(dispatch->images, formats.begin(), &ComputeImage::format);
                auto shader = CachedShader(*dispatch->shader, formats);
                if (!shader) {
                    const auto& source = *dispatch->shader;
                    const auto hash = Sha256Of(std::span(source.image).first(source.code_size));
                    auto detail = std::format("nvnQueueSubmitCommands (compute code {:#x} bytes, SHA-256 ", source.code_size);
                    for (auto byte : std::span(hash).first<8>()) detail += std::format("{:02x}", byte);
                    const auto& size = source.compute->local_size;
                    detail += std::format(", local {}x{}x{}, shared {} bytes)", size[0], size[1], size[2],
                                          source.compute->shared_bytes);
                    failure_ = std::move(shader.error()).WithContext(detail);
                    return BIWA_NSO_HOST_CALLBACK_FAILED;
                }
                FrameDispatch job{.groups = dispatch->groups, .shader = *shader};
                const auto& words = (*shader)->uniform_words;
                job.constants.resize(kMaxwellComputeDriverWords + words.size());
                for (std::size_t slot = 0; slot < job.images.size(); ++slot) {
                    const auto& image = dispatch->images[slot];
                    const auto& access = (*shader)->images[slot];
                    job.constants[2 + slot] = image.handle;
                    if (access.used()) {
                        job.images[slot] = image.view;
                    }
                }
                const bool after_write = std::ranges::any_of(words, [&](const MaxwellUniformWord& word) {
                    const auto& range = dispatch->uniforms[word.slot];
                    return word.offset + 4 <= range.size && overlaps(storage_dirty, range.address + word.offset, 4);
                }) || (!(*shader)->indexed_uniform_slots.empty() && [&] {
                    const auto& range = dispatch->uniforms[(*shader)->indexed_uniform_slots.front()];
                    return overlaps(storage_dirty, range.address, range.size);
                }());
                if (after_write) {
                    if (auto done = submit(); done != BIWA_NSO_OK) {
                        return done;
                    }
                }
                for (std::size_t slot = 0; slot < job.buffers.size(); ++slot) {
                    const auto access = (*shader)->buffers[slot];
                    AddressRange bind{};
                    if (slot < kMaxwellStorageSlots) {
                        if (slot < dispatch->uniforms.size()) {
                            const auto& range = dispatch->uniforms[slot];
                            bind = {range.address, range.size};
                        }
                    } else {
                        const auto& range = storage[kNvnComputeStage][slot - kMaxwellStorageSlots];
                        if (range.pool) {
                            const auto* pool = FindObject(Object::kPool, range.pool);
                            if (!pool) {
                                return Stop("nvnQueueSubmitCommands", "recorded storage binding lost its memory pool");
                            }
                            bind = {pool->builder.storage + range.offset, range.size};
                        }
                    }
                    const auto member = kMaxwellBufferBase + 4 * slot;
                    job.constants[member] = static_cast<std::uint32_t>(bind.address);
                    job.constants[member + 1] = static_cast<std::uint32_t>(bind.address >> 32);
                    job.constants[member + 2] = static_cast<std::uint32_t>(bind.size);
                    if (!access.used()) {
                        continue;
                    }
                    if (!bind.size || bind.size % 4) {
                        return Stop("nvnQueueSubmitCommands", std::format("compute {} slot {} is unbound or unaligned",
                            slot < kMaxwellStorageSlots ? "UBO" : "SSBO", slot % kMaxwellStorageSlots));
                    }
                    if (!Probe(context, bind.address, bind.size, false) ||
                        (access.write && !Probe(context, bind.address, bind.size, true))) {
                        return MemoryFault(context, bind.address);
                    }
                    auto& buffer = job.buffers[slot];
                    buffer.address = bind.address;
                    buffer.bytes.resize(bind.size);
                    if (!snapshot(bind.address, buffer.bytes)) {
                        return MemoryFault(context, bind.address);
                    }
                    storage_bound.push_back(bind);
                    if (access.write) {
                        storage_dirty.push_back(bind);
                    }
                }
                for (std::size_t i = 0; i < words.size(); ++i) {
                    const auto& word = words[i];
                    const auto& range = dispatch->uniforms[word.slot];
                    if (word.offset + sizeof(std::uint32_t) <= range.size &&
                        !snapshot(range.address + word.offset,
                                  std::as_writable_bytes(std::span(&job.constants[kMaxwellComputeDriverWords + i], 1)))) {
                        return MemoryFault(context, range.address + word.offset);
                    }
                }
                if (!(*shader)->indexed_uniform_slots.empty()) {
                    const auto& range = dispatch->uniforms[(*shader)->indexed_uniform_slots.front()];
                    job.indexed_constants.resize(range.size & ~3u);
                    if (!job.indexed_constants.empty() && !snapshot(range.address, job.indexed_constants)) {
                        return MemoryFault(context, range.address);
                    }
                }
                for (unsigned slot = 0; slot < job.cubes.size(); ++slot) {
                    if ((*shader)->sampled_3d[slot]) job.volumes[slot] = dispatch->volumes[slot];
                    if ((*shader)->sampled_2d[slot]) {
                        const auto& colors = dispatch->color_samples;
                        const auto color = std::ranges::find(colors, slot, &SampledBinding::slot);
                        if (color != colors.end()) {
                            auto sample = SampledTexture(*color, context);
                            if (!sample) {
                                failure_ = std::move(sample.error()).WithContext("nvnQueueSubmitCommands");
                                return BIWA_NSO_HOST_CALLBACK_FAILED;
                            }
                            job.color_samples.push_back(std::move(*sample));
                            continue;
                        }
                        if (!dispatch->depth_samples[slot]) {
                            const auto handle = dispatch->texture_handles[slot];
                            auto detail = std::format("compute slot {} needs a 2D color or nearest depth sampler (handle {:#x}",
                                                      slot, handle.value_or(0));
                            if (texture_pool && sampler_pool && handle) {
                                SampledBinding info{slot, *handle};
                                ResolveSampled(info, texture_pool, sampler_pool);
                                if (info.texture) {
                                    const auto& t = *info.texture;
                                    const auto& v = info.view;
                                    const auto& s = info.sampler;
                                    detail += std::format(", format {:#x} target {} levels {} view {:#x}/{} mip {}/{} "
                                        "layer {}/{} swizzle {:#x} mode {} filters {}/{} compare {} reduction {} aniso {}",
                                        t.format, t.target, t.levels, v.format, v.target, v.first_level, v.levels,
                                        v.first_layer, v.layers, v.swizzle, v.depth_stencil_mode, s.min_filter, s.mag_filter,
                                        s.compare_mode, s.reduction, s.max_anisotropy);
                                }
                            }
                            return Stop("nvnQueueSubmitCommands", detail + ")");
                        }
                        job.depth_samples[slot] = dispatch->depth_samples[slot];
                    }
                    if (!(*shader)->cubes.test(slot)) {
                        continue;
                    }
                    if (dispatch->cubes[slot]) {
                        const auto& binding = *dispatch->cubes[slot];
                        job.cubes[slot] = binding.view;
                        if (binding.texture->packaged.present) {
                            job.cubes[slot]->load = [this, texture = binding.texture, &context](auto level, auto layer) {
                                return SampledTexels(*texture, context, level, layer);
                            };
                        }
                        continue;
                    }
                    if (const auto handle = dispatch->texture_handles[slot]) {
                        std::string detail;
                        if (texture_pool) {
                            const auto& descriptors = std::get<TextureDescriptorPool>(texture_pool->state);
                            const auto found = descriptors.find(*handle & (kMaxTextureDescriptors - 1));
                            if (found != descriptors.end()) {
                                const auto& v = found->second.view;
                                if (auto t = found->second.texture.lock()) {
                                    detail = std::format("target {}, format {:#x}, view {} format {:#x}, layers {}+{}, "
                                                         "levels {}+{}, swizzle {:#x}", t->target, t->format, v.target,
                                                         v.format, v.first_layer, v.layers, v.first_level, v.levels, v.swizzle);
                                }
                            }
                        }
                        if (sampler_pool) {
                            const auto& samplers = std::get<SamplerDescriptorPool>(sampler_pool->state);
                            const auto found = samplers.find(*handle >> kTextureIdBits);
                            if (found != samplers.end()) {
                                const auto& sampler = found->second;
                                detail += std::format(", compare {}, reduction {}, anisotropy {}",
                                                      sampler.compare_mode, sampler.reduction, sampler.max_anisotropy);
                            }
                        }
                        return Stop("nvnQueueSubmitCommands", std::format(
                            "compute cube texture slot {} has unsupported texture/sampler handle {:#x} "
                            "(pools {}/{}, {})", slot, *handle, texture_pool != nullptr, sampler_pool != nullptr, detail));
                    }
                    const auto values = std::span(job.constants).subspan(kMaxwellComputeDriverWords);
                    if (!optional_compute_cube_ ||
                        !std::ranges::all_of(words, [&](const MaxwellUniformWord& word) {
                            return word.offset + 4 <= dispatch->uniforms[word.slot].size;
                        }) || !optional_compute_cube_(dispatch->shader->digest, slot, words, values)) {
                        return Stop("nvnQueueSubmitCommands", std::format(
                            "compute cube texture slot {} has no command-buffer binding", slot));
                    }
                    auto cube = ZeroCube();
                    if (!cube) {
                        failure_ = std::move(cube.error()).WithContext("nvnQueueSubmitCommands");
                        return BIWA_NSO_HOST_CALLBACK_FAILED;
                    }
                    job.cubes[slot] = *cube;
                    if (context.trace_nvn && context.trace_nvn_calls) {
                        const auto reason = std::format("Biwa optional zero compute cubemap slot {}", slot);
                        context.trace_nvn(&cpu, &context, reason.c_str(), nullptr, false);
                    }
                }
                for (unsigned slot = 0; slot < job.images.size(); ++slot) {
                    if ((*shader)->images[slot].write) {
                        const auto& image = dispatch->images[slot];
                        edit(*image.texture, image.view->view_format).reset();
                    }
                }
                work.emplace_back(std::move(job));
            } else if (const auto* clear = std::get_if<ClearTarget>(&command)) {
                if (clear->clear.mask == 0) {
                    continue;
                }
                auto& texture = *clear->texture;
                auto& color = edit(texture, clear->format);
                if (clear->clear.mask == kRgbaMask) {
                    color = KnownClear{clear->clear.color, clear->format};
                } else if (color && color->format == clear->format) {
                    clear->clear.Apply(color->color);
                } else {
                    return Stop("nvnQueueSubmitCommands", "masked clear requires a known uniform color in that view");
                }
                if (auto* pass = last_pass(); pass && pass->texture == texture.id && pass->draw_count == 0 &&
                    pass->view_format == clear->format) {
                    pass->clear = color->color;
                } else {
                    start_pass(texture, clear->format, color->color);
                }
            } else {
                const auto& draw = std::get<DrawRange>(command);
                auto submitted = draw.draw;
                auto indices = draw.indices;
                if (indices && indices->argument_buffer) {
                    // Compute may have produced the arguments in this same batch.
                    auto& index = *indices;
                    IndexedArguments args{};
                    if (overlaps(storage_dirty, index.argument_address, sizeof(args))) {
                        if (auto done = submit(); done != BIWA_NSO_OK) return done;
                    }
                    if (!snapshot(index.argument_address, std::as_writable_bytes(std::span(&args, 1)))) {
                        return MemoryFault(context, index.argument_address);
                    }
                    if (!args.count || !args.instances) continue;
                    const auto end = (std::uint64_t{args.first_index} + args.count) * index.index_size;
                    const auto& buffer = objects_.at(index.buffer).builder;
                    const auto offset = index.address - BufferBase(buffer);
                    if (end > buffer.byte_count - offset || args.count > INT32_MAX ||
                        args.instances > INT32_MAX || args.base_instance > INT32_MAX) {
                        return Stop("nvnQueueSubmitCommands", "invalid indexed indirect draw range");
                    }
                    index.address += std::uint64_t{args.first_index} * index.index_size;
                    index.count = args.count;
                    index.base_vertex = args.base_vertex;
                    submitted.base_instance = args.base_instance;
                    submitted.instance_count = args.instances;
                }
                auto draw_uniforms = draw.uniforms;
                for (std::size_t i = 0; i < draw_uniforms.size(); ++i) InheritUniforms(draw_uniforms[i], inherited[i]);
                // Resolve against this invocation's inherited bindings, before a
                // dependent submit can erase the pending GPU writer ranges.
                std::array<MaxwellSelector, kMaxwellSelectorLimit> selection{};
                std::size_t selected = 0;
                if (const auto& vertex = draw.shaders[0]) {
                    const auto inputs = draw.draw.layout.Classes();
                    unsigned missing = 0;
                    for (unsigned slot = 0; slot < kMaxwellStorageSlots; ++slot) {
                        if (!storage[0][slot].size) missing |= 1u << slot;
                    }
                    const auto key = std::tuple{vertex->digest, inputs, missing};
                    if (selector_plans_.size() >= 256 && !selector_plans_.contains(key)) selector_plans_.clear();
                    auto [plan, fresh] = selector_plans_.try_emplace(key);
                    if (fresh) {
                        const auto image = std::span(vertex->image);
                        plan->second = VertexSelectors(image.first(vertex->code_size), image.subspan(vertex->code_size), inputs, missing);
                    }
                    for (const auto word : plan->second) {
                        const auto& range = draw_uniforms[0][word.slot];
                        const auto address = range.address + word.offset;
                        if (word.offset + 4 > range.size || overlaps(storage_dirty, address, 4)) {
                            return Stop("nvnQueueSubmitCommands", std::format(
                                "vertex selector UBO {}+{:#x} is {}", word.slot, word.offset,
                                word.offset + 4 > range.size ? "unbound or truncated" : "pending GPU write"));
                        }
                        auto& selector = selection[selected++];
                        selector.word = word;
                        if (!snapshot(address, std::as_writable_bytes(std::span(&selector.value, 1)))) {
                            return MemoryFault(context, address);
                        }
                        if (selector.value > 15) {
                            return Stop("nvnQueueSubmitCommands", std::format(
                                "vertex selector UBO {}+{:#x} exceeds discrete range 0..15", word.slot, word.offset));
                        }
                    }
                }
                const auto selectors = std::span(selection).first(selected);
                const bool dependent = std::ranges::any_of(draw.vertices, [&](const VertexRange& input) {
                        return input.size && overlaps(storage_dirty, input.address, input.size);
                    }) ||
                    (indices && overlaps(storage_dirty, indices->address,
                                              std::uint64_t{indices->count} * indices->index_size)) ||
                    std::ranges::any_of(draw_uniforms, [&](const StageUniforms& uniforms) {
                        return std::ranges::any_of(uniforms, [&](const UniformRange& range) {
                            return overlaps(storage_dirty, range.address, range.size);
                        });
                    });
                // Graphics currently stages vertex/index data and uniforms from guest memory.
                // Finish a dependent compute batch before taking those CPU snapshots.
                if (dependent) {
                    if (auto done = submit(); done != BIWA_NSO_OK) {
                        return done;
                    }
                }
                const auto& targets = draw.targets.written ? draw.targets : batch_targets;
                auto& raster = submitted.raster;
                if (!raster.viewport) raster.viewport = batch_viewport;
                if (!raster.scissor) raster.scissor = batch_scissor;
                if (!targets.depth_texture) {
                    raster.depth_test = raster.depth_write = raster.stencil_test = false;
                }
                const bool attachmentless = !targets.texture && !targets.depth_texture;
                FrameExtent extent{0, 0};
                if (attachmentless) {
                    // Anchor at (0,0) so offsets and fragment coordinates survive.
                    // Prefer the viewport to the common unbounded INT_MAX scissor.
                    const auto edge = [](double origin, double size) {
                        return static_cast<std::uint32_t>(std::clamp(std::ceil(origin + size), 1., double(INT32_MAX)));
                    };
                    if (raster.viewport) {
                        const auto& v = *raster.viewport;
                        extent = {edge(v.x, v.width), edge(v.y, v.height)};
                    } else if (raster.scissor && raster.scissor->width != INT32_MAX &&
                               raster.scissor->height != INT32_MAX) {
                        const auto& r = *raster.scissor;
                        extent = {edge(r.x, r.width), edge(r.y, r.height)};
                    }
                } else if (targets.depth_texture) {
                    extent = targets.depth_texture->extent;
                }
                const auto depth = targets.depth_texture
                    ? std::optional(FrameDepthTarget{targets.depth_texture->id, targets.depth_texture->extent}) : std::nullopt;
                const auto color = targets.texture ? std::optional(targets.texture->id) : std::nullopt;
                if (targets.texture) {
                    edit(*targets.texture, targets.format).reset();
                }
                std::optional<FrameColorTarget> second;
                if (targets.second_texture) {
                    auto& texture = *targets.second_texture;
                    edit(texture, targets.second_format).reset();
                    second = FrameColorTarget{texture.id, ColorFormat(texture.format), targets.second_format};
                }
                // A barrier between draws with the same attachments can stay
                // inside one pass when there is no earlier storage access to
                // order. Vertex and uniform updates are per-draw snapshots.
                // Feedback copies still split rendering at their exact draw.
                // Isolate attachmentless draws for their own area and storage barrier.
                const auto compatible = [&](const FramePass& previous) {
                    return !attachmentless && previous.texture == color && previous.view_format == targets.format &&
                           (!previous.draw_count || (previous.depth == depth && previous.second == second));
                };
                if (work.size() >= 2 && storage_bound.empty() && std::holds_alternative<FrameBarrier>(work.back())) {
                    const auto* prior = std::get_if<FramePass>(&work[work.size() - 2]);
                    if (prior && compatible(*prior)) {
                        work.pop_back();
                        ++merged_barriers_;
                    }
                }
                auto* pass = last_pass();
                if (!pass || !compatible(*pass)) {
                    if (targets.texture) {
                        pass = &start_pass(*targets.texture, targets.format, std::nullopt);
                    } else {
                        pass = &std::get<FramePass>(work.emplace_back(FramePass{
                            .texture = std::nullopt, .extent = extent, .format = targets.format,
                            .view_format = targets.format, .first_draw = draws.size(), .depth = depth}));
                    }
                }
                pass->depth = depth;
                pass->second = second;
                const auto vertex_start = vertices.size();
                const auto storage_start = storage_bound.size();
                if (indices) {
                    const auto& index = *indices;
                    const auto offset = vertices.size();
                    const auto index_bytes = std::uint64_t{index.count} * index.index_size;
                    const auto padded_bytes = AlignUp(index_bytes, sizeof(std::uint32_t));
                    if (padded_bytes > vertices.max_size() - offset) {
                        return Stop("nvnQueueSubmitCommands", "index upload size overflows");
                    }
                    vertices.resize(offset + padded_bytes);
                    auto input = std::span(vertices).subspan(offset, index_bytes);
                    if (!snapshot(index.address, input)) {
                        return MemoryFault(context, index.address);
                    }
                    std::uint32_t last = 0;
                    for (std::size_t i = 0; i < input.size(); i += index.index_size) {
                        std::uint32_t value = 0;
                        std::memcpy(&value, input.data() + i, index.index_size);
                        const auto vertex = std::int64_t{value} + index.base_vertex;
                        if (vertex < 0 || vertex >= UINT32_MAX) {
                            return Stop("nvnQueueSubmitCommands", "index plus base vertex exceeds the vertex range");
                        }
                        last = std::max(last, static_cast<std::uint32_t>(vertex));
                    }
                    submitted.vertex_count = last + 1;
                    submitted.indices = FrameIndices{offset, index.count, index.base_vertex, index.index_size};
                }
                for (unsigned slot = 0; slot < draw.vertices.size(); ++slot) {
                    const auto& binding = submitted.layout.bindings[slot];
                    if (!binding.end) continue;
                    const auto& input = draw.vertices[slot];
                    const auto bytes = binding.Size(submitted.vertex_count, submitted.base_instance,
                                                    submitted.instance_count);
                    const auto first = vertices.size();
                    if (bytes > input.size || AlignUp(bytes, 4) > vertices.max_size() - first) {
                        return Stop("nvnQueueSubmitCommands", std::format("vertex stream {} needs {} bytes, bound {}",
                                                                         slot, bytes, input.size));
                    }
                    vertices.resize(first + AlignUp(bytes, 4));
                    if (!snapshot(input.address, std::span(vertices).subspan(first, bytes))) {
                        return MemoryFault(context, input.address);
                    }
                    submitted.vertex_offsets[slot] = first;
                }
                for (std::size_t i = 0; i < submitted.shaders.size(); ++i) {
                    if (draw.shaders[i]) {
                        std::array<MaxwellSelector, kMaxwellSelectorLimit> fragment_selection{};
                        std::size_t count = 0;
                        if (i == 1) {
                            const auto& source = *draw.shaders[i];
                            const auto key = std::tuple{source.digest, VertexClasses{}, 0u};
                            if (selector_plans_.size() >= 256 && !selector_plans_.contains(key)) selector_plans_.clear();
                            auto [plan, fresh] = selector_plans_.try_emplace(key);
                            if (fresh) plan->second = FragmentCubeSelectors(std::span(source.image).first(source.code_size));
                            for (auto word : plan->second) {
                                const auto& range = draw_uniforms[i][word.slot];
                                if (word.offset + 4 > range.size) continue;
                                std::int32_t value;
                                const auto address = range.address + word.offset;
                                if (!snapshot(address, std::as_writable_bytes(std::span(&value, 1)))) {
                                    return MemoryFault(context, address);
                                }
                                // Key only on the sign test. The shader still sees the original word.
                                fragment_selection[count++] = {word, unsigned(value > 0)};
                            }
                        }
                        const auto translate = [&](std::uint32_t stencil_slots) {
                            return CachedShader(*draw.shaders[i], {}, i == 0 ? submitted.layout.Classes() : VertexClasses{},
                                                   i == 0 ? selectors.first(selected) : std::span(fragment_selection).first(count),
                                                   i == 0 ? submitted.layout.EnabledAttribMask() : 0,
                                                   i == 1 && submitted.shaders[0] ? submitted.shaders[0]->varying_slots : UINT32_MAX,
                                                   i != 1 || color.has_value(), i == 1 ? submitted.alpha_test : 8, stencil_slots);
                        };
                        auto shader = translate(0);
                        if (!shader) {
                            // Fingerprint the code without control data or pool-dependent padding.
                            const auto& source = *draw.shaders[i];
                            const auto hash = Sha256Of(std::span(source.image).first(source.code_size));
                            auto detail = std::format("nvnQueueSubmitCommands ({} code {:#x} bytes, SHA-256 ",
                                                      i == 0 ? "vertex" : "fragment", source.code_size);
                            for (auto byte : std::span(hash).first<8>()) detail += std::format("{:02x}", byte);
                            if (i == 0) {
                                detail += std::format(", bind {} count={} enabled={:#06x}, inputs ",
                                    draw.attrib_bind.serial, draw.attrib_bind.count, submitted.layout.EnabledAttribMask());
                                for (const auto type : submitted.layout.Classes()) {
                                    detail += "-fiu"[static_cast<unsigned>(type)];
                                }
                                for (unsigned loc = 0; loc < submitted.layout.attributes.size(); ++loc) {
                                    const auto& attr = submitted.layout.attributes[loc];
                                    if (!attr.format) continue;
                                    detail += std::format(", A{} fmt {:#x} stream {}+{} stride {}", loc, attr.format,
                                                          attr.stream, attr.offset, submitted.layout.bindings[attr.stream].stride);
                                }
                                if (const auto& fragment = draw.shaders[1]) {
                                    const auto code = std::span(fragment->image).first(fragment->code_size);
                                    const auto digest = Sha256Of(code);
                                    detail += std::format(", paired fragment {:#x} bytes SHA-256 ", code.size());
                                    for (auto byte : std::span(digest).first<8>()) detail += std::format("{:02x}", byte);
                                }
                                for (const auto& selector : selectors) {
                                    detail += std::format(", UBO {}+{:#x}={}", selector.word.slot,
                                                          selector.word.offset, selector.value);
                                }
                            }
                            failure_ = std::move(shader.error()).WithContext(detail + ")");
                            return BIWA_NSO_HOST_CALLBACK_FAILED;
                        }
                        for (unsigned slot = 0; slot < kMaxwellStorageSlots; ++slot) {
                            if (!(*shader)->graphics_storage[slot]) continue;
                            const auto& range = storage[i][slot];
                            const auto* pool = FindObject(Object::kPool, range.pool);
                            if (!pool || !range.size) {
                                const auto& source = *draw.shaders[i];
                                const auto hash = Sha256Of(std::span(source.image).first(source.code_size));
                                auto detail = std::format("graphics stage {} SSBO {} unbound, code {:#x} bytes SHA-256 ",
                                                          i, slot, source.code_size);
                                for (auto byte : std::span(hash).first<8>()) detail += std::format("{:02x}", byte);
                                return Stop("nvnQueueSubmitCommands", detail);
                            }
                            auto& buffer = submitted.storage[i][slot];
                            buffer.address = pool->builder.storage + range.offset;
                            if ((*shader)->buffers[slot].write) {
                                if (!Probe(context, buffer.address, range.size, true)) {
                                    return MemoryFault(context, buffer.address);
                                }
                                storage_dirty.push_back({buffer.address, range.size});
                            }
                            buffer.bytes.resize(range.size);
                            if (!snapshot(buffer.address, buffer.bytes)) return MemoryFault(context, buffer.address);
                            storage_bound.push_back({buffer.address, range.size});
                        }
                        const auto& words = (*shader)->uniform_words;
                        auto& values = submitted.uniform_words[i];
                        values.resize(words.size());
                        for (std::size_t j = 0; j < words.size(); ++j) {
                            const auto& word = words[j];
                            if (i == 0) {
                                const auto it = std::ranges::find(selectors, word, &MaxwellSelector::word);
                                if (it != selectors.end()) {
                                    values[j] = it->value;
                                    continue;
                                }
                            }
                            const auto& range = draw_uniforms[i][word.slot];
                            if (word.offset + sizeof(values[j]) <= range.size) {
                                const auto address = range.address + word.offset;
                                if (!snapshot(address, std::as_writable_bytes(std::span(&values[j], 1)))) {
                                    return MemoryFault(context, address);
                                }
                            }
                        }
                        std::size_t binding = i;
                        for (const auto slot : (*shader)->indexed_uniform_slots) {
                            const auto& range = draw_uniforms[i][slot];
                            auto& bytes = submitted.indexed_uniforms[binding];
                            binding += submitted.shaders.size();
                            bytes.resize(range.size & ~3u);
                            if (!bytes.empty() && !snapshot(range.address, bytes)) {
                                return MemoryFault(context, range.address);
                            }
                        }
                        std::uint32_t stencil_slots = 0;
                        for (unsigned slot = 0; slot < kMaxwellSampledSlots; ++slot) {
                            if (!(*shader)->GraphicsTextures()[slot]) {
                                continue;
                            }
                            const auto& stage = draw.sampled[i];
                            const auto found = std::ranges::find(stage, slot, &SampledBinding::slot);
                            const auto handle = texture_handles[i][slot];
                            if (!handle) {
                                const auto& source = *draw.shaders[i];
                                const auto hash = Sha256Of(std::span(source.image).first(source.code_size));
                                auto detail = std::format("graphics stage {} texture slot {} has no live descriptor pair, "
                                                          "code {:#x} bytes SHA-256 ", i, slot, source.code_size);
                                for (auto byte : std::span(hash).first<8>()) detail += std::format("{:02x}", byte);
                                detail += std::format(", required {:#x}, bound", (*shader)->GraphicsTextures().to_ullong());
                                for (unsigned n = 0; n < kMaxwellSampledSlots; ++n) {
                                    if (texture_handles[i][n]) detail += std::format(" {}={:#x}", n, *texture_handles[i][n]);
                                }
                                return Stop("nvnQueueSubmitCommands", detail);
                            }
                            auto binding = found != stage.end() && found->handle == *handle
                                ? *found : SampledBinding{slot, *handle};
                            if (!binding.texture) {
                                ResolveSampled(binding, texture_pool, sampler_pool);
                            }
                            if (!binding.texture) {
                                return Stop("nvnQueueSubmitCommands", std::format(
                                    "graphics stage {} texture slot {} handle {:#x} has no live descriptor pair (pools {}, {})",
                                    i, slot, binding.handle, texture_pool != nullptr, sampler_pool != nullptr));
                            }
                            auto sampled = SampledTexture(binding, context);
                            if (!sampled) {
                                failure_ = std::move(sampled.error()).WithContext("nvnQueueSubmitCommands");
                                return BIWA_NSO_HOST_CALLBACK_FAILED;
                            }
                            const auto target = binding.view.target == TextureView::kInheritTarget
                                ? binding.texture->target : binding.view.target;
                            // A color TEXS array instruction may use a plain 2D descriptor.
                            // Vulkan exposes that descriptor as a one-layer 2D array view.
                            const bool single_layer = target == kTexture2D && sampled->layer_count == 1 && !sampled->depth;
                            const bool array_match = (*shader)->sampled_2d_array[slot]
                                ? (single_layer || (target == kTexture2DArray && !sampled->depth))
                                : (target != kTexture2DArray || sampled->compare_func);
                            if ((*shader)->depth_compare_2d_array[slot] != bool(sampled->compare_func) ||
                                !array_match ||
                                (*shader)->cubes[slot] != (target == kTextureCube)) {
                                auto detail = std::format("graphics stage {} slot {} sampler type disagrees with shader "
                                                          "(handle {:#x}, target {}, compare {}, cube {}, shadow {}, array {})",
                                    i, slot, binding.handle, target, bool(sampled->compare_func),
                                    (*shader)->cubes.test(slot), (*shader)->depth_compare_2d_array.test(slot),
                                    (*shader)->sampled_2d_array.test(slot));
                                if (i == 1) {
                                    const auto& source = *draw.shaders[i];
                                    const auto code = std::span(source.image).first(source.code_size);
                                    detail += std::format(", code {:#x} bytes SHA-256 ", code.size());
                                    const auto hash = Sha256Of(code);
                                    for (auto byte : std::span(hash).first<8>()) detail += std::format("{:02x}", byte);
                                    for (const auto& word : FragmentCubeSelectors(code)) {
                                        const auto& range = draw_uniforms[i][word.slot];
                                        if (word.offset + 4 > range.size) {
                                            detail += std::format(", UBO {}+{:#x} size={} written={}",
                                                                  word.slot, word.offset, range.size, range.written);
                                        }
                                    }
                                }
                                for (const auto& sel : std::span(fragment_selection).first(count)) {
                                    detail += std::format(", UBO {}+{:#x} positive={}", sel.word.slot, sel.word.offset, sel.value);
                                }
                                return Stop("nvnQueueSubmitCommands", detail);
                            }
                            // A mapped linear image can change between submissions without
                            // a new descriptor or an explicit copy. UploadTexture reuses
                            // unchanged contents. Never replace a GPU writer's pixels.
                            auto& image = *binding.texture;
                            if (image.cpu_mapped && (image.builder.flags & kTextureLinear) && !sampled->depth &&
                                !image.has_contents && !staged.contains(&image) && sampled_linear.insert(&image).second) {
                                auto upload = sampled->load(0, 0).and_then([&](auto&& pixels) {
                                    return OpenRenderer().and_then([&] {
                                        return renderer_->UploadTexture({image.id, image.extent, sampled->format,
                                                                         0, 0, image.extent}, pixels);
                                    });
                                });
                                if (!upload) {
                                    failure_ = std::move(upload.error()).WithContext("linear sampled texture");
                                    return BIWA_NSO_HOST_CALLBACK_FAILED;
                                }
                            }
                            if (sampled->stencil) stencil_slots |= 1u << slot;
                            submitted.sampled[i].push_back(std::move(*sampled));
                        }
                        // Texture handles may be inherited. Specialize only slots
                        // the program actually reads, after resolving their views.
                        if (stencil_slots) {
                            shader = translate(stencil_slots);
                            if (!shader) {
                                failure_ = std::move(shader.error()).WithContext("stencil texture specialization");
                                return BIWA_NSO_HOST_CALLBACK_FAILED;
                            }
                        }
                        if (const auto mask = (*shader)->defaulted_attrib_mask) {
                            ++defaulted_draws_;
                            defaulted_attributes_ += std::popcount(mask);
                            if (context.trace_nvn && context.trace_nvn_calls) {
                                const auto message = std::format("Biwa vertex draw bind {} count={} enabled={:#06x} defaults={:#06x}",
                                    draw.attrib_bind.serial, draw.attrib_bind.count, submitted.layout.EnabledAttribMask(), mask);
                                context.trace_nvn(&cpu, &context, message.c_str(), nullptr, false);
                            }
                        }
                        submitted.shaders[i] = std::move(*shader);
                    }
                }
                if (submitted.shaders[0] && submitted.shaders[1]) {
                    auto link = ValidateMaxwellVaryings(*submitted.shaders[0], *submitted.shaders[1]);
                    if (!link) {
                        auto detail = std::format("nvnQueueSubmitCommands (bind {} count={} enabled={:#06x}",
                            draw.attrib_bind.serial, draw.attrib_bind.count, submitted.layout.EnabledAttribMask());
                        for (unsigned i = 0; i < 2; ++i) {
                            const auto& source = *draw.shaders[i];
                            const auto hash = Sha256Of(std::span(source.image).first(source.code_size));
                            detail += std::format(", {} {:#x} bytes SHA-256 ", i ? "fragment" : "vertex", source.code_size);
                            for (auto byte : std::span(hash).first<8>()) detail += std::format("{:02x}", byte);
                        }
                        if (context.trace_nvn && context.trace_nvn_calls) {
                            const auto& words = submitted.shaders[1]->uniform_words;
                            for (std::size_t j = 0; j < words.size(); ++j) {
                                const auto message = std::format("Biwa fragment link UBO {}+{:#x}={:#010x}",
                                    words[j].slot, words[j].offset, submitted.uniform_words[1][j]);
                                context.trace_nvn(&cpu, &context, message.c_str(), nullptr, false);
                            }
                        }
                        failure_ = std::move(link.error()).WithContext(detail + ")");
                        return BIWA_NSO_HOST_CALLBACK_FAILED;
                    }
                    const auto& vertex = *submitted.shaders[0];
                    const auto& fragment = *submitted.shaders[1];
                    // Count static defaults per linked draw, never speculate on runtime predicates.
                    const auto defaults = fragment.varyings & ~vertex.varyings;
                    if (defaults.any()) {
                        ++varying_draws_;
                        initialized_varyings_ += (defaults & ~fragment.folded_inputs).count();
                        folded_varyings_ += fragment.folded_inputs.count();
                    }
                }
                if (attachmentless) {
                    // Only translated graphics SSBO writes (including atomics) can
                    // escape this pass. Storage images are compute-only, timestamps
                    // are separate commands and active queries/XFB are unsupported.
                    const bool writes = submitted.WritesStorage();
                    const bool missing_area = !extent.width || !extent.height;
                    const auto action = missing_area
                        ? (writes ? ZeroTargetAction::kMissingArea : ZeroTargetAction::kNoOp)
                        : (writes ? ZeroTargetAction::kStorageWrite : ZeroTargetAction::kReadOnly);
                    const auto& vs = draw.shaders[0];
                    const auto& fs = draw.shaders[1];
                    if (stats_output_ && zero_target_notes_.emplace(vs ? vs->digest : Sha256Digest{},
                            fs ? fs->digest : Sha256Digest{}, targets.written, action).second) {
                        const auto tag = [](const std::shared_ptr<const ShaderSource>& source) {
                            if (!source) return std::string("builtin");
                            const auto hash = Sha256Of(std::span(source->image).first(source->code_size));
                            std::string result;
                            for (auto byte : std::span(hash).first<8>()) result += std::format("{:02x}", byte);
                            return result;
                        };
                        const auto note = std::format("Stats zero-RT binding={} vs={} fs={} instances={} area={}x{} "
                                                      "storage_barrier={} action={}\n",
                            targets.written ? "explicit" : "unset", tag(vs), tag(fs), submitted.instance_count,
                            extent.width, extent.height, action == ZeroTargetAction::kStorageWrite ? "yes" : "no",
                            missing_area ? (writes ? "stop" : "no-op") : "draw");
                        if (missing_area) *stats_output_ << note << std::flush;
                        else target_notes += note;
                    }
                    if (missing_area) {
                        if (writes) return Stop("nvnQueueSubmitCommands", "zero-RT storage write has no bounded raster area");
                        // The isolated pass has no observable outputs. Discard only
                        // this draw's staging, leaving prior bindings and work intact.
                        work.pop_back();
                        vertices.resize(vertex_start);
                        storage_bound.resize(storage_start);
                        continue;
                    }
                } else if (stats_output_ && draw.inherited_targets && !noted_target_inheritance_) {
                    noted_target_inheritance_ = true;
                    target_notes += std::format("Stats CallCommands inherited targets colors={} depth={} instances={}\n",
                        targets.second_texture ? 2 : targets.texture ? 1 : 0, depth.has_value(), submitted.instance_count);
                }
                draws.push_back(std::move(submitted));
                ++pass->draw_count;
            }
        }
        if (list->targets.written) batch_targets = list->targets;
        if (list->viewport) batch_viewport = list->viewport;
        if (list->scissor) batch_scissor = list->scissor;
        list->ApplyUniforms(inherited);
    }
    const auto done = submit();
    if (done == BIWA_NSO_OK) {
        bindings.uniforms = inherited;
        bindings.storage = storage;
        bindings.texture_pool = texture_address;
        bindings.sampler_pool = sampler_address;
        std::copy_n(texture_handles.begin(), bindings.graphics_textures.size(), bindings.graphics_textures.begin());
    }
    return done;
}

BiwaNsoResult NvnFrame::PresentTexture(BiwaCpu& cpu, BiwaNsoContext& context) {
    auto* object = FindObject(Object::kWindow, cpu.x[1]);
    const auto* queue = FindObject(Object::kQueue, cpu.x[0]);
    if (!object || !queue || object->builder.device != queue->builder.device) {
        return Stop("nvnQueuePresentTexture", "unknown queue or window");
    }
    auto& window = std::get<Window>(object->state);
    if (!window.acquired || (window.acquiring_queue && window.acquiring_queue != cpu.x[0]) ||
        W(cpu, 2) != window.active_texture) {
        return Stop("nvnQueuePresentTexture", "expected a submitted frame for the acquired texture");
    }
    const auto texture_address = window.textures[window.active_texture];
    auto& texture = objects_.at(texture_address);
    const auto& image = *std::get<std::shared_ptr<Texture>>(texture.state);
    if (!image.has_contents) {
        return Stop("nvnQueuePresentTexture", "the acquired texture has no submitted contents");
    }
    if (!renderer_) {
        return Stop("nvnQueuePresentTexture", "the image has not been rendered");
    }
    const auto& device = std::get<Device>(objects_.at(object->builder.device).state);
    const auto r = window.Crop(context);
    const auto interval = std::bit_cast<WindowBuilder>(object->builder).present_interval;
    if (context.trace_nvn && context.trace_nvn_calls) {
        const auto message = std::format("Biwa present {}x{} crop {},{} {}x{} origin {} interval {}", image.extent.width,
            image.extent.height, r.x, r.y, r.width, r.height, device.upper_left ? "upper-left" : "lower-left", interval);
        context.trace_nvn(&cpu, &context, message.c_str(), nullptr, false);
    }
    auto result = renderer_->PresentTexture(image.id, window.id, static_cast<std::uint32_t>(window.textures.size()),
                                            {r, !device.upper_left, interval});
    if (!result) {
        failure_ = std::move(result).error();
        return BIWA_NSO_HOST_CALLBACK_FAILED;
    }
    pixels_ = *result;
    ++frames_;
    if (stats_output_) RecordPresent();
    window.next_texture = (window.active_texture + 1) % window.textures.size();
    window.acquired = false;
    window.acquiring_queue = 0;
    std::optional<BiwaPadState> pad;
    if (mode_ == FrameMode::kWindow) {
        if (last_window_retired_) {
            renderer_->ReleaseWindow(last_window_);
            last_window_retired_ = false;
        }
        last_window_ = window.id;
        pad = renderer_->PollWindow(input_config_);
        if (!pad) return BIWA_NSO_WINDOW_CLOSED;
    }
    if (!script_.empty()) {
        if (next_input_ < script_.size() && script_[next_input_].frame == frames_) {
            ++next_input_;
            if (context.trace_nvn && context.trace_nvn_calls) {
                const auto label = std::format("Biwa scripted HID frame {}", frames());
                context.trace_nvn(&cpu, &context, label.c_str(), nullptr, false);
            }
        }
        pad = next_input_ ? script_[next_input_ - 1].pad : BiwaPadState{};
    }
    if (pad && context.publish_npad && !context.publish_npad(context.state, &*pad)) {
        return Stop("nvnQueuePresentTexture", "could not publish controller sample");
    }
    matched_frame_ = stop_hash_ && renderer_->LastDumpMatches(*stop_hash_);
    return matched_frame_ || frames_ == frame_limit_ ? BIWA_NSO_WINDOW_CLOSED : BIWA_NSO_OK;
}

void NvnFrame::RecordPresent() {
    const auto now = std::chrono::steady_clock::now();
    if (frames_ > 1) {
        const auto ms = std::chrono::duration<double, std::milli>(now - last_present_).count();
        intervals_ms_.push_back(static_cast<float>(ms));
        interval_ms_ += ms;
        elapsed_ms_ += ms;
    }
    last_present_ = now;
    if (interval_ms_ >= 1000) {
        WriteStats(false);
        previous_stats_ = render_stats();
        interval_start_ = intervals_ms_.size();
        interval_ms_ = 0;
    }
}

void NvnFrame::WriteSummary() const {
    if (stats_output_) WriteStats(true);
}

void NvnFrame::WriteStats(bool summary) const {
    const auto stats = render_stats();
    const auto base = summary ? RenderStats{} : previous_stats_;
    const auto samples = std::span(intervals_ms_).subspan(summary ? 0 : interval_start_);
    const double ms = summary ? elapsed_ms_ : interval_ms_;
    *stats_output_ << std::format("Stats {} frame={} fps={:.2f} p99_ms={:.2f} passes={} barriers={} "
                                  "pipelines={} pipeline_ms={:.2f} depth_reads={} depth_copies={} color_copies={} reused_reads={} merged_barriers={}\n",
                                  summary ? "summary" : "interval", frames(), ms ? 1000 * samples.size() / ms : 0.,
                                  FrameP99(samples), stats.passes - base.passes, stats.barriers - base.barriers,
                                  stats.pipelines - base.pipelines, stats.pipeline_ms - base.pipeline_ms,
                                  stats.depth_reads - base.depth_reads, stats.depth_copies - base.depth_copies,
                                  stats.color_copies - base.color_copies, stats.reused_reads - base.reused_reads,
                                  stats.merged_barriers - base.merged_barriers) << std::flush;
}

BiwaNsoResult NvnFrame::Stop(std::string_view operation, std::string_view reason) {
    failure_.emplace(Errc::kInvalidArgument, std::format("{}: {}", operation, reason));
    return BIWA_NSO_HOST_CALLBACK_FAILED;
}

Status NvnFrame::StartWindow(bool fastmem, std::stop_source close) {
    BIWA_RETURN_IF_ERROR(OpenRenderer());
    return renderer_->StartWindow(fastmem, std::move(close));
}

void NvnFrame::WaitForClose() {
    if (renderer_) {
        renderer_->WaitForClose();
    }
}

}  // namespace biwa::graphics
