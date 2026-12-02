// SPDX-FileCopyrightText: Copyright 2026 suyu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// D6: keep NOMINMAX/LEAN_AND_MEAN ahead of every include so <windows.h> below cannot inject the
// min/max macros into this translation unit.
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#endif

#include <cstdio>
#include <exception>
#include <typeinfo>

#ifdef _WIN32
#include <windows.h>
#endif

#include "common/assert.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "common/thread.h"
#include "core/frontend/graphics_context.h"
#include "video_core/control/scheduler.h"
#include "video_core/dma_pusher.h"
#include "video_core/gpu_backend.h"
#include "video_core/gpu_platform.h"
#include "video_core/gpu_thread.h"
#include "video_core/renderer_vulkan/vk_stall_probe.h"
#include "video_core/host1x/host1x.h"
#include "video_core/renderer_base.h"

// RTTI is disabled in this tree (/GR- on MSVC, -fno-rtti on GCC/Clang; see src/CMakeLists.txt).
// typeid() on a polymorphic type is a static-type warning on MSVC and a hard error on GCC, so it
// is only used when the compiler reports RTTI as available.
#if defined(_CPPRTTI) || defined(__GXX_RTTI)
#define SUYU_VIDEO_CORE_HAS_RTTI 1
#else
#define SUYU_VIDEO_CORE_HAS_RTTI 0
#endif

namespace {

#ifdef _WIN32
/// D6 diagnostic: prints the raw return addresses of the GPU thread's current stack and the
/// module+offset each one belongs to, so they can be resolved offline against the build's PDBs.
/// Deliberately avoids dbghelp: video_core is linked into targets that do not link it. suyu_gfx
/// installs its own std::terminate handler, which also symbolises what survives the rethrow.
void PrintGpuThreadStackTrace() noexcept {
    void* frames[32]{};
    const USHORT count = ::RtlCaptureStackBackTrace(1, 32, frames, nullptr);
    std::fprintf(stderr, "[suyu] GPU thread stack (%u frame(s), raw return addresses):\n",
                 static_cast<unsigned>(count));
    for (USHORT index = 0; index < count; ++index) {
        HMODULE module = nullptr;
        if (::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                     GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                 reinterpret_cast<LPCWSTR>(frames[index]), &module) != 0 &&
            module != nullptr) {
            wchar_t wide_path[512]{};
            const DWORD length = ::GetModuleFileNameW(module, wide_path, 512);
            char path[1024]{};
            if (length > 0) {
                ::WideCharToMultiByte(CP_UTF8, 0, wide_path, -1, path,
                                      static_cast<int>(sizeof(path)), nullptr, nullptr);
            }
            const char* name = path;
            for (const char* cursor = path; *cursor != '\0'; ++cursor) {
                if (*cursor == '\\' || *cursor == '/') {
                    name = cursor + 1;
                }
            }
            const auto offset = reinterpret_cast<ULONG_PTR>(frames[index]) -
                                reinterpret_cast<ULONG_PTR>(module);
            std::fprintf(stderr, "  [%02u] %p  %s+0x%llX\n", static_cast<unsigned>(index),
                         frames[index], name, static_cast<unsigned long long>(offset));
        } else {
            std::fprintf(stderr, "  [%02u] %p  <not inside a loaded module>\n",
                         static_cast<unsigned>(index), frames[index]);
        }
    }
}
#else
void PrintGpuThreadStackTrace() noexcept {}
#endif

} // namespace

namespace VideoCommon::GPUThread {

ThreadManager::ThreadManager(VideoCore::GpuPlatform& platform_, VideoCore::GpuBackend& gpu_)
    : platform{platform_}
    , gpu{gpu_}
{}

ThreadManager::~ThreadManager() = default;

void ThreadManager::StartThread(VideoCore::RendererBase& renderer, Core::Frontend::GraphicsContext& context, Tegra::Control::Scheduler& scheduler) {
    rasterizer = renderer.ReadRasterizer();
    thread = std::jthread([&](std::stop_token stop_token) {
        Common::SetCurrentThreadName("GPU");
        Common::SetCurrentThreadPriority(Common::ThreadPriority::Critical);
        platform.RegisterHostThread();

        // D6: this thread had no exception boundary. An exception thrown by a command
        // (scheduler.Push() -> command processing -> renderer) unwound straight out of this
        // thread function and called std::terminate, which on this tree produced no log line,
        // no "SUYU_GFX EXIT" and no WER record. Diagnose it, then rethrow: the process must
        // still die exactly as before, because continuing with a GPU thread that silently lost
        // the throwing command would corrupt the emulation state instead of failing loudly.
        try {
            auto current_context = context.Acquire();
            CommandDataContainer next;
            while (!stop_token.stop_requested()) {
                {
                    ::Vulkan::StallProbe::Accum probe{::Vulkan::StallProbe::gpu_idle_ns};
                    state.queue.PopWait(next, stop_token);
                }
                if (stop_token.stop_requested()) {
                    break;
                }
                if (auto* submit_list = std::get_if<SubmitListCommand>(&next.data)) {
                    scheduler.Push(gpu, submit_list->channel, std::move(submit_list->entries));
                } else if (std::holds_alternative<GPUTickCommand>(next.data)) {
                    gpu.TickWork();
                } else if (const auto* flush = std::get_if<FlushRegionCommand>(&next.data)) {
                    renderer.ReadRasterizer()->FlushRegion(flush->addr, flush->size);
                } else if (const auto* invalidate =
                               std::get_if<InvalidateRegionCommand>(&next.data)) {
                    renderer.ReadRasterizer()->OnCacheInvalidation(invalidate->addr,
                                                                   invalidate->size);
                } else {
                    ASSERT(false);
                }
                state.signaled_fence.store(next.fence);
                if (next.block) {
                    // We have to lock the write_lock to ensure that the condition_variable wait
                    // does not race between the check and the lock itself.
                    std::scoped_lock lk{state.write_lock};
                    state.cv.notify_all();
                }
            }
        } catch (const std::exception& error) {
#if SUYU_VIDEO_CORE_HAS_RTTI
            std::fprintf(stderr,
                         "[suyu] GPU thread: uncaught exception escaped; std::terminate follows "
                         "(type=%s what=\"%s\")\n",
                         typeid(error).name(), error.what());
#else
            std::fprintf(stderr,
                         "[suyu] GPU thread: uncaught exception escaped; std::terminate follows "
                         "(type=std::exception-derived, RTTI disabled; what=\"%s\")\n",
                         error.what());
#endif
            PrintGpuThreadStackTrace();
            std::fflush(stderr);
            throw;
        } catch (...) {
            std::fprintf(stderr,
                         "[suyu] GPU thread: uncaught exception of an unknown type escaped; "
                         "std::terminate follows\n");
            PrintGpuThreadStackTrace();
            std::fflush(stderr);
            throw;
        }
    });
}

void ThreadManager::ShutdownThread() {
    if (!thread.joinable()) {
        return;
    }
    {
        // Under write_lock so no producer can pass the stop check in PushCommand and then
        // block in EmplaceWait on a queue whose consumer has already exited.
        std::scoped_lock lk{state.write_lock};
        thread.request_stop();
    }
    thread.join();
}

void ThreadManager::SubmitList(s32 channel, Tegra::CommandList&& entries, bool is_async) {
    PushCommand(SubmitListCommand(channel, std::move(entries)), false, is_async);
}

void ThreadManager::FlushRegion(DAddr addr, u64 size, bool is_async) {
    if (!is_async) {
        // Always flush with synchronous GPU mode
        PushCommand(FlushRegionCommand(addr, size), false, is_async);
    }
}

void ThreadManager::TickGPU(bool is_async) {
    PushCommand(GPUTickCommand(), false, is_async);
}

void ThreadManager::InvalidateRegion(DAddr addr, u64 size) {
    rasterizer->OnCacheInvalidation(addr, size);
}

void ThreadManager::FlushAndInvalidateRegion(DAddr addr, u64 size, bool is_async) {
    if (Settings::IsGPULevelHigh()) {
        if (!is_async) {
            PushCommand(FlushRegionCommand(addr, size), false, is_async);
        } else {
            const u64 fence = gpu.RequestFlush(addr, size);
            TickGPU(is_async);
            gpu.WaitForSyncOperation(fence);
        }
    }
    rasterizer->OnCacheInvalidation(addr, size);
}

u64 ThreadManager::PushCommand(CommandData&& command_data, bool block, bool is_async) {
    if (!is_async) {
        // In synchronous GPU mode, block the caller until the command has executed
        block = true;
    }

    std::unique_lock lk(state.write_lock);
    if (thread.get_stop_token().stop_requested()) {
        // No consumer is left; queueing would only fill the queue and block the caller.
        return state.last_fence;
    }
    const u64 fence{++state.last_fence};
    state.queue.EmplaceWait(std::move(command_data), fence, block);

    if (block) {
        state.cv.wait(lk, thread.get_stop_token(), [this, fence] {
            return fence <= state.signaled_fence.load(std::memory_order_relaxed);
        });
    }

    return fence;
}

} // namespace VideoCommon::GPUThread
