// SPDX-FileCopyrightText: Copyright 2026 suyu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <functional>

#include "common/common_types.h"

namespace VideoCore {

/**
 * The host services the GPU stack needs, and nothing else.
 *
 * This is the entire contract between `src/video_core/` and the emulator core that owns it. The
 * GPU backend, its command thread, its DMA pusher and its engines take a reference to this
 * interface instead of the core object, so the whole GPU stack can be compiled and linked into a
 * process that does not have the core at all (the P3/P4 gfx process).
 *
 * It is intentionally narrow: five methods, each one a service that genuinely lives outside the
 * GPU. Everything else the GPU needs is either owned by the GPU itself (Host1x, engines, command
 * thread) or passed in by value (device memory, renderer). Do not grow this interface with
 * accessors for GPU-owned objects; hand those out through `GpuBackend` or a concrete reference.
 *
 * The in-process frontend backs this with the live core object in `src/core/core.cpp`; the gfx
 * process will provide its own implementation in P3/P4.
 */
class GpuPlatform {
public:
    virtual ~GpuPlatform() = default;

    /// True while the emulated console is powered on. Polled by the DMA pusher to stop work.
    virtual bool IsPoweredOn() = 0;

    /// Reports the guest memory ranges the CPU dirtied since the last call, one callback per
    /// range. The GPU invalidates its cached view of those ranges before reading guest memory.
    virtual void GatherGPUDirtyMemory(std::function<void(PAddr, std::size_t)>& callback) = 0;

    /// The GPU time base as observed by the guest, in GPU ticks. The user's GPU overclock
    /// setting is already applied: this is the value `GpuBackend::GetTicks()` must return and the
    /// value the Maxwell3D query engine stamps into guest memory.
    virtual u64 GetGPUTicks() = 0;

    /// Called once per guest frame, after the renderer has finished presenting it.
    virtual void EndGameFrame() = 0;

    /// Registers the calling thread with the host core. The GPU thread calls this on startup.
    virtual void RegisterHostThread() = 0;
};

} // namespace VideoCore
