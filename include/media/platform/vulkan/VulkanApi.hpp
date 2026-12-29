#pragma once
// Vulkan without a link dependency: the loader (libvulkan.so.1, vulkan-1.dll) is opened at run time, so a program that contains this
// back end still starts on a machine without Vulkan. Only the entry points used here are resolved.
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan_core.h>
#include <cstdint>
#include <initializer_list>

// Windows.h makes CreateSemaphore a macro: the member keeps its own name whatever was included before.
#pragma push_macro("CreateSemaphore")
#undef CreateSemaphore

namespace media::platform::vulkan {
#define MEDIA_VK_INSTANCE_FUNCTIONS(X) \
    X(DestroyInstance) X(EnumeratePhysicalDevices) X(GetPhysicalDeviceProperties2) X(GetPhysicalDeviceFeatures2) \
    X(GetPhysicalDeviceMemoryProperties) X(GetPhysicalDeviceQueueFamilyProperties2) X(EnumerateDeviceExtensionProperties) \
    X(GetPhysicalDeviceVideoCapabilitiesKHR) X(GetPhysicalDeviceVideoFormatPropertiesKHR) X(CreateDevice) X(GetDeviceProcAddr)
#define MEDIA_VK_DEVICE_FUNCTIONS(X) \
    X(DestroyDevice) X(GetDeviceQueue) X(DeviceWaitIdle) X(QueueSubmit2) X(AllocateMemory) X(FreeMemory) X(MapMemory) X(UnmapMemory) \
    X(InvalidateMappedMemoryRanges) X(CreateBuffer) X(DestroyBuffer) X(GetBufferMemoryRequirements) X(BindBufferMemory) \
    X(CreateImage) X(DestroyImage) X(GetImageMemoryRequirements) X(BindImageMemory) X(CreateImageView) X(DestroyImageView) \
    X(CreateSemaphore) X(DestroySemaphore) X(GetSemaphoreCounterValue) X(WaitSemaphores) \
    X(CreateCommandPool) X(DestroyCommandPool) X(AllocateCommandBuffers) X(BeginCommandBuffer) X(EndCommandBuffer) \
    X(CreateQueryPool) X(DestroyQueryPool) X(GetQueryPoolResults) X(CmdResetQueryPool) X(CmdBeginQuery) X(CmdEndQuery) \
    X(CmdPipelineBarrier2) X(CmdCopyImageToBuffer) X(CreateVideoSessionKHR) X(DestroyVideoSessionKHR) \
    X(GetVideoSessionMemoryRequirementsKHR) X(BindVideoSessionMemoryKHR) X(CreateVideoSessionParametersKHR) \
    X(DestroyVideoSessionParametersKHR) X(CmdBeginVideoCodingKHR) X(CmdEndVideoCodingKHR) X(CmdControlVideoCodingKHR) X(CmdDecodeVideoKHR)

struct Api {
    PFN_vkGetInstanceProcAddr GetInstanceProcAddr = nullptr;
    PFN_vkCreateInstance CreateInstance = nullptr;
#define X(name) PFN_vk##name name = nullptr;
    MEDIA_VK_INSTANCE_FUNCTIONS(X)
    MEDIA_VK_DEVICE_FUNCTIONS(X)
#undef X
};
#pragma pop_macro("CreateSemaphore")
enum class VideoCodec : std::uint8_t { H264, Hevc };

// One Vulkan 1.3 device able to decode video, with its decode queue and a queue that can copy pictures.
class VulkanVideoDevice final {
public:
    VulkanVideoDevice() noexcept = default;
    ~VulkanVideoDevice() noexcept { Close(); }
    VulkanVideoDevice(const VulkanVideoDevice&) = delete;
    VulkanVideoDevice& operator=(const VulkanVideoDevice&) = delete;
    // The first physical device that decodes `codec`. False (LastError) without a loader, a device or the codec.
    [[nodiscard]] bool Open(VideoCodec codec) noexcept;
    void Close() noexcept;
    [[nodiscard]] bool Decodes(VideoCodec codec) const noexcept { return (codecs_ & Operation(codec)) != 0; }
    [[nodiscard]] static VkVideoCodecOperationFlagsKHR Operation(VideoCodec codec) noexcept {
        return codec == VideoCodec::H264 ? VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR : VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR;
    }
    [[nodiscard]] const Api& Functions() const noexcept { return api_; }
    [[nodiscard]] VkPhysicalDevice Physical() const noexcept { return physical_; }
    [[nodiscard]] VkDevice Device() const noexcept { return device_; }
    [[nodiscard]] VkQueue DecodeQueue() const noexcept { return decode_; }
    [[nodiscard]] VkQueue CopyQueue() const noexcept { return copy_; }
    [[nodiscard]] std::uint32_t DecodeFamily() const noexcept { return decode_family_; }
    [[nodiscard]] std::uint32_t CopyFamily() const noexcept { return copy_family_; }
    [[nodiscard]] bool DecodeStatusQueries() const noexcept { return status_queries_; }
    // Intel's Windows driver (seen in 32.0.101.7088) reads a null reference in its media library, and the process dies, at a picture
    // without references that follows others in the same session: the decoder names an earlier picture for it (nothing reads it).
    [[nodiscard]] bool NeedsStandInReference() const noexcept { return stand_in_reference_; }
    [[nodiscard]] const char* Name() const noexcept { return name_; }
    [[nodiscard]] VkResult LastError() const noexcept { return error_; }
    // A memory type of `bits` with every `required` property, `preferred` ones too when there is one; UINT32_MAX without.
    [[nodiscard]] std::uint32_t MemoryType(std::uint32_t bits, VkMemoryPropertyFlags required, VkMemoryPropertyFlags preferred = 0) const noexcept;
    [[nodiscard]] VkMemoryPropertyFlags MemoryFlags(std::uint32_t type) const noexcept { return memory_.memoryTypes[type].propertyFlags; }
private:
    [[nodiscard]] bool Choose(VkPhysicalDevice physical, VideoCodec codec) noexcept;
    Api api_{};
    void* library_ = nullptr;
    VkInstance instance_ = VK_NULL_HANDLE;
    VkPhysicalDevice physical_ = VK_NULL_HANDLE;
    VkDevice device_ = VK_NULL_HANDLE;
    VkQueue decode_ = VK_NULL_HANDLE, copy_ = VK_NULL_HANDLE;
    std::uint32_t decode_family_ = 0, copy_family_ = 0;
    VkVideoCodecOperationFlagsKHR codecs_ = 0;
    VkPhysicalDeviceMemoryProperties memory_{};
    VkResult error_ = VK_SUCCESS;
    bool status_queries_ = false, stand_in_reference_ = false;
    char name_[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE]{};
};
}
