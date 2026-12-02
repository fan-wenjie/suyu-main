// SPDX-FileCopyrightText: Copyright 2026 suyu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <thread>
#include <vector>

#include "common/address_space.h"
#include "common/common_types.h"
#include "core/hle/service/nvdrv/nvdata.h"
#include "gfx_ipc/frame.h"
#include "gfx_ipc/nvdrv_wire.h"
#include "video_core/host1x/syncpoint_manager.h"

namespace Core {
class DeviceMemory;
} // namespace Core

namespace Tegra {
class MemoryManager;
struct CommandList;
} // namespace Tegra

namespace GfxIpc {
class Channel;
} // namespace GfxIpc

namespace VideoCore {
class GpuBackend;
} // namespace VideoCore

namespace SuyuGfx {

/**
 * Frontend half of the P5 nvdrv ioctl bridge.
 *
 * The backend owns the guest-visible DeviceFD and maps it to a self-describing token (device kind
 * in the high byte, backend-chosen instance in the low 24 bits). This class creates per-token state
 * lazily and answers the ioctls that can be executed in this process:
 *
 *  - B1: nvhost-ctrl-gpu constants/queries, nvhost-gpu channel metadata, nvhost-ctrl
 *    NvOsGetConfigU32, and the ZBC table.
 *  - B2: nvmap IocCreate/IocFromId/IocAlloc/IocFree/IocParam/IocGetId. IocAlloc is the one B2
 *    command that carries a guest VA; the backend translates it into a page list of raw physical
 *    offsets before forwarding (see the translation appendix in gfx_ipc/nvdrv_wire.h).
 *  - B3: nvhost-as-gpu. The address space (GMMU), the SMMU allocations and the nvmap pinning are
 *    all created here, on top of this process' MaxwellDeviceMemoryManager. Populating that page
 *    table is what Core::DeviceMemoryManager::MapRawPages() exists for: the backend resolved the
 *    guest pages, this process writes them into tracked_entries.
 *  - B4: AllocGPFIFO / SubmitGPFIFO drive the real GPU thread, and the nvhost-ctrl event ioctls
 *    arm a syncpoint watcher that sends method 3000 when the GPU reaches the fence. The guest's
 *    KEvent lives in the backend process (see nvdrv.h); this side never blocks on a wait.
 *  - D10: nvhost-nvdec / nvhost-nvjpg / nvhost-vic. The two video nodes get their own Host1x
 *    channel (channel syncpoint + a `devices[]` entry in this process' Host1x) and Submit() feeds
 *    the command lists it receives to the decoder that lives here. NvJpg only has the 'H'/0x1
 *    handshake, exactly like the in-process nvhost_nvjpg. See docs/d10-nvdec-bridge.md.
 *
 * Everything that is still not implemented answers with a specific error and a one-time
 * explanation, never with fabricated success.
 *
 * Threading
 * ---------
 * Every request frame arrives on the single reader thread started by main.cpp; that thread is the
 * only caller of HandleFrame(). Sends are serialised by `send_mutex_` because a second producer
 * exists: the syncpoint watcher runs on the GPU thread (Tegra::Host1x::SyncpointManager's action
 * callback) and cannot call Channel::Send() directly - the transport is single-writer. The action
 * therefore only queues the event id, and `signal_thread_` drains the queue and sends method 3000.
 * That thread is a writer, never a reader, so the "one reader" rule is preserved.
 *
 * `gpu_` is set later, by the main thread, once CreateGPU() returns: the reader starts before the
 * GPU exists so that the backend's first B1 ioctl is answered during Vulkan initialisation instead
 * of blocking until the command loop is entered.
 */
class NvdrvServer final {
public:
    NvdrvServer(GfxIpc::Channel& channel, Core::DeviceMemory& device_memory, u64 backing_size);
    ~NvdrvServer();

    NvdrvServer(const NvdrvServer&) = delete;
    NvdrvServer& operator=(const NvdrvServer&) = delete;

    /// Publishes the GPU once CreateGPU() succeeded (or nullptr when it failed). Safe to call from
    /// the main thread while the reader thread is already serving B1 ioctls.
    void SetGpu(VideoCore::GpuBackend* gpu) noexcept {
        gpu_.store(gpu, std::memory_order_release);
        {
            std::scoped_lock lk{gpu_wait_mutex_};
            gpu_published_ = true;
        }
        gpu_wait_cv_.notify_all();
    }

    [[nodiscard]] VideoCore::GpuBackend* Gpu() const noexcept {
        return gpu_.load(std::memory_order_acquire);
    }

    /// Blocks the reader thread until SetGpu() has published the GPU-creation outcome (the GPU
    /// itself, or nullptr when creation failed). B3/B4 ioctls, EventWait and nvmap pin answer
    /// with NotInitialized when they race CreateGPU() on the main thread, and the guest cannot
    /// digest that error: in the split process it walked off to PC=0 (docs §10, RC1). The wait
    /// restores the in-process ordering, where the guest only reaches those ioctls after the GPU
    /// exists. Returns nullptr after `timeout` so a wedged CreateGPU() cannot hang the transport
    /// forever.
    [[nodiscard]] VideoCore::GpuBackend* WaitForGpu(
        std::chrono::milliseconds timeout = std::chrono::milliseconds{120000});

    /// Handles one 2000/2001/2002 frame. Returns false when the response could not be sent, which
    /// the caller must treat like any other transport failure.
    bool HandleFrame(const GfxIpc::FrameHeader& header, std::span<const u8> payload);

    /// Sends one frame. The only thread-safe send entry point: the reader thread uses it for ioctl
    /// responses and applet captures, the signal thread for method 3000.
    bool SendFrame(s32 method, std::span<const u8> payload);

    /// Drops the per-device state (GMMU, channel states, armed syncpoint watchers) while the GPU is
    /// still alive. main.cpp calls this after the reader thread has stopped and before the GPU is
    /// destroyed, so a ChannelState/GMMU is never the last owner of objects that live in the GPU.
    void ReleaseGpuState();

private:
    // -------------------------------------------------------------------------------------
    // B3: per-/dev/nvhost-as-gpu state, a System-free port of Devices::nvhost_as_gpu.
    // -------------------------------------------------------------------------------------
    struct AsGpuState;

    // -------------------------------------------------------------------------------------
    // B4: per-/dev/nvhost-gpu channel state.
    // -------------------------------------------------------------------------------------
    struct GpuChannel;

    // -------------------------------------------------------------------------------------
    // D10: per-/dev/nvhost-nvdec|vic channel state (channel syncpoint, Host1x device slot and the
    // command-list worker). Defined in the .cpp, like AsGpuState and GpuChannel: it needs the
    // Tegra::Host1x device types, which this header deliberately does not pull in.
    // -------------------------------------------------------------------------------------
    struct Host1xChannel;

    struct ZbcColorEntry {
        std::array<u32, 4> color_ds{};
        std::array<u32, 4> color_l2{};
        u32 format{};
        u32 ref_cnt{};
    };

    struct ZbcDepthEntry {
        u32 depth{};
        u32 format{};
        u32 ref_cnt{};
    };

    /// One nvmap handle. Mirrors the fields of NvCore::NvMap::Handle that are visible through the
    /// ioctl surface. `physical_pages` is the page list the backend translated in B2; `d_address`
    /// and `pins` are the SMMU state B3 needs and this process can now create.
    struct NvmapHandle {
        u64 size{};      ///< Page-aligned size, exactly what the guest asked CreateHandle() for.
        u64 align{};     ///< Alignment requested by IocAlloc, page-aligned at minimum.
        u64 aligned_size{}; ///< `align`-aligned size, mirrors NvCore::NvMap::Handle::aligned_size.
        u64 orig_size{}; ///< Unaligned size reported by IocParam(Size).
        u32 flags{};
        u8 kind{};
        s32 dupes{1};    ///< Mirrors NvCore::NvMap::Handle::dupes, so IocFree matches single-process.
        bool allocated{};
        s32 pins{};      ///< SMMU pin count, mirrors NvCore::NvMap::Handle::pins.
        /// Guest VA IocAlloc was called with. Kept for logging and verification only: it is not
        /// usable as an address in this process.
        u64 guest_va{};
        /// Raw physical offset (>> 12) of each 4 KiB page backing `guest_va`, in order. Empty until
        /// IocAlloc succeeds.
        std::vector<u32> physical_pages;
        /// SMMU (device address) allocation while pinned.
        DAddr d_address{};
        /// Low-area GPUVAddr of this handle in Host1x's own GMMU while it is mapped for a video
        /// channel (nvmap's `Handle::pin_virt_address`). This is what nvhost-nvdec/vic MapBuffer
        /// hands back to the guest, and what the decoder resolves its registers through.
        u32 pin_virt_address{};
        /// How many MapBuffer() calls currently reference `pin_virt_address`. Bookkeeping only:
        /// an UnmapBuffer() does not tear the window down (see UnpinNvmapHandleLowArea()), so this
        /// is what ReleaseLowAreaMapping() logs before the last reference goes away.
        s32 low_area_pins{};
    };

    /// Per-token state. Only the members needed by implemented ioctls are present.
    struct DeviceState {
        u64 client_data{};
        s32 nvmap_fd{};
        u32 channel_priority{};
        u32 channel_timeslice{};
        u64 zcull_address{};
        u32 zcull_mode{};
        std::array<bool, 6> object_contexts{};
        std::vector<ZbcColorEntry> zbc_colors;
        std::vector<ZbcDepthEntry> zbc_depths;
        /// Set for DeviceKind::AsGpu tokens only.
        std::unique_ptr<AsGpuState> as_gpu;
        /// Set for DeviceKind::Gpu tokens only.
        std::unique_ptr<GpuChannel> channel;
        /// Set for DeviceKind::NvDec and DeviceKind::Vic tokens only. DeviceKind::NvJpg never
        /// creates one: the in-process nvhost_nvjpg has no Host1x channel either.
        std::unique_ptr<Host1xChannel> host1x;
    };

    /// Frontend-local syncpoint allocator. Mirrors the parts of NvCore::SyncpointManager that the
    /// in-process devices use, without pulling a Core::System in: ids are reserved here and the
    /// counters live in Tegra::Host1x::SyncpointManager, which the GPU thread increments.
    struct SyncpointPool {
        SyncpointPool();
        [[nodiscard]] u32 Allocate();
        void Free(u32 id);
        [[nodiscard]] u32 Increment(u32 id, u32 amount);
        [[nodiscard]] u32 Current(u32 id) const;
        /// Mirrors NvCore::SyncpointManager::IsSyncpointAllocated(): true when `id` is reserved, so
        /// the counter operations are meaningful. Read-only; it changes no counter.
        [[nodiscard]] bool IsReserved(u32 id) const;

        std::array<bool, Service::Nvidia::MaxSyncPoints> reserved{};
        std::array<u32, Service::Nvidia::MaxSyncPoints> max_value{};
        mutable std::mutex mutex;
    };

    /// One nvhost-ctrl event slot. `registered` mirrors nvhost_ctrl::InternalEvent::registered;
    /// `armed` mirrors "the guest is waiting on this slot", i.e. a syncpoint watcher exists.
    struct WatchedEvent {
        bool registered{};
        bool armed{};
        /// Set by the watcher callback (GPU thread) when the syncpoint reached its target. The
        /// callback cannot clear `armed` itself: SyncpointManager runs guest actions while holding
        /// its non-recursive `guard`, so touching the manager from inside the action deadlocks.
        /// The next EventWait/Disarm on this slot harvests the flag and resets the slot, exactly
        /// like the in-process device's EventState::Signalled.
        std::atomic_bool fired{false};
        u32 syncpoint{};
        u32 target{};
        Tegra::Host1x::SyncpointManager::ActionHandle handle{};
    };

    [[nodiscard]] DeviceState& StateFor(u32 token);
    [[nodiscard]] AsGpuState& AsGpuFor(u32 token);
    [[nodiscard]] GpuChannel& ChannelFor(u32 token);

    // -------------------------------------------------------------------------------------
    // Request handlers
    // -------------------------------------------------------------------------------------

    [[nodiscard]] Service::Nvidia::NvResult HandleNvhostCtrlGpu(
        u32 token, Service::Nvidia::Ioctl command, std::span<const u8> input,
        std::span<u8> output, std::span<u8> inline_output, bool is_ioctl3);

    [[nodiscard]] Service::Nvidia::NvResult HandleNvhostGpu(
        u32 token, Service::Nvidia::Ioctl command, std::span<const u8> input,
        std::span<const u8> inline_input, std::span<u8> output, s32 method);

    [[nodiscard]] Service::Nvidia::NvResult HandleNvhostAsGpu(
        u32 token, Service::Nvidia::Ioctl command, std::span<const u8> input,
        std::span<u8> output, std::span<u8> inline_output, s32 method);

    [[nodiscard]] Service::Nvidia::NvResult HandleNvhostCtrl(
        Service::Nvidia::Ioctl command, std::span<const u8> input, std::span<u8> output,
        s32 method);

    /// Handles one nvmap ioctl. `command` is the raw Ioctl word: the handler checks both the group
    /// (nvmap only accepts 0x1) and the command id, exactly like Devices::nvmap::Ioctl1().
    [[nodiscard]] Service::Nvidia::NvResult HandleNvmap(Service::Nvidia::Ioctl command,
                                                        std::span<const u8> input,
                                                        std::span<u8> output);

    // -------------------------------------------------------------------------------------
    // D10: nvhost-nvdec / nvhost-nvjpg / nvhost-vic
    // -------------------------------------------------------------------------------------

    /// /dev/nvhost-nvdec (kind 7). Dispatch table: nvhost_nvdec.cpp:23-58.
    [[nodiscard]] Service::Nvidia::NvResult HandleNvhostNvDec(
        u32 token, Service::Nvidia::Ioctl command, std::span<const u8> input, std::span<u8> output,
        s32 method);

    /// /dev/nvhost-vic (kind 9). Dispatch table: nvhost_vic.cpp:23-56.
    [[nodiscard]] Service::Nvidia::NvResult HandleNvhostVic(
        u32 token, Service::Nvidia::Ioctl command, std::span<const u8> input, std::span<u8> output,
        s32 method);

    /// /dev/nvhost-nvjpg (kind 8). Dispatch table: nvhost_nvjpg.cpp:19-36 - one command in total.
    [[nodiscard]] Service::Nvidia::NvResult HandleNvhostNvJpg(
        u32 token, Service::Nvidia::Ioctl command, std::span<const u8> input, std::span<u8> output,
        s32 method);

    /// The command table nvhost_nvdec.cpp and nvhost_vic.cpp share through nvhost_nvdec_common;
    /// `kind` selects the two commands VIC does not have (0x7 SetSubmitTimeout, 0x23 GetClkRate).
    [[nodiscard]] Service::Nvidia::NvResult HandleNvhostNvDecCommon(
        u32 token, GfxIpc::Nvdrv::DeviceKind kind, Service::Nvidia::Ioctl command,
        std::span<const u8> input, std::span<u8> output, s32 method);

    /// Returns the channel for `token`, creating the Host1x device, its syncpoint and its command
    /// worker on first use. Returns nullptr only when the GPU never got published (RC1's wait
    /// already blocks for it), which the caller answers with NotInitialized.
    [[nodiscard]] Host1xChannel* Host1xChannelFor(u32 token, GfxIpc::Nvdrv::DeviceKind kind);

    /// D10 handler of group 0x0 / cmd 0x1. `command_raw` is only used to key the one-time report
    /// of a malformed submission.
    [[nodiscard]] Service::Nvidia::NvResult NvDecSubmit(Host1xChannel& channel, u32 command_raw,
                                                        std::span<const u8> input,
                                                        std::span<u8> output);
    /// D10 handler of group 0x0 / cmd 0x9.
    [[nodiscard]] Service::Nvidia::NvResult NvDecMapBuffer(std::span<const u8> input,
                                                           std::span<u8> output);
    /// D10 handler of group 0x0 / cmd 0xa.
    [[nodiscard]] Service::Nvidia::NvResult NvDecUnmapBuffer(std::span<const u8> input,
                                                             std::span<u8> output);

    /// Host1x command-list worker: drains `Host1xChannel::pending` and runs the same submission-mode
    /// state machine as Tegra::CDmaPusher (video_core/cdma_pusher.cpp:27-96).
    void Host1xWorkerMain(Host1xChannel& channel);
    /// Executes one method word of a video channel's command list (CDmaPusher::ExecuteCommand).
    void ExecuteHost1xCommand(Host1xChannel& channel, u32 method, u32 argument);

    /// Reads `size` bytes at `offset` from the frontend's copy of an nvmap handle (its translated
    /// page list plus the shared backing). Returns false when the range is not fully backed.
    [[nodiscard]] bool ReadNvmapRange(const NvmapHandle& handle, u64 offset,
                                      std::span<u8> destination) const;

    /// NvMap::PinHandle(handle, low_area_pin = true): the normal SMMU pin plus a mapping in
    /// Host1x's low GMMU. Returns the low-area GPUVAddr (0 on failure).
    [[nodiscard]] DAddr PinNvmapHandleLowArea(u32 handle_id);
    /// NvMap::UnpinHandle: drops this MapBuffer reference but keeps the window mapped, because the
    /// in-process unmap is deferred to handle-free time (core/nvmap.cpp:242-258).
    void UnpinNvmapHandleLowArea(u32 handle_id);
    /// The deferred half: unmaps the low-area window and drops the SMMU reference it held.
    /// NvMap::FreeHandle() force-unmaps the same way (core/nvmap.cpp:288-294).
    void ReleaseLowAreaMapping(u32 handle_id);

    /// Allocates/frees a Host1x `devices[]` slot. There is no Close wire method, so a slot lives
    /// until this process exits; the allocator exists to keep the index small and in range.
    [[nodiscard]] s32 AllocateHost1xFd();
    void FreeHost1xFd(s32 fd);

    // -------------------------------------------------------------------------------------
    // B3 handlers (one per ioctl)
    // -------------------------------------------------------------------------------------

    [[nodiscard]] Service::Nvidia::NvResult AllocAsEx(AsGpuState& as,
                                                      GfxIpc::Nvdrv::AsGpuAllocAsEx& params);
    [[nodiscard]] Service::Nvidia::NvResult AllocateSpace(AsGpuState& as,
                                                          GfxIpc::Nvdrv::AsGpuAllocSpace& params);
    [[nodiscard]] Service::Nvidia::NvResult FreeSpace(AsGpuState& as,
                                                      GfxIpc::Nvdrv::AsGpuFreeSpace& params);
    [[nodiscard]] Service::Nvidia::NvResult Remap(AsGpuState& as, std::span<const u8> input);
    [[nodiscard]] Service::Nvidia::NvResult MapBufferEx(AsGpuState& as,
                                                        GfxIpc::Nvdrv::AsGpuMapBufferEx& params);
    [[nodiscard]] Service::Nvidia::NvResult UnmapBuffer(AsGpuState& as,
                                                        GfxIpc::Nvdrv::AsGpuUnmapBuffer& params);
    [[nodiscard]] Service::Nvidia::NvResult BindChannel(AsGpuState& as,
                                                       GfxIpc::Nvdrv::BindChannel& params);
    void GetVaRegionsImpl(AsGpuState& as, GfxIpc::Nvdrv::AsGpuGetVaRegions& params);
    [[nodiscard]] bool FreeMappingLocked(AsGpuState& as, u64 offset);

    // -------------------------------------------------------------------------------------
    // B4 handlers
    // -------------------------------------------------------------------------------------

    [[nodiscard]] Service::Nvidia::NvResult HandleAllocGpfifo(u32 token,
                                                              std::span<const u8> input,
                                                              std::span<u8> output);
    [[nodiscard]] Service::Nvidia::NvResult HandleSubmitGpfifo(
        u32 token, Service::Nvidia::Ioctl command, std::span<const u8> input,
        std::span<const u8> inline_input, std::span<u8> output);
    [[nodiscard]] Service::Nvidia::NvResult SubmitGpfifoImpl(
        u32 token, GfxIpc::Nvdrv::GpuSubmitGpfifo& params, Tegra::CommandList&& entries,
        std::span<u8> output);
    [[nodiscard]] bool LoadCommandListHeaders(const GfxIpc::Nvdrv::GpuSubmitGpfifo& params,
                                               Service::Nvidia::Ioctl command,
                                               std::span<const u8> input,
                                               std::span<const u8> inline_input,
                                               Tegra::CommandList& entries);
    [[nodiscard]] bool IsFenceSignalled(Service::Nvidia::NvFence fence) const;
    void EnsureChannelSyncpoint(GpuChannel& device);

    // -------------------------------------------------------------------------------------
    // KEvent bridge (frontend side)
    // -------------------------------------------------------------------------------------

    [[nodiscard]] Service::Nvidia::NvResult EventWait(GfxIpc::Nvdrv::CtrlEventWait& params,
                                                      bool is_allocation);
    [[nodiscard]] Service::Nvidia::NvResult EventRegister(u32 event_id);
    [[nodiscard]] Service::Nvidia::NvResult EventUnregister(u32 event_id);
    [[nodiscard]] Service::Nvidia::NvResult EventUnregisterBatch(u64 mask);
    [[nodiscard]] Service::Nvidia::NvResult EventClearWait(u32 event_id);
    [[nodiscard]] u32 FindFreeEventSlot(u32 syncpoint);
    void DisarmEventLocked(u32 slot);

    /// Called by the syncpoint watcher (GPU thread): queues method 3000 for the signal thread.
    /// Never touches the channel itself.
    void QueueEventSignal(u32 event_id);
    void SignalThreadMain();

    // -------------------------------------------------------------------------------------
    // nvmap SMMU pinning + shared-backing reads
    // -------------------------------------------------------------------------------------

    [[nodiscard]] DAddr PinNvmapHandle(u32 handle);
    void UnpinNvmapHandle(u32 handle);
    [[nodiscard]] bool BuildPhysicalPages(const NvmapHandle& handle,
                                          std::vector<PAddr>& pages) const;
    [[nodiscard]] bool ReadBacking(const GfxIpc::Nvdrv::TranslationAppendix& appendix,
                                   std::size_t size, std::span<u8> destination) const;

    bool SendResponse(s32 method, Service::Nvidia::NvResult result, std::span<const u8> output,
                      std::span<const u8> inline_output);

    /// Reports a command that cannot be executed in this process. Returns `failure` (by default
    /// NotSupported, for device kinds that are not bridged at all) and logs the reason once per
    /// (device kind, command) so a per-frame ioctl cannot flood the log.
    Service::Nvidia::NvResult UnsupportedCommand(
        u32 token_kind, u32 command_raw, const char* reason,
        Service::Nvidia::NvResult failure = Service::Nvidia::NvResult::NotSupported);

    /// True the first time `key` is seen. Used to log a diagnostic exactly once.
    [[nodiscard]] bool FirstTime(u64 key);

    std::atomic<VideoCore::GpuBackend*> gpu_{nullptr};
    /// Set exactly once, by SetGpu(): "the CreateGPU()/Start() attempt has finished". WaitForGpu()
    /// blocks on this instead of on the pointer, so a failed creation is also a publish.
    std::mutex gpu_wait_mutex_;
    std::condition_variable gpu_wait_cv_;
    bool gpu_published_{};
    GfxIpc::Channel& channel_;
    Core::DeviceMemory* device_memory_{};
    u8* backing_base_{};
    u64 backing_size_{};

    /// Serialises all Send() calls: reader thread (responses, captures) and signal thread (3000).
    std::mutex send_mutex_;

    std::map<u32, DeviceState> states_;

    /// The nvmap handle table is global, not per device token: the in-process NvMap owns one
    /// Container-wide table, so two /dev/nvmap opens share handle ids.
    std::map<u32, NvmapHandle> nvmap_handles_;
    /// Handle ids increment by 4 per allocation, matching NvCore::NvMap::HandleIdIncrement.
    u32 next_nvmap_handle_{4};

    /// Next Host1x `devices[]` slot. P5 has no Close wire method, so a slot is normally never
    /// returned; the counter only exists to keep the index small and inside the array.
    s32 next_host1x_fd_{1};

    /// Channel syncpoints handed to nvhost-gpu submissions.
    SyncpointPool syncpoints_;

    /// nvhost-ctrl event slots (global, like the single-process nvhost_ctrl device table).
    std::array<WatchedEvent, Service::Nvidia::MaxNvEvents> events_{};
    std::mutex events_mutex_;

    /// Event-signal queue drained by `signal_thread_`.
    std::thread signal_thread_;
    std::mutex signal_mutex_;
    std::condition_variable signal_cv_;
    std::vector<u32> pending_signals_;
    bool signal_thread_stop_{};

    /// Commands already reported, keyed by (device kind << 32) | command, so each logs once.
    std::map<u64, bool> reported_unsupported_;

    /// Monotonic fallback for GetGpuTime when the GPU could not be created (transport-only mode).
    u64 fallback_ticks_{};
};

} // namespace SuyuGfx
