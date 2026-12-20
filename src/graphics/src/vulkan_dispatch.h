// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define VK_USE_PLATFORM_WIN32_KHR
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

namespace biwa::graphics {

struct VulkanLibrary {
#ifdef _WIN32
    HMODULE handle = LoadLibraryExW(L"vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    ~VulkanLibrary() {
        if (handle) {
            FreeLibrary(handle);
        }
    }
    PFN_vkGetInstanceProcAddr GetProc() const {
        return handle ? reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(handle, "vkGetInstanceProcAddr"))
                      : nullptr;
    }
#else
    void* handle = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    ~VulkanLibrary() {
        if (handle) {
            dlclose(handle);
        }
    }
    PFN_vkGetInstanceProcAddr GetProc() const {
        return handle ? reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(handle, "vkGetInstanceProcAddr")) : nullptr;
    }
#endif

    VulkanLibrary() = default;
    VulkanLibrary(const VulkanLibrary&) = delete;
    VulkanLibrary& operator=(const VulkanLibrary&) = delete;
};

#define BIWA_VK_INSTANCE(F)                \
    F(DestroyInstance)                    \
    F(EnumeratePhysicalDevices)            \
    F(GetPhysicalDeviceFeatures2)          \
    F(GetPhysicalDeviceProperties2)        \
    F(GetPhysicalDeviceFormatProperties)   \
    F(GetPhysicalDeviceMemoryProperties)   \
    F(GetPhysicalDeviceQueueFamilyProperties) \
    F(EnumerateDeviceExtensionProperties)  \
    F(CreateDevice)                       \
    F(GetDeviceProcAddr)

#define BIWA_VK_DEVICE(F)        \
    F(DestroyDevice)             \
    F(DeviceWaitIdle)            \
    F(GetDeviceQueue)            \
    F(CreateCommandPool)         \
    F(DestroyCommandPool)        \
    F(ResetCommandPool)          \
    F(AllocateCommandBuffers)    \
    F(BeginCommandBuffer)        \
    F(EndCommandBuffer)          \
    F(CreateFence)               \
    F(DestroyFence)              \
    F(ResetFences)               \
    F(WaitForFences)             \
    F(QueueSubmit)               \
    F(CreateImage)               \
    F(DestroyImage)              \
    F(GetImageMemoryRequirements) \
    F(BindImageMemory)           \
    F(CreateBuffer)              \
    F(DestroyBuffer)             \
    F(GetBufferMemoryRequirements) \
    F(BindBufferMemory)          \
    F(AllocateMemory)            \
    F(FreeMemory)                \
    F(MapMemory)                 \
    F(UnmapMemory)               \
    F(FlushMappedMemoryRanges)   \
    F(InvalidateMappedMemoryRanges) \
    F(CmdPipelineBarrier)        \
    F(CmdClearColorImage)        \
    F(CmdCopyImageToBuffer)       \
    F(CmdCopyBufferToImage)       \
    F(CmdCopyImage)               \
    F(CmdBlitImage)               \
    F(CmdCopyBuffer)              \
    F(CreateImageView)            \
    F(DestroyImageView)           \
    F(CreateSampler)        \
    F(DestroySampler)        \
    F(CreateShaderModule)        \
    F(DestroyShaderModule)       \
    F(CreatePipelineCache)       \
    F(GetPipelineCacheData)      \
    F(DestroyPipelineCache)      \
    F(CreatePipelineLayout)      \
    F(DestroyPipelineLayout)     \
    F(CreateDescriptorSetLayout) \
    F(DestroyDescriptorSetLayout) \
    F(CreateDescriptorPool)      \
    F(DestroyDescriptorPool)     \
    F(AllocateDescriptorSets)    \
    F(UpdateDescriptorSets)      \
    F(CreateGraphicsPipelines)   \
    F(CreateComputePipelines)    \
    F(DestroyPipeline)           \
    F(CmdBeginRendering)         \
    F(CmdEndRendering)           \
    F(CmdClearAttachments)       \
    F(CmdBindPipeline)           \
    F(CmdBindDescriptorSets)     \
    F(CmdPushConstants)         \
    F(CmdDispatch)               \
    F(CmdSetViewport)            \
    F(CmdSetScissor)             \
    F(CmdSetBlendConstants)      \
    F(CmdSetCullMode)            \
    F(CmdSetFrontFace)           \
    F(CmdSetPrimitiveTopology)  \
    F(CmdSetRasterizerDiscardEnable) \
    F(CmdSetDepthBiasEnable)     \
    F(CmdSetDepthBias)           \
    F(CmdSetDepthTestEnable)     \
    F(CmdSetDepthWriteEnable)    \
    F(CmdSetDepthCompareOp)      \
    F(CmdSetStencilTestEnable)   \
    F(CmdSetStencilOp)           \
    F(CmdSetStencilCompareMask)  \
    F(CmdSetStencilWriteMask)    \
    F(CmdSetStencilReference)    \
    F(CmdBindVertexBuffers)      \
    F(CmdBindIndexBuffer)        \
    F(CmdDrawIndexed)            \
    F(CmdDraw)

#ifdef _WIN32
#define BIWA_VK_SURFACE(F)                \
    F(CreateWin32SurfaceKHR)              \
    F(GetPhysicalDeviceWin32PresentationSupportKHR) \
    F(DestroySurfaceKHR)                  \
    F(GetPhysicalDeviceSurfaceSupportKHR) \
    F(GetPhysicalDeviceSurfaceCapabilitiesKHR) \
    F(GetPhysicalDeviceSurfacePresentModesKHR) \
    F(GetPhysicalDeviceSurfaceFormatsKHR)

#define BIWA_VK_SWAPCHAIN(F)   \
    F(CreateSwapchainKHR)       \
    F(DestroySwapchainKHR)      \
    F(GetSwapchainImagesKHR)    \
    F(AcquireNextImageKHR)      \
    F(QueuePresentKHR)
#endif

struct VulkanDispatch {
#define DECLARE(fn) PFN_vk##fn fn = nullptr;
    BIWA_VK_INSTANCE(DECLARE)
    BIWA_VK_DEVICE(DECLARE)
#ifdef _WIN32
    BIWA_VK_SURFACE(DECLARE)
    BIWA_VK_SWAPCHAIN(DECLARE)
#endif
#undef DECLARE

    void LoadInstance(PFN_vkGetInstanceProcAddr get, VkInstance instance, [[maybe_unused]] bool windowed) {
#define LOAD(fn) fn = reinterpret_cast<PFN_vk##fn>(get(instance, "vk" #fn));
        BIWA_VK_INSTANCE(LOAD)
#ifdef _WIN32
        if (windowed) {
            BIWA_VK_SURFACE(LOAD)
        }
#endif
#undef LOAD
    }

    void LoadDevice(VkDevice device, [[maybe_unused]] bool windowed) {
#define LOAD(fn) fn = reinterpret_cast<PFN_vk##fn>(GetDeviceProcAddr(device, "vk" #fn));
        BIWA_VK_DEVICE(LOAD)
#ifdef _WIN32
        if (windowed) {
            BIWA_VK_SWAPCHAIN(LOAD)
        }
#endif
#undef LOAD
    }
};

#undef BIWA_VK_INSTANCE
#undef BIWA_VK_DEVICE
#ifdef _WIN32
#undef BIWA_VK_SURFACE
#undef BIWA_VK_SWAPCHAIN
#endif

}  // namespace biwa::graphics
