// SPDX-FileCopyrightText: Copyright 2026 Lemon-Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Presentation ring owned by the Android frontend process.
//
// The frontend allocates a small ring of AHardwareBuffers (gralloc lives in the app process,
// where the Android graphics stack is at home), hands their native handles to the backend over a
// socketpair, and presents them itself; the backend imports each buffer as a VkImage with
// VK_ANDROID_external_memory_android_hardware_buffer and renders into it. This class is the
// backend half of that contract: it owns the imported images, tracks which slot is free, and
// notifies the frontend (over the protobuf IPC) when a rendered frame is ready.

#pragma once

#include <array>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <optional>
#include <vector>

#include <vulkan/vulkan.h>

#include "common/common_types.h"

#ifdef __ANDROID__
#include <android/hardware_buffer.h>
#endif

namespace Vulkan {

class Device;

/// One frontend-owned buffer ring, as configured by the app process.
struct PresentRingConfig {
    u32 width{};
    u32 height{};
    /// Bumped by the backend whenever the frontend reconfigures the ring (resize, surface change).
    u32 generation{};
#ifdef __ANDROID__
    std::vector<AHardwareBuffer*> buffers;
#endif
};

/// Installed by the Android backend before the renderer is created; returns the ring to use, or
/// nullopt when the frontend has not configured one (desktop, or no surface yet).
using PresentRingProvider = std::function<std::optional<PresentRingConfig>()>;
void SetPresentRingProvider(PresentRingProvider provider);

/// Installed by the Android backend: asks the frontend to present buffer `index`.
using PresentRingFrameCallback = std::function<void(u32 index)>;
void SetPresentRingFrameCallback(PresentRingFrameCallback callback);

/// Returns the ring configuration the provider currently has, if any.
std::optional<PresentRingConfig> FetchPresentRingConfig();

/// Called from the backend IPC thread when the frontend finished presenting buffer `index`.
void NotifyPresentRingBufferReleased(u32 index);

/// A ring of frontend-owned AHardwareBuffers imported as Vulkan images.
class PresentRing {
public:
    PresentRing() = default;
    ~PresentRing();

    PresentRing(const PresentRing&) = delete;
    PresentRing& operator=(const PresentRing&) = delete;

    /// (Re)creates the imported images for `config`. False when the ring cannot be created.
    bool Create(const Device& device, const PresentRingConfig& config);

    /// Destroys the imported images (waits for the device to be idle first).
    void Destroy(const Device& device);

    /// Waits for a free slot and makes it current. False when the ring has to be recreated.
    bool AcquireNextImage();

    /// Waits for the frame's GPU work (`submit_fence`) and asks the frontend to present it.
    void Present(VkFence submit_fence);

    /// Marks a presented slot as free again (called from the backend IPC thread).
    void Release(u32 index);

    /// True when the frontend configured a different ring (size or generation changed).
    bool NeedsRecreation() const;

    u32 GetImageCount() const {
        return static_cast<u32>(slots.size());
    }

    u32 GetWidth() const {
        return width;
    }

    u32 GetHeight() const {
        return height;
    }

    VkExtent2D GetExtent() const {
        return {width, height};
    }

    /// The imported buffers are always RGBA8.
    VkFormat GetImageFormat() const {
        return VK_FORMAT_R8G8B8A8_UNORM;
    }

    /// The layout the blit leaves the imported image in (no swapchain present layout here).
    VkImageLayout GetPresentLayout() const {
        return VK_IMAGE_LAYOUT_GENERAL;
    }

    VkImage CurrentImage() const {
        return slots[current].image;
    }

    u32 GetImageIndex() const {
        return current;
    }

private:
    struct Slot {
        VkImage image{};
        VkDeviceMemory memory{};
        bool free{true};
    };

    bool ImportBuffer(const Device& device, AHardwareBuffer* buffer, Slot& slot);
    void DestroyLocked(const Device& device);

    std::vector<Slot> slots;
#ifdef __ANDROID__
    std::vector<AHardwareBuffer*> buffers;
#endif
    u32 width{};
    u32 height{};
    u32 generation{};
    u32 current{};
    VkDevice vk_device{};

    std::mutex mutex;
    std::condition_variable free_cv;

    /// Serializes Create/Destroy (present thread) against Release (IPC thread).
    std::mutex lifecycle_mutex;
};

} // namespace Vulkan
