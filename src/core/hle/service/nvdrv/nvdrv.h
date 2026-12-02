// SPDX-FileCopyrightText: Copyright 2026 suyu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: 2021 yuzu Emulator Project
// SPDX-FileCopyrightText: 2021 Skyline Team and Contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <vector>
#include <ankerl/unordered_dense.h>

#include "common/common_types.h"
#include "common/typed_address.h"
#include "core/hle/service/kernel_helpers.h"
#include "core/hle/service/nvdrv/core/container.h"
#include "core/hle/service/nvdrv/nvdata.h"
#include "core/hle/service/service.h"

namespace Core::Memory {
class Memory;
}

namespace Core {
class System;
}

namespace Kernel {
class KEvent;
class KProcess;
} // namespace Kernel

namespace VideoCore {
class RemoteGpuBackend;
}

namespace Service::Nvidia {

namespace NvCore {
class Container;
class NvMapBackend;
class RemoteNvMap;
class SyncpointManager;
} // namespace NvCore

namespace Devices {
class nvdevice;
class nvhost_ctrl;
} // namespace Devices

class Module;

class EventInterface {
public:
    explicit EventInterface(Module& module_);
    ~EventInterface();

    Kernel::KEvent* CreateEvent(std::string name);

    void FreeEvent(Kernel::KEvent* event);

private:
    Module& module;
    std::mutex guard;
    std::list<Devices::nvhost_ctrl*> on_signal;
};

class Module final {
public:
    explicit Module(Core::System& system_);
    ~Module();

    /// Returns a pointer to one of the available devices, identified by its name.
    template <typename T>
    std::shared_ptr<T> GetDevice(DeviceFD fd) {
        auto itr = open_files.find(fd);
        if (itr == open_files.end())
            return nullptr;
        return std::static_pointer_cast<T>(itr->second);
    }

    NvResult VerifyFD(DeviceFD fd) const;

    /// True when this Module forwards ioctls to the gfx process instead of owning devices.
    ///
    /// Set once in the constructor from `RemoteGpuBackend::From(system.GPU())`; the environment
    /// variable alone is not enough, because a failed split launch falls back to the in-process GPU
    /// while `SUYU_GFX_PROCESS` stays set.
    [[nodiscard]] bool IsRemote() const {
        return remote != nullptr;
    }

    /// Opens an nvdrv session for `process`. In single-process mode this is exactly
    /// `container.OpenSession(process)`; in remote mode the session is a lightweight record kept
    /// here, because the frontend must not learn about guest processes or page tables.
    NvCore::SessionId OpenSession(Kernel::KProcess* process);

    /// Releases a session obtained from OpenSession().
    void CloseSession(NvCore::SessionId session_id);

    /// Opens a device node and returns a file descriptor to it.
    DeviceFD Open(const std::string& device_name, NvCore::SessionId session_id);

    /// Sends an ioctl command to the specified file descriptor.
    NvResult Ioctl1(DeviceFD fd, Ioctl command, std::span<const u8> input, std::span<u8> output);

    NvResult Ioctl2(DeviceFD fd, Ioctl command, std::span<const u8> input,
                    std::span<const u8> inline_input, std::span<u8> output);

    NvResult Ioctl3(DeviceFD fd, Ioctl command, std::span<const u8> input, std::span<u8> output,
                    std::span<u8> inline_output);

    /// Closes a device file descriptor and returns operation success.
    NvResult Close(DeviceFD fd);

    NvResult QueryEvent(DeviceFD fd, u32 event_id, Kernel::KEvent*& event);

    /// Returns the local device core. Only valid in single-process mode: the remote path has no
    /// Host1x, and therefore no Container, exactly like the GPU side of the split.
    NvCore::Container& GetContainer();

    /// Returns the nvmap handle table nvnflinger's BufferQueueProducer/GraphicBuffer operate on.
    ///
    /// Single-process mode returns the Container's real NvMap. Remote mode returns a host-side
    /// shadow: the real table is in suyu_gfx, and the guest-visible nvmap ioctls are already
    /// forwarded by Ioctl1(). Never returns nullptr.
    [[nodiscard]] NvCore::NvMapBackend& GetNvMapBackend();

private:
    friend class EventInterface;

    // ---------------------------------------------------------------------------------------
    // P5-B4: KEvent bridge (remote mode only)
    //
    // The frontend owns the syncpoints but not the guest kernel, so it cannot signal a
    // Kernel::KEvent. The split is:
    //
    //   - this process creates and owns one KEvent per nvhost-ctrl event slot, and
    //   - the frontend sends method 3000 `{event_id}` the moment its GPU reaches the fence.
    //
    // The KEvent table is a cache keyed by slot. A signal that arrives before the KEvent exists
    // (the guest is allowed to arm a wait before QueryEvent) is latched in
    // `remote_event_pending` and delivered by EnsureRemoteEvent(), so a fast GPU cannot lose a
    // wake-up.
    // ---------------------------------------------------------------------------------------

    /// Returns (creating if needed) the KEvent for `event_id`, delivering a latched signal.
    [[nodiscard]] Kernel::KEvent* EnsureRemoteEvent(u32 event_id);

    /// Returns (creating if needed) the KEvent the in-process device behind `token` would hand out
    /// for `event_id`, or nullptr when that device has no such event.
    ///
    /// /dev/nvhost-ctrl-gpu (ids 1..2) and /dev/nvhost-gpu (ids 1..3) create a fixed set of events
    /// in their constructor and free them in their destructor; nothing in this tree ever signals
    /// them. QueryEvent is the only way the guest can see them, so remote mode has to mirror them
    /// per opened descriptor instead of rejecting the call.
    [[nodiscard]] Kernel::KEvent* EnsureRemoteDeviceEvent(DeviceFD fd, u32 token, u32 event_id);

    /// Frees the per-open device events of `fd`; called from Close() like the in-process device's
    /// destructor.
    void ReleaseRemoteDeviceEvents(DeviceFD fd);

    /// Frees every per-open device event; called from the destructor.
    void ReleaseAllRemoteDeviceEvents();

    /// Signals the KEvent for `event_id`; latches the signal if the KEvent does not exist yet.
    void SignalRemoteEvent(u32 event_id);

    /// Clears the KEvent for `event_id` (IocCtrlClearEventWait).
    void ClearRemoteEvent(u32 event_id);

    /// Destroys the KEvent for `event_id` (IocCtrlEventUnregister).
    void ReleaseRemoteEvent(u32 event_id);

    /// Static trampoline installed through GfxIpc::Nvdrv::SetEventSignalHandler().
    static void OnRemoteEventSignal(u32 event_id);

    /// Ioctl1 forwarding for /dev/nvhost-ctrl's event commands. This process owns the KEvents and
    /// the slot bookkeeping; the frontend only arms/disarms its syncpoint watchers.
    NvResult ForwardRemoteCtrlEvent(DeviceFD fd, u32 token, Ioctl command,
                                    std::span<const u8> input, std::span<u8> output);

    /// Ioctl1 forwarding for a kickoff SubmitGPFIFO (group 'H', cmd 0x1b): translates the guest
    /// VA of the GPFIFO array into a page list and appends it as a translation appendix.
    NvResult ForwardRemoteSubmitGpfifo(DeviceFD fd, u32 token, Ioctl command,
                                       std::span<const u8> input, std::span<u8> output);

    /// Ioctl1 forwarding for nvhost-as-gpu BindChannel: the frontend cannot resolve a backend
    /// DeviceFD, so the fd is rewritten to the DeviceFD's frontend token.
    NvResult ForwardRemoteBindChannel(u32 token, Ioctl command, std::span<const u8> input,
                                      std::span<u8> output);

    /// Manages syncpoints and the nvmap table on the host. Null in remote mode.
    std::unique_ptr<NvCore::Container> container;

    /// Host-side shadow of the frontend nvmap table used by nvnflinger. Non-null only in remote
    /// mode; single-process nvnflinger uses container->GetNvMapFile() instead.
    std::unique_ptr<NvCore::RemoteNvMap> remote_nvmap;

    /// Non-null only when this Module forwards ioctls to the gfx process.
    VideoCore::RemoteGpuBackend* remote{};

    /// Id to use for the next open file descriptor.
    DeviceFD next_fd = 1;

    using FilesContainerType =
        ankerl::unordered_dense::map<DeviceFD, std::shared_ptr<Devices::nvdevice>>;
    /// Mapping of file descriptors to the devices they reference. Empty in remote mode.
    FilesContainerType open_files;

    /// Backend DeviceFD -> frontend device token. Empty in single-process mode.
    ankerl::unordered_dense::map<DeviceFD, u32> remote_tokens;

    /// Instance counter used to build frontend tokens. The high byte carries the device kind, so
    /// the frontend can create the right state without an Open/Close wire method.
    u32 next_remote_instance{};

    /// A session in remote mode. The process pointer is kept for the B3/B4 batches, which need the
    /// program id and (once address translation is available) the page table; no container exists.
    struct RemoteSessionEntry {
        Kernel::KProcess* process{};
        u32 ref_count{};
    };

    ankerl::unordered_dense::map<size_t, RemoteSessionEntry> remote_sessions;
    size_t next_remote_session{1};
    std::mutex remote_session_mutex;

    /// Backend DeviceFD -> session that opened it. Remote mode has no `nvdevice` objects to hold
    /// this, but the VA translation below needs the opening process' page tables: nvmap IocAlloc's
    /// `address` is a guest VA in *that* process' address space.
    ankerl::unordered_dense::map<DeviceFD, NvCore::SessionId> remote_fd_sessions;

    /// Frontend nvmap handle -> the page-aligned size it was created with. IocAlloc does not carry
    /// a size (it belongs to the handle), so the backend has to remember it from IocCreate/IocFromId
    /// in order to know how many guest pages to translate. Empty until the first nvmap Create.
    ankerl::unordered_dense::map<u32, u64> remote_nvmap_handles;

    /// nvhost-ctrl event slot -> KEvent. Empty until the first Register/QueryEvent.
    std::array<Kernel::KEvent*, MaxNvEvents> remote_events{};
    /// Slots whose signal arrived before the KEvent existed (see EnsureRemoteEvent()).
    u64 remote_event_pending{};
    std::mutex remote_event_mutex;

    /// Number of events an opened device can expose through QueryEvent: /dev/nvhost-ctrl-gpu has
    /// two (ids 1..2) and /dev/nvhost-gpu three (ids 1..3), matching
    /// Devices::nvhost_ctrl_gpu::QueryEvent and Devices::nvhost_gpu::QueryEvent.
    static constexpr u32 MaxRemoteDeviceEvents = 3;

    /// Backend DeviceFD -> the device-lifetime events that open exposes, indexed by
    /// `event_id - 1`. The entry appears on the first QueryEvent for that fd and disappears on
    /// Close(), which is exactly the lifetime of the in-process device instance.
    ankerl::unordered_dense::map<DeviceFD, std::array<Kernel::KEvent*, MaxRemoteDeviceEvents>>
        remote_device_events;
    std::mutex remote_device_event_mutex;

    /// The Module that owns the event table. Set for the lifetime of the single remote Module and
    /// read by the static 3000-frame trampoline.
    inline static std::atomic<Module*> remote_signal_target{nullptr};

    /// Returns the opening process' memory interface, or nullptr when the fd/session is unknown or
    /// the session was opened without a process. Only valid in remote mode.
    [[nodiscard]] Core::Memory::Memory* RemoteMemory(DeviceFD fd);

    /// Ioctl1 forwarding, including the B2 guest VA -> PA translation appendix for nvmap.
    NvResult ForwardRemoteIoctl1(DeviceFD fd, u32 token, Ioctl command, std::span<const u8> input,
                                 std::span<u8> output);

    /// Keeps remote_nvmap_handles in sync with the frontend's handle table.
    void TrackRemoteNvmapResult(u32 command, std::span<const u8> input, std::span<const u8> output,
                                NvResult result);

    /// Translates nvmap IocAlloc's guest VA into the page list the frontend needs, and forwards the
    /// call with the appendix appended. Returns InvalidAddress when the range is not backed.
    NvResult ForwardRemoteNvmapAlloc(DeviceFD fd, u32 token, Ioctl command,
                                     std::span<const u8> input, std::span<u8> output);

    KernelHelpers::ServiceContext service_context;

    EventInterface events_interface;

    ankerl::unordered_dense::map<std::string,
                                 std::function<FilesContainerType::iterator(DeviceFD)>>
        builders;
};

void LoopProcess(Core::System& system);

} // namespace Service::Nvidia
