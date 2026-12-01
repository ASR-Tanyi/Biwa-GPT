// SPDX-License-Identifier: GPL-3.0-or-later

#include "biwa/graphics/frame.h"

#include <algorithm>
#include <cstring>
#include <ranges>
#include <string_view>
#include <utility>
#include <vector>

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
    explicit Impl(FrameMode target, FrameExtent size) : mode(target), offscreen_extent(size) {}
    ~Impl();

    Status Initialize();
    Status ChooseDevice();
    Status CreateDevice();
    Status CreateOffscreen();
    Result<std::uint32_t> MemoryType(std::uint32_t bits, VkMemoryPropertyFlags required,
                                      VkMemoryPropertyFlags preferred) const;
    void Transition(VkImage target, VkImageLayout before, VkImageLayout after,
                    VkPipelineStageFlags before_stage, VkPipelineStageFlags after_stage,
                    VkAccessFlags before_access, VkAccessFlags after_access) const;
    Status Record(VkImage target, const Rgba8& color);
    Result<std::optional<Rgba8>> RenderClear(const Rgba8& color);
    Status Submit();
    Result<Rgba8> ReadPixel() const;
#ifdef _WIN32
    Status CreateSurface();
    Status CreateSwapchain();
    Result<std::uint32_t> Acquire();
    Status Present(std::uint32_t index);
#endif

    const FrameMode mode;
    const FrameExtent offscreen_extent;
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
    VkDeviceMemory image_memory = VK_NULL_HANDLE;
    VkBuffer readback = VK_NULL_HANDLE;
    VkDeviceMemory readback_memory = VK_NULL_HANDLE;
    bool coherent = false;
#ifdef _WIN32
    HWND window = nullptr;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    std::vector<VkImage> swapchain_images;
#endif
};

VulkanFrame::Impl::~Impl() {
    if (device) {
        vk.DeviceWaitIdle(device);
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
        if (readback) {
            vk.DestroyBuffer(device, readback, nullptr);
        }
        if (readback_memory) {
            vk.FreeMemory(device, readback_memory, nullptr);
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
            if (!(capabilities.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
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
    target.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    target.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    target.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    BIWA_RETURN_IF_ERROR(VkCheck(vk.CreateImage(device, &target, nullptr, &image), "vkCreateImage"));

    VkMemoryRequirements requirements{};
    vk.GetImageMemoryRequirements(device, image, &requirements);
    const auto image_type = MemoryType(requirements.memoryTypeBits, 0, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (!image_type) {
        return std::unexpected(image_type.error());
    }
    VkMemoryAllocateInfo allocate{};
    allocate.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocate.allocationSize = requirements.size;
    allocate.memoryTypeIndex = *image_type;
    BIWA_RETURN_IF_ERROR(VkCheck(vk.AllocateMemory(device, &allocate, nullptr, &image_memory), "allocate image memory"));
    BIWA_RETURN_IF_ERROR(VkCheck(vk.BindImageMemory(device, image, image_memory, 0), "vkBindImageMemory"));

    VkBufferCreateInfo buffer{};
    buffer.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    buffer.size = sizeof(Rgba8);
    buffer.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    buffer.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    BIWA_RETURN_IF_ERROR(VkCheck(vk.CreateBuffer(device, &buffer, nullptr, &readback), "vkCreateBuffer"));
    vk.GetBufferMemoryRequirements(device, readback, &requirements);
    const auto host_type = MemoryType(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                                      VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (!host_type) {
        return std::unexpected(host_type.error());
    }
    coherent = (memory.memoryTypes[*host_type].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
    allocate.allocationSize = requirements.size;
    allocate.memoryTypeIndex = *host_type;
    BIWA_RETURN_IF_ERROR(
        VkCheck(vk.AllocateMemory(device, &allocate, nullptr, &readback_memory), "allocate readback memory"));
    return VkCheck(vk.BindBufferMemory(device, readback, readback_memory, 0), "vkBindBufferMemory");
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

Status VulkanFrame::Impl::Record(VkImage target, const Rgba8& color) {
    BIWA_RETURN_IF_ERROR(VkCheck(vk.ResetCommandPool(device, pool, 0), "vkResetCommandPool"));
    VkCommandBufferBeginInfo begin{};
    begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    BIWA_RETURN_IF_ERROR(VkCheck(vk.BeginCommandBuffer(commands, &begin), "vkBeginCommandBuffer"));

    Transition(target, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
               VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkClearColorValue value{};
    for (std::size_t i = 0; i < color.size(); ++i) {
        value.float32[i] = color[i] / 255.0f;
    }
    vk.CmdClearColorImage(commands, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &value, 1, &kColorRange);
    if (mode == FrameMode::kWindow) {
        Transition(target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                   VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, 0);
    } else {
        Transition(target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                   VK_ACCESS_TRANSFER_READ_BIT);
        VkBufferImageCopy copy{};
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.imageOffset = {static_cast<std::int32_t>(offscreen_extent.width / 2),
                            static_cast<std::int32_t>(offscreen_extent.height / 2), 0};
        copy.imageExtent = {1, 1, 1};
        vk.CmdCopyImageToBuffer(commands, target, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback, 1, &copy);
        VkBufferMemoryBarrier host{};
        host.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        host.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        host.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        host.buffer = readback;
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
    return VkCheck(vk.WaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX), "wait for the Vulkan clear");
}

Result<Rgba8> VulkanFrame::Impl::ReadPixel() const {
    void* mapped = nullptr;
    BIWA_RETURN_IF_ERROR(
        VkCheck(vk.MapMemory(device, readback_memory, 0, VK_WHOLE_SIZE, 0, &mapped), "vkMapMemory"));
    if (!coherent) {
        VkMappedMemoryRange range{};
        range.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
        range.memory = readback_memory;
        range.size = VK_WHOLE_SIZE;
        const auto invalidate = VkCheck(vk.InvalidateMappedMemoryRanges(device, 1, &range),
                                        "vkInvalidateMappedMemoryRanges");
        if (!invalidate) {
            vk.UnmapMemory(device, readback_memory);
            return std::unexpected(invalidate.error());
        }
    }
    Rgba8 pixel{};
    std::memcpy(pixel.data(), mapped, pixel.size());
    vk.UnmapMemory(device, readback_memory);
    return pixel;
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
    if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        return Fail(Errc::kUnsupported, "the Win32 surface cannot receive a Vulkan clear");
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
    info.minImageCount = caps.minImageCount + (caps.maxImageCount == 0 || caps.minImageCount < caps.maxImageCount);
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

Result<VulkanFrame> VulkanFrame::Create(FrameMode mode, FrameExtent extent) {
    if (extent.width == 0 || extent.height == 0) {
        return Fail(Errc::kInvalidArgument, "a Vulkan frame must have a nonzero extent");
    }
    auto impl = std::make_unique<Impl>(mode, extent);
    BIWA_RETURN_IF_ERROR(impl->Initialize());
    return VulkanFrame(std::move(impl));
}

Result<std::optional<Rgba8>> VulkanFrame::Impl::RenderClear(const Rgba8& color) {
#ifdef _WIN32
    if (mode == FrameMode::kWindow) {
        const auto index = Acquire();
        if (!index) {
            return std::unexpected(index.error());
        }
        BIWA_RETURN_IF_ERROR(Record(swapchain_images[*index], color));
        BIWA_RETURN_IF_ERROR(Submit());
        BIWA_RETURN_IF_ERROR(Present(*index));
        return std::nullopt;
    }
#endif
    BIWA_RETURN_IF_ERROR(Record(image, color));
    BIWA_RETURN_IF_ERROR(Submit());
    return ReadPixel().transform([](const Rgba8& pixel) { return std::optional(pixel); });
}

Result<std::optional<Rgba8>> VulkanFrame::Clear(const Rgba8& color) {
    if (!impl_) {
        return Fail(Errc::kInvalidArgument, "the Vulkan frame target is closed");
    }
    auto result = impl_->RenderClear(color);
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
