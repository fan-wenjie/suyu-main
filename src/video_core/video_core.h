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
 * Creates a GPU backend that forwards every GpuBackend call to a GPU living in another process.
 *
 * P1 only reserves the entry point: the transport (P3) and the frontend process (P4) do not exist
 * yet, so this logs an error and returns nullptr. Callers must treat nullptr as a startup failure,
 * exactly like a failed CreateGPU().
 *
 * @param channel Transport endpoint the frontend process is listening on.
 * @param build_id Build id of the running application, used to key the frontend's shader cache.
 */
[[nodiscard]] std::unique_ptr<GpuBackend> CreateRemoteGPU(const std::string& channel,
                                                          const std::array<u8, 0x20>& build_id);

} // namespace VideoCore
