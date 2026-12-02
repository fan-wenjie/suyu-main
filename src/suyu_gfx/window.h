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
// Why Win32 and not SDL
// ---------------------
// The task text says the project already has SDL2; the build in this tree actually uses SDL3
// (ENABLE_SDL3 defaults ON, ENABLE_SDL2 is not defined by the root CMakeLists). Linking SDL3 into
// suyu_gfx would add a runtime DLL dependency and a second video/event subsystem to a process that
// owns no input, while Vulkan only needs an HWND. Win32 therefore keeps the GPU process free of a
// new library and leaves the SDL event loop where it belongs, in the backend.
//
// `--window` is not yet passed by Core::System::TryCreateRemoteGpu() (that spawn site is in
// src/core and outside this task's write scope). The environment variable SUYU_GFX_WINDOW=1 is
// honoured as a temporary bridge so the integrated two-process run can use the window today; the
// command-line flag remains the forward-compatible contract for the spawn site to adopt.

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

#endif // _WIN32

#ifndef _WIN32
/// Compile-only placeholder for the platforms where the split GPU process has no window support.
/// Create() always fails, and main.cpp reports that `--window` is Windows-only before calling it.
class GfxWindow final : public Core::Frontend::EmuWindow {
public:
    static std::unique_ptr<GfxWindow> Create(std::string& error) {
        error = "presentation windows are implemented for Win32 only";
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
#endif // !_WIN32

} // namespace SuyuGfx
