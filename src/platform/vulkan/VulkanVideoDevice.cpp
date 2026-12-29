#include "media/platform/vulkan/VulkanApi.hpp"
#include <cstring>
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#undef CreateSemaphore
#else
#include <dlfcn.h>
#endif

namespace media::platform::vulkan {
namespace {
constexpr std::uint32_t kMaxFamilies = 16, kMaxExtensions = 512;
#if defined(_WIN32)
void* OpenLoader() noexcept { return LoadLibraryExW(L"vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32); }
void CloseLoader(void* library) noexcept { FreeLibrary(static_cast<HMODULE>(library)); }
PFN_vkGetInstanceProcAddr Entry(void* library) noexcept {
    return reinterpret_cast<PFN_vkGetInstanceProcAddr>(reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(library), "vkGetInstanceProcAddr")));
}
#else
void* OpenLoader() noexcept { return dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL); }
void CloseLoader(void* library) noexcept { dlclose(library); }
PFN_vkGetInstanceProcAddr Entry(void* library) noexcept { return reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(library, "vkGetInstanceProcAddr")); }
#endif
const char* CodecExtension(VideoCodec codec) noexcept {
    return codec == VideoCodec::H264 ? VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME : VK_KHR_VIDEO_DECODE_H265_EXTENSION_NAME;
}
}
bool VulkanVideoDevice::Open(VideoCodec codec) noexcept {
    if (library_) return false;
    auto fail = [&](VkResult result) noexcept { Close(); error_ = result; return false; };
    library_ = OpenLoader();
    if (!library_) return fail(VK_ERROR_INITIALIZATION_FAILED);
    api_.GetInstanceProcAddr = Entry(library_);
    if (!api_.GetInstanceProcAddr) return fail(VK_ERROR_INITIALIZATION_FAILED);
    api_.CreateInstance = reinterpret_cast<PFN_vkCreateInstance>(api_.GetInstanceProcAddr(nullptr, "vkCreateInstance"));
    if (!api_.CreateInstance) return fail(VK_ERROR_INITIALIZATION_FAILED);
    VkApplicationInfo application{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    application.pEngineName = "AVION"; application.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO}; info.pApplicationInfo = &application;
    auto result = api_.CreateInstance(&info, nullptr, &instance_);
    if (result != VK_SUCCESS) { instance_ = VK_NULL_HANDLE; return fail(result); }
    bool complete = true;
#define X(name) api_.name = reinterpret_cast<PFN_vk##name>(api_.GetInstanceProcAddr(instance_, "vk" #name)); \
    if (!api_.name && std::strstr(#name, "KHR") == nullptr) complete = false;
    MEDIA_VK_INSTANCE_FUNCTIONS(X)
#undef X
    if (!complete || !api_.GetPhysicalDeviceVideoCapabilitiesKHR || !api_.GetPhysicalDeviceVideoFormatPropertiesKHR) return fail(VK_ERROR_EXTENSION_NOT_PRESENT);
    VkPhysicalDevice devices[16]{}; std::uint32_t count = 16;
    result = api_.EnumeratePhysicalDevices(instance_, &count, devices);
    if (result != VK_SUCCESS && result != VK_INCOMPLETE) return fail(result);
    bool chosen = false;
    for (std::uint32_t i = 0; i < count && !chosen; ++i) chosen = Choose(devices[i], codec);
    if (!chosen) return fail(VK_ERROR_FEATURE_NOT_PRESENT);

    // Both codecs' extensions when the queue has both, so one device serves either.
    const char* extensions[5]{VK_KHR_VIDEO_QUEUE_EXTENSION_NAME, VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME};
    std::uint32_t extension_count = 2;
    for (const auto each : {VideoCodec::H264, VideoCodec::Hevc}) if (Decodes(each)) extensions[extension_count++] = CodecExtension(each);
    const float priority = 1.0f;
    VkDeviceQueueCreateInfo queues[2]{};
    for (auto& queue : queues) { queue.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO; queue.queueCount = 1; queue.pQueuePriorities = &priority; }
    queues[0].queueFamilyIndex = decode_family_; queues[1].queueFamilyIndex = copy_family_;
    VkPhysicalDeviceVulkan12Features features12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES}; features12.timelineSemaphore = VK_TRUE;
    VkPhysicalDeviceVulkan13Features features13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    features13.synchronization2 = VK_TRUE; features13.pNext = &features12;
    VkDeviceCreateInfo create{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    create.pNext = &features13; create.queueCreateInfoCount = decode_family_ == copy_family_ ? 1u : 2u; create.pQueueCreateInfos = queues;
    create.enabledExtensionCount = extension_count; create.ppEnabledExtensionNames = extensions;
    result = api_.CreateDevice(physical_, &create, nullptr, &device_);
    if (result != VK_SUCCESS) { device_ = VK_NULL_HANDLE; return fail(result); }
#define X(name) api_.name = reinterpret_cast<PFN_vk##name>(api_.GetDeviceProcAddr(device_, "vk" #name)); if (!api_.name) complete = false;
    MEDIA_VK_DEVICE_FUNCTIONS(X)
#undef X
    if (!complete) return fail(VK_ERROR_EXTENSION_NOT_PRESENT);
    api_.GetDeviceQueue(device_, decode_family_, 0, &decode_); api_.GetDeviceQueue(device_, copy_family_, 0, &copy_);
    api_.GetPhysicalDeviceMemoryProperties(physical_, &memory_);
    error_ = VK_SUCCESS; return true;
}
bool VulkanVideoDevice::Choose(VkPhysicalDevice physical, VideoCodec codec) noexcept {
    VkPhysicalDeviceDriverProperties driver{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2}; properties.pNext = &driver;
    api_.GetPhysicalDeviceProperties2(physical, &properties);
    if (properties.properties.apiVersion < VK_API_VERSION_1_3) return false;
    static VkExtensionProperties extensions[kMaxExtensions]; // Setup only, on one thread: too large for a small stack.
    std::uint32_t count = kMaxExtensions;
    const auto result = api_.EnumerateDeviceExtensionProperties(physical, nullptr, &count, extensions);
    if (result != VK_SUCCESS && result != VK_INCOMPLETE) return false;
    auto has = [&](const char* name) noexcept {
        for (std::uint32_t i = 0; i < count; ++i) if (std::strcmp(extensions[i].extensionName, name) == 0) return true;
        return false;
    };
    if (!has(VK_KHR_VIDEO_QUEUE_EXTENSION_NAME) || !has(VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME) || !has(CodecExtension(codec))) return false;
    VkPhysicalDeviceVulkan12Features features12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceVulkan13Features features13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES}; features13.pNext = &features12;
    VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2}; features.pNext = &features13;
    api_.GetPhysicalDeviceFeatures2(physical, &features);
    if (!features12.timelineSemaphore || !features13.synchronization2) return false;
    VkQueueFamilyProperties2 families[kMaxFamilies]{};
    VkQueueFamilyVideoPropertiesKHR video[kMaxFamilies]{};
    VkQueueFamilyQueryResultStatusPropertiesKHR queries[kMaxFamilies]{};
    for (std::uint32_t i = 0; i < kMaxFamilies; ++i) {
        queries[i].sType = VK_STRUCTURE_TYPE_QUEUE_FAMILY_QUERY_RESULT_STATUS_PROPERTIES_KHR;
        video[i].sType = VK_STRUCTURE_TYPE_QUEUE_FAMILY_VIDEO_PROPERTIES_KHR; video[i].pNext = &queries[i];
        families[i].sType = VK_STRUCTURE_TYPE_QUEUE_FAMILY_PROPERTIES_2; families[i].pNext = &video[i];
    }
    std::uint32_t family_count = kMaxFamilies;
    api_.GetPhysicalDeviceQueueFamilyProperties2(physical, &family_count, families);
    std::uint32_t decode = UINT32_MAX, copy = UINT32_MAX;
    for (std::uint32_t i = 0; i < family_count; ++i) {
        const auto flags = families[i].queueFamilyProperties.queueFlags;
        if (decode == UINT32_MAX && (flags & VK_QUEUE_VIDEO_DECODE_BIT_KHR) && (video[i].videoCodecOperations & Operation(codec))) decode = i;
        // Graphics and compute queues can always copy, whether or not they say so.
        if (copy == UINT32_MAX && (flags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT))) copy = i;
    }
    if (decode == UINT32_MAX || copy == UINT32_MAX) return false;
    codecs_ = 0;
    for (const auto each : {VideoCodec::H264, VideoCodec::Hevc})
        if ((video[decode].videoCodecOperations & Operation(each)) && has(CodecExtension(each))) codecs_ |= Operation(each);
    physical_ = physical; decode_family_ = decode; copy_family_ = copy; status_queries_ = queries[decode].queryResultStatusSupport == VK_TRUE;
    stand_in_reference_ = driver.driverID == VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS;
    std::memcpy(name_, properties.properties.deviceName, sizeof(name_)); name_[sizeof(name_) - 1] = 0;
    return true;
}
std::uint32_t VulkanVideoDevice::MemoryType(std::uint32_t bits, VkMemoryPropertyFlags required, VkMemoryPropertyFlags preferred) const noexcept {
    for (const auto wanted : {required | preferred, required})
        for (std::uint32_t i = 0; i < memory_.memoryTypeCount; ++i)
            if ((bits >> i & 1u) && (memory_.memoryTypes[i].propertyFlags & wanted) == wanted) return i;
    return UINT32_MAX;
}
void VulkanVideoDevice::Close() noexcept {
    if (device_) { if (api_.DeviceWaitIdle) (void)api_.DeviceWaitIdle(device_); if (api_.DestroyDevice) api_.DestroyDevice(device_, nullptr); }
    if (instance_ && api_.DestroyInstance) api_.DestroyInstance(instance_, nullptr);
    if (library_) CloseLoader(library_);
    device_ = VK_NULL_HANDLE; instance_ = VK_NULL_HANDLE; library_ = nullptr; physical_ = VK_NULL_HANDLE;
    decode_ = copy_ = VK_NULL_HANDLE; codecs_ = 0; api_ = {};
}
}
