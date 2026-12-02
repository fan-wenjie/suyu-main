// SPDX-FileCopyrightText: Copyright 2026 suyu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2014 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <memory>
#include <string>

#include "common/common_types.h"

namespace Core {
class DeviceMemory;
}

namespace Core::Frontend {
class EmuWindow;
}

namespace VideoCore {

class GpuBackend;
class GpuPlatform;

/**
 * Creates the GPU backend that lives in this process and binds a renderer to it.
 * @param emu_window    Window used to create the graphics context and to present to.
 * @param platform      Host services the GPU stack needs (power state, GPU ticks, guest dirty
 *                      memory, perf stats, host thread registration). Must outlive the backend.
 * @param device_memory Guest physical memory backing the GPU's device memory manager. Must
 *                      outlive the backend.
 * @returns The backend, or nullptr if the renderer failed to initialize.
 */
[[nodiscard]] std::unique_ptr<GpuBackend> CreateGPU(Core::Frontend::EmuWindow& emu_window,
                                                    GpuPlatform& platform,
                                                    Core::DeviceMemory& device_memory);

/**
 * Creates a GPU backend that forwards the calls the split process model can carry to a GPU living
 * in `suyu_gfx.exe`.
 *
 * P4 implements exactly four of the 42 GpuBackend methods over the channel: RequestComposite
 * (method 1001), GetAppletCaptureBuffer (1002), GetTicks (a local counter until P5 shares the
 * frontend's state block) and NotifyShutdown/destructor (method 0). Every other still-local method
 * is documented and handled per its BackendBoundary tag in gpu_backend_remote.h.
 *
 * The frontend must already be running and serving `channel` when this is called; the call is the
 * client half of the handshake and fails after the transport's connect timeout if it is not.
 *
 * @param channel Channel name the frontend was started with (`--gfx-channel`).
 * @param build_id Build id of the running application. P4 only logs it; P5 keys the frontend's
 *                 shader cache on it.
 * @returns The proxy, or nullptr when the frontend is unreachable. Callers must treat nullptr as a
 *          startup failure, exactly like a failed CreateGPU().
 */
[[nodiscard]] std::unique_ptr<GpuBackend> CreateRemoteGPU(const std::string& channel,
                                                          const std::array<u8, 0x20>& build_id);

} // namespace VideoCore
