// SPDX-License-Identifier: GPL-3.0-or-later

#include "biwa/graphics/frame.h"

#include <algorithm>
#include <cstring>
#include <ranges>
#include <string_view>
#include <utility>
#include <vector>

#include "position_color_spirv.h"
#include "vulkan_dispatch.h"

namespace biwa::graphics {
namespace {

constexpr VkImageSubresourceRange kColorRange{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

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
    explicit Impl(FrameMode target, FrameExtent size, FramePipeline requested, std::uint32_t images)
        : mode(target), offscreen_extent(size), draw_enabled(requested == FramePipeline::kPositionColor),
          preferred_images(images) {}
    ~Impl();

    Status Initialize();
    Status ChooseDevice();
    Status CreateDevice();
    Status CreateOffscreen();
    Status CreateBuffer(BufferAllocation& out, VkDeviceSize size, VkBufferUsageFlags usage,
                        VkMemoryPropertyFlags required, VkMemoryPropertyFlags preferred);
    void ReleaseBuffer(BufferAllocation& allocation);
    Status UploadVertices(std::span<const DrawTriangle> triangles);
    Result<VkImageView> View(VkImage target, VkFormat format);
    Status CreateDrawPipeline(VkFormat format);
    Result<VkShaderModule> Shader(std::span<const std::uint32_t> words);
    void RecordDraw(const FrameAttachment& target, VkClearColorValue clear, std::uint32_t vertex_count) const;
    VkImageUsageFlags ColorUsage() const;
    Result<std::uint32_t> MemoryType(std::uint32_t bits, VkMemoryPropertyFlags required,
                                      VkMemoryPropertyFlags preferred) const;
    void Transition(VkImage target, VkImageLayout before, VkImageLayout after,
                    VkPipelineStageFlags before_stage, VkPipelineStageFlags after_stage,
                    VkAccessFlags before_access, VkAccessFlags after_access) const;
    Status Record(const FrameAttachment& target, const Rgba8& color, std::span<const DrawTriangle> triangles);
    Result<std::optional<FramePixels>> Render(const Rgba8& color, std::span<const DrawTriangle> triangles);
    Status Submit();
    Result<FramePixels> ReadPixels() const;
#ifdef _WIN32
    Status CreateSurface();
    Status CreateSwapchain();
    Result<std::uint32_t> Acquire();
    Status Present(std::uint32_t index);
#endif

    const FrameMode mode;
    const FrameExtent offscreen_extent;
    const bool draw_enabled;
    const std::uint32_t preferred_images;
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
    VkImage image = VK_NULL_HANDLE;
    VkImageView image_view = VK_NULL_HANDLE;
    VkDeviceMemory image_memory = VK_NULL_HANDLE;
    BufferAllocation readback;
    BufferAllocation vertex_upload;
    BufferAllocation vertex_buffer;
    VkPipelineLayout pipeline_layout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
#ifdef _WIN32
    HWND window = nullptr;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    std::vector<VkImage> swapchain_images;
    std::vector<VkImageView> swapchain_views;
    VkExtent2D swapchain_extent{};
#endif
};

VulkanFrame::Impl::~Impl() {
    if (device) {
        vk.DeviceWaitIdle(device);
        if (pipeline) {
            vk.DestroyPipeline(device, pipeline, nullptr);
        }
        if (pipeline_layout) {
            vk.DestroyPipelineLayout(device, pipeline_layout, nullptr);
        }
#ifdef _WIN32
        for (const auto view : swapchain_views) {
            vk.DestroyImageView(device, view, nullptr);
        }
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
        if (image_view) {
            vk.DestroyImageView(device, image_view, nullptr);
        }
        if (image) {
            vk.DestroyImage(device, image, nullptr);
        }
        if (image_memory) {
            vk.FreeMemory(device, image_memory, nullptr);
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
    return CreateOffscreen();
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
        if (mode == FrameMode::kOffscreen &&
            (offscreen_extent.width > properties.limits.maxImageDimension2D ||
             offscreen_extent.height > properties.limits.maxImageDimension2D)) {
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
            if ((capabilities.supportedUsageFlags & ColorUsage()) != ColorUsage()) {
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

Status VulkanFrame::Impl::UploadVertices(std::span<const DrawTriangle> triangles) {
    if (triangles.empty()) {
        return {};
    }
    if (triangles.size() > UINT32_MAX / 3) {
        return Fail(Errc::kInvalidArgument, "too many vertices in the frame");
    }
    if (vertex_buffer.size < triangles.size_bytes()) {
        // The preceding frame completed its fence before returning to the guest.
        ReleaseBuffer(vertex_buffer);
        ReleaseBuffer(vertex_upload);
        const auto size = std::max<VkDeviceSize>(triangles.size_bytes(), 64 * 1024);
        BIWA_RETURN_IF_ERROR(CreateBuffer(vertex_upload, size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, VK_MEMORY_PROPERTY_HOST_COHERENT_BIT));
        BIWA_RETURN_IF_ERROR(CreateBuffer(vertex_buffer, size,
            VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0));
    }
    void* mapped = nullptr;
    BIWA_RETURN_IF_ERROR(VkCheck(vk.MapMemory(device, vertex_upload.memory, 0, VK_WHOLE_SIZE, 0, &mapped),
                                 "map vertex upload"));
    std::memcpy(mapped, triangles.data(), triangles.size_bytes());
    Status flush;
    if (!vertex_upload.coherent) {
        VkMappedMemoryRange range{};
        range.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
        range.memory = vertex_upload.memory;
        range.size = VK_WHOLE_SIZE;
        flush = VkCheck(vk.FlushMappedMemoryRanges(device, 1, &range), "flush vertex upload");
    }
    vk.UnmapMemory(device, vertex_upload.memory);
    return flush;
}

Status VulkanFrame::Impl::CreateOffscreen() {
    VkImageCreateInfo target{};
    target.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    target.imageType = VK_IMAGE_TYPE_2D;
    target.format = VK_FORMAT_R8G8B8A8_UNORM;
    target.extent = {offscreen_extent.width, offscreen_extent.height, 1};
    target.mipLevels = 1;
    target.arrayLayers = 1;
    target.samples = VK_SAMPLE_COUNT_1_BIT;
    target.tiling = VK_IMAGE_TILING_OPTIMAL;
    target.usage = ColorUsage() | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    target.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    target.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    BIWA_RETURN_IF_ERROR(VkCheck(vk.CreateImage(device, &target, nullptr, &image), "vkCreateImage"));

    VkMemoryRequirements requirements{};
    vk.GetImageMemoryRequirements(device, image, &requirements);
    const auto image_type = MemoryType(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
    if (!image_type) {
        return std::unexpected(image_type.error());
    }
    VkMemoryAllocateInfo allocate{};
    allocate.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocate.allocationSize = requirements.size;
    allocate.memoryTypeIndex = *image_type;
    BIWA_RETURN_IF_ERROR(VkCheck(vk.AllocateMemory(device, &allocate, nullptr, &image_memory), "allocate image memory"));
    BIWA_RETURN_IF_ERROR(VkCheck(vk.BindImageMemory(device, image, image_memory, 0), "vkBindImageMemory"));

    BIWA_RETURN_IF_ERROR(CreateBuffer(readback, 2 * sizeof(Rgba8), VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, VK_MEMORY_PROPERTY_HOST_COHERENT_BIT));
    if (draw_enabled) {
        const auto view = View(image, target.format);
        if (!view) {
            return std::unexpected(view.error());
        }
        image_view = *view;
        return CreateDrawPipeline(target.format);
    }
    return {};
}

VkImageUsageFlags VulkanFrame::Impl::ColorUsage() const {
    return VK_IMAGE_USAGE_TRANSFER_DST_BIT | (draw_enabled ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : 0);
}

Result<VkImageView> VulkanFrame::Impl::View(VkImage target, VkFormat format) {
    VkImageViewCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    info.image = target;
    info.viewType = VK_IMAGE_VIEW_TYPE_2D;
    info.format = format;
    info.subresourceRange = kColorRange;
    VkImageView view = VK_NULL_HANDLE;
    BIWA_RETURN_IF_ERROR(VkCheck(vk.CreateImageView(device, &info, nullptr, &view), "vkCreateImageView"));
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

Status VulkanFrame::Impl::CreateDrawPipeline(VkFormat format) {
    VkPipelineLayoutCreateInfo layout_info{};
    layout_info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    BIWA_RETURN_IF_ERROR(
        VkCheck(vk.CreatePipelineLayout(device, &layout_info, nullptr, &pipeline_layout), "vkCreatePipelineLayout"));

    const auto vert = Shader(kPositionColorVertex);
    if (!vert) {
        return std::unexpected(vert.error());
    }
    const auto frag = Shader(kPositionColorFragment);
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

    VkPipelineVertexInputStateCreateInfo vertex_input{};
    vertex_input.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    constexpr VkVertexInputBindingDescription binding{0, sizeof(DrawVertex), VK_VERTEX_INPUT_RATE_VERTEX};
    constexpr VkVertexInputAttributeDescription attributes[]{
        {0, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(DrawVertex, x)},
        {1, 0, VK_FORMAT_R8G8B8A8_UNORM, offsetof(DrawVertex, color)},
    };
    vertex_input.vertexBindingDescriptionCount = 1;
    vertex_input.pVertexBindingDescriptions = &binding;
    vertex_input.vertexAttributeDescriptionCount = std::size(attributes);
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
    attachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo blend{};
    blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    blend.attachmentCount = 1;
    blend.pAttachments = &attachment;
    constexpr VkDynamicState states[]{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamic{};
    dynamic.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dynamic.dynamicStateCount = 2;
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
    info.pColorBlendState = &blend;
    info.pDynamicState = &dynamic;
    info.layout = pipeline_layout;
    const auto result = vk.CreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline);
    vk.DestroyShaderModule(device, *frag, nullptr);
    vk.DestroyShaderModule(device, *vert, nullptr);
    return VkCheck(result, "vkCreateGraphicsPipelines");
}

void VulkanFrame::Impl::RecordDraw(const FrameAttachment& target, VkClearColorValue clear,
                                   std::uint32_t vertex_count) const {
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
    vk.CmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);

    const auto width = static_cast<float>(target.extent.width);
    const auto height = static_cast<float>(target.extent.height);
    const VkViewport viewport{0, height, width, -height, 0, 1};
    const VkRect2D scissor{{0, 0}, target.extent};
    vk.CmdSetViewport(commands, 0, 1, &viewport);
    vk.CmdSetScissor(commands, 0, 1, &scissor);
    constexpr VkDeviceSize buffer_offset = 0;
    vk.CmdBindVertexBuffers(commands, 0, 1, &vertex_buffer.buffer, &buffer_offset);
    vk.CmdDraw(commands, vertex_count, 1, 0, 0);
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
                                  std::span<const DrawTriangle> triangles) {
    BIWA_RETURN_IF_ERROR(VkCheck(vk.ResetCommandPool(device, pool, 0), "vkResetCommandPool"));
    VkCommandBufferBeginInfo begin{};
    begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    BIWA_RETURN_IF_ERROR(VkCheck(vk.BeginCommandBuffer(commands, &begin), "vkBeginCommandBuffer"));

    const bool draw = !triangles.empty();
    const auto layout = draw ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    const auto stage = draw ? VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT : VK_PIPELINE_STAGE_TRANSFER_BIT;
    const auto access = draw ? VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT : VK_ACCESS_TRANSFER_WRITE_BIT;
    Transition(target.image, VK_IMAGE_LAYOUT_UNDEFINED, layout, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, stage, 0, access);
    VkClearColorValue value{};
    for (std::size_t i = 0; i < color.size(); ++i) {
        value.float32[i] = color[i] / 255.0f;
    }
    if (draw) {
        const VkBufferCopy copy{0, 0, triangles.size_bytes()};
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
        RecordDraw(target, value, static_cast<std::uint32_t>(triangles.size() * 3));
    } else {
        vk.CmdClearColorImage(commands, target.image, layout, &value, 1, &kColorRange);
    }
    if (mode == FrameMode::kWindow) {
        Transition(target.image, layout, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                   stage, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, access, 0);
    } else {
        Transition(target.image, layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   stage, VK_PIPELINE_STAGE_TRANSFER_BIT, access, VK_ACCESS_TRANSFER_READ_BIT);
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
        const auto it = std::ranges::find_if(*formats, [format](const VkSurfaceFormatKHR& candidate) {
            return candidate.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR && candidate.format == format;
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
    if ((caps.supportedUsageFlags & ColorUsage()) != ColorUsage()) {
        return Fail(Errc::kUnsupported, "the Win32 surface does not support the requested color usage");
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
    info.imageUsage = ColorUsage();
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
    if (draw_enabled) {
        swapchain_views.reserve(swapchain_images.size());
        for (const auto image : swapchain_images) {
            const auto view = View(image, selected->format);
            if (!view) {
                return std::unexpected(view.error());
            }
            swapchain_views.push_back(*view);
        }
        return CreateDrawPipeline(selected->format);
    }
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
                                        std::uint32_t preferred_images) {
    if (extent.width == 0 || extent.height == 0) {
        return Fail(Errc::kInvalidArgument, "a Vulkan frame must have a nonzero extent");
    }
    auto impl = std::make_unique<Impl>(mode, extent, pipeline, preferred_images);
    BIWA_RETURN_IF_ERROR(impl->Initialize());
    return VulkanFrame(std::move(impl));
}

Result<std::optional<FramePixels>> VulkanFrame::Impl::Render(const Rgba8& color,
                                                            std::span<const DrawTriangle> triangles) {
    if (!triangles.empty() && !draw_enabled) {
        return Fail(Errc::kUnsupported, "the Vulkan frame target has no draw pipeline");
    }
    BIWA_RETURN_IF_ERROR(UploadVertices(triangles));
#ifdef _WIN32
    if (mode == FrameMode::kWindow) {
        const auto index = Acquire();
        if (!index) {
            return std::unexpected(index.error());
        }
        const FrameAttachment attachment{swapchain_images[*index],
                                          draw_enabled ? swapchain_views[*index] : VK_NULL_HANDLE, swapchain_extent};
        BIWA_RETURN_IF_ERROR(Record(attachment, color, triangles));
        BIWA_RETURN_IF_ERROR(Submit());
        BIWA_RETURN_IF_ERROR(Present(*index));
        return std::nullopt;
    }
#endif
    const FrameAttachment attachment{image, image_view, {offscreen_extent.width, offscreen_extent.height}};
    BIWA_RETURN_IF_ERROR(Record(attachment, color, triangles));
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
    if (!impl_) {
        return Fail(Errc::kInvalidArgument, "the Vulkan frame target is closed");
    }
    auto result = impl_->Render(background, triangles);
    if (!result) {
        // A failed acquisition or submit may leave an image owned by the device.
        impl_.reset();
    }
    return result;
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
