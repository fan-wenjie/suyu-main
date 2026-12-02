// SPDX-FileCopyrightText: Copyright 2026 suyu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
//
// P6: real presentation window for the GPU process.
//
// `suyu_gfx.exe --window` creates a top-level Win32 window, exposes its HWND through
// EmuWindow::WindowSystemInfo (WindowSystemType::Windows), and pumps its message queue from the
// main thread while the process waits for the backend. Vulkan's Win32 WSI needs nothing else: the
// swapchain is created from this HWND and presentation happens on the GPU thread.
//
// D13 adds the Android variant: there is no HWND and no cross-process ANativeWindow, so the GPU
// process owns an AImageReader and hands every presented AHardwareBuffer to the UI process over
// the socket it inherited from the backend. See docs/d13-multiplatform-process.md §3.3.
//
// Why Win32 and not SDL
// ---------------------
// The task text says the project already has SDL2; the build in this tree actually uses SDL3
// (ENABLE_SDL3 defaults ON, ENABLE_SDL2 is not defined by the root CMakeLists). Linking SDL3 into
// suyu_gfx would add a runtime DLL dependency and a second video/event subsystem to a process that
// owns no input, while Vulkan only needs an HWND. Win32 therefore keeps the GPU process free of a
// new library and leaves the SDL event loop where it belongs, in the backend.
//
// `--window` is not passed by Core::System::TryCreateRemoteGpu() on Windows (the two-process
// acceptance drives it through SUYU_GFX_WINDOW=1); the command-line flag remains the
// forward-compatible contract for the spawn site to adopt. Android does not use `--window`: the
// launcher passes --gfx-surface-fd instead.

#pragma once

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <memory>
#include <string>
#include <system_error>
#include <utility>

#include "common/common_types.h"
#include "core/frontend/emu_window.h"
#include "core/frontend/graphics_context.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif defined(__ANDROID__)
#include <android/hardware_buffer.h>
#include <android/native_window.h>
#include <media/NdkImageReader.h>
#include <poll.h>
#include <unistd.h>
#include "common/dynamic_library.h"
#endif

namespace SuyuGfx {

/// True when SUYU_GFX_WINDOW is "1" or "true". See the file header for why this exists.
[[nodiscard]] inline bool WindowRequestedByEnvironment() {
    const char* const value = std::getenv("SUYU_GFX_WINDOW");
    return value != nullptr && (std::strcmp(value, "1") == 0 || std::strcmp(value, "true") == 0);
}

/// Directory the benchmark hook writes its per-frame CSV into, or an empty path when the hook is
/// disabled. The benchmark script owns the directory; normal runs leave the variable unset.
///
/// The hook deliberately does not use Common::Log: the logging backend throttles one call site to
/// 32 messages per 5 s, and the default `*:Info` filter would have dropped a LOG_DEBUG variant
/// entirely. A dedicated file gives one row per presented frame and leaves the ordinary log
/// byte-for-byte unchanged.
[[nodiscard]] inline std::filesystem::path BenchFrameLogDirectory() {
    const char* const value = std::getenv("SUYU_BENCH_FRAME_LOG");
    if (value == nullptr || *value == '\0') {
        return {};
    }
    return std::filesystem::path{value};
}

#ifdef _WIN32

/**
 * Minimal EmuWindow backed by a Win32 top-level window.
 *
 * The renderer reads GetWindowInfo()/GetFramebufferLayout() at construction, so the HWND and a
 * 1280x720 layout must be published before CreateGPU() is called. The window is created on the
 * main thread and its messages are pumped by PumpMessages() in the main wait loop; the GPU thread
 * presents independently.
 */
class GfxWindow final : public Core::Frontend::EmuWindow {
public:
    /// Creates the window class and the top-level window. Returns nullptr and fills `error` on
    /// failure. The returned object owns the HWND and destroys it on destruction.
    [[nodiscard]] static std::unique_ptr<GfxWindow> Create(std::string& error) {
        auto window = std::unique_ptr<GfxWindow>(new GfxWindow());

        const HINSTANCE instance = ::GetModuleHandleW(nullptr);
        static constexpr wchar_t class_name[] = L"SuyuGfxPresentationWindow";

        WNDCLASSEXW window_class{};
        window_class.cbSize = sizeof(window_class);
        window_class.style = CS_HREDRAW | CS_VREDRAW;
        window_class.lpfnWndProc = &GfxWindow::WindowProc;
        window_class.hInstance = instance;
        window_class.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
        window_class.lpszClassName = class_name;

        if (::RegisterClassExW(&window_class) == 0 &&
            ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            error = "RegisterClassExW failed (error " + std::to_string(::GetLastError()) + ")";
            return nullptr;
        }

        RECT client_area{0, 0, static_cast<LONG>(LayoutWidth), static_cast<LONG>(LayoutHeight)};
        ::AdjustWindowRectEx(&client_area, WS_OVERLAPPEDWINDOW, FALSE, 0);

        const HWND hwnd = ::CreateWindowExW(
            0, class_name, L"suyu | suyu_gfx (GPU process)", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT,
            CW_USEDEFAULT, client_area.right - client_area.left,
            client_area.bottom - client_area.top, nullptr, nullptr, instance, window.get());
        if (hwnd == nullptr) {
            error = "CreateWindowExW failed (error " + std::to_string(::GetLastError()) + ")";
            return nullptr;
        }

        window->hwnd_ = hwnd;
        window->window_info.type = Core::Frontend::WindowSystemType::Windows;
        window->window_info.display_connection = nullptr;
        window->window_info.render_surface = hwnd;
        window->window_info.render_surface_scale = 1.0f;
        window->UpdateCurrentFramebufferLayout(LayoutWidth, LayoutHeight);
        window->NotifyClientAreaSizeChanged({LayoutWidth, LayoutHeight});

        const std::filesystem::path bench_dir = BenchFrameLogDirectory();
        if (!bench_dir.empty()) {
            std::error_code error_code;
            std::filesystem::create_directories(bench_dir, error_code);
            window->bench_file_.open(bench_dir / "frames_gfx.txt",
                                     std::ios::out | std::ios::trunc);
            if (window->bench_file_) {
                // One row per presented frame, fixed 3-decimal milliseconds, flushed per row so a
                // force-killed run still leaves the samples it produced.
                window->bench_file_ << std::unitbuf << std::fixed << std::setprecision(3);
                window->bench_frame_log_ = true;
            }
        }

        ::ShowWindow(hwnd, SW_SHOWNORMAL);
        ::UpdateWindow(hwnd);
        return window;
    }

    ~GfxWindow() override {
        if (hwnd_ != nullptr) {
            ::DestroyWindow(hwnd_);
            hwnd_ = nullptr;
        }
    }

    GfxWindow(const GfxWindow&) = delete;
    GfxWindow& operator=(const GfxWindow&) = delete;

    std::unique_ptr<Core::Frontend::GraphicsContext> CreateSharedContext() const override {
        // Vulkan does not need a driver-level context; RendererNull does not render. OpenGL is
        // rejected before the window is created in main.cpp, so the base no-op context is correct.
        return std::make_unique<Core::Frontend::GraphicsContext>();
    }

    bool IsShown() const override {
        // Written by the main thread's window proc, read by the GPU thread while presenting.
        return !minimized_.load(std::memory_order_relaxed) &&
               !closed_.load(std::memory_order_relaxed);
    }

    /// Pumps every pending message without blocking. Returns false once the window has been closed
    /// (WM_CLOSE/WM_DESTROY), which is the frontend's request to leave.
    bool PumpMessages() {
        MSG message{};
        while (::PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE) != FALSE) {
            if (message.message == WM_QUIT) {
                closed_.store(true, std::memory_order_relaxed);
                break;
            }
            ::TranslateMessage(&message);
            ::DispatchMessageW(&message);
        }
        return !closed_.load(std::memory_order_relaxed);
    }

    [[nodiscard]] bool WasClosed() const {
        return closed_.load(std::memory_order_relaxed);
    }

    [[nodiscard]] void* NativeHandle() const {
        return hwnd_;
    }

    void OnFrameDisplayed() override {
        if (!bench_frame_log_) {
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        if (have_last_present_) {
            bench_file_ << std::chrono::duration<double, std::milli>(now - last_present_).count()
                        << '\n';
        }
        last_present_ = now;
        have_last_present_ = true;
    }

private:
    GfxWindow() = default;

    static constexpr u32 LayoutWidth = 1280;
    static constexpr u32 LayoutHeight = 720;

    static LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
        auto* const self = reinterpret_cast<GfxWindow*>(
            ::GetWindowLongPtrW(hwnd, GWLP_USERDATA));

        switch (message) {
        case WM_NCCREATE: {
            const auto* const create_struct = reinterpret_cast<const CREATESTRUCTW*>(lparam);
            ::SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                                reinterpret_cast<LONG_PTR>(create_struct->lpCreateParams));
            return TRUE;
        }
        case WM_CLOSE:
            if (self != nullptr) {
                self->closed_.store(true, std::memory_order_relaxed);
            }
            ::DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            if (self != nullptr) {
                self->hwnd_ = nullptr;
                self->closed_.store(true, std::memory_order_relaxed);
            }
            ::PostQuitMessage(0);
            return 0;
        case WM_SIZE:
            if (self != nullptr) {
                if (wparam == SIZE_MINIMIZED) {
                    self->minimized_.store(true, std::memory_order_relaxed);
                } else if (wparam != SIZE_MAXHIDE) {
                    self->minimized_.store(false, std::memory_order_relaxed);
                    const u32 width = LOWORD(lparam);
                    const u32 height = HIWORD(lparam);
                    if (width != 0 && height != 0) {
                        self->UpdateCurrentFramebufferLayout(width, height);
                        self->NotifyClientAreaSizeChanged({width, height});
                    }
                }
            }
            return 0;
        default:
            break;
        }
        return ::DefWindowProcW(hwnd, message, wparam, lparam);
    }

    HWND hwnd_{};
    std::atomic_bool closed_{false};
    std::atomic_bool minimized_{false};

    bool bench_frame_log_{};
    bool have_last_present_{};
    std::chrono::steady_clock::time_point last_present_{};
    std::ofstream bench_file_;
};

#elif defined(__ANDROID__)

/**
 * Graphics context for the Android GPU process.
 *
 * Android arm64 builds obtain their Vulkan entry points from the frontend-provided driver handle
 * instead of dlopen()ing the loader themselves (video_core/vulkan_common/vulkan_library.cpp), so
 * this context must hand the renderer a real library. D13 uses the system loader; forwarding the
 * adrenotools custom driver to the GPU process is listed as a follow-up in the D13 doc.
 */
class GraphicsContext_AndroidGfx final : public Core::Frontend::GraphicsContext {
public:
    explicit GraphicsContext_AndroidGfx(std::shared_ptr<Common::DynamicLibrary> driver_library)
        : driver_library_{std::move(driver_library)} {}

    ~GraphicsContext_AndroidGfx() override = default;

    std::shared_ptr<Common::DynamicLibrary> GetDriverLibrary() override {
        return driver_library_;
    }

private:
    std::shared_ptr<Common::DynamicLibrary> driver_library_;
};

/**
 * Presentation window of the Android GPU process.
 *
 * The UI process owns the SurfaceView and never gives it away: there is no public NDK API to pass
 * an ANativeWindow to another process. What *is* transferable is the produced AHardwareBuffer, and
 * the app already uses exactly that (Backend.kt reads handles from a dedicated socketpair). D13
 * therefore keeps the whole producer side in the GPU process: an AImageReader owns the
 * ANativeWindow the renderer draws into, and every presented buffer is written to the inherited
 * hardwareBufferFd with AHardwareBuffer_sendHandleToUnixSocket().
 *
 * The reader is drained from PumpMessages() (the main thread's 15 ms wait loop) instead of through
 * an AImageReader_ImageListener: the listener dispatch expects the creating thread to own a Java
 * ALooper, which a re-executed native process does not have. PumpMessages() uses the async acquire,
 * waits for the returned acquire fence with poll() (bounded), and then forwards the buffer. Polling
 * also matches how the wait loop already paces the process.
 */
class GfxWindow final : public Core::Frontend::EmuWindow {
public:
    /// `surface_fd` is the inherited hardware-buffer socket, `width`/`height` the layout the
    /// backend is using. Returns nullptr and fills `error` when the reader or the Vulkan loader
    /// cannot be created, which makes main() exit before the backend can attach to this process.
    [[nodiscard]] static std::unique_ptr<GfxWindow> Create(int surface_fd, u32 width, u32 height,
                                                           std::string& error) {
        if (surface_fd < 0) {
            error = "no hardware-buffer socket was inherited";
            return nullptr;
        }
        if (width == 0 || height == 0) {
            width = LayoutWidth;
            height = LayoutHeight;
        }

        auto window = std::unique_ptr<GfxWindow>(new GfxWindow());
        window->surface_fd_ = surface_fd;

        // The renderer needs the library handle: on Android arm64 video_core takes its Vulkan
        // entry points from GraphicsContext::GetDriverLibrary() and does not open the loader.
        auto driver_library = std::make_shared<Common::DynamicLibrary>();
        if (!driver_library->Open("libvulkan.so")) {
            error = "could not open libvulkan.so";
            return nullptr;
        }
        window->driver_library_ = std::move(driver_library);

        // Same configuration the in-process Android backend uses for its BackendWindow: Vulkan WSI
        // presents into the reader's ANativeWindow, and the UI wraps the resulting buffer in a
        // Bitmap. A single image keeps the GPU process from owning a queue of frames.
        constexpr u64 Usage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
                              AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER;
        if (AImageReader_newWithUsage(static_cast<int32_t>(width), static_cast<int32_t>(height),
                                      AIMAGE_FORMAT_RGBA_8888, Usage, 1,
                                      &window->reader_) != AMEDIA_OK ||
            window->reader_ == nullptr) {
            error = "AImageReader_newWithUsage failed";
            window->reader_ = nullptr;
            return nullptr;
        }

        ANativeWindow* native_window = nullptr;
        if (AImageReader_getWindow(window->reader_, &native_window) != AMEDIA_OK ||
            native_window == nullptr) {
            error = "AImageReader_getWindow failed";
            return nullptr;
        }

        window->window_info.type = Core::Frontend::WindowSystemType::Android;
        window->window_info.display_connection = nullptr;
        window->window_info.render_surface = native_window;
        window->window_info.render_surface_scale = 1.0f;
        window->UpdateCurrentFramebufferLayout(width, height);
        window->NotifyClientAreaSizeChanged({width, height});
        return window;
    }

    ~GfxWindow() override {
        if (reader_ != nullptr) {
            AImageReader_delete(reader_);
            reader_ = nullptr;
        }
        if (surface_fd_ >= 0) {
            // This process' copy of the inherited socket; the backend's descriptor is unaffected.
            ::close(surface_fd_);
            surface_fd_ = -1;
        }
    }

    GfxWindow(const GfxWindow&) = delete;
    GfxWindow& operator=(const GfxWindow&) = delete;

    std::unique_ptr<Core::Frontend::GraphicsContext> CreateSharedContext() const override {
        return std::make_unique<GraphicsContext_AndroidGfx>(driver_library_);
    }

    bool IsShown() const override {
        // The UI process owns visibility; this process keeps presenting until method 0.
        return true;
    }

    void OnFrameDisplayed() override {}

    /// Drains every buffer the renderer has queued. Always returns true: closing the window is the
    /// UI's decision and reaches this process as a shutdown frame, not as a window event.
    bool PumpMessages() {
        if (reader_ == nullptr) {
            return true;
        }

        for (;;) {
            AImage* image = nullptr;
            int acquire_fence_fd = -1;
            // Async: this runs on the main wait loop and must not block forever on the producer.
            // The returned fence signals when the producer's GPU work is done; wait for it
            // (bounded) before forwarding the buffer, or the UI could sample a half-written frame.
            if (AImageReader_acquireNextImageAsync(reader_, &image, &acquire_fence_fd) !=
                    AMEDIA_OK ||
                image == nullptr) {
                if (acquire_fence_fd >= 0) {
                    ::close(acquire_fence_fd);
                }
                return true;
            }

            if (acquire_fence_fd >= 0) {
                pollfd fence{};
                fence.fd = acquire_fence_fd;
                fence.events = POLLIN;
                // A wedged producer must not stall the wait loop forever: a timed-out frame is
                // still forwarded, the UI shows a stale image at worst.
                (void)::poll(&fence, 1, kAcquireFenceTimeoutMs);
                ::close(acquire_fence_fd);
            }

            AHardwareBuffer* buffer = nullptr;
            if (AImage_getHardwareBuffer(image, &buffer) == AMEDIA_OK && buffer != nullptr) {
                if (AHardwareBuffer_sendHandleToUnixSocket(buffer, surface_fd_) == 0) {
                    ++frames_sent_;
                }
            }
            AImage_delete(image);
        }
    }

    [[nodiscard]] bool WasClosed() const {
        return false;
    }

    [[nodiscard]] void* NativeHandle() const {
        return nullptr;
    }

private:
    GfxWindow() = default;

    static constexpr u32 LayoutWidth = 1280;
    static constexpr u32 LayoutHeight = 720;
    /// Upper bound on how long PumpMessages() waits for the producer's acquire fence. The main
    /// wait loop wakes every 15 ms, so this only matters when a frame is genuinely late.
    static constexpr int kAcquireFenceTimeoutMs = 50;

    AImageReader* reader_{};
    int surface_fd_{-1};
    std::shared_ptr<Common::DynamicLibrary> driver_library_;
    std::atomic<u64> frames_sent_{0};
};

#else
/// Compile-only placeholder for the platforms where the split GPU process has no window support.
/// Create() always fails, and main.cpp reports that a presentation window is not implemented on
/// this platform before calling it.
class GfxWindow final : public Core::Frontend::EmuWindow {
public:
    static std::unique_ptr<GfxWindow> Create(std::string& error) {
        error = "presentation windows are implemented for Win32 and Android only";
        return nullptr;
    }

    ~GfxWindow() override = default;

    std::unique_ptr<Core::Frontend::GraphicsContext> CreateSharedContext() const override {
        return std::make_unique<Core::Frontend::GraphicsContext>();
    }

    bool IsShown() const override {
        return false;
    }

    bool PumpMessages() {
        return false;
    }

    [[nodiscard]] bool WasClosed() const {
        return true;
    }

    [[nodiscard]] void* NativeHandle() const {
        return nullptr;
    }

    void OnFrameDisplayed() override {}

private:
    GfxWindow() = default;
};
#endif // _WIN32 / __ANDROID__ / other POSIX

} // namespace SuyuGfx
