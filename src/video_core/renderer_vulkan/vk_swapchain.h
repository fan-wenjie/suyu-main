// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>
#include <vector>

#include "common/common_types.h"
#include "video_core/renderer_vulkan/vk_present_ring.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Layout {
struct FramebufferLayout;
}

namespace Vulkan {

class Device;
class Scheduler;

class Swapchain {
public:
    explicit Swapchain(
        VkSurfaceKHR_T* surface,
        const Device& device,
        Scheduler& scheduler,
        u32 width,
        u32 height);
    ~Swapchain();

    /// Creates (or recreates) the swapchain with a given size. `surface` may be null when the
    /// presentation ring (frontend-owned buffers) is in use.
    void Create(
        VkSurfaceKHR_T* surface,
        u32 width,
        u32 height);

    /// Acquires the next image, waits as needed. Returns true when the swapchain is outdated.
    bool AcquireNextImage();

    /// Presents the rendered image to the swapchain (desktop/Android native window path).
    void Present(VkSemaphore render_semaphore);

    /// Presentation-ring path: waits for the GPU work of the current image and asks the frontend
    /// to present it. Does not use a Vulkan swapchain or present queue.
    void SubmitRingFrame(VkFence submit_fence);

    /// True when the renderer draws into the frontend-owned presentation ring instead of a
    /// VkSwapchainKHR.
    bool IsRing() const {
        return ring.has_value();
    }

    /// Returns true when the swapchain needs to be recreated.
    bool NeedsRecreation() const;

    /// Returns true when the swapchain is outdated.
    bool IsOutDated() const {
        return is_outdated;
    }

    /// Returns true when the swapchain is suboptimal.
    bool IsSubOptimal() const {
        return is_suboptimal;
    }

    VkExtent2D GetSize() const {
        return IsRing() ? ring->GetExtent() : extent;
    }

    std::size_t GetImageCount() const {
        return IsRing() ? ring->GetImageCount() : image_count;
    }

    std::size_t GetImageIndex() const {
        return image_index;
    }

    std::size_t GetFrameIndex() const {
        return frame_index;
    }

    VkImage GetImageIndex(std::size_t index) const {
        return images[index];
    }

    VkImage CurrentImage() const {
        return IsRing() ? ring->CurrentImage() : images[image_index];
    }

    VkFormat GetImageViewFormat() const {
        return IsRing() ? ring->GetImageFormat() : image_view_format;
    }

    VkFormat GetImageFormat() const {
        return IsRing() ? ring->GetImageFormat() : surface_format.format;
    }

    VkSemaphore CurrentPresentSemaphore() const {
        return *present_semaphores[frame_index];
    }

    VkSemaphore CurrentRenderSemaphore() const {
        return *render_semaphores[image_index];
    }

    u32 GetWidth() const {
        return IsRing() ? ring->GetWidth() : width;
    }

    u32 GetHeight() const {
        return IsRing() ? ring->GetHeight() : height;
    }

    VkExtent2D GetExtent() const {
        return IsRing() ? ring->GetExtent() : extent;
    }

    /// The layout the blit leaves the current image in. Presentation-ring images are not
    /// swapchain images, so PRESENT_SRC_KHR is not available for them.
    VkImageLayout GetPresentLayout() const {
        return IsRing() ? ring->GetPresentLayout() : VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    }

private:
    void CreateSwapchain(const VkSurfaceCapabilitiesKHR& capabilities);
    void CreateSemaphores();
    void CreateImageViews();

    void Destroy();

    bool NeedsPresentModeUpdate() const;

    VkSurfaceKHR_T* surface;

    const Device& device;
    Scheduler& scheduler;

    vk::SwapchainKHR swapchain;

    std::size_t image_count{};
    std::vector<VkImage> images;
    std::vector<u64> resource_ticks;
    std::vector<vk::Semaphore> present_semaphores;
    std::vector<vk::Semaphore> render_semaphores;

    u32 width;
    u32 height;

    u32 image_index{};
    u32 frame_index{};

    VkFormat image_view_format{};
    VkExtent2D extent{};
    VkPresentModeKHR present_mode{};
    VkSurfaceFormatKHR surface_format{};
    bool has_imm{false};
    bool has_mailbox{false};
    bool has_fifo_relaxed{false};

    bool is_outdated{};
    bool is_suboptimal{};

    /// Frontend-owned presentation ring; engaged when the renderer draws into app-allocated
    /// AHardwareBuffers instead of a platform surface.
    std::optional<PresentRing> ring;
};

} // namespace Vulkan
