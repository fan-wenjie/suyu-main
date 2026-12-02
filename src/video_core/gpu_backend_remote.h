// SPDX-FileCopyrightText: Copyright 2026 suyu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "common/common_types.h"
#include "gfx_ipc/nvdrv_wire.h"
#include "video_core/gpu_backend.h"

namespace GfxIpc {
class Channel;
} // namespace GfxIpc

namespace VideoCore {

// ---------------------------------------------------------------------------------------------
// P4 control protocol (contract with src/suyu_gfx, see docs/ioctl-split-pc-plan.md §P4)
// ---------------------------------------------------------------------------------------------

/// Teardown frame. Sent once, by NotifyShutdown() or by the destructor, whichever comes first.
inline constexpr s32 kRemoteGpuMethodShutdown = 0;

/// Composite request, sent by RequestComposite(); no response frame in P4.
inline constexpr s32 kRemoteGpuMethodComposite = 1001;

/// Applet capture request. Empty request payload, one response frame with the same method whose
/// payload is handed back as `std::vector<u8>` (possibly empty).
inline constexpr s32 kRemoteGpuMethodGetAppletCaptureBuffer = 1002;

// P5 nvdrv ioctl forwarding. The payload layouts are defined once in gfx_ipc/nvdrv_wire.h; these
// aliases exist so that code which only includes this header can name the methods without pulling
// the wire header into its own includes.
inline constexpr s32 kRemoteGpuMethodIoctl1 = GfxIpc::Nvdrv::kMethodIoctl1;
inline constexpr s32 kRemoteGpuMethodIoctl2 = GfxIpc::Nvdrv::kMethodIoctl2;
inline constexpr s32 kRemoteGpuMethodIoctl3 = GfxIpc::Nvdrv::kMethodIoctl3;
inline constexpr s32 kRemoteGpuMethodEventSignal = GfxIpc::Nvdrv::kMethodEventSignal;

/**
 * GpuBackend implementation that owns nothing and forwards the handful of methods the split
 * process model can actually carry to a GPU living in `suyu_gfx.exe`.
 *
 * Transport
 * ---------
 * The proxy is the *client* end of `GfxIpc::CreateChannel()` (is_server == false): the frontend
 * publishes the channel named on its command line and this side connects to it. That
 * direction is deliberate: a client that cannot connect fails after the transport's own timeout
 * and `Create()` returns nullptr, so `Core::System` can fall back to `CreateGPU()` instead of
 * blocking startup forever on a frontend that never came up.
 *
 * Wire format of a Composite (1001) request payload, little-endian:
 *
 *     offset   0: layer count  u32
 *     offset   4: fence count  u32
 *     offset   8: layer count * Tegra::FramebufferConfig, 52 bytes each (GfxIpc::WritePod)
 *     offset 8 + 52 * layer count: fence count * Service::Nvidia::NvFence, 8 bytes each
 *
 * Both element encodings come from gfx_ipc/serialize.h, so the two processes cannot drift on
 * padding or enum width. `suyu_gfx` must decode with the same layout; a u32 count is enough for
 * any frame a Switch title can produce.
 *
 * What actually crosses the channel
 * ---------------------------------
 *  - RequestComposite()            -> 1001, fire-and-forget (no acknowledgement yet)
 *  - GetAppletCaptureBuffer()      -> 1002, request/response
 *  - GetTicks()                    -> local counter, P5 replaces it with the shared state block
 *  - NotifyShutdown() / destructor -> 0, at most once
 *  - Ioctl1/2/3()                  -> 2000/2001/2002, request/response (P5 B1)
 *  - event signals                 -> 3000, frontend -> backend (reserved for B4)
 *
 * Everything else follows the BackendBoundary tags in gpu_backend.h:
 *
 *  - BackendBoundary::FrontendLocal and BackendBoundary::DeviceObjectAccessor must never be called
 *    in the backend process in P4/P5 (P4 阶段后端不得调用). The ones that would have to hand out a
 *    live object (engine, renderer, shader notifier, DMA pusher) are UNREACHABLE; the ones that
 *    are plain notifications are no-ops, because core/memory.cpp reaches them from the guest CPU
 *    path and aborting there would take the whole emulator down for a cache hint.
 *  - BackendBoundary::ChannelAndAddressSpace is where the B3/B4 ioctls will land in P5. Until those
 *    batches run in the frontend, a call here returns a default and names the first stray caller.
 *  - BackendBoundary::CrossProcess methods other than the ones above (the two Host1x() accessors,
 *    ShutdownThread) are handled the same way: fatal assert or no-op as the type allows.
 *
 * The ioctl methods are deliberately not part of the 42-method GpuBackend interface. nvdrv owns the
 * device table and the guest-visible fd; the GPU proxy only provides the transport for it, so these
 * are ordinary public methods on the concrete proxy, discovered by nvdrv through From().
 *
 * Threading
 * ---------
 * `GfxIpc::Channel` is not thread-safe, and RequestComposite (nvdisp thread) and
 * GetAppletCaptureBuffer (VI/compositor thread) really do arrive from different threads, so every
 * transport access is serialised by `channel_mutex`. GetAppletCaptureBuffer and the ioctl exchange
 * therefore block the mutex while they wait for their response; a composite issued from another
 * thread waits for them.
 *
 * Lifecycle
 * ---------
 * The channel is the lifetime of the frontend's GPU: closing it is what makes the frontend's
 * Receive() return false, and the shutdown frame is the only graceful way out. Both happen in the
 * destructor, which is why `Core::System` must destroy `gpu_core` before reaping the child.
 */
class RemoteGpuBackend final : public GpuBackend {
public:
    /// Connects to the frontend serving `channel_name` and returns the proxy. Returns nullptr when
    /// the transport could not be created (invalid name, frontend not listening, peer died), which
    /// callers must treat as a startup failure.
    [[nodiscard]] static std::unique_ptr<RemoteGpuBackend> Create(
        std::string channel_name, const std::array<u8, 0x20>& build_id);

    ~RemoteGpuBackend() override;

    /// Returns the active proxy when `backend` is this process' RemoteGpuBackend, otherwise
    /// nullptr. Used by nvdrv to decide, at Module construction time, whether its device table
    /// belongs to this process or to the gfx process.
    ///
    /// RTTI is disabled in this build (/GR-, -fno-rtti), so this is an identity comparison against
    /// the one instance registered by the constructor rather than a dynamic_cast. It is inline on
    /// purpose: `core` (nvdrv) and `video_core` are separate static libraries, and reading the
    /// inline static variable here avoids adding a new cross-library function symbol.
    [[nodiscard]] static RemoteGpuBackend* From(GpuBackend& backend) noexcept {
        const RemoteGpuBackend* const active = active_instance.load(std::memory_order_acquire);
        if (active == nullptr || static_cast<const GpuBackend*>(active) != &backend) {
            return nullptr;
        }
        // The object is not actually const: `backend` is the same live proxy stored above.
        return const_cast<RemoteGpuBackend*>(active);
    }

    // -----------------------------------------------------------------------------------------
    // P5 ioctl forwarding (B1 and later batches)
    //
    // The guest-visible DeviceFD stays in this process; Module maps it to a frontend token and
    // calls one of these. Each call is a synchronous request/response exchange on the P4 channel:
    // the reply is matched by method number and may be interleaved with method 3000 event frames.
    //
    // Ioctl3's response body is `output` followed by `inline_output`; the frontend is given both
    // sizes in the request and the backend splits the reply at output.size().
    // -----------------------------------------------------------------------------------------

    [[nodiscard]] Service::Nvidia::NvResult Ioctl1(
        u32 fd_token, Service::Nvidia::Ioctl command, std::span<const u8> input,
        std::span<u8> output);

    [[nodiscard]] Service::Nvidia::NvResult Ioctl2(
        u32 fd_token, Service::Nvidia::Ioctl command, std::span<const u8> input,
        std::span<const u8> inline_input, std::span<u8> output);

    [[nodiscard]] Service::Nvidia::NvResult Ioctl3(
        u32 fd_token, Service::Nvidia::Ioctl command, std::span<const u8> input,
        std::span<u8> output, std::span<u8> inline_output);

    // -----------------------------------------------------------------------------------------
    // BackendBoundary::CrossProcess
    // -----------------------------------------------------------------------------------------

    void RequestComposite(std::vector<Tegra::FramebufferConfig>&& layers,
                          std::vector<Service::Nvidia::NvFence>&& fences) override;

    std::vector<u8> GetAppletCaptureBuffer() override;

    /// P4 stand-in: a local counter advanced once per composite request. It is monotonic so guest
    /// timestamp queries do not go backwards, but it is not a time base. P5 replaces it with the
    /// shared state block the frontend writes its real GPU ticks into.
    [[nodiscard]] u64 GetTicks() const override;

    /// P4 阶段后端不得调用: Host1x lives in the gfx process and cannot be proxied by reference.
    /// UNREACHABLE, not a mock.
    [[nodiscard]] Tegra::Host1x::Host1x& Host1x() override;
    [[nodiscard]] const Tegra::Host1x::Host1x& Host1x() const override;

    /// Sends the shutdown frame (idempotent).
    void NotifyShutdown() override;

    /// No wire method in the P4 contract: the frontend stops its own GPU thread when it receives
    /// kRemoteGpuMethodShutdown. Nothing to join in this process.
    void ShutdownThread() override;

    // -----------------------------------------------------------------------------------------
    // BackendBoundary::ChannelAndAddressSpace
    //
    // These belong to the B3/B4 ioctl batches. The ioctl frames themselves are carried by
    // Ioctl1/2/3(), but the channel/GMMU work is still not reachable here, so each one returns a
    // default and reports the first stray caller.
    // -----------------------------------------------------------------------------------------

    [[nodiscard]] std::shared_ptr<Tegra::Control::ChannelState> AllocateChannel() override;

    void InitChannel(Tegra::Control::ChannelState& to_init, u64 program_id) override;

    void BindChannel(s32 channel_id) override;

    void ReleaseChannel(Tegra::Control::ChannelState& to_release) override;

    void InitAddressSpace(Tegra::MemoryManager& memory_manager) override;

    void PushGPUEntries(s32 channel, Tegra::CommandList&& entries) override;

    void FlushCommands() override;

    void OnCommandListEnd() override;

    void TickWork() override;

    [[nodiscard]] u64 RequestFlush(DAddr addr, std::size_t size) override;

    [[nodiscard]] u64 CurrentSyncRequestFence() const override;

    void WaitForSyncOperation(u64 fence) override;

    // -----------------------------------------------------------------------------------------
    // BackendBoundary::FrontendLocal
    // -----------------------------------------------------------------------------------------

    /// P4 阶段后端不得调用: a renderer can only be bound by the process that creates it.
    void BindRenderer(std::unique_ptr<VideoCore::RendererBase> renderer) override;

    /// P4 阶段后端不得调用: starts the frontend's GPU thread.
    void Start() override;

    /// P4 阶段后端不得调用: the CPU context belongs to the frontend's window.
    void ObtainContext() override;

    /// P4 阶段后端不得调用: see ObtainContext().
    void ReleaseContext() override;

    /// P4 阶段后端不得调用: the DMA pusher lives in the gfx process.
    [[nodiscard]] Tegra::DmaPusher& DmaPusher() override;
    [[nodiscard]] const Tegra::DmaPusher& DmaPusher() const override;

    /// Configuration queries. Nothing outside the frontend asks for them today; returning false
    /// keeps the answer well defined (no async emulation, no nvdec in this process) instead of
    /// aborting on a query that cannot corrupt any state.
    [[nodiscard]] bool IsAsync() const override;

    [[nodiscard]] bool UseNvdec() const override;

    /// The five cache-coherence hooks below are called by core/memory.cpp on the guest CPU's
    /// memory path, i.e. in this process, at access rate. They are silent no-ops on purpose: P4's
    /// frontend renders headless, nothing has to be flushed into the host's view of guest memory,
    /// and the defaults below mean "no flush needed" to every caller. They must not log per call.
    void FlushRegion(DAddr addr, u64 size) override;

    [[nodiscard]] RasterizerDownloadArea OnCPURead(DAddr addr, u64 size) override;

    [[nodiscard]] bool OnCPUWrite(DAddr addr, u64 size) override;

    void InvalidateRegion(DAddr addr, u64 size) override;

    void FlushAndInvalidateRegion(DAddr addr, u64 size) override;

    /// P4 阶段后端不得调用: only a renderer invalidates its own caches. No-op here.
    void InvalidateGPUCache() override;

    /// P4 阶段后端不得调用: the frontend's renderer reports its own frame end. No-op here (the
    /// host's PerfStats::EndGameFrame is not driven by the frontend in P4).
    void RendererFrameEndNotify() override;

    // -----------------------------------------------------------------------------------------
    // BackendBoundary::DeviceObjectAccessor
    //
    // P4 阶段后端不得调用. These hand out live objects that only exist in the gfx process; a proxy
    // cannot return a reference to them and must not invent a stand-in one.
    // -----------------------------------------------------------------------------------------

    [[nodiscard]] Tegra::Engines::Maxwell3D& Maxwell3D() override;
    [[nodiscard]] const Tegra::Engines::Maxwell3D& Maxwell3D() const override;

    [[nodiscard]] Tegra::Engines::KeplerCompute& KeplerCompute() override;
    [[nodiscard]] const Tegra::Engines::KeplerCompute& KeplerCompute() const override;

    [[nodiscard]] VideoCore::RendererBase& Renderer() override;
    [[nodiscard]] const VideoCore::RendererBase& Renderer() const override;

    [[nodiscard]] VideoCore::ShaderNotify& ShaderNotify() override;
    [[nodiscard]] const VideoCore::ShaderNotify& ShaderNotify() const override;

private:
    RemoteGpuBackend(std::unique_ptr<GfxIpc::Channel> channel, std::string channel_name,
                     const std::array<u8, 0x20>& build_id);

    /// Reports a call to a method P4 does not implement. The first call in the process is a
    /// warning that names the method; later calls return after one relaxed load, because some of
    /// these sit on per-command paths.
    void Unsupported(const char* method) const;

    /// Sends kRemoteGpuMethodShutdown at most once. The caller must hold `channel_mutex`.
    void SendShutdownLocked();

    /// Dispatches one method 3000 payload into GfxIpc::Nvdrv::DispatchEventSignal(). Shared by
    /// the ioctl exchange loop and the out-of-band pump.
    static void DispatchEventSignalFrame(std::span<const u8> payload);

    /// Starts/stops the out-of-band frame pump. Started by the constructor and stopped by the
    /// destructor before the channel is dropped.
    void StartEventPump();
    void StopEventPump();
    void EventPumpMain(std::shared_ptr<GfxIpc::Channel> pump_channel);

    /// Shared implementation of the three ioctl methods. The method number selects the request
    /// header layout; `inline_input` is only used by Ioctl2 and `inline_output` only by Ioctl3.
    [[nodiscard]] Service::Nvidia::NvResult ExchangeIoctl(
        s32 method, u32 fd_token, Service::Nvidia::Ioctl command, std::span<const u8> input,
        std::span<const u8> inline_input, std::span<u8> output, std::span<u8> inline_output);

    /// Points at the single live proxy, so Module can tell whether `System::GPU()` is remote
    /// without RTTI. Registered by the constructor and cleared by the destructor.
    inline static std::atomic<const RemoteGpuBackend*> active_instance{nullptr};

    /// The transport. Shared with the event pump so that a `channel.reset()` by a failing exchange
    /// cannot destroy the object the pump is polling; the pipe only closes once both are done.
    std::shared_ptr<GfxIpc::Channel> channel;
    std::string channel_name;
    /// Build id of the application this backend serves. P4 only logs it; P5 keys the frontend's
    /// shader cache on it (which is why it is stored instead of being logged and dropped).
    std::array<u8, 0x20> build_id;
    mutable std::mutex channel_mutex;
    mutable std::atomic<u64> tick_counter{};
    /// Guarded by `channel_mutex`.
    bool shutdown_sent{};

    /// Out-of-band frame pump (P5-B4).
    ///
    /// The KEvent bridge needs method 3000 to be consumed while *no* ioctl exchange is in flight:
    /// the guest is blocked in WaitSynchronization on the event, so nothing calls ExchangeIoctl().
    /// The pump polls for readability without touching the stream, then takes `channel_mutex` only
    /// to consume the frame that is already there. Every request/response exchange keeps the
    /// stream for its whole duration, so there is exactly one receiver at a time.
    std::thread event_pump;
    std::atomic_bool event_pump_stop{false};
};

} // namespace VideoCore
