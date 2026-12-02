// SPDX-FileCopyrightText: Copyright 2026 suyu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: 2014 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#if __has_include(<cxxabi.h>)
#include <cxxabi.h>
#endif
#include <memory>

#include "common/logging.h"
#include "common/settings.h"
#include "core/frontend/emu_window.h"
#include "core/frontend/graphics_context.h"
#include "video_core/gpu.h"
#include "video_core/gpu_backend.h"
#include "video_core/gpu_backend_remote.h"
#include "video_core/host1x/gpu_device_memory_manager.h"
#include "video_core/host1x/host1x.h"
#include "video_core/renderer_base.h"
#include "video_core/renderer_null/renderer_null.h"
#ifdef HAS_OPENGL
#include "video_core/renderer_opengl/renderer_opengl.h"
#endif
#include "video_core/renderer_vulkan/renderer_vulkan.h"
#include "video_core/video_core.h"

namespace {

/**
 * EmuWindow used by the null-window CreateGPU() overload.
 *
 * The renderer stack requires a `Core::Frontend::EmuWindow&`, so a process without a window (the
 * headless `suyu_gfx` smoke test, a transport-only run, or a backend that has not been given
 * `--window` yet) needs a minimal adapter. It advertises the already-supported Headless window
 * system, supplies the base no-op GraphicsContext, and gives RendererBase a non-zero layout to
 * read during construction. This is the same shape the libretro core uses (RetroEmuWindow).
 *
 * It lives for the process lifetime on purpose: renderers keep a reference to it, so it must
 * outlive every backend. CreateGPU() can therefore be called repeatedly but never concurrently.
 */
class NullEmuWindow final : public Core::Frontend::EmuWindow {
public:
    NullEmuWindow() {
        window_info.type = Core::Frontend::WindowSystemType::Headless;
        window_info.render_surface = nullptr;
        UpdateCurrentFramebufferLayout(1280u, 720u);
    }

    ~NullEmuWindow() override = default;

    std::unique_ptr<Core::Frontend::GraphicsContext> CreateSharedContext() const override {
        return std::make_unique<Core::Frontend::GraphicsContext>();
    }

    bool IsShown() const override {
        // There is no window to minimise, so keep the renderer from pausing itself.
        return true;
    }
};

std::unique_ptr<VideoCore::RendererBase> CreateRenderer(Core::Frontend::EmuWindow& emu_window, Tegra::GPU& gpu, std::unique_ptr<Core::Frontend::GraphicsContext> context) {
    auto& device_memory = gpu.Host1x().MemoryManager();
    switch (Settings::values.renderer_backend.GetValue()) {
#ifdef HAS_OPENGL
    case Settings::RendererBackend::OpenGL_GLSL:
    case Settings::RendererBackend::OpenGL_GLASM:
    case Settings::RendererBackend::OpenGL_SPIRV:
        return std::make_unique<OpenGL::RendererOpenGL>(emu_window, device_memory, gpu, std::move(context));
#endif
    case Settings::RendererBackend::Vulkan:
        return std::make_unique<Vulkan::RendererVulkan>(emu_window, device_memory, gpu, std::move(context));
    case Settings::RendererBackend::Null:
        return std::make_unique<Null::RendererNull>(emu_window, gpu, std::move(context));
    default:
        return nullptr;
    }
}

} // Anonymous namespace

namespace VideoCore {

/// @brief Creates an emulated GPU instance using the given host platform and guest device memory.
std::unique_ptr<GpuBackend> CreateGPU(Core::Frontend::EmuWindow& emu_window,
                                      GpuPlatform& platform,
                                      Core::DeviceMemory& device_memory) {
    Settings::UpdateRescalingInfo();

    const auto nvdec_value = Settings::values.nvdec_emulation.GetValue();
    const bool use_nvdec = nvdec_value != Settings::NvdecEmulation::Off;
    const bool use_async = Settings::values.use_asynchronous_gpu_emulation.GetValue();
    auto gpu = std::make_unique<Tegra::GPU>(platform, device_memory, use_async, use_nvdec);
    auto context = emu_window.CreateSharedContext();
    auto scope = context->Acquire();
    try {
        auto renderer = CreateRenderer(emu_window, *gpu, std::move(context));
        gpu->BindRenderer(std::move(renderer));
    } catch (const std::exception& exception) {
        scope.Cancel();
        LOG_ERROR(HW_GPU, "Failed to initialize GPU: {}", exception.what());
        return nullptr;
    } catch (...) {
        // CreateRenderer owns the context once it is called, and the unwind that got us here has
        // already destroyed it, so the guard must be cancelled before it can reach DoneCurrent()
        // through the dead reference. Types that are not std::exception - a vk::Exception escaping
        // a renderer's member initialisers, or an Objective-C exception out of MoltenVK, for
        // instance - used to skip the handler above entirely and leave the guard active.
        scope.Cancel();
#if __has_include(<cxxabi.h>)
        const std::type_info* const type = abi::__cxa_current_exception_type();
        LOG_ERROR(HW_GPU, "Failed to initialize GPU: unhandled exception of type {}",
                  type ? type->name() : "unknown");
#else
        LOG_ERROR(HW_GPU, "Failed to initialize GPU: unhandled exception of unknown type");
#endif
        return nullptr;
    }
    return gpu;
}

std::unique_ptr<GpuBackend> CreateGPU(std::nullptr_t, GpuPlatform& platform,
                                      Core::DeviceMemory& device_memory) {
    // Function-local so that the adapter is constructed on first use and destroyed after main()
    // has returned (i.e. after every backend and renderer that references it). The nullptr_t
    // parameter is intentionally unnamed: it only selects this overload.
    static NullEmuWindow headless_window;
    return CreateGPU(headless_window, platform, device_memory);
}

std::unique_ptr<GpuBackend> CreateRemoteGPU(const std::string& channel,
                                            const std::array<u8, 0x20>& build_id) {
    // The gfx process has to be running already: creating the transport is the client half of the
    // handshake, and the frontend is the half that publishes the channel name. A nullptr here
    // means "the frontend is not there", which callers treat exactly like a failed CreateGPU();
    // RemoteGpuBackend::Create() logs the reason.
    return RemoteGpuBackend::Create(channel, build_id);
}

} // namespace VideoCore
