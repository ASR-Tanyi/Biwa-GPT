// SPDX-License-Identifier: GPL-3.0-or-later

#include "biwa/graphics/frame.h"

#include <algorithm>
#include <compare>
#include <cstring>
#include <map>
#include <ranges>
#include <string_view>
#include <utility>
#include <vector>

#include "position_color_spirv.h"
#include "vulkan_dispatch.h"

namespace biwa::graphics {
namespace {

constexpr VkImageSubresourceRange kColorRange{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
constexpr std::array kColorFormats{VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB};

constexpr VkFormat ColorFormat(FrameColorFormat format) {
    return format == FrameColorFormat::kRgba8Srgb ? kColorFormats[1] : kColorFormats[0];
}
constexpr std::array kShaderStages{VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT};
constexpr std::array kTriangleTopologies{VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP,
                                         VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN};
constexpr std::array kBlendFactors{
    VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC_COLOR, VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,
    VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_FACTOR_DST_ALPHA,
    VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA, VK_BLEND_FACTOR_DST_COLOR, VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR,
    VK_BLEND_FACTOR_SRC_ALPHA_SATURATE,
};

VkViewport DrawViewport(const FrameRasterState& state, VkExtent2D extent) {
    const auto rect = state.viewport.value_or(FrameRect{0, 0, extent.width, extent.height});
    return {static_cast<float>(rect.x), static_cast<float>(std::int64_t{extent.height} - rect.y),
            static_cast<float>(rect.width), -static_cast<float>(rect.height), 0, 1};
}

VkRect2D DrawScissor(const FrameRasterState& state, VkExtent2D extent) {
    if (!state.scissor) {
        return {{0, 0}, extent};
    }
    const auto& rect = *state.scissor;
    const auto top = std::int64_t{extent.height} - rect.y - rect.height;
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

struct FrameAttachment {
    VkImage image;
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
    auto operator<=>(const ImageViewKey&) const = default;
};

struct ImageAllocation {
    VkImage image = VK_NULL_HANDLE;
    VkExtent2D extent{};
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    std::map<ImageViewKey, VkImageView> views;
};

struct BufferAllocation {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkDeviceSize size = 0;
    bool coherent = false;
};

struct DeviceChoice {
    VkPhysicalDevice device = VK_NULL_HANDLE;
    std::uint32_t family = 0;
    bool discrete = false;
};

struct DrawPipeline {
    VkPipeline handle;
    VertexLayout layout;
    FrameColorState color;
    VkFormat format;
    bool programmable;
    bool zero_to_one_depth;
    std::array<std::weak_ptr<const MaxwellShader>, 2> shaders;
};

bool ReadsDriverConstants(const FrameDraw& draw) {
    return std::ranges::any_of(draw.shaders, [](const auto& shader) { return shader && shader->reads_base_instance; });
}

#ifdef _WIN32
LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_CLOSE) {
        PostQuitMessage(0);  // Destroy the window after its Vulkan surface.
        return 0;
    }
    return DefWindowProcW(window, message, wparam, lparam);
}

Result<HWND> OpenWindow(HINSTANCE module) {
    constexpr auto* kClass = L"BiwaFirstFrame";
    WNDCLASSW type{};
    type.lpfnWndProc = WindowProc;
    type.hInstance = module;
    type.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));  // IDC_ARROW
    type.lpszClassName = kClass;
    if (!RegisterClassW(&type) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return Failf(Errc::kIo, "RegisterClassW failed (Win32 error {})", GetLastError());
    }

    constexpr DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    RECT bounds{0, 0, 640, 360};
    if (!AdjustWindowRect(&bounds, style, FALSE)) {
        return Failf(Errc::kIo, "AdjustWindowRect failed (Win32 error {})", GetLastError());
    }
    const HWND window = CreateWindowExW(0, kClass, L"Biwa", style, CW_USEDEFAULT, CW_USEDEFAULT,
                                        bounds.right - bounds.left, bounds.bottom - bounds.top,
                                        nullptr, nullptr, module, nullptr);
    if (!window) {
        return Failf(Errc::kIo, "CreateWindowExW failed (Win32 error {})", GetLastError());
    }
    ShowWindow(window, SW_SHOWNORMAL);
    return window;
}
#endif

}  // namespace

struct VulkanFrame::Impl {
    explicit Impl(FrameMode target, FrameExtent size, FramePipeline requested, std::uint32_t images, FrameColorFormat format)
        : mode(target), default_extent(size), draw_enabled(requested != FramePipeline::kClearOnly),
          preferred_images(images), default_format(format) {}
    ~Impl();

    Status Initialize();
    Status ChooseDevice();
    Status CreateDevice();
    Result<FrameAttachment> ColorImage(std::uint64_t key, FrameExtent extent, VkFormat format, VkFormat view_format,
                                       bool use_view);
    Status CreateColorImage(ImageAllocation& image, FrameExtent extent, VkFormat format);
    void ReleaseImage(ImageAllocation& image);
    void ReleaseTexture(std::uint64_t key);
    Status CreateBuffer(BufferAllocation& out, VkDeviceSize size, VkBufferUsageFlags usage,
                        VkMemoryPropertyFlags required, VkMemoryPropertyFlags preferred);
    void ReleaseBuffer(BufferAllocation& allocation);
    Status WriteBuffer(const BufferAllocation& buffer, std::span<const std::byte> data);
    Status UploadVertices(std::span<const std::byte> vertices);
    Status CreateDrawLayout();
    Status UploadDriverConstants(std::span<const FrameDraw> draws);
    Result<std::vector<VkPipeline>> PrepareDraws(std::span<const FrameDraw> draws, VkFormat format);
    Result<VkImageView> View(ImageAllocation& image, ImageViewKey key);
    Result<VkPipeline> CreateDrawPipeline(const FrameDraw& draw, VkFormat format);
    Result<VkShaderModule> Shader(std::span<const std::uint32_t> words);
    void RecordDraws(const FrameAttachment& target, VkClearColorValue clear, std::span<const FrameDraw> draws,
                     std::span<const VkPipeline> draw_pipelines) const;
    Result<std::uint32_t> MemoryType(std::uint32_t bits, VkMemoryPropertyFlags required,
                                      VkMemoryPropertyFlags preferred) const;
    void Transition(VkImage target, VkImageLayout before, VkImageLayout after,
                    VkPipelineStageFlags before_stage, VkPipelineStageFlags after_stage,
                    VkAccessFlags before_access, VkAccessFlags after_access) const;
    Status Record(const FrameAttachment& target, const Rgba8& color, std::size_t vertex_bytes,
                  std::span<const FrameDraw> draws, std::span<const VkPipeline> draw_pipelines, VkImage present_image);
    Result<std::optional<FramePixels>> Render(std::uint64_t key, FrameExtent extent, FrameColorFormat format, const Rgba8& color,
                                             std::span<const std::byte> vertices, std::span<const FrameDraw> draws,
                                             FrameColorFormat view_format);
    Status Submit();
    Result<FramePixels> ReadPixels() const;
#ifdef _WIN32
    Status CreateSurface();
    Status CreateSwapchain();
    Result<std::uint32_t> Acquire();
    Status Present(std::uint32_t index);
#endif

    const FrameMode mode;
    const FrameExtent default_extent;
    const bool draw_enabled;
    const std::uint32_t preferred_images;
    const FrameColorFormat default_format;
    VulkanLibrary library;
    VulkanDispatch vk;
    VkInstance instance = VK_NULL_HANDLE;
    DeviceChoice choice;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer commands = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties memory{};
    VkPhysicalDeviceLimits limits{};
    std::map<std::uint64_t, ImageAllocation> images;
    BufferAllocation readback;
    BufferAllocation vertex_upload;
    BufferAllocation vertex_buffer;
    BufferAllocation driver_buffer;
    VkDeviceSize driver_stride = sizeof(std::uint32_t);
    VkDescriptorSetLayout driver_layout = VK_NULL_HANDLE;
    VkDescriptorPool driver_pool = VK_NULL_HANDLE;
    VkDescriptorSet driver_set = VK_NULL_HANDLE;
    VkPipelineLayout pipeline_layout = VK_NULL_HANDLE;
    std::vector<DrawPipeline> pipelines;
#ifdef _WIN32
    HWND window = nullptr;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    std::vector<VkImage> swapchain_images;
    VkExtent2D swapchain_extent{};
#endif
};

VulkanFrame::Impl::~Impl() {
    if (device) {
        vk.DeviceWaitIdle(device);
        for (const auto& pipeline : pipelines) {
            vk.DestroyPipeline(device, pipeline.handle, nullptr);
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
        if (swapchain) {
            vk.DestroySwapchainKHR(device, swapchain, nullptr);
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
        ReleaseBuffer(readback);
        ReleaseBuffer(driver_buffer);
        for (auto& [key, image] : images) {
            ReleaseImage(image);
        }
        vk.DestroyDevice(device, nullptr);
    }
#ifdef _WIN32
    if (surface) {
        vk.DestroySurfaceKHR(instance, surface, nullptr);
    }
#endif
    if (instance) {
        vk.DestroyInstance(instance, nullptr);
    }
#ifdef _WIN32
    if (window) {
        DestroyWindow(window);
    }
#endif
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
#ifdef _WIN32
    if (mode == FrameMode::kWindow) {
        BIWA_RETURN_IF_ERROR(CreateSurface());
    }
#endif
    BIWA_RETURN_IF_ERROR(ChooseDevice());
    BIWA_RETURN_IF_ERROR(CreateDevice());
#ifdef _WIN32
    if (mode == FrameMode::kWindow) {
        return CreateSwapchain();
    }
#endif
    return CreateBuffer(readback, 2 * sizeof(Rgba8), VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
}

Status VulkanFrame::Impl::ChooseDevice() {
    const auto devices = List<VkPhysicalDevice>(
        [&](auto* size, auto* data) { return vk.EnumeratePhysicalDevices(instance, size, data); },
        "vkEnumeratePhysicalDevices");
    if (!devices) {
        return std::unexpected(devices.error());
    }
    for (const auto candidate : *devices) {
        VkPhysicalDeviceProperties properties{};
        vk.GetPhysicalDeviceProperties(candidate, &properties);
        if (properties.apiVersion < VK_API_VERSION_1_3) {
            continue;
        }
        if (default_extent.width > properties.limits.maxImageDimension2D ||
            default_extent.height > properties.limits.maxImageDimension2D) {
            continue;
        }
        if (draw_enabled) {
            VkPhysicalDeviceDynamicRenderingFeatures dynamic{};
            dynamic.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES;
            VkPhysicalDeviceFeatures2 features{};
            features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
            features.pNext = &dynamic;
            vk.GetPhysicalDeviceFeatures2(candidate, &features);
            if (!dynamic.dynamicRendering) {
                continue;
            }
        }
        const bool discrete = properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
        if (choice.device && (choice.discrete || !discrete)) {
            continue;
        }
#ifdef _WIN32
        if (surface) {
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
            VkSurfaceCapabilitiesKHR capabilities{};
            BIWA_RETURN_IF_ERROR(VkCheck(vk.GetPhysicalDeviceSurfaceCapabilitiesKHR(candidate, surface, &capabilities),
                                         "vkGetPhysicalDeviceSurfaceCapabilitiesKHR"));
            VkFormatProperties source{};
            vk.GetPhysicalDeviceFormatProperties(candidate, ColorFormat(default_format), &source);
            if (!(capabilities.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT) ||
                !(source.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT)) {
                continue;
            }
        }
#endif
        std::uint32_t count = 0;
        vk.GetPhysicalDeviceQueueFamilyProperties(candidate, &count, nullptr);
        std::vector<VkQueueFamilyProperties> families(count);
        vk.GetPhysicalDeviceQueueFamilyProperties(candidate, &count, families.data());
        for (std::uint32_t i = 0; i < count; ++i) {
            if (families[i].queueCount == 0 || !(families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) {
                continue;
            }
#ifdef _WIN32
            if (surface) {
                VkBool32 supports = VK_FALSE;
                BIWA_RETURN_IF_ERROR(VkCheck(vk.GetPhysicalDeviceSurfaceSupportKHR(candidate, i, surface, &supports),
                                             "vkGetPhysicalDeviceSurfaceSupportKHR"));
                if (!supports) {
                    continue;
                }
            }
#endif
            choice = {candidate, i, discrete};
            limits = properties.limits;
            break;
        }
    }
    if (!choice.device) {
        return Fail(Errc::kNotFound, "no Vulkan 1.3 device supports the requested frame target");
    }
    return {};
}

Status VulkanFrame::Impl::CreateDevice() {
    driver_stride = std::max<VkDeviceSize>(driver_stride, limits.minUniformBufferOffsetAlignment);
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
    if (draw_enabled) {
        dynamic.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES;
        dynamic.dynamicRendering = VK_TRUE;
        info.pNext = &dynamic;
    }
#ifdef _WIN32
    const char* extension = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    if (surface) {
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
            VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0));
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

Result<FrameAttachment> VulkanFrame::Impl::ColorImage(std::uint64_t key, FrameExtent extent, VkFormat format,
                                                      VkFormat view_format, bool use_view) {
    const auto [it, inserted] = images.try_emplace(key);
    auto& image = it->second;
    if (inserted) {
        const auto created = CreateColorImage(image, extent, format);
        if (!created) {
            ReleaseImage(image);
            images.erase(it);
            return std::unexpected(created.error());
        }
    }
    if (image.extent.width != extent.width || image.extent.height != extent.height || image.format != format) {
        return Fail(Errc::kInvalidArgument, "Vulkan texture layout changed without releasing its image");
    }
    FrameAttachment attachment{image.image, VK_NULL_HANDLE, image.extent};
    if (use_view) {
        const auto view = View(image, {view_format});
        if (!view) {
            return std::unexpected(view.error());
        }
        attachment.view = *view;
    }
    return attachment;
}

Status VulkanFrame::Impl::CreateColorImage(ImageAllocation& image, FrameExtent extent, VkFormat format) {
    if (extent.width == 0 || extent.height == 0 || extent.width > limits.maxImageDimension2D ||
        extent.height > limits.maxImageDimension2D) {
        return Fail(Errc::kInvalidArgument, "color image extent exceeds the Vulkan device limits");
    }
    VkImageFormatListCreateInfo formats{};
    formats.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO;
    formats.viewFormatCount = kColorFormats.size();
    formats.pViewFormats = kColorFormats.data();
    VkImageCreateInfo target{};
    target.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    target.imageType = VK_IMAGE_TYPE_2D;
    target.pNext = &formats;
    target.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    target.format = format;
    target.extent = {extent.width, extent.height, 1};
    target.mipLevels = 1;
    target.arrayLayers = 1;
    target.samples = VK_SAMPLE_COUNT_1_BIT;
    target.tiling = VK_IMAGE_TILING_OPTIMAL;
    target.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                   (draw_enabled ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : 0);
    target.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    target.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    image.extent = {extent.width, extent.height};
    image.format = format;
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

void VulkanFrame::Impl::ReleaseImage(ImageAllocation& image) {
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

Result<VkImageView> VulkanFrame::Impl::View(ImageAllocation& image, ImageViewKey key) {
    if (const auto it = image.views.find(key); it != image.views.end()) {
        return it->second;
    }
    VkImageViewCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    info.image = image.image;
    info.viewType = VK_IMAGE_VIEW_TYPE_2D;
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
    std::array<VkDescriptorSetLayoutBinding, kShaderStages.size()> bindings{};
    for (std::uint32_t i = 0; i < bindings.size(); ++i) {
        bindings[i] = {i, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, kShaderStages[i], nullptr};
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

Status VulkanFrame::Impl::UploadDriverConstants(std::span<const FrameDraw> draws) {
    if (!std::ranges::any_of(draws, ReadsDriverConstants)) {
        return {};
    }
    const auto per_draw = driver_stride * kShaderStages.size();
    if (draws.size() > UINT32_MAX / per_draw) {
        return Fail(Errc::kInvalidArgument, "driver constant offsets exceed the Vulkan dynamic offset range");
    }
    if (!driver_set) {
        const VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, kShaderStages.size()};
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
    const auto bytes = draws.size() * per_draw;
    if (driver_buffer.size < bytes) {
        ReleaseBuffer(driver_buffer);
        BIWA_RETURN_IF_ERROR(CreateBuffer(driver_buffer, std::max<VkDeviceSize>(bytes, 4096),
                                         VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                                         VK_MEMORY_PROPERTY_HOST_COHERENT_BIT));
        const VkDescriptorBufferInfo buffer{driver_buffer.buffer, 0, sizeof(std::uint32_t)};
        std::array<VkWriteDescriptorSet, kShaderStages.size()> writes{};
        for (std::uint32_t i = 0; i < writes.size(); ++i) {
            auto& write = writes[i];
            write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            write.dstSet = driver_set;
            write.dstBinding = i;
            write.descriptorCount = 1;
            write.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
            write.pBufferInfo = &buffer;
        }
        vk.UpdateDescriptorSets(device, writes.size(), writes.data(), 0, nullptr);
    }
    std::vector<std::byte> values(bytes);
    for (std::size_t i = 0; i < draws.size(); ++i) {
        const auto& draw = draws[i];
        for (std::size_t stage = 0; stage < draw.shaders.size(); ++stage) {
            if (draw.shaders[stage] && draw.shaders[stage]->reads_base_instance) {
                std::memcpy(values.data() + i * per_draw + stage * driver_stride,
                            &draw.base_instance, sizeof(draw.base_instance));
            }
        }
    }
    return WriteBuffer(driver_buffer, values);
}

Result<std::vector<VkPipeline>> VulkanFrame::Impl::PrepareDraws(std::span<const FrameDraw> draws, VkFormat format) {
    std::vector<VkPipeline> prepared;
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
        const bool programmable = draw.shaders[0] != nullptr;
        const auto it = std::ranges::find_if(pipelines, [&](const DrawPipeline& pipeline) {
            return pipeline.layout == draw.layout && pipeline.color == draw.color && pipeline.format == format &&
                   pipeline.programmable == programmable &&
                   (!programmable ||
                    (pipeline.zero_to_one_depth == draw.zero_to_one_depth &&
                     pipeline.shaders[0].lock() == draw.shaders[0] && pipeline.shaders[1].lock() == draw.shaders[1]));
        });
        if (it != pipelines.end()) {
            prepared.push_back(it->handle);
            continue;
        }
        // Reserve the slot before creating the Vulkan object so allocation failure cannot leak it.
        pipelines.emplace_back();
        const auto pipeline = CreateDrawPipeline(draw, format);
        if (!pipeline) {
            pipelines.pop_back();
            return std::unexpected(pipeline.error());
        }
        pipelines.back() = {*pipeline, draw.layout, draw.color, format, programmable, draw.zero_to_one_depth,
                            {draw.shaders[0], draw.shaders[1]}};
        prepared.push_back(*pipeline);
    }
    return prepared;
}

Result<VkPipeline> VulkanFrame::Impl::CreateDrawPipeline(const FrameDraw& draw, VkFormat format) {
    const bool programmable = draw.shaders[0] != nullptr;
    const auto vert = Shader(programmable ? std::span<const std::uint32_t>(draw.shaders[0]->spirv) : kPositionColorVertex);
    if (!vert) {
        return std::unexpected(vert.error());
    }
    const auto frag = Shader(programmable ? std::span<const std::uint32_t>(draw.shaders[1]->spirv) : kPositionColorFragment);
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
    const VkVertexInputBindingDescription binding{0, draw.layout.stride, VK_VERTEX_INPUT_RATE_VERTEX};
    const VkVertexInputAttributeDescription attributes[]{
        {0, 0, VK_FORMAT_R32G32_SFLOAT, draw.layout.position_offset},
        {1, 0, VK_FORMAT_R8G8B8A8_UNORM, offsetof(DrawVertex, color)},
    };
    vertex_input.vertexBindingDescriptionCount = 1;
    vertex_input.pVertexBindingDescriptions = &binding;
    vertex_input.vertexAttributeDescriptionCount = programmable ? 1 : std::size(attributes);
    vertex_input.pVertexAttributeDescriptions = attributes;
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
    raster.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo samples{};
    samples.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    samples.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    VkPipelineColorBlendAttachmentState attachment{};
    attachment.colorWriteMask = draw.color.write_mask;
    attachment.blendEnable = draw.color.blend_enable;
    if (draw.color.blend_enable) {
        attachment.srcColorBlendFactor = kBlendFactors[draw.color.factors[0] - 1];
        attachment.dstColorBlendFactor = kBlendFactors[draw.color.factors[1] - 1];
        attachment.srcAlphaBlendFactor = kBlendFactors[draw.color.factors[2] - 1];
        attachment.dstAlphaBlendFactor = kBlendFactors[draw.color.factors[3] - 1];
        attachment.colorBlendOp = static_cast<VkBlendOp>(draw.color.equations[0] - 1);
        attachment.alphaBlendOp = static_cast<VkBlendOp>(draw.color.equations[1] - 1);
    }
    VkPipelineColorBlendStateCreateInfo blend{};
    blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    blend.attachmentCount = 1;
    blend.pAttachments = &attachment;
    VkPipelineDepthStencilStateCreateInfo depth_stencil{};
    depth_stencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    depth_stencil.front.compareMask = depth_stencil.back.compareMask = UINT32_MAX;
    depth_stencil.front.writeMask = depth_stencil.back.writeMask = UINT32_MAX;
    constexpr VkDynamicState states[]{
        VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE,
        VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
        VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP,
    };
    VkPipelineDynamicStateCreateInfo dynamic{};
    dynamic.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dynamic.dynamicStateCount = std::size(states);
    dynamic.pDynamicStates = states;
    VkPipelineRenderingCreateInfo rendering{};
    rendering.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachmentFormats = &format;

    VkGraphicsPipelineCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    info.pNext = &rendering;
    info.stageCount = 2;
    info.pStages = stages;
    info.pVertexInputState = &vertex_input;
    info.pInputAssemblyState = &assembly;
    info.pViewportState = &viewport;
    info.pRasterizationState = &raster;
    info.pMultisampleState = &samples;
    info.pDepthStencilState = &depth_stencil;
    info.pColorBlendState = &blend;
    info.pDynamicState = &dynamic;
    info.layout = pipeline_layout;
    VkPipeline pipeline = VK_NULL_HANDLE;
    const auto result = vk.CreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline);
    vk.DestroyShaderModule(device, *frag, nullptr);
    vk.DestroyShaderModule(device, *vert, nullptr);
    BIWA_RETURN_IF_ERROR(VkCheck(result, "vkCreateGraphicsPipelines"));
    return pipeline;
}

void VulkanFrame::Impl::RecordDraws(const FrameAttachment& target, VkClearColorValue clear,
                                    std::span<const FrameDraw> draws, std::span<const VkPipeline> draw_pipelines) const {
    VkRenderingAttachmentInfo attachment{};
    attachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    attachment.imageView = target.view;
    attachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachment.clearValue.color = clear;
    VkRenderingInfo render{};
    render.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    render.renderArea.extent = target.extent;
    render.layerCount = 1;
    render.colorAttachmentCount = 1;
    render.pColorAttachments = &attachment;
    vk.CmdBeginRendering(commands, &render);

    for (std::size_t i = 0; i < draws.size(); ++i) {
        const auto& draw = draws[i];
        const auto& raster = draw.raster;
        vk.CmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, draw_pipelines[i]);
        const auto viewport = DrawViewport(raster, target.extent);
        const auto scissor = DrawScissor(raster, target.extent);
        vk.CmdSetViewport(commands, 0, 1, &viewport);
        vk.CmdSetScissor(commands, 0, 1, &scissor);
        vk.CmdSetCullMode(commands, raster.cull_face);
        vk.CmdSetFrontFace(commands, raster.counter_clockwise ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE);
        vk.CmdSetPrimitiveTopology(commands, kTriangleTopologies[raster.primitive - 4]);
        vk.CmdSetDepthTestEnable(commands, raster.depth_test);
        vk.CmdSetDepthWriteEnable(commands, raster.depth_write);
        vk.CmdSetDepthCompareOp(commands, static_cast<VkCompareOp>(raster.depth_compare - 1));
        vk.CmdSetStencilTestEnable(commands, raster.stencil_test);
        for (std::uint32_t face = 0; face < raster.stencil.size(); ++face) {
            const auto stencil = raster.stencil[face];
            vk.CmdSetStencilOp(commands, 1u << face, static_cast<VkStencilOp>(((stencil >> 4) & 15) - 1),
                               static_cast<VkStencilOp>(((stencil >> 12) & 15) - 1),
                               static_cast<VkStencilOp>(((stencil >> 8) & 15) - 1),
                               static_cast<VkCompareOp>((stencil & 15) - 1));
        }
        if (ReadsDriverConstants(draw)) {
            const auto offset = (i * kShaderStages.size()) * driver_stride;
            const std::uint32_t offsets[]{static_cast<std::uint32_t>(offset),
                                          static_cast<std::uint32_t>(offset + driver_stride)};
            vk.CmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout,
                                     0, 1, &driver_set, std::size(offsets), offsets);
        }
        const VkDeviceSize buffer_offset = draw.vertex_offset;
        vk.CmdBindVertexBuffers(commands, 0, 1, &vertex_buffer.buffer, &buffer_offset);
        vk.CmdDraw(commands, draw.vertex_count, draw.instance_count, 0, draw.base_instance);
    }
    vk.CmdEndRendering(commands);
}

void VulkanFrame::Impl::Transition(VkImage target, VkImageLayout before, VkImageLayout after,
                                   VkPipelineStageFlags before_stage, VkPipelineStageFlags after_stage,
                                   VkAccessFlags before_access, VkAccessFlags after_access) const {
    VkImageMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.srcAccessMask = before_access;
    barrier.dstAccessMask = after_access;
    barrier.oldLayout = before;
    barrier.newLayout = after;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = target;
    barrier.subresourceRange = kColorRange;
    vk.CmdPipelineBarrier(commands, before_stage, after_stage, 0, 0, nullptr, 0, nullptr, 1, &barrier);
}

Status VulkanFrame::Impl::Record(const FrameAttachment& target, const Rgba8& color,
                                  std::size_t vertex_bytes, std::span<const FrameDraw> draws,
                                  std::span<const VkPipeline> draw_pipelines, VkImage present_image) {
    BIWA_RETURN_IF_ERROR(VkCheck(vk.ResetCommandPool(device, pool, 0), "vkResetCommandPool"));
    VkCommandBufferBeginInfo begin{};
    begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    BIWA_RETURN_IF_ERROR(VkCheck(vk.BeginCommandBuffer(commands, &begin), "vkBeginCommandBuffer"));

    const auto layout = target.view ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    const auto stage = target.view ? VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT : VK_PIPELINE_STAGE_TRANSFER_BIT;
    const auto access = target.view ? VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT : VK_ACCESS_TRANSFER_WRITE_BIT;
    Transition(target.image, VK_IMAGE_LAYOUT_UNDEFINED, layout, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, stage, 0, access);
    VkClearColorValue value{};
    for (std::size_t i = 0; i < color.size(); ++i) {
        value.float32[i] = color[i] / 255.0f;
    }
    if (!draws.empty()) {
        const VkBufferCopy copy{0, 0, vertex_bytes};
        vk.CmdCopyBuffer(commands, vertex_upload.buffer, vertex_buffer.buffer, 1, &copy);
        VkBufferMemoryBarrier ready{};
        ready.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        ready.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        ready.dstAccessMask = VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT;
        ready.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        ready.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        ready.buffer = vertex_buffer.buffer;
        ready.size = copy.size;
        vk.CmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_VERTEX_INPUT_BIT,
                              0, 0, nullptr, 1, &ready, 0, nullptr);
    }
    if (target.view) {
        RecordDraws(target, value, draws, draw_pipelines);
    } else {
        vk.CmdClearColorImage(commands, target.image, layout, &value, 1, &kColorRange);
    }
    Transition(target.image, layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
               stage, VK_PIPELINE_STAGE_TRANSFER_BIT, access, VK_ACCESS_TRANSFER_READ_BIT);
#ifdef _WIN32
    if (present_image) {
        Transition(present_image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
        VkImageBlit blit{};
        blit.srcSubresource = blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.srcOffsets[1] = {static_cast<std::int32_t>(target.extent.width),
                              static_cast<std::int32_t>(target.extent.height), 1};
        blit.dstOffsets[1] = {static_cast<std::int32_t>(swapchain_extent.width),
                              static_cast<std::int32_t>(swapchain_extent.height), 1};
        vk.CmdBlitImage(commands, target.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, present_image,
                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);
        Transition(present_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                   VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                   VK_ACCESS_TRANSFER_WRITE_BIT, 0);
    } else
#else
    (void)present_image;
#endif
    {
        VkBufferImageCopy copies[2]{};
        copies[0].imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copies[0].imageOffset = {static_cast<std::int32_t>(target.extent.width / 2),
                                 static_cast<std::int32_t>(target.extent.height / 2), 0};
        copies[0].imageExtent = {1, 1, 1};
        copies[1] = copies[0];
        copies[1].bufferOffset = sizeof(Rgba8);
        copies[1].imageOffset = {0, 0, 0};
        vk.CmdCopyImageToBuffer(commands, target.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback.buffer, 2, copies);
        VkBufferMemoryBarrier host{};
        host.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        host.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        host.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        host.buffer = readback.buffer;
        host.size = VK_WHOLE_SIZE;
        vk.CmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0,
                              0, nullptr, 1, &host, 0, nullptr);
    }
    return VkCheck(vk.EndCommandBuffer(commands), "vkEndCommandBuffer");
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

Result<FramePixels> VulkanFrame::Impl::ReadPixels() const {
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
    FramePixels pixels{};
    static_assert(sizeof(pixels) == 2 * sizeof(Rgba8));
    std::memcpy(&pixels, mapped, sizeof(pixels));
    vk.UnmapMemory(device, readback.memory);
    return pixels;
}

#ifdef _WIN32
Status VulkanFrame::Impl::CreateSurface() {
    const HINSTANCE module = GetModuleHandleW(nullptr);
    auto opened = OpenWindow(module);
    if (!opened) {
        return std::unexpected(std::move(opened).error());
    }
    window = *opened;
    VkWin32SurfaceCreateInfoKHR info{};
    info.sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR;
    info.hinstance = module;
    info.hwnd = window;
    return VkCheck(vk.CreateWin32SurfaceKHR(instance, &info, nullptr, &surface), "vkCreateWin32SurfaceKHR");
}

Status VulkanFrame::Impl::CreateSwapchain() {
    const auto formats = List<VkSurfaceFormatKHR>(
        [&](auto* size, auto* data) { return vk.GetPhysicalDeviceSurfaceFormatsKHR(choice.device, surface, size, data); },
        "vkGetPhysicalDeviceSurfaceFormatsKHR");
    if (!formats) {
        return std::unexpected(formats.error());
    }
    constexpr std::array preferred{VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM,
                                   VK_FORMAT_B8G8R8A8_SRGB, VK_FORMAT_R8G8B8A8_SRGB};
    std::optional<VkSurfaceFormatKHR> selected;
    for (const auto format : preferred) {
        if (default_format == FrameColorFormat::kRgba8Srgb &&
            format != VK_FORMAT_B8G8R8A8_SRGB && format != VK_FORMAT_R8G8B8A8_SRGB) {
            continue;
        }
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

    VkSurfaceCapabilitiesKHR caps{};
    BIWA_RETURN_IF_ERROR(VkCheck(vk.GetPhysicalDeviceSurfaceCapabilitiesKHR(choice.device, surface, &caps),
                                 "vkGetPhysicalDeviceSurfaceCapabilitiesKHR"));
    if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        return Fail(Errc::kUnsupported, "the Win32 surface does not support copying to the swapchain");
    }
    VkExtent2D extent = caps.currentExtent;
    if (extent.width == UINT32_MAX) {
        RECT client{};
        if (!GetClientRect(window, &client)) {
            return Failf(Errc::kIo, "GetClientRect failed (Win32 error {})", GetLastError());
        }
        extent.width = std::clamp(static_cast<std::uint32_t>(std::max<LONG>(0, client.right - client.left)),
                                  caps.minImageExtent.width, caps.maxImageExtent.width);
        extent.height = std::clamp(static_cast<std::uint32_t>(std::max<LONG>(0, client.bottom - client.top)),
                                   caps.minImageExtent.height, caps.maxImageExtent.height);
    }
    if (extent.width == 0 || extent.height == 0) {
        return Fail(Errc::kIo, "the Win32 surface has zero extent");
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
    info.surface = surface;
    info.minImageCount = std::max({caps.minImageCount, preferred_images, 2u});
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
    info.clipped = VK_TRUE;
    BIWA_RETURN_IF_ERROR(VkCheck(vk.CreateSwapchainKHR(device, &info, nullptr, &swapchain), "vkCreateSwapchainKHR"));
    auto images = List<VkImage>(
        [&](auto* size, auto* data) { return vk.GetSwapchainImagesKHR(device, swapchain, size, data); },
        "vkGetSwapchainImagesKHR");
    if (!images) {
        return std::unexpected(std::move(images).error());
    }
    if (images->empty()) {
        return Fail(Errc::kIo, "vkGetSwapchainImagesKHR returned no images");
    }
    swapchain_images = std::move(*images);
    swapchain_extent = extent;
    return {};
}

Result<std::uint32_t> VulkanFrame::Impl::Acquire() {
    std::uint32_t index = 0;
    BIWA_RETURN_IF_ERROR(VkCheck(vk.ResetFences(device, 1, &fence), "vkResetFences"));
    const auto result = vk.AcquireNextImageKHR(device, swapchain, UINT64_C(5'000'000'000),
                                               VK_NULL_HANDLE, fence, &index);
    if (result != VK_SUBOPTIMAL_KHR) {
        BIWA_RETURN_IF_ERROR(VkCheck(result, "vkAcquireNextImageKHR"));
    }
    BIWA_RETURN_IF_ERROR(VkCheck(vk.WaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX),
                                 "wait for swapchain image acquisition"));
    return index;
}

Status VulkanFrame::Impl::Present(std::uint32_t index) {
    VkPresentInfoKHR present{};
    present.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    present.swapchainCount = 1;
    present.pSwapchains = &swapchain;
    present.pImageIndices = &index;
    const auto result = vk.QueuePresentKHR(queue, &present);
    if (result == VK_SUBOPTIMAL_KHR) {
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
                                        std::uint32_t preferred_images, FrameColorFormat format) {
    if (extent.width == 0 || extent.height == 0) {
        return Fail(Errc::kInvalidArgument, "a Vulkan frame must have a nonzero extent");
    }
    auto impl = std::make_unique<Impl>(mode, extent, pipeline, preferred_images, format);
    BIWA_RETURN_IF_ERROR(impl->Initialize());
    return VulkanFrame(std::move(impl));
}

Result<std::optional<FramePixels>> VulkanFrame::Impl::Render(std::uint64_t key, FrameExtent extent, FrameColorFormat format, const Rgba8& color,
                                                            std::span<const std::byte> vertices,
                                                            std::span<const FrameDraw> draws, FrameColorFormat view_format) {
    const bool use_view = !draws.empty() || view_format != format;
    if (use_view && !draw_enabled) {
        return Fail(Errc::kUnsupported, "the Vulkan frame target has no draw pipeline");
    }
    for (const auto& draw : draws) {
        const bool programmable = draw.shaders[0] != nullptr;
        const auto& raster = draw.raster;
        const auto viewport = DrawViewport(raster, {extent.width, extent.height});
        if (raster.cull_face > 3 || raster.primitive < 4 || raster.primitive > 6 ||
            raster.depth_compare < 1 || raster.depth_compare > 8 || raster.depth_test || raster.stencil_test ||
            viewport.width <= 0 || viewport.height >= 0 || viewport.width > limits.maxViewportDimensions[0] ||
            -viewport.height > limits.maxViewportDimensions[1] ||
            viewport.x < limits.viewportBoundsRange[0] || viewport.x + viewport.width > limits.viewportBoundsRange[1] ||
            viewport.y + viewport.height < limits.viewportBoundsRange[0] || viewport.y > limits.viewportBoundsRange[1]) {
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
        if (draw.color.write_mask > 15 ||
            (draw.color.blend_enable &&
             (!std::ranges::all_of(draw.color.factors, [](auto f) { return f >= 1 && f <= kBlendFactors.size(); }) ||
              !std::ranges::all_of(draw.color.equations, [](auto op) { return op >= 1 && op <= 5; })))) {
            return Fail(Errc::kInvalidArgument, "invalid Vulkan blend state");
        }
        const auto position_end = std::uint64_t{draw.layout.position_offset} + 2 * sizeof(float);
        const auto last_bytes = programmable ? position_end : sizeof(DrawVertex);
        if (programmable != (draw.shaders[1] != nullptr) ||
            (!programmable && draw.layout != VertexLayout{}) ||
            (programmable && (draw.shaders[0]->stage != ShaderStage::kVertex ||
                              draw.shaders[1]->stage != ShaderStage::kFragment)) ||
            draw.layout.stride < last_bytes || draw.layout.stride > limits.maxVertexInputBindingStride ||
            draw.layout.position_offset > limits.maxVertexInputAttributeOffset ||
            draw.layout.stride % 4 || draw.layout.position_offset % 4 ||
            draw.vertex_count == 0 || draw.vertex_offset % 4 || vertices.size() % 4 ||
            draw.vertex_offset > vertices.size() ||
            std::uint64_t{draw.vertex_count - 1} * draw.layout.stride + last_bytes >
                vertices.size() - draw.vertex_offset) {
            return Fail(Errc::kInvalidArgument, "invalid Vulkan draw layout, shaders, or vertex range");
        }
    }
    const auto pipelines_for_draws = PrepareDraws(draws, ColorFormat(view_format));
    if (!pipelines_for_draws) {
        return std::unexpected(pipelines_for_draws.error());
    }
    BIWA_RETURN_IF_ERROR(UploadVertices(vertices));
    BIWA_RETURN_IF_ERROR(UploadDriverConstants(draws));
    const auto attachment = ColorImage(key, extent, ColorFormat(format), ColorFormat(view_format), use_view);
    if (!attachment) {
        return std::unexpected(attachment.error());
    }
#ifdef _WIN32
    if (mode == FrameMode::kWindow) {
        const auto index = Acquire();
        if (!index) {
            return std::unexpected(index.error());
        }
        BIWA_RETURN_IF_ERROR(Record(*attachment, color, vertices.size(), draws, *pipelines_for_draws,
                                    swapchain_images[*index]));
        BIWA_RETURN_IF_ERROR(Submit());
        BIWA_RETURN_IF_ERROR(Present(*index));
        return std::nullopt;
    }
#endif
    BIWA_RETURN_IF_ERROR(Record(*attachment, color, vertices.size(), draws, *pipelines_for_draws, VK_NULL_HANDLE));
    BIWA_RETURN_IF_ERROR(Submit());
    return ReadPixels().transform([](FramePixels pixels) { return std::optional(pixels); });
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
    const FrameDraw draw{.vertex_count = static_cast<std::uint32_t>(triangles.size() * 3)};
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
    auto result = impl_->Render(texture, extent, format, background, vertices, draws, view_format.value_or(format));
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

void VulkanFrame::WaitForClose() {
#ifdef _WIN32
    if (impl_ && impl_->window) {
        MSG message{};
        while (GetMessageW(&message, nullptr, 0, 0) > 0) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    }
#endif
}

}  // namespace biwa::graphics
