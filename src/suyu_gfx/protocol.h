// SPDX-FileCopyrightText: Copyright 2026 suyu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// P4/P5 control protocol between the emulator backend and the headless gfx process.
//
// The method numbers and the Composite payload layout are a wire contract: the backend proxy in
// src/video_core/gpu_backend_remote.h encodes them with the same constants. Keep the values in
// sync; main.cpp static_asserts them against the backend header so a silent drift fails the build.

#include <cstddef>

#include "common/common_types.h"
#include "gfx_ipc/nvdrv_wire.h"

namespace SuyuGfx {

/// Teardown frame. Sent by the backend once, on shutdown.
static constexpr s32 kMethodShutdown = 0;

/// Composite request. Fire-and-forget in P4: no response frame.
static constexpr s32 kMethodComposite = 1001;

/// Applet capture request/response. The request payload is empty; the response is one frame with
/// the same method whose payload is the bytes returned by GpuBackend::GetAppletCaptureBuffer().
static constexpr s32 kMethodGetAppletCaptureBuffer = 1002;

/// P5 nvdrv ioctl forwarding. The payload layouts live in gfx_ipc/nvdrv_wire.h; main.cpp asserts
/// these values against the backend header so a drift fails the build.
static constexpr s32 kMethodIoctl1 = GfxIpc::Nvdrv::kMethodIoctl1;
static constexpr s32 kMethodIoctl2 = GfxIpc::Nvdrv::kMethodIoctl2;
static constexpr s32 kMethodIoctl3 = GfxIpc::Nvdrv::kMethodIoctl3;
/// P5-B4: one event slot reached its syncpoint. Payload is a single u32 event id; sent by the
/// frontend's signal thread, consumed by the backend's event pump or ioctl receive loop.
static constexpr s32 kMethodEventSignal = GfxIpc::Nvdrv::kMethodEventSignal;

/// Composite (1001) request payload, little-endian, no padding:
///
///   offset  0: layer count  u32
///   offset  4: fence count  u32
///   offset  8: layer_count * 52 bytes (GfxIpc::PodWireSize<Tegra::FramebufferConfig>)
///   offset  8 + 52 * layer_count: fence_count * 8 bytes
///              (GfxIpc::PodWireSize<Service::Nvidia::NvFence>)
///
/// Both element encodings come from gfx_ipc/serialize.h, exactly like the backend's encoder.
static constexpr std::size_t kCompositeCountsSize = 2 * sizeof(u32);

/// Defensive bounds on a Composite request. A Switch title produces a handful of layers and a
/// small fence set; these caps keep a malformed or hostile frame from making this process
/// allocate unbounded vectors before the payload-size check rejects it.
static constexpr u32 kMaxCompositeLayers = 64;
static constexpr u32 kMaxCompositeFences = 4096;

} // namespace SuyuGfx
