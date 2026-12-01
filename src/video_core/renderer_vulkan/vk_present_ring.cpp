// SPDX-FileCopyrightText: Copyright 2026 Lemon-Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <mutex>
#include <utility>

#include <vulkan/vulkan.h>
#ifdef __ANDROID__
#include <vulkan/vulkan_android.h>

#include <android/hardware_buffer.h>
#endif

#include "common/logging.h"
#include "video_core/renderer_vulkan/vk_present_ring.h"
#include "video_core/vulkan_common/vulkan_device.h"

namespace Vulkan {

namespace {

std::mutex g_provider_mutex;
PresentRingProvider g_provider;
PresentRingFrameCallback g_frame_callback;
PresentRing* g_active_ring = nullptr;

#ifdef __ANDROID__
struct DeviceFunctions {
    PFN_vkCreateImage create_image{};
    PFN_vkDestroyImage destroy_image{};
    PFN_vkAllocateMemory allocate_memory{};
    PFN_vkFreeMemory free_memory{};
    PFN_vkBindImageMemory bind_image_memory{};
    PFN_vkGetAndroidHardwareBufferPropertiesANDROID get_buffer_properties{};
    PFN_vkWaitForFences wait_for_fences{};
};

DeviceFunctions g_functions;

template <typename T>
T GetDeviceFunction(VkDevice device, const vk::DeviceDispatch& dld, const char* name) {
    return reinterpret_cast<T>(dld.vkGetDeviceProcAddr(device, name));
}

void LoadDeviceFunctions(VkDevice device, const vk::DeviceDispatch& dld) {
    g_functions.create_image = GetDeviceFunction<PFN_vkCreateImage>(device, dld, "vkCreateImage");
    g_functions.destroy_image =
        GetDeviceFunction<PFN_vkDestroyImage>(device, dld, "vkDestroyImage");
    g_functions.allocate_memory =
        GetDeviceFunction<PFN_vkAllocateMemory>(device, dld, "vkAllocateMemory");
    g_functions.free_memory = GetDeviceFunction<PFN_vkFreeMemory>(device, dld, "vkFreeMemory");
    g_functions.bind_image_memory =
        GetDeviceFunction<PFN_vkBindImageMemory>(device, dld, "vkBindImageMemory");
    g_functions.get_buffer_properties =
        GetDeviceFunction<PFN_vkGetAndroidHardwareBufferPropertiesANDROID>(
            device, dld, "vkGetAndroidHardwareBufferPropertiesANDROID");
    g_functions.wait_for_fences =
        GetDeviceFunction<PFN_vkWaitForFences>(device, dld, "vkWaitForFences");
}
#endif

} // Anonymous namespace

void SetPresentRingProvider(PresentRingProvider provider) {
    std::scoped_lock lock{g_provider_mutex};
    g_provider = std::move(provider);
}

void SetPresentRingFrameCallback(PresentRingFrameCallback callback) {
    std::scoped_lock lock{g_provider_mutex};
    g_frame_callback = std::move(callback);
}

std::optional<PresentRingConfig> FetchPresentRingConfig() {
    PresentRingProvider provider;
    {
        std::scoped_lock lock{g_provider_mutex};
        provider = g_provider;
    }
    if (!provider) {
        return std::nullopt;
    }
    return provider();
}

void NotifyPresentRingBufferReleased(u32 index) {
    PresentRing* ring;
    {
        std::scoped_lock lock{g_provider_mutex};
        ring = g_active_ring;
    }
    if (ring) {
        ring->Release(index);
    }
}

PresentRing::~PresentRing() {
    // The device is already destroyed by the time the renderer tears this down: leaks are the
    // driver's to reclaim with the process. Destroy() handles the normal path.
}

#ifdef __ANDROID__

bool PresentRing::ImportBuffer(const Device& device, AHardwareBuffer* buffer, Slot& slot) {
    VkAndroidHardwareBufferFormatPropertiesANDROID format_properties{
        .sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID,
        .pNext = nullptr,
    };
    VkAndroidHardwareBufferPropertiesANDROID properties{
        .sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID,
        .pNext = &format_properties,
    };
    if (g_functions.get_buffer_properties(vk_device, buffer, &properties) != VK_SUCCESS) {
        LOG_ERROR(Render_Vulkan, "Present ring: failed to query AHardwareBuffer properties");
        return false;
    }

    VkExternalFormatANDROID external_format{
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_FORMAT_ANDROID,
        .pNext = nullptr,
        .externalFormat = format_properties.externalFormat,
    };
    const bool has_external_format = format_properties.externalFormat != 0;

    VkExternalMemoryImageCreateInfo external_memory{
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
        .pNext = has_external_format ? &external_format : nullptr,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID,
    };

    const VkFormat format =
        (!has_external_format && format_properties.format != VK_FORMAT_UNDEFINED)
            ? format_properties.format
            : (has_external_format ? VK_FORMAT_UNDEFINED : VK_FORMAT_R8G8B8A8_UNORM);

    const VkImageCreateInfo image_info{
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = &external_memory,
        .flags = 0,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = format,
        .extent = {.width = width, .height = height, .depth = 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };

    VkImage image{};
    if (g_functions.create_image(vk_device, &image_info, nullptr, &image) != VK_SUCCESS) {
        LOG_ERROR(Render_Vulkan, "Present ring: failed to create external image");
        return false;
    }

    // Pick a memory type the AHardwareBuffer can be bound to (device local preferred).
    uint32_t memory_type = 0;
    const uint32_t bits = properties.memoryTypeBits;
    for (uint32_t i = 0; i < 32; i++) {
        if ((bits & (1u << i)) != 0) {
            memory_type = i;
            break;
        }
    }

    VkImportAndroidHardwareBufferInfoANDROID import_info{
        .sType = VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID,
        .pNext = nullptr,
        .buffer = buffer,
    };
    VkMemoryDedicatedAllocateInfo dedicated_info{
        .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
        .pNext = &import_info,
        .image = image,
    };
    const VkMemoryAllocateInfo allocate_info{
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &dedicated_info,
        .allocationSize = properties.allocationSize,
        .memoryTypeIndex = memory_type,
    };

    VkDeviceMemory memory{};
    if (g_functions.allocate_memory(vk_device, &allocate_info, nullptr, &memory) != VK_SUCCESS) {
        LOG_ERROR(Render_Vulkan, "Present ring: failed to import AHardwareBuffer memory");
        g_functions.destroy_image(vk_device, image, nullptr);
        return false;
    }
    if (g_functions.bind_image_memory(vk_device, image, memory, 0) != VK_SUCCESS) {
        LOG_ERROR(Render_Vulkan, "Present ring: failed to bind imported memory");
        g_functions.free_memory(vk_device, memory, nullptr);
        g_functions.destroy_image(vk_device, image, nullptr);
        return false;
    }

    slot.image = image;
    slot.memory = memory;
    slot.free = true;
    return true;
}

bool PresentRing::Create(const Device& device, const PresentRingConfig& config) {
    std::scoped_lock lifecycle{lifecycle_mutex};

    if (config.buffers.empty() || config.width == 0 || config.height == 0) {
        return false;
    }
    if (!slots.empty() && config.generation == generation && config.width == width &&
        config.height == height && config.buffers.size() == slots.size()) {
        return true;
    }

    DestroyLocked(device);

    vk_device = *device.GetLogical();
    LoadDeviceFunctions(vk_device, device.GetDispatchLoader());
    if (!g_functions.get_buffer_properties || !g_functions.create_image) {
        LOG_ERROR(Render_Vulkan,
                  "Present ring: VK_ANDROID_external_memory_android_hardware_buffer unavailable");
        return false;
    }

    width = config.width;
    height = config.height;
    generation = config.generation;
    current = 0;
    buffers = config.buffers;
    slots.resize(buffers.size());

    for (size_t i = 0; i < buffers.size(); i++) {
        if (!ImportBuffer(device, buffers[i], slots[i])) {
            DestroyLocked(device);
            return false;
        }
    }
    LOG_INFO(Render_Vulkan, "Present ring: imported {} buffers ({}x{})", slots.size(), width,
             height);

    {
        std::scoped_lock lock{g_provider_mutex};
        g_active_ring = this;
    }
    return true;
}

void PresentRing::DestroyLocked(const Device& device) {
    if (vk_device == VK_NULL_HANDLE) {
        return;
    }
    void(device.GetLogical().WaitIdle());
    for (auto& slot : slots) {
        if (slot.image != VK_NULL_HANDLE) {
            g_functions.destroy_image(vk_device, slot.image, nullptr);
            slot.image = VK_NULL_HANDLE;
        }
        if (slot.memory != VK_NULL_HANDLE) {
            g_functions.free_memory(vk_device, slot.memory, nullptr);
            slot.memory = VK_NULL_HANDLE;
        }
    }
    slots.clear();
    for (AHardwareBuffer* buffer : buffers) {
        if (buffer) {
            AHardwareBuffer_release(buffer);
        }
    }
    buffers.clear();

    std::scoped_lock lock{g_provider_mutex};
    if (g_active_ring == this) {
        g_active_ring = nullptr;
    }
}

void PresentRing::Destroy(const Device& device) {
    std::scoped_lock lifecycle{lifecycle_mutex};
    DestroyLocked(device);
}

#else

bool PresentRing::Create(const Device&, const PresentRingConfig&) {
    return false;
}

void PresentRing::Destroy(const Device&) {}

void PresentRing::DestroyLocked(const Device&) {}

bool PresentRing::ImportBuffer(const Device&, AHardwareBuffer*, Slot&) {
    return false;
}

#endif // __ANDROID__

bool PresentRing::AcquireNextImage() {
    std::unique_lock lock{mutex};
    free_cv.wait(lock, [this] {
        return std::any_of(slots.begin(), slots.end(), [](const Slot& slot) { return slot.free; });
    });
    if (slots.empty()) {
        return false;
    }
    for (size_t i = 0; i < slots.size(); i++) {
        if (slots[i].free) {
            slots[i].free = false;
            current = static_cast<u32>(i);
            return true;
        }
    }
    return false;
}

void PresentRing::Present(VkFence submit_fence) {
    u32 index;
    {
        std::scoped_lock lock{mutex};
        index = current;
    }
#ifdef __ANDROID__
    if (submit_fence != VK_NULL_HANDLE && g_functions.wait_for_fences) {
        void(g_functions.wait_for_fences(vk_device, 1, &submit_fence, VK_TRUE, UINT64_MAX));
    }
#else
    (void)submit_fence;
#endif

    PresentRingFrameCallback callback;
    {
        std::scoped_lock lock{g_provider_mutex};
        callback = g_frame_callback;
    }
    if (callback) {
        callback(index);
    }
}

void PresentRing::Release(u32 index) {
    std::scoped_lock lock{mutex};
    if (index < slots.size()) {
        slots[index].free = true;
        free_cv.notify_all();
    }
}

bool PresentRing::NeedsRecreation() const {
    const auto config = FetchPresentRingConfig();
    if (!config) {
        return true;
    }
    return config->generation != generation || config->width != width ||
           config->height != height || config->buffers.size() != slots.size();
}

} // namespace Vulkan
