// SPDX-FileCopyrightText: 2021 yuzu Emulator Project
// SPDX-FileCopyrightText: 2021 Skyline Team and Contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstring>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/ranges.h>
#include "common/alignment.h"
#include "common/assert.h"
#include "common/logging.h"
#include "core/core.h"
#include "core/hle/kernel/k_event.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/service/ipc_helpers.h"
#include "core/hle/service/nvdrv/core/container.h"
#include "core/hle/service/nvdrv/devices/nvdevice.h"
#include "core/hle/service/nvdrv/devices/nvdisp_disp0.h"
#include "core/hle/service/nvdrv/devices/nvhost_as_gpu.h"
#include "core/hle/service/nvdrv/devices/nvhost_ctrl.h"
#include "core/hle/service/nvdrv/devices/nvhost_ctrl_gpu.h"
#include "core/hle/service/nvdrv/devices/nvhost_gpu.h"
#include "core/hle/service/nvdrv/devices/nvhost_nvdec.h"
#include "core/hle/service/nvdrv/devices/nvhost_nvdec_common.h"
#include "core/hle/service/nvdrv/devices/nvhost_nvjpg.h"
#include "core/hle/service/nvdrv/devices/nvhost_vic.h"
#include "core/hle/service/nvdrv/devices/nvmap.h"
#include "core/hle/service/nvdrv/nvdrv.h"
#include "core/hle/service/nvdrv/nvdrv_interface.h"
#include "core/hle/service/nvdrv/nvmemp.h"
#include "core/hle/service/nvnflinger/nvnflinger.h"
#include "core/hle/service/server_manager.h"
#include "core/memory.h"
#include "gfx_ipc/nvdrv_wire.h"
#include "video_core/gpu.h"
#include "video_core/gpu_backend_remote.h"

namespace Service::Nvidia {

namespace {

/// Maps a device node name to the frontend token kind. The set matches the builders in the
/// Module constructor; an unknown name is rejected exactly like the single-process Open().
[[nodiscard]] std::optional<GfxIpc::Nvdrv::DeviceKind> RemoteDeviceKindFromName(
    std::string_view name) {
    using GfxIpc::Nvdrv::DeviceKind;
    if (name == "/dev/nvhost-as-gpu") {
        return DeviceKind::AsGpu;
    }
    if (name == "/dev/nvhost-gpu") {
        return DeviceKind::Gpu;
    }
    if (name == "/dev/nvhost-ctrl-gpu") {
        return DeviceKind::CtrlGpu;
    }
    if (name == "/dev/nvmap") {
        return DeviceKind::NvMap;
    }
    if (name == "/dev/nvdisp_disp0") {
        return DeviceKind::Disp;
    }
    if (name == "/dev/nvhost-ctrl") {
        return DeviceKind::Ctrl;
    }
    if (name == "/dev/nvhost-nvdec") {
        return DeviceKind::NvDec;
    }
    if (name == "/dev/nvhost-nvjpg") {
        return DeviceKind::NvJpg;
    }
    if (name == "/dev/nvhost-vic") {
        return DeviceKind::Vic;
    }
    return std::nullopt;
}

/// The events one open of a device node exposes for its whole lifetime.
///
/// Devices::nvhost_ctrl_gpu creates two ("CtrlGpuErrorNotifier", "CtrlGpuUnknownEvent") and
/// Devices::nvhost_gpu three, selected by the ids their QueryEvent() switches on. They are the
/// only events in this tree that are handed out but never signalled.
struct RemoteDeviceEventTable {
    u32 count{};
    std::array<const char*, 3> names{};
};

[[nodiscard]] const RemoteDeviceEventTable* RemoteDeviceEventsFor(
    GfxIpc::Nvdrv::DeviceKind kind) {
    static const RemoteDeviceEventTable ctrl_gpu{
        2, {{"CtrlGpuErrorNotifier", "CtrlGpuUnknownEvent", nullptr}}};
    static const RemoteDeviceEventTable gpu{
        3,
        {{"GpuChannelSMExceptionBreakpointInt", "GpuChannelSMExceptionBreakpointPause",
          "GpuChannelErrorNotifier"}}};

    switch (kind) {
    case GfxIpc::Nvdrv::DeviceKind::CtrlGpu:
        return &ctrl_gpu;
    case GfxIpc::Nvdrv::DeviceKind::Gpu:
        return &gpu;
    default:
        return nullptr;
    }
}

} // Anonymous namespace

EventInterface::EventInterface(Module& module_) : module{module_}, guard{}, on_signal{} {}

EventInterface::~EventInterface() = default;

Kernel::KEvent* EventInterface::CreateEvent(std::string name) {
    Kernel::KEvent* new_event = module.service_context.CreateEvent(std::move(name));
    return new_event;
}

void EventInterface::FreeEvent(Kernel::KEvent* event) {
    module.service_context.CloseEvent(event);
}

void LoopProcess(Core::System& system) {
    auto server_manager = std::make_unique<ServerManager>(system);
    auto module = std::make_shared<Module>(system);
    const auto NvdrvInterfaceFactoryForApplication = [&, module] {
        return std::make_shared<NVDRV>(system, module, "nvdrv");
    };
    const auto NvdrvInterfaceFactoryForApplets = [&, module] {
        return std::make_shared<NVDRV>(system, module, "nvdrv:a");
    };
    const auto NvdrvInterfaceFactoryForSysmodules = [&, module] {
        return std::make_shared<NVDRV>(system, module, "nvdrv:s");
    };
    const auto NvdrvInterfaceFactoryForTesting = [&, module] {
        return std::make_shared<NVDRV>(system, module, "nvdrv:t");
    };
    server_manager->RegisterNamedService("nvdrv", NvdrvInterfaceFactoryForApplication);
    server_manager->RegisterNamedService("nvdrv:a", NvdrvInterfaceFactoryForApplets);
    server_manager->RegisterNamedService("nvdrv:s", NvdrvInterfaceFactoryForSysmodules);
    server_manager->RegisterNamedService("nvdrv:t", NvdrvInterfaceFactoryForTesting);
    server_manager->RegisterNamedService("nvmemp", std::make_shared<NVMEMP>(system));
    ServerManager::RunServer(std::move(server_manager));
}

Module::Module(Core::System& system)
    : service_context{system, "nvdrv"}, events_interface{*this} {
    // P5 split mode: every device lives in the gfx process. Constructing a Container here would
    // resolve system.Host1x(), which is exactly the UNREACHABLE the P4-B delivery reported. The
    // proxy is queried instead of the environment variable so that a failed split launch, which
    // falls back to CreateGPU() while SUYU_GFX_PROCESS stays set, keeps the in-process path.
    if (auto* const remote_backend = VideoCore::RemoteGpuBackend::From(system.GPU())) {
        remote = remote_backend;
        // nvnflinger still runs in this process and owns the guest-visible BufferQueues. Its
        // GraphicBuffer bookkeeping (duplicate/pin/unpin/free) needs a table to talk to, but the
        // real one is in suyu_gfx; RemoteNvMap is that process-local shadow.
        remote_nvmap = std::make_unique<NvCore::RemoteNvMap>();
        // P5-B4: method 3000 frames are dispatched by the transport into this trampoline, which
        // signals the guest KEvent for the slot. Installed here (and cleared by the destructor)
        // so that a request that arrives before the bridge exists cannot call into a dead Module.
        remote_signal_target.store(this, std::memory_order_release);
        GfxIpc::Nvdrv::SetEventSignalHandler(&Module::OnRemoteEventSignal);
        LOG_INFO(Service_NVDRV,
                 "nvdrv: remote GPU mode; device ioctls are forwarded to suyu_gfx (B1 constants, "
                 "B2 nvmap, B3 address space, B4 submit/events)");
        return;
    }

    container = std::make_unique<NvCore::Container>(system.Host1x());
    builders["/dev/nvhost-as-gpu"] = [this, &system](DeviceFD fd) {
        auto device = std::make_shared<Devices::nvhost_as_gpu>(system, *this, *container);
        return open_files.emplace(fd, std::move(device)).first;
    };
    builders["/dev/nvhost-gpu"] = [this, &system](DeviceFD fd) {
        auto device = std::make_shared<Devices::nvhost_gpu>(system, events_interface, *container);
        return open_files.emplace(fd, std::move(device)).first;
    };
    builders["/dev/nvhost-ctrl-gpu"] = [this, &system](DeviceFD fd) {
        auto device = std::make_shared<Devices::nvhost_ctrl_gpu>(system, events_interface);
        return open_files.emplace(fd, std::move(device)).first;
    };
    builders["/dev/nvmap"] = [this, &system](DeviceFD fd) {
        auto device = std::make_shared<Devices::nvmap>(system, *container);
        return open_files.emplace(fd, std::move(device)).first;
    };
    builders["/dev/nvdisp_disp0"] = [this, &system](DeviceFD fd) {
        auto device = std::make_shared<Devices::nvdisp_disp0>(system, *container);
        return open_files.emplace(fd, std::move(device)).first;
    };
    builders["/dev/nvhost-ctrl"] = [this, &system](DeviceFD fd) {
        auto device = std::make_shared<Devices::nvhost_ctrl>(system, events_interface, *container);
        return open_files.emplace(fd, std::move(device)).first;
    };
    builders["/dev/nvhost-nvdec"] = [this, &system](DeviceFD fd) {
        auto device = std::make_shared<Devices::nvhost_nvdec>(system, *container);
        return open_files.emplace(fd, std::move(device)).first;
    };
    builders["/dev/nvhost-nvjpg"] = [this, &system](DeviceFD fd) {
        auto device = std::make_shared<Devices::nvhost_nvjpg>(system);
        return open_files.emplace(fd, std::move(device)).first;
    };
    builders["/dev/nvhost-vic"] = [this, &system](DeviceFD fd) {
        auto device = std::make_shared<Devices::nvhost_vic>(system, *container);
        return open_files.emplace(fd, std::move(device)).first;
    };
}

Module::~Module() {
    if (remote == nullptr) {
        return;
    }

    // Drop the trampoline before releasing the events it can signal.
    GfxIpc::Nvdrv::SetEventSignalHandler(nullptr);
    Module* expected = this;
    remote_signal_target.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);

    for (auto*& event : remote_events) {
        if (event != nullptr) {
            events_interface.FreeEvent(event);
            event = nullptr;
        }
    }
    remote_event_pending = 0;

    // The per-open device events outlive no Module either; free them before the ServiceContext
    // (and the kernel) they belong to goes away.
    ReleaseAllRemoteDeviceEvents();
}

NvCore::Container& Module::GetContainer() {
    if (container == nullptr) {
        // Only the VI/NVNflinger paths still reach this in remote mode. They need the local nvmap
        // table, which P5 deliberately does not create: the table belongs to the frontend. Make the
        // failure explicit instead of dereferencing a null Container.
        UNREACHABLE_MSG("Module::GetContainer(): the nvmap/Host1x core lives in suyu_gfx");
    }
    return *container;
}

NvCore::NvMapBackend& Module::GetNvMapBackend() {
    if (container != nullptr) {
        // Single-process: the real table, exactly the object every nvnflinger path used before.
        return container->GetNvMapFile();
    }

    // Remote mode: the table lives in the frontend. This shadow only serves GraphicBuffer's
    // emulator-internal reference counting; guest nvmap ioctls never go through it.
    ASSERT(remote_nvmap != nullptr);
    return *remote_nvmap;
}

NvCore::SessionId Module::OpenSession(Kernel::KProcess* process) {
    if (container != nullptr) {
        return container->OpenSession(process);
    }

    std::scoped_lock lk{remote_session_mutex};
    if (process != nullptr) {
        for (auto& [id, session] : remote_sessions) {
            if (session.process == process) {
                session.ref_count++;
                return NvCore::SessionId{id};
            }
        }
    }

    const size_t id = next_remote_session++;
    remote_sessions.emplace(id, RemoteSessionEntry{.process = process, .ref_count = 1});
    return NvCore::SessionId{id};
}

void Module::CloseSession(NvCore::SessionId session_id) {
    if (container != nullptr) {
        container->CloseSession(session_id);
        return;
    }

    std::scoped_lock lk{remote_session_mutex};
    const auto it = remote_sessions.find(session_id.id);
    if (it == remote_sessions.end()) {
        return;
    }
    if (it->second.ref_count > 1) {
        it->second.ref_count--;
        return;
    }
    remote_sessions.erase(it);
}

NvResult Module::VerifyFD(DeviceFD fd) const {
    if (fd < 0) {
        LOG_ERROR(Service_NVDRV, "Invalid DeviceFD={}!", fd);
        return NvResult::InvalidState;
    }

    const bool known = remote != nullptr ? remote_tokens.find(fd) != remote_tokens.end()
                                         : open_files.find(fd) != open_files.end();
    if (!known) {
        LOG_ERROR(Service_NVDRV, "Could not find DeviceFD={}!", fd);
        return NvResult::NotImplemented;
    }

    return NvResult::Success;
}

DeviceFD Module::Open(const std::string& device_name, NvCore::SessionId session_id) {
    if (remote != nullptr) {
        const auto kind = RemoteDeviceKindFromName(device_name);
        if (!kind) {
            LOG_ERROR(Service_NVDRV, "Trying to open unknown device {}", device_name);
            return INVALID_NVDRV_FD;
        }

        // The token is self-describing (kind in the high byte), so the frontend can create its
        // state on the first ioctl without an Open wire method. P5 leaves the state allocated
        // until the gfx process exits; Close() only drops the backend mapping.
        const DeviceFD fd = next_fd++;
        remote_tokens.emplace(fd, GfxIpc::Nvdrv::MakeDeviceToken(*kind, next_remote_instance++));
        // Remember which process opened the fd: nvmap IocAlloc's guest VA belongs to that
        // process' address space, and only its page tables can translate it.
        remote_fd_sessions.emplace(fd, session_id);
        LOG_DEBUG(Service_NVDRV, "opened remote device {} as fd {}", device_name, fd);
        return fd;
    }

    auto it = builders.find(device_name);
    if (it == builders.end()) {
        LOG_ERROR(Service_NVDRV, "Trying to open unknown device {}", device_name);
        return INVALID_NVDRV_FD;
    }

    const DeviceFD fd = next_fd++;
    auto& builder = it->second;
    auto device = builder(fd)->second;

    device->OnOpen(session_id, fd);

    return fd;
}

namespace {

/// Appends one little-endian u32 to `destination`. The build is little-endian (see
/// gfx_ipc/frame.h), so this is a memcpy with the byte order spelled out at the wire boundary.
void AppendU32LE(std::vector<u8>& destination, u32 value) {
    const u8 bytes[sizeof(u32)]{static_cast<u8>(value & 0xFF),
                                static_cast<u8>((value >> 8) & 0xFF),
                                static_cast<u8>((value >> 16) & 0xFF),
                                static_cast<u8>((value >> 24) & 0xFF)};
    destination.insert(destination.end(), std::begin(bytes), std::end(bytes));
}

} // Anonymous namespace

Kernel::KEvent* Module::EnsureRemoteEvent(u32 event_id) {
    if (event_id >= MaxNvEvents) {
        return nullptr;
    }

    std::scoped_lock lk{remote_event_mutex};
    Kernel::KEvent*& event = remote_events[event_id];
    if (event == nullptr) {
        event = events_interface.CreateEvent(std::string{"NVCTRL::NvEvent_"} +
                                             std::to_string(event_id));
        if (event == nullptr) {
            LOG_ERROR(Service_NVDRV, "QueryEvent: could not create a KEvent for slot {}", event_id);
            return nullptr;
        }
    }

    const u64 bit = 1ULL << event_id;
    if ((remote_event_pending & bit) != 0) {
        // The frontend reached the fence before the guest asked for the event. Deliver the
        // latched signal now so the wake-up is not lost.
        remote_event_pending &= ~bit;
        event->Signal(service_context.kernel);
    }
    return event;
}

Kernel::KEvent* Module::EnsureRemoteDeviceEvent(DeviceFD fd, u32 token, u32 event_id) {
    const auto kind = GfxIpc::Nvdrv::DecodeDeviceKind(token);
    const RemoteDeviceEventTable* const table = RemoteDeviceEventsFor(kind);
    if (table == nullptr || event_id == 0 || event_id > table->count) {
        return nullptr;
    }

    std::scoped_lock lk{remote_device_event_mutex};
    auto& events = remote_device_events[fd];
    Kernel::KEvent*& event = events[event_id - 1];
    if (event == nullptr) {
        event = events_interface.CreateEvent(table->names[event_id - 1]);
        if (event == nullptr) {
            LOG_ERROR(Service_NVDRV,
                      "QueryEvent: could not create the KEvent for fd {} event id {}", fd,
                      event_id);
            return nullptr;
        }
    }
    return event;
}

void Module::ReleaseRemoteDeviceEvents(DeviceFD fd) {
    std::scoped_lock lk{remote_device_event_mutex};
    const auto it = remote_device_events.find(fd);
    if (it == remote_device_events.end()) {
        return;
    }
    for (auto*& event : it->second) {
        if (event != nullptr) {
            events_interface.FreeEvent(event);
            event = nullptr;
        }
    }
    remote_device_events.erase(it);
}

void Module::ReleaseAllRemoteDeviceEvents() {
    std::scoped_lock lk{remote_device_event_mutex};
    for (auto& entry : remote_device_events) {
        for (auto*& event : entry.second) {
            if (event != nullptr) {
                events_interface.FreeEvent(event);
                event = nullptr;
            }
        }
    }
    remote_device_events.clear();
}

void Module::OnRemoteEventSignal(u32 event_id) {
    Module* const module = remote_signal_target.load(std::memory_order_acquire);
    if (module == nullptr) {
        static std::atomic_bool reported{false};
        if (!reported.exchange(true, std::memory_order_relaxed)) {
            LOG_WARNING(Service_NVDRV,
                        "Received a GPU event signal (slot {}) after the nvdrv Module was destroyed",
                        event_id);
        }
        return;
    }
    module->SignalRemoteEvent(event_id);
}

void Module::SignalRemoteEvent(u32 event_id) {
    if (event_id >= MaxNvEvents) {
        static std::atomic_bool reported{false};
        if (!reported.exchange(true, std::memory_order_relaxed)) {
            LOG_ERROR(Service_NVDRV, "Received a GPU event signal for invalid slot {}", event_id);
        }
        return;
    }

    std::scoped_lock lk{remote_event_mutex};
    Kernel::KEvent* const event = remote_events[event_id];
    if (event == nullptr) {
        // The guest armed the wait, the GPU won the race against QueryEvent. Latch it.
        remote_event_pending |= 1ULL << event_id;
        return;
    }
    event->Signal(service_context.kernel);
}

void Module::ClearRemoteEvent(u32 event_id) {
    if (event_id >= MaxNvEvents) {
        return;
    }

    std::scoped_lock lk{remote_event_mutex};
    remote_event_pending &= ~(1ULL << event_id);
    if (Kernel::KEvent* const event = remote_events[event_id]; event != nullptr) {
        event->Clear(service_context.kernel);
    }
}

void Module::ReleaseRemoteEvent(u32 event_id) {
    if (event_id >= MaxNvEvents) {
        return;
    }

    std::scoped_lock lk{remote_event_mutex};
    remote_event_pending &= ~(1ULL << event_id);
    Kernel::KEvent*& event = remote_events[event_id];
    if (event != nullptr) {
        events_interface.FreeEvent(event);
        event = nullptr;
    }
}

Core::Memory::Memory* Module::RemoteMemory(DeviceFD fd) {
    const auto session_id = remote_fd_sessions.find(fd);
    if (session_id == remote_fd_sessions.end()) {
        return nullptr;
    }

    std::scoped_lock lk{remote_session_mutex};
    const auto session = remote_sessions.find(session_id->second.id);
    if (session == remote_sessions.end() || session->second.process == nullptr) {
        return nullptr;
    }
    return &session->second.process->GetMemory();
}

void Module::TrackRemoteNvmapResult(u32 command, std::span<const u8> input,
                                    std::span<const u8> output, NvResult result) {
    if (result != NvResult::Success) {
        return;
    }

    switch (command) {
    case GfxIpc::Nvdrv::kNvmapCmdCreate: {
        const auto request = GfxIpc::Nvdrv::ReadFixed<GfxIpc::Nvdrv::NvmapIocCreate>(input);
        const auto reply = GfxIpc::Nvdrv::ReadFixed<GfxIpc::Nvdrv::NvmapIocCreate>(output);
        if (reply.handle != 0) {
            remote_nvmap_handles.insert_or_assign(
                reply.handle, Common::AlignUp<u64>(request.size, Core::Memory::YUZU_PAGESIZE));
        }
        break;
    }
    case GfxIpc::Nvdrv::kNvmapCmdFromId: {
        const auto request = GfxIpc::Nvdrv::ReadFixed<GfxIpc::Nvdrv::NvmapIocFromId>(input);
        const auto reply = GfxIpc::Nvdrv::ReadFixed<GfxIpc::Nvdrv::NvmapIocFromId>(output);
        const auto source = remote_nvmap_handles.find(request.id);
        if (reply.handle != 0 && source != remote_nvmap_handles.end()) {
            remote_nvmap_handles.insert_or_assign(reply.handle, source->second);
        }
        break;
    }
    case GfxIpc::Nvdrv::kNvmapCmdFree: {
        const auto request = GfxIpc::Nvdrv::ReadFixed<GfxIpc::Nvdrv::NvmapIocFree>(input);
        if (request.handle != 0) {
            remote_nvmap_handles.erase(request.handle);
        }
        break;
    }
    default:
        break;
    }
}

NvResult Module::ForwardRemoteNvmapAlloc(DeviceFD fd, u32 token, Ioctl command,
                                         std::span<const u8> input, std::span<u8> output) {
    const auto params = GfxIpc::Nvdrv::ReadFixed<GfxIpc::Nvdrv::NvmapIocAlloc>(input);

    // IocAlloc carries no size: it belongs to the handle the guest created earlier, so the only
    // way to know how many guest pages this address spans is the table kept by
    // TrackRemoteNvmapResult(). An unknown handle means the guest is passing an address for
    // memory the backend never saw allocated; translating it would be guesswork.
    const auto size = remote_nvmap_handles.find(params.handle);
    if (size == remote_nvmap_handles.end()) {
        LOG_ERROR(Service_NVDRV,
                  "nvmap IocAlloc: handle {:#X} was not created through this Module; cannot "
                  "translate guest VA {:#X}",
                  params.handle, params.address);
        return NvResult::InvalidAddress;
    }

    Core::Memory::Memory* const memory = RemoteMemory(fd);
    if (memory == nullptr) {
        LOG_ERROR(Service_NVDRV,
                  "nvmap IocAlloc: DeviceFD {} has no guest process; cannot translate VA {:#X}",
                  fd, params.address);
        return NvResult::InvalidAddress;
    }

    const u64 map_size = Common::AlignUp(size->second, Core::Memory::YUZU_PAGESIZE);
    const auto pages =
        memory->GetRawPhysicalPageList(Common::ProcessAddress(params.address), map_size);
    if (!pages || pages->empty()) {
        LOG_ERROR(Service_NVDRV,
                  "nvmap IocAlloc: guest VA {:#X}+{:#X} is not backed by guest DRAM (handle "
                  "{:#X})",
                  params.address, map_size, params.handle);
        return NvResult::InvalidAddress;
    }
    if (pages->size() > GfxIpc::Nvdrv::kMaxTranslatedPages) {
        LOG_ERROR(Service_NVDRV, "nvmap IocAlloc: {:#X} bytes span too many pages to translate",
                  map_size);
        return NvResult::InvalidSize;
    }

    // The guest's parameter block may be truncated (the in-process wrapper zero-pads it), so the
    // appendix is anchored on the wire structure's size, not on input.size().
    std::vector<u8> translated(sizeof(GfxIpc::Nvdrv::NvmapIocAlloc), u8{0});
    std::memcpy(translated.data(), input.data(), (std::min)(input.size(), translated.size()));

    AppendU32LE(translated, static_cast<u32>(pages->size()));
    AppendU32LE(translated, 0);
    for (const PAddr page : *pages) {
        if ((page & (Core::Memory::YUZU_PAGESIZE - 1)) != 0) {
            // GetRawPhysicalPageList returns page-aligned offsets; a misaligned one would silently
            // corrupt the frontend's page table, so refuse instead.
            LOG_ERROR(Service_NVDRV, "nvmap IocAlloc: unaligned physical page {:#X}", page);
            return NvResult::InvalidAddress;
        }
        AppendU32LE(translated, static_cast<u32>(page >> Core::Memory::YUZU_PAGEBITS));
    }

    return remote->Ioctl1(token, command, std::span<const u8>{translated}, output);
}

NvResult Module::ForwardRemoteBindChannel(u32 token, Ioctl command, std::span<const u8> input,
                                          std::span<u8> output) {
    // BindChannel names the nvhost-gpu DeviceFD that the frontend GMMU should be attached to.
    // A backend DeviceFD means nothing on the other side of the channel; the fd is rewritten to
    // the device's frontend token, which the frontend maps to the channel state it created for
    // that nvhost-gpu open.
    const auto params = GfxIpc::Nvdrv::ReadFixed<GfxIpc::Nvdrv::BindChannel>(input);
    const auto target = remote_tokens.find(params.fd);
    if (target == remote_tokens.end()) {
        LOG_ERROR(Service_NVDRV, "BindChannel: fd {} was not opened through this Module", params.fd);
        return NvResult::BadParameter;
    }
    if (GfxIpc::Nvdrv::DecodeDeviceKind(target->second) != GfxIpc::Nvdrv::DeviceKind::Gpu) {
        LOG_ERROR(Service_NVDRV, "BindChannel: fd {} is not an nvhost-gpu device", params.fd);
        return NvResult::BadParameter;
    }

    GfxIpc::Nvdrv::BindChannel rewritten{};
    rewritten.fd = static_cast<s32>(target->second);
    const std::span<const u8> bytes{reinterpret_cast<const u8*>(&rewritten), sizeof(rewritten)};
    return remote->Ioctl1(token, command, bytes, output);
}

NvResult Module::ForwardRemoteSubmitGpfifo(DeviceFD fd, u32 token, Ioctl command,
                                           std::span<const u8> input, std::span<u8> output) {
    const auto params = GfxIpc::Nvdrv::ReadFixed<GfxIpc::Nvdrv::GpuSubmitGpfifo>(input);

    // The non-kickoff shapes carry the command list headers inline (group 'H' cmd 0x8 in the
    // variable part of the input, cmd 0x1b through Ioctl2's inline buffer), so nothing has to be
    // translated here. Only the Ioctl1 kickoff form names a guest VA.
    if (params.num_entries == 0 || params.address == 0) {
        return remote->Ioctl1(token, command, input, output);
    }
    if (params.num_entries > GfxIpc::Nvdrv::kMaxSubmitGpfifoEntries) {
        LOG_ERROR(Service_NVDRV, "SubmitGPFIFO: refusing {} command list headers",
                  params.num_entries);
        return NvResult::InvalidSize;
    }

    Core::Memory::Memory* const memory = RemoteMemory(fd);
    if (memory == nullptr) {
        LOG_ERROR(Service_NVDRV,
                  "SubmitGPFIFO: DeviceFD {} has no guest process; cannot translate GPFIFO VA "
                  "{:#X}",
                  fd, params.address);
        return NvResult::InvalidAddress;
    }

    const u64 start_offset = params.address & Core::Memory::YUZU_PAGEMASK;
    const u64 header_bytes =
        static_cast<u64>(params.num_entries) * GfxIpc::Nvdrv::kCommandListHeaderSize;
    const u64 range_size = Common::AlignUp(start_offset + header_bytes, Core::Memory::YUZU_PAGESIZE);
    const auto base = Common::ProcessAddress(params.address & ~Core::Memory::YUZU_PAGEMASK);
    const auto pages = memory->GetRawPhysicalPageList(base, range_size);
    if (!pages || pages->empty()) {
        LOG_ERROR(Service_NVDRV,
                  "SubmitGPFIFO: guest VA {:#X}+{:#X} is not backed by guest DRAM",
                  params.address, range_size);
        return NvResult::InvalidAddress;
    }
    if (pages->size() > GfxIpc::Nvdrv::kMaxTranslatedPages) {
        LOG_ERROR(Service_NVDRV, "SubmitGPFIFO: {:#X} bytes span too many pages to translate",
                  range_size);
        return NvResult::InvalidSize;
    }

    // Same appendix framing as nvmap IocAlloc, anchored on the fixed structure. The reserved
    // header word carries the sub-page offset of the first entry, because a GPFIFO array is not
    // guaranteed to start on a page boundary.
    std::vector<u8> translated(sizeof(GfxIpc::Nvdrv::GpuSubmitGpfifo), u8{0});
    std::memcpy(translated.data(), input.data(), (std::min)(input.size(), translated.size()));
    AppendU32LE(translated, static_cast<u32>(pages->size()));
    AppendU32LE(translated, static_cast<u32>(start_offset));
    for (const PAddr page : *pages) {
        if ((page & (Core::Memory::YUZU_PAGESIZE - 1)) != 0) {
            LOG_ERROR(Service_NVDRV, "SubmitGPFIFO: unaligned physical page {:#X}", page);
            return NvResult::InvalidAddress;
        }
        AppendU32LE(translated, static_cast<u32>(page >> Core::Memory::YUZU_PAGEBITS));
    }

    return remote->Ioctl1(token, command, std::span<const u8>{translated}, output);
}

NvResult Module::ForwardRemoteCtrlEvent(DeviceFD fd, u32 token, Ioctl command,
                                        std::span<const u8> input, std::span<u8> output) {
    if (command.group != GfxIpc::Nvdrv::kNvhostCtrlGroup) {
        return remote->Ioctl1(token, command, input, output);
    }

    switch (command.cmd) {
    case GfxIpc::Nvdrv::kNvhostCtrlCmdEventRegister: {
        const auto params = GfxIpc::Nvdrv::ReadFixed<GfxIpc::Nvdrv::CtrlEventRegister>(input);
        if (params.user_event_id >= MaxNvEvents) {
            return NvResult::BadParameter;
        }
        const NvResult result = remote->Ioctl1(token, command, input, output);
        if (result == NvResult::Success) {
            // Mirrors nvhost_ctrl::IocCtrlEventRegister: re-registering a slot frees the previous
            // KEvent before creating the new one.
            ReleaseRemoteEvent(params.user_event_id);
            // Side effect only: create (or reuse) the KEvent and deliver a latched signal. The
            // pointer is not needed here, and the explicit void() cast keeps the [[nodiscard]]
            // contract visible on clang, which treats an ignored result as an error under
            // -Werror=all (-Wunused-result). D13 made this file part of the Android build.
            void(EnsureRemoteEvent(params.user_event_id));
        }
        return result;
    }
    case GfxIpc::Nvdrv::kNvhostCtrlCmdEventUnregister: {
        const auto params = GfxIpc::Nvdrv::ReadFixed<GfxIpc::Nvdrv::CtrlEventUnregister>(input);
        const NvResult result = remote->Ioctl1(token, command, input, output);
        if (result == NvResult::Success) {
            ReleaseRemoteEvent(params.user_event_id & 0xFFu);
        }
        return result;
    }
    case GfxIpc::Nvdrv::kNvhostCtrlCmdEventUnregisterBatch: {
        const auto params =
            GfxIpc::Nvdrv::ReadFixed<GfxIpc::Nvdrv::CtrlEventUnregisterBatch>(input);
        const NvResult result = remote->Ioctl1(token, command, input, output);
        if (result == NvResult::Success) {
            u64 mask = params.user_events;
            while (mask != 0) {
                const u32 event_id = static_cast<u32>(std::countr_zero(mask));
                mask &= ~(1ULL << event_id);
                ReleaseRemoteEvent(event_id);
            }
        }
        return result;
    }
    case GfxIpc::Nvdrv::kNvhostCtrlCmdClearEventWait: {
        const auto params = GfxIpc::Nvdrv::ReadFixed<GfxIpc::Nvdrv::CtrlClearEventWait>(input);
        const NvResult result = remote->Ioctl1(token, command, input, output);
        if (result == NvResult::Success) {
            ClearRemoteEvent(params.event_id & 0xFFFFu);
        }
        return result;
    }
    case GfxIpc::Nvdrv::kNvhostCtrlCmdEventWait:
    case GfxIpc::Nvdrv::kNvhostCtrlCmdEventWaitAsync:
        // The frontend answers Success (fence already reached) or Timeout (watcher armed). The
        // KEvent table is not touched here: QueryEvent creates the event, and a signal that
        // overtakes it is latched by SignalRemoteEvent().
        return remote->Ioctl1(token, command, input, output);
    default:
        return remote->Ioctl1(token, command, input, output);
    }
}

NvResult Module::ForwardRemoteIoctl1(DeviceFD fd, u32 token, Ioctl command,
                                     std::span<const u8> input, std::span<u8> output) {
    const auto kind = GfxIpc::Nvdrv::DecodeDeviceKind(token);

    if (kind == GfxIpc::Nvdrv::DeviceKind::NvMap &&
        command.group == GfxIpc::Nvdrv::kNvmapGroup) {
        if (command.cmd == GfxIpc::Nvdrv::kNvmapCmdAlloc) {
            return ForwardRemoteNvmapAlloc(fd, token, command, input, output);
        }

        const NvResult result = remote->Ioctl1(token, command, input, output);
        TrackRemoteNvmapResult(command.cmd, input, output, result);
        return result;
    }

    if (kind == GfxIpc::Nvdrv::DeviceKind::AsGpu &&
        command.group == GfxIpc::Nvdrv::kNvhostAsGpuGroup &&
        command.cmd == GfxIpc::Nvdrv::kNvhostAsGpuCmdBindChannel) {
        return ForwardRemoteBindChannel(token, command, input, output);
    }

    if (kind == GfxIpc::Nvdrv::DeviceKind::Gpu &&
        command.group == GfxIpc::Nvdrv::kNvhostGpuGroup &&
        command.cmd == GfxIpc::Nvdrv::kNvhostGpuCmdSubmitGpfifo) {
        return ForwardRemoteSubmitGpfifo(fd, token, command, input, output);
    }

    if (kind == GfxIpc::Nvdrv::DeviceKind::Ctrl) {
        return ForwardRemoteCtrlEvent(fd, token, command, input, output);
    }

    // Everything else carries only GPUVAddrs, nvmap handle ids or plain constants; the frontend
    // owns every address that appears in them.
    return remote->Ioctl1(token, command, input, output);
}

NvResult Module::Ioctl1(DeviceFD fd, Ioctl command, std::span<const u8> input,
                        std::span<u8> output) {
    if (fd < 0) {
        LOG_ERROR(Service_NVDRV, "Invalid DeviceFD={}!", fd);
        return NvResult::InvalidState;
    }

    if (remote != nullptr) {
        const auto token = remote_tokens.find(fd);
        if (token == remote_tokens.end()) {
            LOG_ERROR(Service_NVDRV, "Could not find remote DeviceFD={}!", fd);
            return NvResult::NotImplemented;
        }
        return ForwardRemoteIoctl1(fd, token->second, command, input, output);
    }

    const auto itr = open_files.find(fd);

    if (itr == open_files.end()) {
        LOG_ERROR(Service_NVDRV, "Could not find DeviceFD={}!", fd);
        return NvResult::NotImplemented;
    }

    return itr->second->Ioctl1(fd, command, input, output);
}

NvResult Module::Ioctl2(DeviceFD fd, Ioctl command, std::span<const u8> input,
                        std::span<const u8> inline_input, std::span<u8> output) {
    if (fd < 0) {
        LOG_ERROR(Service_NVDRV, "Invalid DeviceFD={}!", fd);
        return NvResult::InvalidState;
    }

    if (remote != nullptr) {
        const auto token = remote_tokens.find(fd);
        if (token == remote_tokens.end()) {
            LOG_ERROR(Service_NVDRV, "Could not find remote DeviceFD={}!", fd);
            return NvResult::NotImplemented;
        }
        return remote->Ioctl2(token->second, command, input, inline_input, output);
    }

    const auto itr = open_files.find(fd);

    if (itr == open_files.end()) {
        LOG_ERROR(Service_NVDRV, "Could not find DeviceFD={}!", fd);
        return NvResult::NotImplemented;
    }

    return itr->second->Ioctl2(fd, command, input, inline_input, output);
}

NvResult Module::Ioctl3(DeviceFD fd, Ioctl command, std::span<const u8> input, std::span<u8> output,
                        std::span<u8> inline_output) {
    if (fd < 0) {
        LOG_ERROR(Service_NVDRV, "Invalid DeviceFD={}!", fd);
        return NvResult::InvalidState;
    }

    if (remote != nullptr) {
        const auto token = remote_tokens.find(fd);
        if (token == remote_tokens.end()) {
            LOG_ERROR(Service_NVDRV, "Could not find remote DeviceFD={}!", fd);
            return NvResult::NotImplemented;
        }
        return remote->Ioctl3(token->second, command, input, output, inline_output);
    }

    const auto itr = open_files.find(fd);

    if (itr == open_files.end()) {
        LOG_ERROR(Service_NVDRV, "Could not find DeviceFD={}!", fd);
        return NvResult::NotImplemented;
    }

    return itr->second->Ioctl3(fd, command, input, output, inline_output);
}

NvResult Module::Close(DeviceFD fd) {
    if (remote != nullptr) {
        // Closing a descriptor that this Module does not have installed is a no-op, not an error:
        // the guest really does call Close(0) while tearing down its GPU error-notifier setup, and
        // 0 (like -1) is simply a value no Open() ever returned here. Answering Success keeps a
        // harmless cleanup from turning into an Error line and from pushing the guest further down
        // its failure path.
        const auto token = remote_tokens.find(fd);
        if (token == remote_tokens.end()) {
            LOG_DEBUG(Service_NVDRV,
                      "Close: DeviceFD={} is not open here; treating the close as idempotent", fd);
            return NvResult::Success;
        }
        // P5 has no Close wire method. The frontend state for this token stays allocated; it is
        // reaped when the gfx process exits. B2+ can add a Close frame if token churn matters.
        remote_tokens.erase(token);
        remote_fd_sessions.erase(fd);
        // The device-lifetime KEvents belong to this open, exactly like the in-process device's
        // events belong to the device instance that Close() destroys.
        ReleaseRemoteDeviceEvents(fd);
        return NvResult::Success;
    }

    if (fd < 0) {
        LOG_ERROR(Service_NVDRV, "Invalid DeviceFD={}!", fd);
        return NvResult::InvalidState;
    }

    const auto itr = open_files.find(fd);

    if (itr == open_files.end()) {
        LOG_ERROR(Service_NVDRV, "Could not find DeviceFD={}!", fd);
        return NvResult::NotImplemented;
    }

    itr->second->OnClose(fd);

    open_files.erase(itr);

    return NvResult::Success;
}

NvResult Module::QueryEvent(DeviceFD fd, u32 event_id, Kernel::KEvent*& event) {
    if (fd < 0) {
        LOG_ERROR(Service_NVDRV, "Invalid DeviceFD={}!", fd);
        return NvResult::InvalidState;
    }

    if (remote != nullptr) {
        const auto token = remote_tokens.find(fd);
        if (token == remote_tokens.end()) {
            LOG_ERROR(Service_NVDRV, "QueryEvent: device fd {} was not opened through this Module",
                      fd);
            return NvResult::NotImplemented;
        }

        const auto kind = GfxIpc::Nvdrv::DecodeDeviceKind(token->second);
        if (kind == GfxIpc::Nvdrv::DeviceKind::Ctrl) {
            // nvhost_ctrl hands out one KEvent per event slot; the slot is encoded in the value
            // the frontend returned from IocCtrlEventWait (allocation form: low four bits).
            const u32 slot = GfxIpc::Nvdrv::EventValue::DecodeSlot(event_id);
            if (slot >= MaxNvEvents) {
                // In-process nvhost_ctrl accepts only the two SyncpointEventValue encodings and
                // fails the request for anything else. Keeping that contract, but reporting the
                // value once here, turns a silent "Invalid event request!" into something that
                // names the unexpected encoding.
                static std::atomic_bool reported{false};
                if (!reported.exchange(true, std::memory_order_relaxed)) {
                    LOG_WARNING(Service_NVDRV,
                                "QueryEvent(fd={}, event_id={:#X}) decodes to slot {}, outside "
                                "the {}-slot event table",
                                fd, event_id, slot, MaxNvEvents);
                }
                event = nullptr;
                return NvResult::BadParameter;
            }

            Kernel::KEvent* const kevent = EnsureRemoteEvent(slot);
            if (kevent == nullptr) {
                event = nullptr;
                return NvResult::BadParameter;
            }
            event = kevent;
            return NvResult::Success;
        }

        // /dev/nvhost-ctrl-gpu (ids 1..2) and /dev/nvhost-gpu (ids 1..3) expose a fixed set of
        // events that exist for the lifetime of the open. The in-process devices create them in
        // their constructor; P5 rejected the query instead, which is what left the guest without a
        // waitable GPU error notifier.
        if (Kernel::KEvent* const kevent = EnsureRemoteDeviceEvent(fd, token->second, event_id);
            kevent != nullptr) {
            event = kevent;
            return NvResult::Success;
        }

        // as-gpu / nvdisp / nvdec return nullptr in the in-process path too, and so does an
        // unknown event id on ctrl-gpu / nvhost-gpu. Report the same failure the guest would see
        // in a single-process run, naming the request once.
        static std::atomic_bool reported{false};
        if (!reported.exchange(true, std::memory_order_relaxed)) {
            LOG_WARNING(Service_NVDRV,
                        "QueryEvent(fd={}, event_id={}) on device kind {} has no event; the "
                        "in-process device returns none either",
                        fd, event_id, static_cast<u32>(kind));
        }
        event = nullptr;
        return NvResult::BadParameter;
    }

    const auto itr = open_files.find(fd);

    if (itr == open_files.end()) {
        LOG_ERROR(Service_NVDRV, "Could not find DeviceFD={}!", fd);
        return NvResult::NotImplemented;
    }

    event = itr->second->QueryEvent(event_id);
    if (!event) {
        return NvResult::BadParameter;
    }
    return NvResult::Success;
}

} // namespace Service::Nvidia
