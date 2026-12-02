// SPDX-FileCopyrightText: Copyright 2026 suyu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <memory>
#include <vector>

#include "common/common_types.h"
#include "core/hle/service/nvdrv/nvdata.h"
#include "video_core/framebuffer_config.h"
#include "video_core/rasterizer_download_area.h"

namespace VideoCore {
class RendererBase;
class ShaderNotify;
} // namespace VideoCore

namespace Tegra {

class DmaPusher;
class MemoryManager;
struct CommandList;

namespace Control {
struct ChannelState;
} // namespace Control

namespace Engines {
class Maxwell3D;
class KeplerCompute;
} // namespace Engines

namespace Host1x {
class Host1x;
} // namespace Host1x

} // namespace Tegra

namespace VideoCore {

/**
 * Which boundary a GpuBackend method belongs to once the nvdrv ioctl split turns the emulator into
 * two processes. The interface declares the whole public surface of Tegra::GPU in one class so that
 * P1 can swap the owner of the GPU without touching call sites; these tags tell the remote proxy
 * written in P4 what it has to do with each method.
 */
enum class BackendBoundary : u8 {
    /// Must be executed by the frontend process. A remote proxy forwards the call and waits for the
    /// result; this is what makes the GPU usable from a process that does not own the renderer.
    CrossProcess,

    /// Channel and address space plumbing. Used by the B3/B4 ioctl batches (Zcull/window binding,
    /// AllocGPFIFO, MapBufferEx, SubmitGPFIFO, event wait/register), which run in the frontend once
    /// the ioctl boundary is in place but do not by themselves leave the process in P1.
    ChannelAndAddressSpace,

    /// Frontend-local state, or CPU cache-coherence hooks fed by backend code. A remote proxy may
    /// assert(false): nothing outside the frontend process may call these after P4, and the handful
    /// of backend call sites that exist today are either UI-thread setup or routed through
    /// BackendBoundary::CrossProcess methods instead.
    FrontendLocal,

    /// Accessors for device objects that only exist in the frontend process (renderer, engines,
    /// DMA pusher, shader notifier). They are part of this interface only because in-process call
    /// sites used to reach them through the emulator core's GPU handle; a remote proxy must never
    /// be asked for them.
    DeviceObjectAccessor,
};

/**
 * GPU ownership handle.
 *
 * P1 only needs the indirection: Tegra::GPU is the single implementation, and CreateGPU() hands out
 * a std::unique_ptr<GpuBackend> exactly as before. There is no IPC here, no change to any method's
 * behaviour, and no caller outside the emulator's own process.
 *
 * The methods are grouped below in the same order as BackendBoundary, so a reader (and P4) can map
 * a group to a process without reading gpu.cpp.
 */
class GpuBackend {
public:
    GpuBackend() = default;
    virtual ~GpuBackend() = default;

    GpuBackend(const GpuBackend&) = delete;
    GpuBackend& operator=(const GpuBackend&) = delete;
    GpuBackend(GpuBackend&&) = delete;
    GpuBackend& operator=(GpuBackend&&) = delete;

    // ---------------------------------------------------------------------------------------
    // BackendBoundary::CrossProcess
    // ---------------------------------------------------------------------------------------

    /// Hands a composed frame (layers already translated to DAddr) to the presentation path.
    virtual void RequestComposite(std::vector<Tegra::FramebufferConfig>&& layers,
                                  std::vector<Service::Nvidia::NvFence>&& fences) = 0;

    /// Returns the pixels of the last applet capture, as produced by the renderer.
    virtual std::vector<u8> GetAppletCaptureBuffer() = 0;

    /// Returns the GPU tick counter handed to the guest through the timer engine.
    [[nodiscard]] virtual u64 GetTicks() const = 0;

    /// Gets a mutable reference to the Host1x interface.
    [[nodiscard]] virtual Tegra::Host1x::Host1x& Host1x() = 0;

    /// Gets an immutable reference to the Host1x interface.
    [[nodiscard]] virtual const Tegra::Host1x::Host1x& Host1x() const = 0;

    /// Tells the GPU that the application is shutting down.
    virtual void NotifyShutdown() = 0;

    /// Stops and joins the GPU thread.
    virtual void ShutdownThread() = 0;

    // ---------------------------------------------------------------------------------------
    // BackendBoundary::ChannelAndAddressSpace
    // ---------------------------------------------------------------------------------------

    [[nodiscard]] virtual std::shared_ptr<Tegra::Control::ChannelState> AllocateChannel() = 0;

    virtual void InitChannel(Tegra::Control::ChannelState& to_init, u64 program_id) = 0;

    virtual void BindChannel(s32 channel_id) = 0;

    virtual void ReleaseChannel(Tegra::Control::ChannelState& to_release) = 0;

    virtual void InitAddressSpace(Tegra::MemoryManager& memory_manager) = 0;

    /// Pushes GPU command entries to be processed.
    virtual void PushGPUEntries(s32 channel, Tegra::CommandList&& entries) = 0;

    /// Flushes all currently written commands into the host GPU for execution.
    virtual void FlushCommands() = 0;

    /// Signals the end of a command list.
    virtual void OnCommandListEnd() = 0;

    /// Ticks pending requests within the GPU.
    virtual void TickWork() = 0;

    /// Requests a host GPU memory flush from the CPU.
    [[nodiscard]] virtual u64 RequestFlush(DAddr addr, std::size_t size) = 0;

    /// Obtains the current flush request fence id.
    [[nodiscard]] virtual u64 CurrentSyncRequestFence() const = 0;

    virtual void WaitForSyncOperation(u64 fence) = 0;

    // ---------------------------------------------------------------------------------------
    // BackendBoundary::FrontendLocal
    // ---------------------------------------------------------------------------------------

    /// Binds a renderer to the GPU. Called once, from CreateGPU().
    virtual void BindRenderer(std::unique_ptr<VideoCore::RendererBase> renderer) = 0;

    /// Performs any additional setup necessary in order to begin GPU emulation.
    virtual void Start() = 0;

    /// Obtains the CPU context used by the guest CPU thread.
    virtual void ObtainContext() = 0;

    /// Releases the CPU context used by the guest CPU thread.
    virtual void ReleaseContext() = 0;

    /// Gets a mutable reference to the GPU DMA pusher.
    [[nodiscard]] virtual Tegra::DmaPusher& DmaPusher() = 0;

    /// Gets an immutable reference to the GPU DMA pusher.
    [[nodiscard]] virtual const Tegra::DmaPusher& DmaPusher() const = 0;

    [[nodiscard]] virtual bool IsAsync() const = 0;

    [[nodiscard]] virtual bool UseNvdec() const = 0;

    /// Notifies the rasterizer that the given region has to be flushed to guest memory.
    virtual void FlushRegion(DAddr addr, u64 size) = 0;

    /// Notifies the rasterizer that the guest CPU is about to read the given region.
    [[nodiscard]] virtual RasterizerDownloadArea OnCPURead(DAddr addr, u64 size) = 0;

    /// Notifies the rasterizer that the guest CPU is about to write the given region.
    virtual bool OnCPUWrite(DAddr addr, u64 size) = 0;

    /// Notifies the rasterizer that the given region has to be invalidated.
    virtual void InvalidateRegion(DAddr addr, u64 size) = 0;

    /// Notifies the rasterizer that the given region has to be flushed and invalidated.
    virtual void FlushAndInvalidateRegion(DAddr addr, u64 size) = 0;

    /// Invalidates the host GPU caches so that CPU writes become visible to rendering.
    virtual void InvalidateGPUCache() = 0;

    /// Signals the end of a rendered frame to the renderer.
    virtual void RendererFrameEndNotify() = 0;

    // ---------------------------------------------------------------------------------------
    // BackendBoundary::DeviceObjectAccessor
    // ---------------------------------------------------------------------------------------

    /// Returns a reference to the Maxwell3D GPU engine of the currently bound channel.
    [[nodiscard]] virtual Tegra::Engines::Maxwell3D& Maxwell3D() = 0;

    /// Returns a const reference to the Maxwell3D GPU engine of the currently bound channel.
    [[nodiscard]] virtual const Tegra::Engines::Maxwell3D& Maxwell3D() const = 0;

    /// Returns a reference to the KeplerCompute GPU engine of the currently bound channel.
    [[nodiscard]] virtual Tegra::Engines::KeplerCompute& KeplerCompute() = 0;

    /// Returns a const reference to the KeplerCompute GPU engine of the currently bound channel.
    [[nodiscard]] virtual const Tegra::Engines::KeplerCompute& KeplerCompute() const = 0;

    /// Returns a reference to the underlying renderer.
    [[nodiscard]] virtual VideoCore::RendererBase& Renderer() = 0;

    /// Returns a const reference to the underlying renderer.
    [[nodiscard]] virtual const VideoCore::RendererBase& Renderer() const = 0;

    /// Returns a reference to the shader build notifier.
    [[nodiscard]] virtual VideoCore::ShaderNotify& ShaderNotify() = 0;

    /// Returns a const reference to the shader build notifier.
    [[nodiscard]] virtual const VideoCore::ShaderNotify& ShaderNotify() const = 0;
};

} // namespace VideoCore
