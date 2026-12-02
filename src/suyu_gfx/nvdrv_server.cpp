// SPDX-FileCopyrightText: Copyright 2026 suyu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "nvdrv_server.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <deque>
#include <exception>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "common/alignment.h"
#include "common/assert.h"
#include "common/bit_util.h"
#include "common/logging.h"
#include "core/device_memory.h"
#include "gfx_ipc/channel.h"
#include "gfx_ipc/serialize.h"
#include "video_core/control/channel_state.h"
#include "video_core/dma_pusher.h"
#include "video_core/engines/puller.h"
#include "video_core/gpu_backend.h"
#include "video_core/host1x/control.h"
#include "video_core/host1x/host1x.h"
#include "video_core/host1x/nvdec.h"
#include "video_core/host1x/vic.h"
#include "video_core/memory_manager.h"
#include "video_core/pte_kind.h"

namespace SuyuGfx {

using Service::Nvidia::Ioctl;
using Service::Nvidia::NvFence;
using Service::Nvidia::NvResult;

namespace NvWire = GfxIpc::Nvdrv;

namespace {

constexpr u64 kPageSize = 0x1000;
constexpr u32 kPageBits = 12;
/// Mirrors NvCore's BIG_PAGE_SIZE (16 * 4 KiB): the SMMU allocations are rounded up to it.
constexpr u64 kSmmuBigPageSize = 16 * kPageSize;

/// Mapping used by nvhost_gpu::GetObjectContextClassNumberIndex().
[[nodiscard]] s32 ObjectContextIndex(u32 class_num) noexcept {
    switch (class_num) {
    case 0x902D:
        return 0;
    case 0xB197:
        return 1;
    case 0xB1C0:
        return 2;
    case 0xA140:
        return 3;
    case 0xB0B5:
        return 4;
    case 0xB06F:
        return 5;
    default:
        return -1;
    }
}

[[nodiscard]] GfxIpc::Nvdrv::GpuCharacteristics MakeGpuCharacteristics() noexcept {
    GfxIpc::Nvdrv::GpuCharacteristics gc{};
    gc.arch = 0x120;
    gc.impl = 0xb;
    gc.rev = 0xa1;
    gc.num_gpc = 0x1;
    gc.l2_cache_size = 0x40000ULL;
    gc.on_board_video_memory_size = 0x0ULL;
    gc.num_tpc_per_gpc = 0x2;
    gc.bus_type = 0x20;
    gc.big_page_size = 0x20000;
    gc.compression_page_size = 0x20000;
    gc.pde_coverage_bit_count = 0x1B;
    gc.available_big_page_sizes = 0x30000;
    gc.gpc_mask = 0x1;
    gc.sm_arch_sm_version = 0x503;
    gc.sm_arch_spa_version = 0x503;
    gc.sm_arch_warp_count = 0x80;
    gc.gpu_va_bit_count = 0x28;
    gc.reserved = 0x0;
    gc.flags = 0x55ULL;
    gc.twod_class = 0x902D;
    gc.threed_class = 0xB197;
    gc.compute_class = 0xB1C0;
    gc.gpfifo_class = 0xB06F;
    gc.inline_to_memory_class = 0xA140;
    gc.dma_copy_class = 0xB0B5;
    gc.max_fbps_count = 0x1;
    gc.fbp_en_mask = 0x0;
    gc.max_ltc_per_fbp = 0x2;
    gc.max_lts_per_ltc = 0x1;
    gc.max_tex_per_tpc = 0x0;
    gc.max_gpc_count = 0x1;
    gc.rop_l2_en_mask_0 = 0x21D70;
    gc.rop_l2_en_mask_1 = 0x0;
    gc.chipname = 0x6230326D67ULL;
    gc.gr_compbit_store_base_hw = 0x0ULL;
    return gc;
}

[[nodiscard]] GfxIpc::Nvdrv::GpuCharacteristicsArgs MakeGpuCharacteristicsArgs() noexcept {
    GfxIpc::Nvdrv::GpuCharacteristicsArgs params{};
    params.gpu_characteristics_buf_size = 0xA0ULL;
    params.gpu_characteristics_buf_addr = 0xdeadbeefULL;
    params.gc = MakeGpuCharacteristics();
    return params;
}

// ---------------------------------------------------------------------------------------------
// B4: the fence action command lists nvhost_gpu::SubmitGPFIFOImpl() appends around a submission.
// Copied from the in-process device so the guest sees the same command stream.
// ---------------------------------------------------------------------------------------------

[[nodiscard]] Tegra::CommandHeader BuildFenceAction(Tegra::Engines::Puller::FenceOperation op,
                                                    u32 syncpoint_id) {
    Tegra::Engines::Puller::FenceAction result{};
    result.op.Assign(op);
    result.syncpoint_id.Assign(syncpoint_id);
    return {result.raw};
}

[[nodiscard]] boost::container::small_vector<Tegra::CommandHeader, 512> BuildWaitCommandList(
    NvFence fence) {
    return {
        Tegra::BuildCommandHeader(Tegra::BufferMethods::SyncpointPayload, 1,
                                  Tegra::SubmissionMode::Increasing),
        {fence.value},
        Tegra::BuildCommandHeader(Tegra::BufferMethods::SyncpointOperation, 1,
                                  Tegra::SubmissionMode::Increasing),
        BuildFenceAction(Tegra::Engines::Puller::FenceOperation::Acquire, fence.id),
    };
}

[[nodiscard]] boost::container::small_vector<Tegra::CommandHeader, 512> BuildIncrementCommandList(
    NvFence fence) {
    boost::container::small_vector<Tegra::CommandHeader, 512> result{
        Tegra::BuildCommandHeader(Tegra::BufferMethods::SyncpointPayload, 1,
                                  Tegra::SubmissionMode::Increasing),
        {}};

    for (u32 count = 0; count < 2; ++count) {
        result.push_back(Tegra::BuildCommandHeader(Tegra::BufferMethods::SyncpointOperation, 1,
                                                   Tegra::SubmissionMode::Increasing));
        result.push_back(
            BuildFenceAction(Tegra::Engines::Puller::FenceOperation::Increment, fence.id));
    }

    return result;
}

[[nodiscard]] boost::container::small_vector<Tegra::CommandHeader, 512>
BuildIncrementWithWfiCommandList(NvFence fence) {
    boost::container::small_vector<Tegra::CommandHeader, 512> result{
        Tegra::BuildCommandHeader(Tegra::BufferMethods::WaitForIdle, 1,
                                  Tegra::SubmissionMode::Increasing),
        {}};
    auto increment_list{BuildIncrementCommandList(fence)};
    result.insert(result.end(), increment_list.begin(), increment_list.end());
    return result;
}

} // Anonymous namespace

// ---------------------------------------------------------------------------------------------
// B3: the address space of one /dev/nvhost-as-gpu open.
//
// A direct port of Devices::nvhost_as_gpu's VM/GMMU bookkeeping. The only differences are where
// the two former Core::System dependencies come from: the SMMU is `gpu->Host1x().MemoryManager()`,
// and the GMMU is bound with `gpu->InitAddressSpace()` instead of `system.GPU()`.
// ---------------------------------------------------------------------------------------------

struct NvdrvServer::AsGpuState {
    using Allocator = Common::FlatAllocator<u32, 0, 32>;

    static constexpr u32 YUZU_PAGESIZE = 0x1000;
    static constexpr u32 PAGE_SIZE_BITS = 12;
    static constexpr u32 SUPPORTED_BIG_PAGE_SIZES = 0x30000;
    static constexpr u32 DEFAULT_BIG_PAGE_SIZE = 0x20000;
    static constexpr u32 VA_START_SHIFT = 10;
    static constexpr u64 DEFAULT_VA_SPLIT = 1ULL << 34;
    static constexpr u64 DEFAULT_VA_RANGE = 1ULL << 37;

    struct Mapping {
        DAddr ptr{};
        u64 offset{};
        u64 size{};
        u32 handle{};
        bool fixed{};
        bool big_page{};
        bool sparse_alloc{};
    };

    struct Allocation {
        std::vector<u64> mappings;
        u64 size{};
        u32 page_size{};
        bool sparse{};
        bool big_pages{};
    };

    u32 big_page_size{DEFAULT_BIG_PAGE_SIZE};
    u32 big_page_size_bits{17};
    u64 va_range_start{u64(DEFAULT_BIG_PAGE_SIZE) << VA_START_SHIFT};
    u64 va_range_split{DEFAULT_VA_SPLIT};
    u64 va_range_end{DEFAULT_VA_RANGE};

    std::optional<Allocator> big_page_allocator;
    std::optional<Allocator> small_page_allocator;
    bool initialised{};

    std::unique_ptr<Tegra::MemoryManager> gmmu;

    std::map<u64, Mapping> mapping_map;
    std::map<u64, Allocation> allocation_map;
    std::set<u64> map_buffer_offsets;
    std::mutex mutex;
};

// ---------------------------------------------------------------------------------------------
// B4: the GPU channel behind one /dev/nvhost-gpu open.
// ---------------------------------------------------------------------------------------------

struct NvdrvServer::GpuChannel {
    std::shared_ptr<Tegra::Control::ChannelState> channel;
    u32 syncpoint{};
    bool syncpoint_allocated{};
    std::mutex mutex;
};

// ---------------------------------------------------------------------------------------------
// D10: the Host1x channel behind one /dev/nvhost-nvdec or /dev/nvhost-vic open.
//
// In-process the device owns a Host1x channel for its whole lifetime: OnOpen() takes a channel
// syncpoint and calls Host1x::StartDevice(fd, ChannelType::NvDec|VIC, syncpoint)
// (nvhost_nvdec.cpp:72-77, nvhost_vic.cpp:70-73), Submit() pushes the guest's command lists with
// Host1x::PushEntries(fd, ...) (nvhost_nvdec_common.cpp:110-118), and the Tegra::CDmaPusher that
// StartDevice() constructs runs them on a thread of its own.
//
// P5 has no Open/Close wire method (nvdrv.cpp:869-890), so the channel is created by the first
// ioctl that needs it and lives until this process exits. `host1x_fd` is a frontend-local index
// into Host1x::devices: the backend's DeviceFD, and the token's instance field, are both
// meaningless here, and the array is only 1024 entries wide.
//
// The command-list worker reproduces CDmaPusher's loop instead of calling Host1x::PushEntries()
// because PushEntries() takes a Core::Memory::CpuGuestMemory, whose constructor needs a
// Core::Memory::Memory - an object that only exists in the backend process. See
// docs/d10-nvdec-bridge.md §5.1 for the reasoning and for what the reimplementation covers.
// ---------------------------------------------------------------------------------------------

struct NvdrvServer::Host1xChannel {
    /// Index into Host1x::devices, -1 before the channel is started.
    s32 host1x_fd{-1};
    GfxIpc::Nvdrv::DeviceKind kind{};
    Tegra::Host1x::ChannelType type{};
    /// Channel syncpoint: nvhost_nvdec_common::channel_syncpoint, handed out by GetSyncpoint.
    u32 syncpoint{};
    bool started{};

    /// Submit() fills this; the worker drains it. Guarded by `mutex`.
    std::deque<std::vector<u32>> pending;
    mutable std::mutex mutex;
    std::condition_variable cv;
    std::thread worker;
    bool stopping{};

    /// Worker thread only: the parser state CDmaPusher keeps per device, plus the host1x control
    /// processor it would own. `current_class` starts at ChClassId(0) = NoClass; the in-process
    /// pusher starts at ChClassId(fd) (cdma_pusher.cpp:25), which is an artefact of fd numbering
    /// and is always overwritten by the SetClass header the guest opens a list with.
    Tegra::ChClassId current_class{};
    Tegra::ThiRegisters thi_regs{};
    Tegra::Host1x::Control control{};
    u32 count{};
    u32 method_offset{};
    u32 mask{};
    bool incrementing{};
    bool bad_mode_reported{};

    ~Host1xChannel() {
        {
            std::scoped_lock lk{mutex};
            stopping = true;
        }
        cv.notify_all();
        if (worker.joinable()) {
            worker.join();
        }
    }
};

// ---------------------------------------------------------------------------------------------
// Syncpoints
// ---------------------------------------------------------------------------------------------

NvdrvServer::SyncpointPool::SyncpointPool() {
    // Mirrors NvCore::SyncpointManager's reservations: the vblank syncpoints are client managed
    // and the fixed channel syncpoints belong to other engines.
    reserved[26] = true;
    reserved[27] = true;
    for (const u32 id : {0x0Cu, 0x36u, 0x37u}) {
        reserved[id] = true;
    }
}

u32 NvdrvServer::SyncpointPool::Allocate() {
    std::scoped_lock lk{mutex};
    const u32 count = static_cast<u32>(reserved.size());
    for (u32 id = 1; id < count; id++) {
        if (!reserved[id]) {
            reserved[id] = true;
            max_value[id] = 0;
            return id;
        }
    }
    return 0;
}

void NvdrvServer::SyncpointPool::Free(u32 id) {
    if (id >= static_cast<u32>(reserved.size())) {
        return;
    }
    std::scoped_lock lk{mutex};
    reserved[id] = false;
    max_value[id] = 0;
}

u32 NvdrvServer::SyncpointPool::Increment(u32 id, u32 amount) {
    if (id >= static_cast<u32>(reserved.size())) {
        return 0;
    }
    std::scoped_lock lk{mutex};
    max_value[id] += amount;
    return max_value[id];
}

u32 NvdrvServer::SyncpointPool::Current(u32 id) const {
    if (id >= static_cast<u32>(reserved.size())) {
        return 0;
    }
    std::scoped_lock lk{mutex};
    return max_value[id];
}

bool NvdrvServer::SyncpointPool::IsReserved(u32 id) const {
    if (id >= static_cast<u32>(reserved.size())) {
        return false;
    }
    std::scoped_lock lk{mutex};
    return reserved[id];
}

// ---------------------------------------------------------------------------------------------
// Construction / teardown
// ---------------------------------------------------------------------------------------------

NvdrvServer::NvdrvServer(GfxIpc::Channel& channel, Core::DeviceMemory& device_memory,
                         u64 backing_size)
    : channel_{channel}, device_memory_{&device_memory}, backing_size_{backing_size} {
    backing_base_ = static_cast<u8*>(device_memory.buffer.BackingBasePointer());

    signal_thread_ = std::thread{[this] { SignalThreadMain(); }};

    LOG_INFO(Frontend,
             "suyu_gfx: nvdrv ioctl server ready (P5 B1 constants/queries, B2 nvmap handle table, "
             "B3 address space, B4 submit + KEvent bridge, D10 nvdec/nvjpg/vic)");
}

NvdrvServer::~NvdrvServer() {
    {
        std::scoped_lock lk{signal_mutex_};
        signal_thread_stop_ = true;
    }
    signal_cv_.notify_all();
    if (signal_thread_.joinable()) {
        signal_thread_.join();
    }
}

VideoCore::GpuBackend* NvdrvServer::WaitForGpu(std::chrono::milliseconds timeout) {
    // RC1: the reader thread may serve B3/B4 ioctls before the main thread has finished
    // CreateGPU(). Answering those with NotInitialized is not digestible by the guest (it jumped
    // to PC=0), so block here until SetGpu() publishes the outcome - the in-process ordering is
    // that the guest only reaches these ioctls once the GPU exists. The wait is sliced so the
    // delay is visible in the log instead of looking like a stall.
    std::unique_lock lk{gpu_wait_mutex_};
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!gpu_published_) {
        constexpr auto slice = std::chrono::seconds{5};
        if (gpu_wait_cv_.wait_for(lk, slice, [this] { return gpu_published_; })) {
            break;
        }
        const auto remaining =
            std::chrono::duration_cast<std::chrono::seconds>(deadline - std::chrono::steady_clock::now());
        if (remaining.count() <= 0) {
            LOG_ERROR(Frontend,
                      "suyu_gfx: WaitForGpu: the GPU was not published within {} ms; answering "
                      "with NotInitialized",
                      timeout.count());
            return nullptr;
        }
        LOG_INFO(Frontend,
                 "suyu_gfx: WaitForGpu: still waiting for the GPU to be published ({} s left)",
                 remaining.count());
    }
    return gpu_.load(std::memory_order_acquire);
}

void NvdrvServer::ReleaseGpuState() {
    // Disarm first: the watchers hold `this` and would queue signals while the GPU (and the
    // SyncpointManager they are registered on) is being torn down.
    {
        std::scoped_lock lk{events_mutex_};
        for (u32 slot = 0; slot < Service::Nvidia::MaxNvEvents; slot++) {
            DisarmEventLocked(slot);
            events_[slot].registered = false;
        }
    }
    states_.clear();
}

NvdrvServer::DeviceState& NvdrvServer::StateFor(u32 token) {
    return states_.try_emplace(token).first->second;
}

NvdrvServer::AsGpuState& NvdrvServer::AsGpuFor(u32 token) {
    DeviceState& state = StateFor(token);
    if (!state.as_gpu) {
        state.as_gpu = std::make_unique<AsGpuState>();
    }
    return *state.as_gpu;
}

NvdrvServer::GpuChannel& NvdrvServer::ChannelFor(u32 token) {
    DeviceState& state = StateFor(token);
    if (!state.channel) {
        state.channel = std::make_unique<GpuChannel>();
    }
    GpuChannel& device = *state.channel;
    if (!device.channel) {
        if (VideoCore::GpuBackend* const gpu = Gpu(); gpu != nullptr) {
            device.channel = gpu->AllocateChannel();
        }
    }
    return device;
}

// ---------------------------------------------------------------------------------------------
// Frame dispatch
// ---------------------------------------------------------------------------------------------

bool NvdrvServer::HandleFrame(const GfxIpc::FrameHeader& header,
                              std::span<const u8> payload) {
    if (!GfxIpc::Nvdrv::IsIoctlMethod(header.method)) {
        return true;
    }

    const auto request = GfxIpc::Nvdrv::ParseIoctlRequest(header.method, payload);
    if (!request) {
        LOG_WARNING(Frontend, "suyu_gfx: malformed ioctl frame method {} ({} bytes)",
                    header.method, payload.size());
        const bool sent = SendResponse(header.method, NvResult::BadParameter,
                                       std::span<const u8>{}, std::span<const u8>{});
        return sent;
    }

    const u64 total_output = static_cast<u64>(request->out_size) + request->inline_out_size;
    if (request->out_size > GfxIpc::Nvdrv::kMaxIoctlBufferSize ||
        request->inline_out_size > GfxIpc::Nvdrv::kMaxIoctlBufferSize ||
        total_output + GfxIpc::Nvdrv::kIoctlResponseHeaderSize > GfxIpc::kMaxFramePayloadSize) {
        LOG_WARNING(Frontend, "suyu_gfx: refusing an ioctl response of {} bytes", total_output);
        const bool sent = SendResponse(header.method, NvResult::BadParameter,
                                       std::span<const u8>{}, std::span<const u8>{});
        return sent;
    }

    std::vector<u8> output(request->out_size);
    std::vector<u8> inline_output(
        header.method == GfxIpc::Nvdrv::kMethodIoctl3 ? request->inline_out_size : 0);

    Ioctl command{};
    command.raw = request->command;

    // The in-process devices answer every unknown (group, command, method) combination with
    // NvResult::NotImplemented (0x1); NotSupported (0x2) has the different meaning "the device
    // exists but does not support this operation". The guest driver distinguishes the two, so the
    // fallback below matches the in-process devices instead of inventing its own code.
    NvResult result = NvResult::NotImplemented;
    const auto kind = GfxIpc::Nvdrv::DecodeDeviceKind(request->fd_token);
    if (GfxIpc::Nvdrv::IsValidDeviceToken(request->fd_token)) {
        switch (kind) {
        case GfxIpc::Nvdrv::DeviceKind::CtrlGpu:
            // nvhost_ctrl_gpu::Ioctl2() is a plain "Unimplemented ioctl" in-process, so Ioctl2
            // must never be dispatched through the Ioctl1 table.
            if (header.method == GfxIpc::Nvdrv::kMethodIoctl2) {
                result = NvResult::NotImplemented;
            } else {
                result = HandleNvhostCtrlGpu(request->fd_token, command, request->input,
                                             std::span<u8>{output}, std::span<u8>{inline_output},
                                             header.method == GfxIpc::Nvdrv::kMethodIoctl3);
            }
            break;
        case GfxIpc::Nvdrv::DeviceKind::Gpu:
            result = HandleNvhostGpu(request->fd_token, command, request->input,
                                     request->inline_input, std::span<u8>{output}, header.method);
            break;
        case GfxIpc::Nvdrv::DeviceKind::AsGpu:
            // nvhost-as-gpu is Ioctl1-only except for GetVaRegions, which also has an Ioctl3 form.
            // Ioctl2 stays NotImplemented, exactly like nvhost_as_gpu::Ioctl2().
            if (header.method == GfxIpc::Nvdrv::kMethodIoctl1 ||
                header.method == GfxIpc::Nvdrv::kMethodIoctl3) {
                result = HandleNvhostAsGpu(request->fd_token, command, request->input,
                                           std::span<u8>{output}, std::span<u8>{inline_output},
                                           header.method);
            }
            break;
        case GfxIpc::Nvdrv::DeviceKind::Ctrl:
            // HandleNvhostCtrl() rejects Ioctl2/3 with NotImplemented, like nvhost_ctrl.
            result = HandleNvhostCtrl(command, request->input, std::span<u8>{output},
                                      header.method);
            break;
        case GfxIpc::Nvdrv::DeviceKind::NvMap:
            // nvmap is Ioctl1-only in this tree; Ioctl2/3 return NotImplemented, like the device.
            if (header.method == GfxIpc::Nvdrv::kMethodIoctl1) {
                result = HandleNvmap(command, request->input, std::span<u8>{output});
            } else {
                result = NvResult::NotImplemented;
            }
            break;
        case GfxIpc::Nvdrv::DeviceKind::Disp:
            // nvdisp_disp0 has no ioctl implementations in-process either (only Composite), so
            // every command is NotImplemented there. Report the same code instead of NotSupported.
            result = UnsupportedCommand(static_cast<u32>(kind), request->command,
                                        "nvdisp_disp0 does not implement any ioctl",
                                        NvResult::NotImplemented);
            break;
        case GfxIpc::Nvdrv::DeviceKind::NvDec:
            result = HandleNvhostNvDec(request->fd_token, command, request->input,
                                       std::span<u8>{output}, header.method);
            break;
        case GfxIpc::Nvdrv::DeviceKind::NvJpg:
            result = HandleNvhostNvJpg(request->fd_token, command, request->input,
                                       std::span<u8>{output}, header.method);
            break;
        case GfxIpc::Nvdrv::DeviceKind::Vic:
            result = HandleNvhostVic(request->fd_token, command, request->input,
                                     std::span<u8>{output}, header.method);
            break;
        default:
            // IsValidDeviceToken() above rejected everything outside DeviceKind::AsGpu..Vic, so
            // this branch is unreachable today. Keep it as a hard failure rather than a fabricated
            // success, so a future kind cannot inherit one by accident.
            result = UnsupportedCommand(static_cast<u32>(kind), request->command,
                                        "this device kind has no handler in the P5 bridge",
                                        NvResult::NotImplemented);
            break;
        }
    }

    // The frontend half of the D3 trace: one INFO line per forwarded ioctl, with the same prefix
    // and the same field order as RemoteGpuBackend::ExchangeIoctl(), so one grep matches both
    // processes. `kind=` names the device node the token decodes to, which the backend side
    // cannot express from the fd alone.
    // This sits after the dispatch and before SendResponse(), so every path that produces a
    // `result` above - including the UnsupportedCommand() early exits - logs exactly one line.
    // LOG_INFO_UNTHROTTLED, not LOG_INFO: AdmitLogMessage() silently drops everything past 32 lines
    // per 5 s from one call site, and a trace that stops at 32 entries reads exactly like the guest
    // stopped issuing ioctls (docs/gpu-split-debug-log.md §9).
    const u32 group_value = static_cast<u32>(command.group);
    const char group_char =
        (group_value >= 0x20 && group_value < 0x7F) ? static_cast<char>(group_value) : '?';
    const u32 cmd_value = static_cast<u32>(command.cmd);
    LOG_INFO_UNTHROTTLED(Service_NVDRV,
             "ioctl-trace: method={} kind={} token=0x{:X} raw=0x{:08X} group=0x{:02X}('{}') "
             "cmd=0x{:02X} in={} out={} result=0x{:08X}",
             header.method, static_cast<u32>(kind), request->fd_token, command.raw, group_value,
             group_char, cmd_value, request->input.size(),
             output.size() + inline_output.size(), static_cast<u32>(result));

    const bool sent = SendResponse(header.method, result, std::span<const u8>{output},
                                   std::span<const u8>{inline_output});
    return sent;
}

// ---------------------------------------------------------------------------------------------
// nvhost-ctrl-gpu (B1)
// ---------------------------------------------------------------------------------------------

NvResult NvdrvServer::HandleNvhostCtrlGpu(u32 token, Ioctl command, std::span<const u8> input,
                                          std::span<u8> output, std::span<u8> inline_output,
                                          bool is_ioctl3) {
    const u32 group = command.group;
    if (group != 'G') {
        // nvhost_ctrl_gpu::Ioctl1()/Ioctl3() fall through to "Unimplemented ioctl" for every other
        // group, which returns NotImplemented.
        return NvResult::NotImplemented;
    }

    DeviceState& state = StateFor(token);

    if (is_ioctl3) {
        switch (command.cmd) {
        case 0x5: {
            const auto params = MakeGpuCharacteristicsArgs();
            GfxIpc::Nvdrv::WriteFixed(output, params);
            if (!inline_output.empty()) {
                GfxIpc::Nvdrv::WriteFixed(inline_output, params.gc);
            }
            return NvResult::Success;
        }
        case 0x6: {
            auto params = GfxIpc::Nvdrv::ReadFixed<GfxIpc::Nvdrv::GpuGetTpcMasksArgs>(input);
            if (params.mask_buffer_size != 0u) {
                params.tcp_mask = 3;
            }
            GfxIpc::Nvdrv::WriteFixed(output, params);
            if (!inline_output.empty()) {
                GfxIpc::Nvdrv::WriteFixed(inline_output, params.tcp_mask);
            }
            return NvResult::Success;
        }
        case 0x13:
            // Same answer as the in-process device: the correlation-info query is not emulated.
            return NvResult::NotImplemented;
        default:
            return NvResult::NotImplemented;
        }
    }

    switch (command.cmd) {
    case 0x1: {
        GfxIpc::Nvdrv::ZcullGetCtxSize params{};
        params.size = 0x1;
        GfxIpc::Nvdrv::WriteFixed(output, params);
        return NvResult::Success;
    }
    case 0x2: {
        GfxIpc::Nvdrv::NvgpuZcullGetInfoArgs params{};
        params.width_align_pixels = 0x20;
        params.height_align_pixels = 0x20;
        params.pixel_squares_by_aliquots = 0x400;
        params.aliquot_total = 0x800;
        params.region_byte_multiplier = 0x20;
        params.region_header_size = 0x20;
        params.subregion_header_size = 0xc0;
        params.subregion_width_align_pixels = 0x20;
        params.subregion_height_align_pixels = 0x40;
        params.subregion_count = 0x10;
        GfxIpc::Nvdrv::WriteFixed(output, params);
        return NvResult::Success;
    }
    case 0x3: {
        const auto params = GfxIpc::Nvdrv::ReadFixed<GfxIpc::Nvdrv::ZbcSetTable>(input);
        // Match the in-process WrapFixed(): the fixed parameter block is echoed to the output
        // buffer when the guest supplied one, even when the handler rejects the request.
        GfxIpc::Nvdrv::WriteFixed(output, params);

        if (params.type > 2u) {
            LOG_ERROR(Service_NVDRV, "ZBCSetTable: invalid type {:#X}", params.type);
            return NvResult::BadParameter;
        }

        if (params.type == 1u) {
            ZbcColorEntry entry{};
            entry.color_ds = params.color_ds;
            entry.color_l2 = params.color_l2;
            entry.format = params.format;
            entry.ref_cnt = 1u;

            const auto it = std::find_if(state.zbc_colors.begin(), state.zbc_colors.end(),
                                         [&entry](const ZbcColorEntry& candidate) {
                                             return candidate.format == entry.format &&
                                                    candidate.color_ds == entry.color_ds &&
                                                    candidate.color_l2 == entry.color_l2;
                                         });
            if (it != state.zbc_colors.end()) {
                it->ref_cnt++;
            } else {
                state.zbc_colors.push_back(entry);
            }
        } else if (params.type == 2u) {
            ZbcDepthEntry entry{};
            entry.depth = params.depth;
            entry.format = params.format;
            entry.ref_cnt = 1u;

            const auto it = std::find_if(state.zbc_depths.begin(), state.zbc_depths.end(),
                                         [&entry](const ZbcDepthEntry& candidate) {
                                             return candidate.format == entry.format &&
                                                    candidate.depth == entry.depth;
                                         });
            if (it != state.zbc_depths.end()) {
                it->ref_cnt++;
            } else {
                state.zbc_depths.push_back(entry);
            }
        }
        return NvResult::Success;
    }
    case 0x4: {
        auto params = GfxIpc::Nvdrv::ReadFixed<GfxIpc::Nvdrv::ZbcQueryTable>(input);
        // WrapFixed() echoes the fixed parameter block to the output buffer even when the handler
        // rejects the request, so write it before the validation that can return early.
        GfxIpc::Nvdrv::WriteFixed(output, params);
        if (params.type > 2u) {
            LOG_ERROR(Service_NVDRV, "ZBCQueryTable: invalid type {:#X}", params.type);
            return NvResult::BadParameter;
        }

        if (params.type == 1u) {
            if (params.index_size >= state.zbc_colors.size()) {
                LOG_ERROR(Service_NVDRV, "ZBCQueryTable: invalid color index {:#X}",
                          params.index_size);
                return NvResult::BadParameter;
            }
            const ZbcColorEntry& entry = state.zbc_colors[params.index_size];
            params.color_ds = entry.color_ds;
            params.color_l2 = entry.color_l2;
            params.depth = 0;
            params.ref_cnt = entry.ref_cnt;
            params.format = entry.format;
            params.index_size = static_cast<u32>(state.zbc_colors.size());
        } else if (params.type == 2u) {
            if (params.index_size >= state.zbc_depths.size()) {
                LOG_ERROR(Service_NVDRV, "ZBCQueryTable: invalid depth index {:#X}",
                          params.index_size);
                return NvResult::BadParameter;
            }
            const ZbcDepthEntry& entry = state.zbc_depths[params.index_size];
            params.color_ds.fill(0);
            params.color_l2.fill(0);
            params.depth = entry.depth;
            params.ref_cnt = entry.ref_cnt;
            params.format = entry.format;
            params.index_size = static_cast<u32>(state.zbc_depths.size());
        }
        GfxIpc::Nvdrv::WriteFixed(output, params);
        return NvResult::Success;
    }
    case 0x5: {
        const auto params = MakeGpuCharacteristicsArgs();
        GfxIpc::Nvdrv::WriteFixed(output, params);
        return NvResult::Success;
    }
    case 0x6: {
        auto params = GfxIpc::Nvdrv::ReadFixed<GfxIpc::Nvdrv::GpuGetTpcMasksArgs>(input);
        if (params.mask_buffer_size != 0u) {
            params.tcp_mask = 3;
        }
        GfxIpc::Nvdrv::WriteFixed(output, params);
        return NvResult::Success;
    }
    case 0x7: {
        // FlushL2: the in-process device is a no-op; nothing to flush in the frontend either.
        const auto params = GfxIpc::Nvdrv::ReadFixed<GfxIpc::Nvdrv::FlushL2>(input);
        GfxIpc::Nvdrv::WriteFixed(output, params);
        return NvResult::Success;
    }
    case 0x14: {
        GfxIpc::Nvdrv::GpuActiveSlotMask params{};
        params.slot = 0x07;
        params.mask = 0x01;
        GfxIpc::Nvdrv::WriteFixed(output, params);
        return NvResult::Success;
    }
    case 0x15: {
        // PmuGetGpuLoad is a single u32 in the in-process device.
        constexpr u32 pmu_gpu_load = 100;
        GfxIpc::Nvdrv::WriteFixed(output, pmu_gpu_load);
        return NvResult::Success;
    }
    case 0x1c: {
        GfxIpc::Nvdrv::GetGpuTime params{};
        if (VideoCore::GpuBackend* const gpu = Gpu(); gpu != nullptr) {
            params.gpu_time = gpu->GetTicks();
        } else {
            params.gpu_time = ++fallback_ticks_;
        }
        GfxIpc::Nvdrv::WriteFixed(output, params);
        return NvResult::Success;
    }
    default:
        return NvResult::NotImplemented;
    }
}

// ---------------------------------------------------------------------------------------------
// nvhost-gpu (B1 metadata + B4 submission)
// ---------------------------------------------------------------------------------------------

NvResult NvdrvServer::HandleNvhostGpu(u32 token, Ioctl command, std::span<const u8> input,
                                      std::span<const u8> inline_input, std::span<u8> output,
                                      s32 method) {
    if (method == GfxIpc::Nvdrv::kMethodIoctl3) {
        // nvhost_gpu::Ioctl3() is a plain "Unimplemented ioctl" in-process.
        return NvResult::NotImplemented;
    }
    if (method == GfxIpc::Nvdrv::kMethodIoctl2 &&
        !(command.group == GfxIpc::Nvdrv::kNvhostGpuGroup &&
          command.cmd == GfxIpc::Nvdrv::kNvhostGpuCmdSubmitGpfifo)) {
        // nvhost_gpu::Ioctl2() only accepts group 'H' cmd 0x1b (inline command list headers).
        // Every other command sent through Ioctl2 falls through to "Unimplemented ioctl".
        return NvResult::NotImplemented;
    }

    DeviceState& state = StateFor(token);
    const u32 group = command.group;

    if (group == 0x0) {
        switch (command.cmd) {
        case 0x3: {
            auto params = GfxIpc::Nvdrv::ReadFixed<GfxIpc::Nvdrv::GetWaitbase>(input);
            params.value = 0;
            GfxIpc::Nvdrv::WriteFixed(output, params);
            return NvResult::Success;
        }
        default:
            return NvResult::NotImplemented;
        }
    }

    if (group == 'H') {
        switch (command.cmd) {
        case 0x1: {
            const auto params = GfxIpc::Nvdrv::ReadFixed<GfxIpc::Nvdrv::SetNvmapFD>(input);
            state.nvmap_fd = params.fd;
            GfxIpc::Nvdrv::WriteFixed(output, params);
            return NvResult::Success;
        }
        case 0x3: {
            // ChannelSetTimeout: accepted and ignored, exactly like the in-process device.
            const auto params = GfxIpc::Nvdrv::ReadFixed<GfxIpc::Nvdrv::ChannelSetTimeout>(input);
            GfxIpc::Nvdrv::WriteFixed(output, params);
            return NvResult::Success;
        }
        case 0x9: {
            auto params = GfxIpc::Nvdrv::ReadFixed<GfxIpc::Nvdrv::AllocObjectContext>(input);
            if (params.flags != 0u) {
                LOG_WARNING(Service_NVDRV, "non-zero flags={:#X} for class={:#X}", params.flags,
                            params.class_num);
                params.flags = 0;
            }
            // WrapFixed() echoes the fixed parameter block to the output buffer even when the
            // handler fails; AllocateObjectContext() has two failure returns below.
            GfxIpc::Nvdrv::WriteFixed(output, params);
            const s32 index = ObjectContextIndex(params.class_num);
            if (index < 0) {
                LOG_ERROR(Service_NVDRV, "Invalid class number for object context: {:#X}",
                          params.class_num);
                return NvResult::BadParameter;
            }
            auto& allocated = state.object_contexts[static_cast<std::size_t>(index)];
            if (allocated) {
                LOG_WARNING(Service_NVDRV,
                            "Object context for class {:#X} already allocated on this channel",
                            params.class_num);
                return NvResult::AlreadyAllocated;
            }
            allocated = true;
            return NvResult::Success;
        }
        case 0xb: {
            const auto params = GfxIpc::Nvdrv::ReadFixed<GfxIpc::Nvdrv::ZcullBind>(input);
            state.zcull_address = params.gpu_va;
            state.zcull_mode = params.mode;
            GfxIpc::Nvdrv::WriteFixed(output, params);
            return NvResult::Success;
        }
        case 0xc: {
            LOG_WARNING(Service_NVDRV, "(remote stub) SetErrorNotifier");
            const auto params = GfxIpc::Nvdrv::ReadFixed<GfxIpc::Nvdrv::SetErrorNotifier>(input);
            GfxIpc::Nvdrv::WriteFixed(output, params);
            return NvResult::Success;
        }
        case 0xd: {
            const auto params =
                GfxIpc::Nvdrv::ReadFixed<GfxIpc::Nvdrv::ChannelSetPriority>(input);
            GfxIpc::Nvdrv::WriteFixed(output, params);
            switch (params.priority) {
            case 0x32:
                state.channel_timeslice = 1300;
                break;
            case 0x64:
                state.channel_timeslice = 2600;
                break;
            case 0x96:
                state.channel_timeslice = 5200;
                break;
            default:
                return NvResult::BadParameter;
            }
            state.channel_priority = params.priority;
            return NvResult::Success;
        }
        case 0x1d: {
            const auto params = GfxIpc::Nvdrv::ReadFixed<GfxIpc::Nvdrv::SetTimeslice>(input);
            GfxIpc::Nvdrv::WriteFixed(output, params);
            if (params.timeslice < 1000u || params.timeslice > 5000u) {
                return NvResult::BadParameter;
            }
            state.channel_timeslice = params.timeslice;
            return NvResult::Success;
        }
        case GfxIpc::Nvdrv::kNvhostGpuCmdAllocGpfifoEx:
        case GfxIpc::Nvdrv::kNvhostGpuCmdAllocGpfifoEx2:
            return HandleAllocGpfifo(token, input, output);
        case GfxIpc::Nvdrv::kNvhostGpuCmdSubmitGpfifoInline:
            // Group 'H' cmd 0x8 is Ioctl1 only and carries the headers in the variable part.
            if (method != GfxIpc::Nvdrv::kMethodIoctl1) {
                return NvResult::NotImplemented;
            }
            return HandleSubmitGpfifo(token, command, input, std::span<const u8>{}, output);
        case GfxIpc::Nvdrv::kNvhostGpuCmdSubmitGpfifo:
            return HandleSubmitGpfifo(token, command, input, inline_input, output);
        default:
            return NvResult::NotImplemented;
        }
    }

    if (group == 'G') {
        switch (command.cmd) {
        case 0x14: {
            const auto params = GfxIpc::Nvdrv::ReadFixed<GfxIpc::Nvdrv::ClientData>(input);
            state.client_data = params.data;
            GfxIpc::Nvdrv::WriteFixed(output, params);
            return NvResult::Success;
        }
        case 0x15: {
            GfxIpc::Nvdrv::ClientData params{};
            params.data = state.client_data;
            GfxIpc::Nvdrv::WriteFixed(output, params);
            return NvResult::Success;
        }
        default:
            return NvResult::NotImplemented;
        }
    }

    return NvResult::NotImplemented;
}

// ---------------------------------------------------------------------------------------------
// nvhost-as-gpu (B3)
// ---------------------------------------------------------------------------------------------

NvResult NvdrvServer::HandleNvhostAsGpu(u32 token, Ioctl command, std::span<const u8> input,
                                        std::span<u8> output, std::span<u8> inline_output,
                                        s32 method) {
    if (command.group != GfxIpc::Nvdrv::kNvhostAsGpuGroup) {
        return NvResult::NotImplemented;
    }
    if (method == GfxIpc::Nvdrv::kMethodIoctl3 &&
        command.cmd != GfxIpc::Nvdrv::kNvhostAsGpuCmdGetVaRegions) {
        // nvhost_as_gpu::Ioctl3() only implements GetVaRegions; every other Ioctl3 command falls
        // through to "Unimplemented ioctl".
        return NvResult::NotImplemented;
    }
    // RC1: wait for the GPU instead of failing - the guest cannot digest NotInitialized here.
    if (WaitForGpu() == nullptr) {
        static std::atomic_bool reported{false};
        if (!reported.exchange(true, std::memory_order_relaxed)) {
            LOG_WARNING(Frontend,
                        "suyu_gfx: nvhost-as-gpu ioctl with no GPU even after the publish wait; "
                        "failing it with NotInitialized");
        }
        return NvResult::NotInitialized;
    }

    AsGpuState& as = AsGpuFor(token);

    switch (command.cmd) {
    case GfxIpc::Nvdrv::kNvhostAsGpuCmdAllocAsEx: {
        auto params = GfxIpc::Nvdrv::ReadFixed<GfxIpc::Nvdrv::AsGpuAllocAsEx>(input);
        const NvResult result = AllocAsEx(as, params);
        GfxIpc::Nvdrv::WriteFixed(output, params);
        return result;
    }
    case GfxIpc::Nvdrv::kNvhostAsGpuCmdAllocateSpace: {
        auto params = GfxIpc::Nvdrv::ReadFixed<GfxIpc::Nvdrv::AsGpuAllocSpace>(input);
        const NvResult result = AllocateSpace(as, params);
        GfxIpc::Nvdrv::WriteFixed(output, params);
        return result;
    }
    case GfxIpc::Nvdrv::kNvhostAsGpuCmdFreeSpace: {
        auto params = GfxIpc::Nvdrv::ReadFixed<GfxIpc::Nvdrv::AsGpuFreeSpace>(input);
        const NvResult result = FreeSpace(as, params);
        GfxIpc::Nvdrv::WriteFixed(output, params);
        return result;
    }
    case GfxIpc::Nvdrv::kNvhostAsGpuCmdMapBufferEx: {
        auto params = GfxIpc::Nvdrv::ReadFixed<GfxIpc::Nvdrv::AsGpuMapBufferEx>(input);
        const NvResult result = MapBufferEx(as, params);
        GfxIpc::Nvdrv::WriteFixed(output, params);
        return result;
    }
    case GfxIpc::Nvdrv::kNvhostAsGpuCmdUnmapBuffer: {
        auto params = GfxIpc::Nvdrv::ReadFixed<GfxIpc::Nvdrv::AsGpuUnmapBuffer>(input);
        const NvResult result = UnmapBuffer(as, params);
        GfxIpc::Nvdrv::WriteFixed(output, params);
        return result;
    }
    case GfxIpc::Nvdrv::kNvhostAsGpuCmdBindChannel: {
        auto params = GfxIpc::Nvdrv::ReadFixed<GfxIpc::Nvdrv::BindChannel>(input);
        const NvResult result = BindChannel(as, params);
        GfxIpc::Nvdrv::WriteFixed(output, params);
        return result;
    }
    case GfxIpc::Nvdrv::kNvhostAsGpuCmdGetVaRegions: {
        auto params = GfxIpc::Nvdrv::ReadFixed<GfxIpc::Nvdrv::AsGpuGetVaRegions>(input);
        std::scoped_lock lk{as.mutex};
        if (!as.initialised) {
            GfxIpc::Nvdrv::WriteFixed(output, params);
            return NvResult::BadValue;
        }
        GetVaRegionsImpl(as, params);
        if (method == GfxIpc::Nvdrv::kMethodIoctl3) {
            const std::size_t count =
                (std::min)(params.regions.size(),
                           inline_output.size() / sizeof(GfxIpc::Nvdrv::AsGpuVaRegion));
            if (count != 0) {
                std::memcpy(inline_output.data(), params.regions.data(),
                            count * sizeof(GfxIpc::Nvdrv::AsGpuVaRegion));
            }
        }
        GfxIpc::Nvdrv::WriteFixed(output, params);
        return NvResult::Success;
    }
    case GfxIpc::Nvdrv::kNvhostAsGpuCmdRemap: {
        const NvResult result = Remap(as, input);
        // WrapVariable() echoes the variable-length entries to the output buffer after the handler
        // runs, regardless of its result. Remap is the only variable-only command in this table.
        const std::size_t entry_size = sizeof(GfxIpc::Nvdrv::AsGpuRemapEntry);
        const std::size_t entries = input.size() / entry_size;
        const std::size_t echoed = (std::min)(output.size(), entries * entry_size);
        if (echoed != 0) {
            std::memcpy(output.data(), input.data(), echoed);
        }
        return result;
    }
    default:
        (void)UnsupportedCommand(
            static_cast<u32>(GfxIpc::Nvdrv::DeviceKind::AsGpu), command.raw,
            "nvhost-as-gpu command is not part of the B3 batch (see "
            "docs/p5-ioctl-bridge-status.md)");
        // The in-process nvhost_as_gpu falls through to "Unimplemented ioctl" -> NotImplemented.
        return NvResult::NotImplemented;
    }
}

NvResult NvdrvServer::AllocAsEx(AsGpuState& as, GfxIpc::Nvdrv::AsGpuAllocAsEx& params) {
    LOG_DEBUG(Service_NVDRV, "(remote) AllocAsEx: big_page_size={:#X}", params.big_page_size);

    std::scoped_lock lk{as.mutex};

    if (as.initialised) {
        LOG_ERROR(Service_NVDRV, "(remote) AllocAsEx: the address space is already initialised");
        return NvResult::InvalidState;
    }

    if (params.big_page_size != 0) {
        if (!std::has_single_bit(params.big_page_size)) {
            LOG_ERROR(Service_NVDRV, "(remote) AllocAsEx: non power-of-2 big page size {:#X}",
                      params.big_page_size);
            return NvResult::BadValue;
        }
        if ((params.big_page_size & AsGpuState::SUPPORTED_BIG_PAGE_SIZES) == 0) {
            LOG_ERROR(Service_NVDRV, "(remote) AllocAsEx: unsupported big page size {:#X}",
                      params.big_page_size);
            return NvResult::BadValue;
        }

        as.big_page_size = params.big_page_size;
        as.big_page_size_bits = std::countr_zero(params.big_page_size);
        as.va_range_start = u64(params.big_page_size) << AsGpuState::VA_START_SHIFT;
    }

    if (params.va_range_start != 0) {
        as.va_range_start = params.va_range_start;
        as.va_range_split = params.va_range_split;
        as.va_range_end = params.va_range_end;
    }

    const u64 max_big_page_bits = Common::Log2Ceil(as.va_range_end);

    const auto start_pages =
        static_cast<u32>(as.va_range_start >> AsGpuState::PAGE_SIZE_BITS);
    const auto end_pages = static_cast<u32>(as.va_range_split >> AsGpuState::PAGE_SIZE_BITS);
    as.small_page_allocator.emplace(start_pages, end_pages);

    const auto start_big_pages =
        static_cast<u32>(as.va_range_split >> as.big_page_size_bits);
    const auto end_big_pages =
        static_cast<u32>((as.va_range_end - as.va_range_split) >> as.big_page_size_bits);
    as.big_page_allocator.emplace(start_big_pages, end_big_pages);

    // The GMMU translates GPUVAddr -> DAddr through Host1x's device memory manager, which is what
    // MapRawPages() populates when a nvmap handle is pinned.
    as.gmmu = std::make_unique<Tegra::MemoryManager>(
        Gpu()->Host1x().MemoryManager(), max_big_page_bits, as.va_range_split,
        as.big_page_size_bits, AsGpuState::PAGE_SIZE_BITS);
    Gpu()->InitAddressSpace(*as.gmmu);
    as.initialised = true;

    LOG_INFO(Frontend,
             "suyu_gfx: (remote) AllocAsEx: big_page={:#X} VA=[{:#X},{:#X}) split={:#X} "
             "big_page_bits={}",
             as.big_page_size, as.va_range_start, as.va_range_end, as.va_range_split,
             as.big_page_size_bits);
    return NvResult::Success;
}

NvResult NvdrvServer::AllocateSpace(AsGpuState& as, GfxIpc::Nvdrv::AsGpuAllocSpace& params) {
    LOG_DEBUG(Service_NVDRV, "(remote) AllocateSpace: pages={:#X}, page_size={:#X}, flags={:#X}",
              params.pages, params.page_size, params.flags);

    std::scoped_lock lk{as.mutex};

    if (!as.initialised) {
        return NvResult::BadValue;
    }
    if (params.page_size != AsGpuState::YUZU_PAGESIZE && params.page_size != as.big_page_size) {
        return NvResult::BadValue;
    }
    if (params.page_size != as.big_page_size &&
        (params.flags & GfxIpc::Nvdrv::kMappingFlagSparse) != 0) {
        LOG_WARNING(Service_NVDRV, "(remote) AllocateSpace: sparse small pages are unimplemented");
        return NvResult::NotImplemented;
    }

    const u32 page_size_bits = params.page_size == AsGpuState::YUZU_PAGESIZE
                                   ? AsGpuState::PAGE_SIZE_BITS
                                   : as.big_page_size_bits;
    auto& allocator = params.page_size == AsGpuState::YUZU_PAGESIZE ? *as.small_page_allocator
                                                                   : *as.big_page_allocator;

    if ((params.flags & GfxIpc::Nvdrv::kMappingFlagFixed) != 0) {
        allocator.AllocateFixed(static_cast<u32>(params.offset >> page_size_bits), params.pages);
    } else {
        params.offset = static_cast<u64>(allocator.Allocate(params.pages)) << page_size_bits;
        if (params.offset == 0) {
            LOG_ERROR(Service_NVDRV, "(remote) AllocateSpace: the GPU AS is full");
            return NvResult::InsufficientMemory;
        }
    }

    const u64 size = static_cast<u64>(params.pages) * params.page_size;
    if ((params.flags & GfxIpc::Nvdrv::kMappingFlagSparse) != 0) {
        as.gmmu->MapSparse(params.offset, size);
    }

    AsGpuState::Allocation allocation{};
    allocation.size = size;
    allocation.page_size = params.page_size;
    allocation.sparse = (params.flags & GfxIpc::Nvdrv::kMappingFlagSparse) != 0;
    allocation.big_pages = params.page_size != AsGpuState::YUZU_PAGESIZE;
    as.allocation_map.insert_or_assign(params.offset, std::move(allocation));

    return NvResult::Success;
}

bool NvdrvServer::FreeMappingLocked(AsGpuState& as, u64 offset) {
    const auto it = as.mapping_map.find(offset);
    if (it == as.mapping_map.end()) {
        return false;
    }

    const AsGpuState::Mapping mapping = it->second;
    if (!mapping.fixed) {
        auto& allocator = mapping.big_page ? *as.big_page_allocator : *as.small_page_allocator;
        const u32 page_size_bits =
            mapping.big_page ? as.big_page_size_bits : AsGpuState::PAGE_SIZE_BITS;
        const u32 page_size = mapping.big_page ? as.big_page_size : AsGpuState::YUZU_PAGESIZE;
        const u64 aligned_size = Common::AlignUp(mapping.size, page_size);
        allocator.Free(static_cast<u32>(mapping.offset >> page_size_bits),
                       static_cast<u32>(aligned_size >> page_size_bits));
    }
    UnpinNvmapHandle(mapping.handle);
    // Sparse mappings are not fully unmapped here, only returned to their sparse state; only
    // FreeSpace can unmap them.
    if (mapping.sparse_alloc) {
        as.gmmu->MapSparse(offset, mapping.size, mapping.big_page);
    } else {
        as.gmmu->Unmap(offset, mapping.size);
    }
    as.mapping_map.erase(offset);
    return true;
}

NvResult NvdrvServer::FreeSpace(AsGpuState& as, GfxIpc::Nvdrv::AsGpuFreeSpace& params) {
    LOG_DEBUG(Service_NVDRV, "(remote) FreeSpace: offset={:#X}, pages={:#X}, page_size={:#X}",
              params.offset, params.pages, params.page_size);

    std::scoped_lock lk{as.mutex};

    if (!as.initialised) {
        return NvResult::BadValue;
    }

    const auto it = as.allocation_map.find(params.offset);
    if (it == as.allocation_map.end()) {
        return NvResult::BadValue;
    }

    const AsGpuState::Allocation allocation = it->second;
    if (allocation.page_size != params.page_size ||
        allocation.size != static_cast<u64>(params.pages) * params.page_size) {
        return NvResult::BadValue;
    }

    for (const u64 mapping_offset : allocation.mappings) {
        if (!FreeMappingLocked(as, mapping_offset)) {
            return NvResult::BadValue;
        }
    }

    if (allocation.sparse) {
        as.gmmu->Unmap(params.offset, allocation.size);
    }

    auto& allocator = params.page_size == AsGpuState::YUZU_PAGESIZE ? *as.small_page_allocator
                                                                   : *as.big_page_allocator;
    const u32 page_size_bits = params.page_size == AsGpuState::YUZU_PAGESIZE
                                   ? AsGpuState::PAGE_SIZE_BITS
                                   : as.big_page_size_bits;
    allocator.Free(static_cast<u32>(params.offset >> page_size_bits),
                   static_cast<u32>(allocation.size >> page_size_bits));
    as.allocation_map.erase(params.offset);
    return NvResult::Success;
}

NvResult NvdrvServer::Remap(AsGpuState& as, std::span<const u8> input) {
    LOG_DEBUG(Service_NVDRV, "(remote) Remap: {} bytes of entries", input.size());

    std::scoped_lock lk{as.mutex};

    if (!as.initialised) {
        return NvResult::BadValue;
    }
    if (input.size() % sizeof(GfxIpc::Nvdrv::AsGpuRemapEntry) != 0) {
        return NvResult::BadParameter;
    }

    for (std::size_t offset = 0; offset + sizeof(GfxIpc::Nvdrv::AsGpuRemapEntry) <= input.size();
         offset += sizeof(GfxIpc::Nvdrv::AsGpuRemapEntry)) {
        GfxIpc::Nvdrv::AsGpuRemapEntry entry{};
        std::memcpy(&entry, input.data() + offset, sizeof(entry));

        const u64 virtual_address =
            static_cast<u64>(entry.as_offset_big_pages) << as.big_page_size_bits;
        const u64 size = static_cast<u64>(entry.big_pages) << as.big_page_size_bits;

        auto alloc = as.allocation_map.upper_bound(virtual_address);
        if (alloc == as.allocation_map.begin() ||
            (virtual_address - std::prev(alloc)->first) + size > std::prev(alloc)->second.size) {
            LOG_WARNING(Service_NVDRV, "(remote) Remap: into an unallocated region");
            return NvResult::BadValue;
        }
        --alloc;

        if (!alloc->second.sparse) {
            LOG_WARNING(Service_NVDRV, "(remote) Remap: into a non-sparse mapping");
            return NvResult::BadValue;
        }

        const bool use_big_pages = alloc->second.big_pages;
        if (entry.handle == 0) {
            as.gmmu->MapSparse(virtual_address, size, use_big_pages);
            continue;
        }

        if (nvmap_handles_.find(entry.handle) == nvmap_handles_.end()) {
            return NvResult::BadValue;
        }
        const DAddr base = PinNvmapHandle(entry.handle);
        if (base == 0) {
            return NvResult::InvalidAddress;
        }
        const DAddr device_address =
            base + (static_cast<u64>(entry.handle_offset_big_pages) << as.big_page_size_bits);
        as.gmmu->Map(virtual_address, device_address, size,
                     static_cast<Tegra::PTEKind>(entry.kind), use_big_pages);
    }

    return NvResult::Success;
}

NvResult NvdrvServer::MapBufferEx(AsGpuState& as, GfxIpc::Nvdrv::AsGpuMapBufferEx& params) {
    LOG_DEBUG(Service_NVDRV,
              "(remote) MapBufferEx: flags={:#X}, handle={:#X}, buffer_offset={}, "
              "mapping_size={}, offset={:#X}",
              params.flags, params.handle, params.buffer_offset, params.mapping_size,
              params.offset);

    std::scoped_lock lk{as.mutex};

    if (!as.initialised) {
        return NvResult::BadValue;
    }

    // Remaps a subregion of an existing mapping to a different PA.
    if ((params.flags & GfxIpc::Nvdrv::kMappingFlagRemap) != 0) {
        const auto it = as.mapping_map.find(static_cast<u64>(params.offset));
        if (it == as.mapping_map.end()) {
            LOG_WARNING(Service_NVDRV,
                        "(remote) MapBufferEx: cannot remap an unmapped region {:#X}",
                        params.offset);
            return NvResult::BadValue;
        }
        const AsGpuState::Mapping mapping = it->second;
        if (mapping.size < params.mapping_size) {
            LOG_WARNING(Service_NVDRV,
                        "(remote) MapBufferEx: cannot remap a partially mapped region {:#X}",
                        params.offset);
            return NvResult::BadValue;
        }
        const u64 gpu_address =
            static_cast<u64>(params.offset) + static_cast<u64>(params.buffer_offset);
        const DAddr device_address = mapping.ptr + static_cast<u64>(params.buffer_offset);
        as.gmmu->Map(gpu_address, device_address, params.mapping_size,
                     static_cast<Tegra::PTEKind>(params.kind), mapping.big_page);
        return NvResult::Success;
    }

    const auto handle_it = nvmap_handles_.find(params.handle);
    if (handle_it == nvmap_handles_.end()) {
        LOG_ERROR(Service_NVDRV, "(remote) MapBufferEx: unknown nvmap handle {:#X}",
                  params.handle);
        return NvResult::BadValue;
    }
    const NvmapHandle& handle = handle_it->second;

    const DAddr base = PinNvmapHandle(params.handle);
    if (base == 0) {
        LOG_ERROR(Service_NVDRV, "(remote) MapBufferEx: could not pin handle {:#X} into the SMMU",
                  params.handle);
        return NvResult::InvalidAddress;
    }
    const DAddr device_address = base + static_cast<u64>(params.buffer_offset);
    const u64 size = params.mapping_size != 0 ? params.mapping_size : handle.orig_size;

    bool big_page = false;
    if (Common::IsAligned(handle.align, as.big_page_size)) {
        big_page = true;
    } else if (!Common::IsAligned(handle.align, AsGpuState::YUZU_PAGESIZE)) {
        LOG_ERROR(Service_NVDRV, "(remote) MapBufferEx: handle {:#X} align {:#X} is unusable",
                  params.handle, handle.align);
        return NvResult::BadValue;
    }

    if ((params.flags & GfxIpc::Nvdrv::kMappingFlagFixed) != 0) {
        auto alloc = as.allocation_map.upper_bound(static_cast<u64>(params.offset));
        if (alloc == as.allocation_map.begin()) {
            LOG_ERROR(Service_NVDRV, "(remote) MapBufferEx: fixed mapping outside an allocation");
            return NvResult::BadValue;
        }
        --alloc;
        if ((static_cast<u64>(params.offset) - alloc->first) + size > alloc->second.size) {
            LOG_ERROR(Service_NVDRV, "(remote) MapBufferEx: fixed mapping outside an allocation");
            return NvResult::BadValue;
        }

        const bool use_big_pages = alloc->second.big_pages && big_page;
        as.gmmu->Map(static_cast<u64>(params.offset), device_address, size,
                     static_cast<Tegra::PTEKind>(params.kind), use_big_pages);

        alloc->second.mappings.push_back(static_cast<u64>(params.offset));
        AsGpuState::Mapping mapping{};
        mapping.ptr = device_address;
        mapping.offset = static_cast<u64>(params.offset);
        mapping.size = size;
        mapping.handle = params.handle;
        mapping.fixed = true;
        mapping.big_page = use_big_pages;
        mapping.sparse_alloc = alloc->second.sparse;
        as.mapping_map.insert_or_assign(static_cast<u64>(params.offset), mapping);
    } else {
        auto& allocator = big_page ? *as.big_page_allocator : *as.small_page_allocator;
        const u32 page_size = big_page ? as.big_page_size : AsGpuState::YUZU_PAGESIZE;
        const u32 page_size_bits =
            big_page ? as.big_page_size_bits : AsGpuState::PAGE_SIZE_BITS;

        params.offset = static_cast<u64>(allocator.Allocate(
                            static_cast<u32>(Common::AlignUp(size, page_size) >> page_size_bits)))
                        << page_size_bits;
        if (params.offset == 0) {
            LOG_ERROR(Service_NVDRV, "(remote) MapBufferEx: the GPU AS is full");
            return NvResult::InsufficientMemory;
        }
        as.gmmu->Map(static_cast<u64>(params.offset), device_address,
                     Common::AlignUp(size, page_size), static_cast<Tegra::PTEKind>(params.kind),
                     big_page);

        AsGpuState::Mapping mapping{};
        mapping.ptr = device_address;
        mapping.offset = static_cast<u64>(params.offset);
        mapping.size = size;
        mapping.handle = params.handle;
        mapping.fixed = false;
        mapping.big_page = big_page;
        mapping.sparse_alloc = false;
        as.mapping_map.insert_or_assign(static_cast<u64>(params.offset), mapping);
    }

    as.map_buffer_offsets.insert(static_cast<u64>(params.offset));
    return NvResult::Success;
}

NvResult NvdrvServer::UnmapBuffer(AsGpuState& as, GfxIpc::Nvdrv::AsGpuUnmapBuffer& params) {
    std::scoped_lock lk{as.mutex};

    const u64 offset = static_cast<u64>(params.offset);
    if (as.map_buffer_offsets.find(offset) == as.map_buffer_offsets.end()) {
        // The in-process device answers success for an unknown offset too.
        return NvResult::Success;
    }
    if (!as.initialised) {
        return NvResult::BadValue;
    }

    const auto it = as.mapping_map.find(offset);
    if (it == as.mapping_map.end()) {
        return NvResult::Success;
    }
    LOG_DEBUG(Service_NVDRV, "(remote) UnmapBuffer: offset={:#X}", offset);

    const AsGpuState::Mapping mapping = it->second;
    if (!mapping.fixed) {
        auto& allocator = mapping.big_page ? *as.big_page_allocator : *as.small_page_allocator;
        const u32 page_size_bits =
            mapping.big_page ? as.big_page_size_bits : AsGpuState::PAGE_SIZE_BITS;
        allocator.Free(static_cast<u32>(mapping.offset >> page_size_bits),
                       static_cast<u32>(mapping.size >> page_size_bits));
    }

    if (mapping.sparse_alloc) {
        as.gmmu->MapSparse(offset, mapping.size, mapping.big_page);
    } else {
        as.gmmu->Unmap(offset, mapping.size);
    }

    UnpinNvmapHandle(mapping.handle);
    as.mapping_map.erase(offset);
    as.map_buffer_offsets.erase(offset);
    return NvResult::Success;
}

NvResult NvdrvServer::BindChannel(AsGpuState& as, GfxIpc::Nvdrv::BindChannel& params) {
    LOG_DEBUG(Service_NVDRV, "(remote) BindChannel: gpu device token {:#X}",
              static_cast<u32>(params.fd));

    if (params.fd < 0) {
        LOG_INFO_UNTHROTTLED(Service_NVDRV, "nvdrv-detail: BindChannel: negative gpu fd {}", params.fd);
        return NvResult::BadValue;
    }

    const u32 gpu_token = static_cast<u32>(params.fd);
    if (GfxIpc::Nvdrv::DecodeDeviceKind(gpu_token) != GfxIpc::Nvdrv::DeviceKind::Gpu) {
        LOG_ERROR(Service_NVDRV, "(remote) BindChannel: {:#X} is not an nvhost-gpu token",
                  gpu_token);
        return NvResult::BadParameter;
    }

    {
        std::scoped_lock lk{as.mutex};
        if (!as.initialised || !as.gmmu) {
            LOG_INFO_UNTHROTTLED(Service_NVDRV,
                     "nvdrv-detail: BindChannel: address space is not initialised (gpu token "
                     "0x{:X})",
                     gpu_token);
            return NvResult::BadValue;
        }
    }

    // BindChannel may arrive before the first AllocGPFIFO; the channel state is created lazily by
    // this call in that case (the backend device does the same in its constructor).
    GpuChannel& device = ChannelFor(gpu_token);
    if (device.channel == nullptr) {
        LOG_ERROR(Service_NVDRV, "(remote) BindChannel: could not create a channel for token {:#X}",
                  gpu_token);
        return NvResult::InvalidState;
    }

    std::scoped_lock channel_lk{device.mutex};
    device.channel->memory_manager = as.gmmu.get();

    LOG_INFO(Frontend, "suyu_gfx: (remote) BindChannel: nvhost-gpu token {:#X} -> GMMU {:#X}",
             gpu_token, reinterpret_cast<std::uintptr_t>(as.gmmu.get()));
    return NvResult::Success;
}

void NvdrvServer::GetVaRegionsImpl(AsGpuState& as, GfxIpc::Nvdrv::AsGpuGetVaRegions& params) {
    params.buf_size = 2 * sizeof(GfxIpc::Nvdrv::AsGpuVaRegion);

    params.regions[0].offset =
        static_cast<u64>(as.small_page_allocator->GetVAStart()) << AsGpuState::PAGE_SIZE_BITS;
    params.regions[0].page_size = AsGpuState::YUZU_PAGESIZE;
    params.regions[0].reserved = 0;
    params.regions[0].pages = static_cast<u64>(as.small_page_allocator->GetVALimit() -
                                               as.small_page_allocator->GetVAStart());

    params.regions[1].offset =
        static_cast<u64>(as.big_page_allocator->GetVAStart()) << as.big_page_size_bits;
    params.regions[1].page_size = as.big_page_size;
    params.regions[1].reserved = 0;
    params.regions[1].pages = static_cast<u64>(as.big_page_allocator->GetVALimit() -
                                               as.big_page_allocator->GetVAStart());
}

// ---------------------------------------------------------------------------------------------
// B4: GPFIFO allocation and submission
// ---------------------------------------------------------------------------------------------

NvResult NvdrvServer::HandleAllocGpfifo(u32 token, std::span<const u8> input,
                                        std::span<u8> output) {
    auto params = GfxIpc::Nvdrv::ReadFixed<GfxIpc::Nvdrv::GpuAllocGpfifoEx>(input);
    // WrapFixed() echoes the fixed block even on the failure returns below; the success paths
    // overwrite it with the reported fence.
    GfxIpc::Nvdrv::WriteFixed(output, params);

    // RC1: wait for the GPU instead of failing (see HandleNvhostAsGpu).
    VideoCore::GpuBackend* const gpu = WaitForGpu();
    if (gpu == nullptr) {
        LOG_INFO_UNTHROTTLED(Service_NVDRV, "nvdrv-detail: AllocGPFIFO: no GPU even after the publish wait (token 0x{:X})", token);
        return NvResult::NotInitialized;
    }

    GpuChannel& device = ChannelFor(token);
    std::scoped_lock lk{device.mutex};

    if (device.channel == nullptr) {
        LOG_INFO_UNTHROTTLED(Service_NVDRV, "nvdrv-detail: AllocGPFIFO: no channel for token 0x{:X}", token);
        return NvResult::InvalidState;
    }
    if (device.channel->initialized) {
        LOG_DEBUG(Service_NVDRV, "(remote) AllocGPFIFO: channel already initialised");
        LOG_INFO_UNTHROTTLED(Service_NVDRV,
                 "nvdrv-detail: AllocGPFIFO: token 0x{:X} is already allocated", token);
        return NvResult::AlreadyAllocated;
    }

    EnsureChannelSyncpoint(device);
    if (!device.syncpoint_allocated) {
        LOG_INFO_UNTHROTTLED(Service_NVDRV,
                 "nvdrv-detail: AllocGPFIFO: no free syncpoint for token 0x{:X}", token);
        return NvResult::InsufficientMemory;
    }

    // Match nvhost_gpu::AllocGPFIFOEx: without a bound address space the channel stays deferred
    // and only the fence is reported.
    if (device.channel->memory_manager == nullptr) {
        LOG_INFO_UNTHROTTLED(Service_NVDRV,
                 "nvdrv-detail: AllocGPFIFO: no address space bound for token 0x{:X}; reporting "
                 "the fence only",
                 token);
        params.fence_out = GfxIpc::Nvdrv::NvFenceWire{
            static_cast<s32>(device.syncpoint), syncpoints_.Current(device.syncpoint)};
        GfxIpc::Nvdrv::WriteFixed(output, params);
        return NvResult::Success;
    }

    gpu->InitChannel(*device.channel, 0);
    params.fence_out = GfxIpc::Nvdrv::NvFenceWire{static_cast<s32>(device.syncpoint),
                                                  syncpoints_.Current(device.syncpoint)};

    LOG_INFO(Frontend, "suyu_gfx: (remote) AllocGPFIFO: channel bind_id={} syncpoint={}",
             device.channel->bind_id, device.syncpoint);

    GfxIpc::Nvdrv::WriteFixed(output, params);
    return NvResult::Success;
}

void NvdrvServer::EnsureChannelSyncpoint(GpuChannel& device) {
    if (device.syncpoint_allocated) {
        return;
    }
    device.syncpoint = syncpoints_.Allocate();
    device.syncpoint_allocated = device.syncpoint != 0;
}

NvResult NvdrvServer::HandleSubmitGpfifo(u32 token, Ioctl command, std::span<const u8> input,
                                         std::span<const u8> inline_input,
                                         std::span<u8> output) {
    auto params = GfxIpc::Nvdrv::ReadFixed<GfxIpc::Nvdrv::GpuSubmitGpfifo>(input);
    // WrapFixedVariable() echoes the fixed block even on the failure returns below; the success
    // path overwrites it with the reported fence and flags.
    GfxIpc::Nvdrv::WriteFixed(output, params);

    // RC1: wait for the GPU instead of failing (see HandleNvhostAsGpu).
    if (WaitForGpu() == nullptr) {
        return NvResult::NotInitialized;
    }
    if (params.num_entries > GfxIpc::Nvdrv::kMaxSubmitGpfifoEntries) {
        LOG_ERROR(Service_NVDRV, "(remote) SubmitGPFIFO: refusing {} entries",
                  params.num_entries);
        return NvResult::InvalidSize;
    }

    Tegra::CommandList entries(params.num_entries);
    if (entries.command_lists.size() != 0 &&
        !LoadCommandListHeaders(params, command, input, inline_input, entries)) {
        LOG_ERROR(Service_NVDRV,
                  "(remote) SubmitGPFIFO: could not obtain {} command list headers (cmd "
                  "{:#X})",
                  params.num_entries, command.raw);
        return NvResult::InvalidAddress;
    }

    return SubmitGpfifoImpl(token, params, std::move(entries), output);
}

bool NvdrvServer::LoadCommandListHeaders(const GfxIpc::Nvdrv::GpuSubmitGpfifo& params,
                                          Ioctl command, std::span<const u8> input,
                                          std::span<const u8> inline_input,
                                          Tegra::CommandList& entries) {
    (void)params;
    const std::size_t count = entries.command_lists.size();
    const std::size_t needed = count * GfxIpc::Nvdrv::kCommandListHeaderSize;
    constexpr std::size_t kFixedSize = sizeof(GfxIpc::Nvdrv::GpuSubmitGpfifo);

    // Case 1: group 'H' cmd 0x8. WrapFixedVariable() hands the command list headers over in the
    // variable part of the input buffer.
    if (command.cmd == GfxIpc::Nvdrv::kNvhostGpuCmdSubmitGpfifoInline) {
        if (input.size() < kFixedSize) {
            return false;
        }
        const std::span<const u8> source = input.subspan(kFixedSize);
        if (source.size() < needed) {
            return false;
        }
        for (std::size_t i = 0; i < count; i++) {
            entries.command_lists[i].raw = GfxIpc::Nvdrv::LoadU64LE(
                source.subspan(i * GfxIpc::Nvdrv::kCommandListHeaderSize,
                               GfxIpc::Nvdrv::kCommandListHeaderSize));
        }
        return true;
    }

    // Case 2: cmd 0x1b through Ioctl2. The headers are the inline input buffer.
    if (!inline_input.empty()) {
        if (inline_input.size() < needed) {
            return false;
        }
        for (std::size_t i = 0; i < count; i++) {
            entries.command_lists[i].raw = GfxIpc::Nvdrv::LoadU64LE(
                inline_input.subspan(i * GfxIpc::Nvdrv::kCommandListHeaderSize,
                                      GfxIpc::Nvdrv::kCommandListHeaderSize));
        }
        return true;
    }

    // Case 3: cmd 0x1b through Ioctl1 (kickoff). The GPFIFO array is a guest VA; the backend
    // translated it into a page list appended after the fixed structure.
    if (const auto appendix = GfxIpc::Nvdrv::ParseTranslationAppendix(input, kFixedSize);
        appendix && !appendix->Empty()) {
        std::vector<u8> raw(needed);
        if (!ReadBacking(*appendix, needed, std::span<u8>{raw})) {
            return false;
        }
        for (std::size_t i = 0; i < count; i++) {
            entries.command_lists[i].raw = GfxIpc::Nvdrv::LoadU64LE(
                std::span<const u8>{raw}.subspan(i * GfxIpc::Nvdrv::kCommandListHeaderSize,
                                                 GfxIpc::Nvdrv::kCommandListHeaderSize));
        }
        return true;
    }

    // Fallback: some guests pass the headers inline after the fixed structure even for 0x1b (this
    // is exactly what the in-process WrapFixedVariable() hands to SubmitGPFIFOBase1). Without an
    // appendix there is nothing else the headers could be.
    if (input.size() >= kFixedSize + needed) {
        const std::span<const u8> source = input.subspan(kFixedSize);
        for (std::size_t i = 0; i < count; i++) {
            entries.command_lists[i].raw = GfxIpc::Nvdrv::LoadU64LE(
                source.subspan(i * GfxIpc::Nvdrv::kCommandListHeaderSize,
                               GfxIpc::Nvdrv::kCommandListHeaderSize));
        }
        return true;
    }

    return false;
}

NvResult NvdrvServer::SubmitGpfifoImpl(u32 token, GfxIpc::Nvdrv::GpuSubmitGpfifo& params,
                                       Tegra::CommandList&& entries, std::span<u8> output) {
    // RC1: wait for the GPU instead of failing (see HandleNvhostAsGpu).
    VideoCore::GpuBackend* const gpu = WaitForGpu();
    if (gpu == nullptr) {
        return NvResult::NotInitialized;
    }

    GpuChannel& device = ChannelFor(token);
    std::scoped_lock lk{device.mutex};

    if (device.channel == nullptr) {
        return NvResult::InvalidState;
    }
    if (device.channel->memory_manager == nullptr) {
        // Without BindChannel there is no GMMU, so every command list header names an address
        // the DMA pusher cannot resolve. Fail instead of pushing a stream into a null page table.
        LOG_ERROR(Service_NVDRV,
                  "(remote) SubmitGPFIFO: the channel has no address space; BindChannel was not "
                  "called");
        return NvResult::BadValue;
    }

    EnsureChannelSyncpoint(device);
    if (!device.syncpoint_allocated) {
        return NvResult::InsufficientMemory;
    }

    if (!device.channel->initialized) {
        gpu->InitChannel(*device.channel, 0);
    }

    const s32 bind_id = device.channel->bind_id;
    const u32 flags = params.flags;
    const NvFence input_fence{.id = params.fence.id, .value = params.fence.value};

    if ((flags & GfxIpc::Nvdrv::kSubmitFlagFenceWait) != 0) {
        if ((flags & GfxIpc::Nvdrv::kSubmitFlagIncrementValue) != 0) {
            return NvResult::BadParameter;
        }
        if (!IsFenceSignalled(input_fence)) {
            gpu->PushGPUEntries(bind_id, Tegra::CommandList{BuildWaitCommandList(input_fence)});
        }
    }

    params.fence.id = static_cast<s32>(device.syncpoint);

    const u32 increment =
        ((flags & GfxIpc::Nvdrv::kSubmitFlagFenceIncrement) != 0 ? 2u : 0u) +
        ((flags & GfxIpc::Nvdrv::kSubmitFlagIncrementValue) != 0 ? params.fence.value : 0u);
    params.fence.value = syncpoints_.Increment(device.syncpoint, increment);

    gpu->PushGPUEntries(bind_id, std::move(entries));

    if ((flags & GfxIpc::Nvdrv::kSubmitFlagFenceIncrement) != 0) {
        const NvFence fence{.id = params.fence.id, .value = params.fence.value};
        if ((flags & GfxIpc::Nvdrv::kSubmitFlagSuppressWfi) != 0) {
            gpu->PushGPUEntries(bind_id,
                                Tegra::CommandList{BuildIncrementCommandList(fence)});
        } else {
            gpu->PushGPUEntries(bind_id,
                                Tegra::CommandList{BuildIncrementWithWfiCommandList(fence)});
        }
    }

    params.flags = 0;
    GfxIpc::Nvdrv::WriteFixed(output, params);
    return NvResult::Success;
}

bool NvdrvServer::IsFenceSignalled(NvFence fence) const {
    if (fence.id < 0 || static_cast<u32>(fence.id) >= Service::Nvidia::MaxSyncPoints) {
        return false;
    }
    if (VideoCore::GpuBackend* const gpu = Gpu(); gpu != nullptr) {
        return gpu->Host1x().GetSyncpointManager().IsReadyGuest(static_cast<u32>(fence.id),
                                                               fence.value);
    }
    return false;
}
// ---------------------------------------------------------------------------------------------
// nvhost-ctrl (B4 event bridge, frontend half)
// ---------------------------------------------------------------------------------------------

NvResult NvdrvServer::HandleNvhostCtrl(Ioctl command, std::span<const u8> input,
                                       std::span<u8> output, s32 method) {
    if (command.group != GfxIpc::Nvdrv::kNvhostCtrlGroup) {
        return NvResult::NotImplemented;
    }
    if (method != GfxIpc::Nvdrv::kMethodIoctl1) {
        // nvhost_ctrl::Ioctl2()/Ioctl3() are plain "Unimplemented ioctl" in-process.
        return NvResult::NotImplemented;
    }

    switch (command.cmd) {
    case 0x1b: {
        // Production mode always reports the variable as missing. The in-process device still
        // echoes the fixed IocGetConfigParams block through WrapFixed(), so mirror that here: the
        // guest may reuse the buffer it passed in.
        const std::size_t echoed = (std::min)(output.size(), input.size());
        if (echoed != 0) {
            std::memcpy(output.data(), input.data(), echoed);
        }
        return NvResult::ConfigVarNotFound;
    }
    case GfxIpc::Nvdrv::kNvhostCtrlCmdEventRegister: {
        auto params = GfxIpc::Nvdrv::ReadFixed<GfxIpc::Nvdrv::CtrlEventRegister>(input);
        const NvResult result = EventRegister(params.user_event_id);
        GfxIpc::Nvdrv::WriteFixed(output, params);
        return result;
    }
    case GfxIpc::Nvdrv::kNvhostCtrlCmdEventUnregister: {
        auto params = GfxIpc::Nvdrv::ReadFixed<GfxIpc::Nvdrv::CtrlEventUnregister>(input);
        const NvResult result = EventUnregister(params.user_event_id & 0xFFu);
        GfxIpc::Nvdrv::WriteFixed(output, params);
        return result;
    }
    case GfxIpc::Nvdrv::kNvhostCtrlCmdEventUnregisterBatch: {
        auto params = GfxIpc::Nvdrv::ReadFixed<GfxIpc::Nvdrv::CtrlEventUnregisterBatch>(input);
        const NvResult result = EventUnregisterBatch(params.user_events);
        GfxIpc::Nvdrv::WriteFixed(output, params);
        return result;
    }
    case GfxIpc::Nvdrv::kNvhostCtrlCmdEventWait:
    case GfxIpc::Nvdrv::kNvhostCtrlCmdEventWaitAsync: {
        auto params = GfxIpc::Nvdrv::ReadFixed<GfxIpc::Nvdrv::CtrlEventWait>(input);
        const NvResult result =
            EventWait(params, command.cmd == GfxIpc::Nvdrv::kNvhostCtrlCmdEventWait);
        GfxIpc::Nvdrv::WriteFixed(output, params);
        return result;
    }
    case GfxIpc::Nvdrv::kNvhostCtrlCmdClearEventWait: {
        auto params = GfxIpc::Nvdrv::ReadFixed<GfxIpc::Nvdrv::CtrlClearEventWait>(input);
        // nvhost_ctrl::IocCtrlClearEventWait uses the low 16 bits (SyncpointEventValue::slot).
        const NvResult result = EventClearWait(params.event_id & 0xFFFFu);
        GfxIpc::Nvdrv::WriteFixed(output, params);
        return result;
    }
    default:
        return NvResult::NotImplemented;
    }
}

void NvdrvServer::DisarmEventLocked(u32 slot) {
    WatchedEvent& event = events_[slot];
    // H5: the watcher may have already fired (and removed itself from the syncpoint manager).
    // Harvest the flag first: deregistering through a fired handle would compare - and possibly
    // erase - an iterator whose node the manager already freed.
    if (event.fired.exchange(false, std::memory_order_acq_rel)) {
        event.armed = false;
        event.handle = {};
    }
    if (!event.armed) {
        return;
    }
    if (VideoCore::GpuBackend* const gpu = Gpu(); gpu != nullptr) {
        gpu->Host1x().GetSyncpointManager().DeregisterGuestAction(event.syncpoint, event.handle);
    }
    event.armed = false;
    event.handle = {};
}

u32 NvdrvServer::FindFreeEventSlot(u32 syncpoint) {
    u32 reusable = Service::Nvidia::MaxNvEvents;
    u32 free_slot = Service::Nvidia::MaxNvEvents;

    for (u32 i = 0; i < Service::Nvidia::MaxNvEvents; i++) {
        WatchedEvent& event = events_[i];
        if (event.registered) {
            if (!event.armed) {
                reusable = i;
                if (event.syncpoint == syncpoint) {
                    return i;
                }
            }
        } else if (free_slot == Service::Nvidia::MaxNvEvents) {
            free_slot = i;
        }
    }

    if (free_slot < Service::Nvidia::MaxNvEvents) {
        events_[free_slot].registered = true;
        events_[free_slot].syncpoint = syncpoint;
        events_[free_slot].fired.store(false, std::memory_order_relaxed);
        return free_slot;
    }
    return reusable;
}

NvResult NvdrvServer::EventRegister(u32 event_id) {
    if (event_id >= Service::Nvidia::MaxNvEvents) {
        return NvResult::BadParameter;
    }

    std::scoped_lock lk{events_mutex_};
    WatchedEvent& event = events_[event_id];
    if (event.armed && event.fired.load(std::memory_order_acquire)) {
        DisarmEventLocked(event_id);
    }
    if (event.registered) {
        if (event.armed) {
            // nvhost_ctrl::FreeEvent() reports Busy for an event that is currently waited on.
            return NvResult::Busy;
        }
        event.registered = false;
    }
    event.registered = true;
    event.syncpoint = 0;
    event.target = 0;
    event.fired.store(false, std::memory_order_relaxed);
    return NvResult::Success;
}

NvResult NvdrvServer::EventUnregister(u32 event_id) {
    if (event_id >= Service::Nvidia::MaxNvEvents) {
        return NvResult::BadParameter;
    }

    std::scoped_lock lk{events_mutex_};
    WatchedEvent& event = events_[event_id];
    if (event.armed && event.fired.load(std::memory_order_acquire)) {
        DisarmEventLocked(event_id);
    }
    if (!event.registered) {
        return NvResult::Success;
    }
    if (event.armed) {
        return NvResult::Busy;
    }
    event.registered = false;
    return NvResult::Success;
}

NvResult NvdrvServer::EventUnregisterBatch(u64 mask) {
    std::scoped_lock lk{events_mutex_};
    while (mask != 0) {
        const u32 event_id = static_cast<u32>(std::countr_zero(mask));
        mask &= ~(1ULL << event_id);
        if (event_id >= Service::Nvidia::MaxNvEvents) {
            continue;
        }
        WatchedEvent& event = events_[event_id];
        if (event.armed && event.fired.load(std::memory_order_acquire)) {
            DisarmEventLocked(event_id);
        }
        if (!event.registered) {
            continue;
        }
        if (event.armed) {
            return NvResult::Busy;
        }
        event.registered = false;
    }
    return NvResult::Success;
}

NvResult NvdrvServer::EventClearWait(u32 event_id) {
    if (event_id >= Service::Nvidia::MaxNvEvents) {
        return NvResult::BadParameter;
    }

    std::scoped_lock lk{events_mutex_};
    DisarmEventLocked(event_id);
    return NvResult::Success;
}

NvResult NvdrvServer::EventWait(GfxIpc::Nvdrv::CtrlEventWait& params, bool is_allocation) {
    // RC1: wait for the GPU instead of failing (see HandleNvhostAsGpu).
    VideoCore::GpuBackend* const gpu = WaitForGpu();
    if (gpu == nullptr) {
        return NvResult::NotInitialized;
    }

    if (params.fence.id < 0 ||
        static_cast<u32>(params.fence.id) >= Service::Nvidia::MaxSyncPoints) {
        return NvResult::BadParameter;
    }
    const u32 fence_id = static_cast<u32>(params.fence.id);

    auto& syncpoints = gpu->Host1x().GetSyncpointManager();

    std::scoped_lock lk{events_mutex_};

    // Already reached: answer with the current value, exactly like nvhost_ctrl.
    if (params.fence.value != 0 && syncpoints.IsReadyGuest(fence_id, params.fence.value)) {
        params.value = syncpoints.GetGuestSyncpointValue(fence_id);
        return NvResult::Success;
    }
    if (params.fence.value == 0) {
        params.value = syncpoints.GetGuestSyncpointValue(fence_id);
        return NvResult::Success;
    }

    const u32 source_value = params.value;
    u32 slot = Service::Nvidia::MaxNvEvents;
    if (is_allocation) {
        params.value = 0;
        slot = FindFreeEventSlot(fence_id);
    } else {
        slot = source_value;
    }

    if (slot >= Service::Nvidia::MaxNvEvents) {
        return NvResult::BadParameter;
    }

    // A zero timeout is a poll: the in-process device answers Timeout without arming anything.
    if (params.timeout == 0) {
        return NvResult::Timeout;
    }

    WatchedEvent& event = events_[slot];
    // H5: harvest a previous wait that already fired - the in-process device reuses the slot the
    // same way (EventState::Signalled is not "being used").
    if (event.armed && event.fired.load(std::memory_order_acquire)) {
        DisarmEventLocked(slot);
    }
    if (!event.registered || event.armed) {
        return NvResult::BadParameter;
    }

    params.value = is_allocation
                       ? GfxIpc::Nvdrv::EventValue::EncodeAllocation(slot, fence_id)
                       : GfxIpc::Nvdrv::EventValue::EncodeDirect(source_value, fence_id);

    event.armed = true;
    event.syncpoint = fence_id;
    event.target = params.fence.value;

    LOG_DEBUG(Service_NVDRV,
              "(remote) EventWait: slot={} syncpoint={} target={} allocation={} "
              "timeout={}",
              slot, fence_id, params.fence.value, is_allocation, params.timeout);

    // The watcher runs on the GPU thread. It must not touch the channel (single-writer), so it
    // only queues the event id; SignalThreadMain() turns that into a method 3000 frame.
    event.handle = syncpoints.RegisterGuestAction(fence_id, params.fence.value, [this, slot] {
        // H5: mark the slot as fired so the next EventWait can harvest it. This runs on the GPU
        // thread while SyncpointManager holds its non-recursive guard, so it must not touch the
        // manager (no DisarmEventLocked here) - two plain stores only.
        events_[slot].fired.store(true, std::memory_order_release);
        QueueEventSignal(slot);
    });

    // This is the tree's "would block": the guest blocks in WaitSynchronization on the KEvent that
    // QueryEvent hands out, never inside this ioctl.
    return NvResult::Timeout;
}

void NvdrvServer::QueueEventSignal(u32 event_id) {
    {
        std::scoped_lock lk{signal_mutex_};
        pending_signals_.push_back(event_id);
    }
    signal_cv_.notify_one();
}

void NvdrvServer::SignalThreadMain() {
    std::unique_lock lk{signal_mutex_};
    for (;;) {
        signal_cv_.wait(lk, [this] { return signal_thread_stop_ || !pending_signals_.empty(); });
        if (pending_signals_.empty()) {
            if (signal_thread_stop_) {
                break;
            }
            continue;
        }

        std::vector<u32> batch;
        batch.swap(pending_signals_);
        lk.unlock();

        for (const u32 event_id : batch) {
            const GfxIpc::Nvdrv::EventSignal signal{event_id};
            const std::span<const u8> bytes{reinterpret_cast<const u8*>(&signal),
                                            sizeof(signal)};
            if (!SendFrame(GfxIpc::Nvdrv::kMethodEventSignal, bytes)) {
                LOG_ERROR(Frontend,
                          "suyu_gfx: failed to send an event signal (slot {}); the transport is "
                          "going away",
                          event_id);
                break;
            }
        }

        lk.lock();
        if (signal_thread_stop_) {
            break;
        }
    }
}

// ---------------------------------------------------------------------------------------------
// nvmap (B2 table + the SMMU pinning B3 needs)
// ---------------------------------------------------------------------------------------------

NvResult NvdrvServer::HandleNvmap(Ioctl command, std::span<const u8> input,
                                  std::span<u8> output) {
    constexpr u64 page_size = 0x1000;
    constexpr u32 page_bits = 12;

    if (command.group != GfxIpc::Nvdrv::kNvmapGroup) {
        // nvmap::Ioctl1() only accepts group 0x1; any other group falls through to
        // "Unimplemented ioctl" and returns NotImplemented.
        return NvResult::NotImplemented;
    }

    switch (command.cmd) {
    case GfxIpc::Nvdrv::kNvmapCmdCreate: {
        auto params = GfxIpc::Nvdrv::ReadFixed<GfxIpc::Nvdrv::NvmapIocCreate>(input);
        // WrapFixed() echoes the fixed block even on the failure returns below.
        GfxIpc::Nvdrv::WriteFixed(output, params);
        LOG_DEBUG(Service_NVDRV, "(remote) nvmap IocCreate size={:#X}", params.size);
        if (params.size == 0) {
            // Same answer as NvMap::CreateHandle: a zero-sized handle is not a handle.
            return NvResult::BadValue;
        }

        NvmapHandle handle{};
        handle.orig_size = params.size;
        handle.size = (static_cast<u64>(params.size) + page_size - 1) & ~(page_size - 1);
        handle.aligned_size = handle.size;
        // NvCore::NvMap::Handle starts with align == 0; Handle::Alloc() is what sets it. Keeping
        // that ordering matters for IocParam(Alignment) on a handle that was created but not yet
        // allocated (the in-process NvMap answers 0 there).
        handle.align = 0;

        const u32 id = next_nvmap_handle_;
        next_nvmap_handle_ += 4;
        nvmap_handles_.emplace(id, std::move(handle));

        params.handle = id;
        GfxIpc::Nvdrv::WriteFixed(output, params);
        return NvResult::Success;
    }
    case GfxIpc::Nvdrv::kNvmapCmdFromId: {
        auto params = GfxIpc::Nvdrv::ReadFixed<GfxIpc::Nvdrv::NvmapIocFromId>(input);
        GfxIpc::Nvdrv::WriteFixed(output, params);
        if (params.id == 0) {
            return NvResult::BadValue;
        }
        const auto it = nvmap_handles_.find(params.id);
        if (it == nvmap_handles_.end()) {
            return NvResult::BadValue;
        }
        if (!it->second.allocated) {
            // NvCore::NvMap::Handle::Duplicate() refuses an unallocated handle: duplication needs
            // the memory accounting that only Alloc() establishes, so IocFromId fails with
            // BadValue until IocAlloc has run.
            return NvResult::BadValue;
        }
        // Ids and handles are 1:1 in this tree (see NvCore::NvMap::IocFromId), so the "duplicate"
        // only bumps the reference count and echoes the same id back.
        it->second.dupes++;
        params.handle = params.id;
        GfxIpc::Nvdrv::WriteFixed(output, params);
        return NvResult::Success;
    }
    case GfxIpc::Nvdrv::kNvmapCmdAlloc: {
        auto params = GfxIpc::Nvdrv::ReadFixed<GfxIpc::Nvdrv::NvmapIocAlloc>(input);
        GfxIpc::Nvdrv::WriteFixed(output, params);

        // `address` is a guest VA and is meaningless here. The only usable address information is
        // the page list the backend appended after translation.
        const auto appendix = GfxIpc::Nvdrv::ParseTranslationAppendix(
            input, sizeof(GfxIpc::Nvdrv::NvmapIocAlloc));
        if (!appendix) {
            LOG_ERROR(Service_NVDRV,
                      "(remote) nvmap IocAlloc: malformed translation appendix for handle {:#X}",
                      params.handle);
            return NvResult::InvalidAddress;
        }
        if (appendix->Empty()) {
            LOG_ERROR(Service_NVDRV,
                      "(remote) nvmap IocAlloc: handle {:#X} VA {:#X} arrived without a "
                      "translated page list",
                      params.handle, params.address);
            return NvResult::InvalidAddress;
        }

        // nvmap::IocAlloc() validates and clamps the alignment before it looks the handle up, and
        // WrapFixed() echoes that clamped value even when the call fails. Keep the same order so a
        // failed call reports the same parameter block.
        if (params.align != 0 && (params.align & (params.align - 1)) != 0) {
            return NvResult::BadValue;
        }
        if (params.align < page_size) {
            params.align = static_cast<u32>(page_size);
        }
        GfxIpc::Nvdrv::WriteFixed(output, params);

        const auto it = nvmap_handles_.find(params.handle);
        if (it == nvmap_handles_.end()) {
            LOG_ERROR(Service_NVDRV, "(remote) nvmap IocAlloc: unknown handle {:#X}",
                      params.handle);
            return NvResult::BadValue;
        }
        if (it->second.allocated) {
            return NvResult::InsufficientMemory;
        }

        // The backend translates exactly the handle's page-aligned size (it learned the size from
        // IocCreate), so a different count means the two sides disagree about the wire contract.
        const u64 expected_pages = it->second.size >> page_bits;
        if (static_cast<u64>(appendix->Count()) != expected_pages) {
            LOG_ERROR(Service_NVDRV,
                      "(remote) nvmap IocAlloc: {} pages translated, {} expected for handle "
                      "{:#X}",
                      appendix->Count(), expected_pages, params.handle);
            return NvResult::InvalidSize;
        }

        NvmapHandle& handle = it->second;
        handle.align = params.align;
        handle.aligned_size = Common::AlignUp(handle.size, handle.align);
        handle.flags = params.flags;
        handle.kind = params.kind;
        handle.guest_va = params.address;
        handle.allocated = true;
        handle.physical_pages.clear();
        handle.physical_pages.reserve(appendix->Count());
        for (u32 index = 0; index < appendix->Count(); ++index) {
            handle.physical_pages.push_back(
                static_cast<u32>(appendix->Page(index) >> page_bits));
        }

        LOG_DEBUG(Service_NVDRV,
                  "(remote) nvmap IocAlloc: handle={:#X} VA={:#X} pages={} align={:#X} "
                  "first_pa_page={:#X}",
                  params.handle, params.address, handle.physical_pages.size(), handle.align,
                  handle.physical_pages.front());
        LOG_INFO_UNTHROTTLED(Service_NVDRV,
                 "nvdrv-detail: nvmap IocAlloc handle={:#X} guest_va={:#X} size={:#X} pages={} "
                 "align={:#X}",
                 params.handle, params.address, handle.size, handle.physical_pages.size(),
                 handle.align);
        GfxIpc::Nvdrv::WriteFixed(output, params);
        return NvResult::Success;
    }
    case GfxIpc::Nvdrv::kNvmapCmdFree: {
        auto params = GfxIpc::Nvdrv::ReadFixed<GfxIpc::Nvdrv::NvmapIocFree>(input);
        GfxIpc::Nvdrv::WriteFixed(output, params);
        LOG_DEBUG(Service_NVDRV, "(remote) nvmap IocFree handle={:#X}", params.handle);
        if (params.handle == 0) {
            return NvResult::Success;
        }

        const auto it = nvmap_handles_.find(params.handle);
        if (it == nvmap_handles_.end()) {
            // The in-process NvMap returns success for a handle that is already gone.
            return NvResult::Success;
        }

        params.address = it->second.guest_va;
        params.size = static_cast<u32>(it->second.size);
        // NvMap::FreeHandle reports only the uncached bit back to the guest.
        params.flags = it->second.flags & 0x1u;

        if (--it->second.dupes <= 0) {
            // FreeHandle() force-unmaps a handle whose last reference is gone. The low-area window
            // goes first: it owns an SMMU reference, and the UnpinNvmapHandle() below is what runs
            // the remaining references down (core/nvmap.cpp:288-294).
            ReleaseLowAreaMapping(params.handle);
            UnpinNvmapHandle(params.handle);
            nvmap_handles_.erase(it);
        }
        GfxIpc::Nvdrv::WriteFixed(output, params);
        return NvResult::Success;
    }
    case GfxIpc::Nvdrv::kNvmapCmdParam: {
        auto params = GfxIpc::Nvdrv::ReadFixed<GfxIpc::Nvdrv::NvmapIocParam>(input);
        GfxIpc::Nvdrv::WriteFixed(output, params);
        if (params.handle == 0) {
            return NvResult::BadValue;
        }
        const auto it = nvmap_handles_.find(params.handle);
        if (it == nvmap_handles_.end()) {
            return NvResult::BadValue;
        }

        const NvmapHandle& handle = it->second;
        switch (static_cast<GfxIpc::Nvdrv::NvmapHandleParam>(params.param)) {
        case GfxIpc::Nvdrv::NvmapHandleParam::Size:
            params.result = static_cast<u32>(handle.orig_size);
            break;
        case GfxIpc::Nvdrv::NvmapHandleParam::Alignment:
            params.result = static_cast<u32>(handle.align);
            break;
        case GfxIpc::Nvdrv::NvmapHandleParam::Base:
            params.result = static_cast<u32>(-22); // POSIX EINVAL, exactly like the device.
            break;
        case GfxIpc::Nvdrv::NvmapHandleParam::Heap:
            params.result = handle.allocated ? 0x40000000u : 0u;
            break;
        case GfxIpc::Nvdrv::NvmapHandleParam::Kind:
            params.result = handle.kind;
            break;
        case GfxIpc::Nvdrv::NvmapHandleParam::IsSharedMemMapped:
            // P5 has no MapSharedMem path: nothing in this process ever commits the guest mapping.
            params.result = 0;
            break;
        default:
            return NvResult::BadValue;
        }

        GfxIpc::Nvdrv::WriteFixed(output, params);
        return NvResult::Success;
    }
    case GfxIpc::Nvdrv::kNvmapCmdGetId: {
        auto params = GfxIpc::Nvdrv::ReadFixed<GfxIpc::Nvdrv::NvmapIocGetId>(input);
        GfxIpc::Nvdrv::WriteFixed(output, params);
        if (params.handle == 0) {
            // NvMap::IocGetId rejects a zero handle with BadValue before the EPERM check.
            return NvResult::BadValue;
        }
        if (nvmap_handles_.find(params.handle) == nvmap_handles_.end()) {
            // The device always answers AccessDenied here, whether or not the handle exists.
            return NvResult::AccessDenied;
        }
        params.id = params.handle;
        GfxIpc::Nvdrv::WriteFixed(output, params);
        return NvResult::Success;
    }
    default:
        return NvResult::NotImplemented;
    }
}

bool NvdrvServer::BuildPhysicalPages(const NvmapHandle& handle,
                                     std::vector<PAddr>& pages) const {
    if (handle.physical_pages.empty()) {
        return false;
    }
    pages.clear();
    pages.reserve(handle.physical_pages.size());
    for (const u32 page : handle.physical_pages) {
        pages.push_back(static_cast<PAddr>(page) << kPageBits);
    }
    return true;
}

DAddr NvdrvServer::PinNvmapHandle(u32 handle_id) {
    const auto it = nvmap_handles_.find(handle_id);
    if (it == nvmap_handles_.end() || !it->second.allocated) {
        return 0;
    }

    NvmapHandle& handle = it->second;
    if (handle.pins != 0) {
        handle.pins++;
        return handle.d_address;
    }

    // RC1: wait for the GPU instead of failing: a 0 d_address reads like a pin failure to the
    // guest and is exactly the kind of divergence that ended in PC=0.
    VideoCore::GpuBackend* const gpu = WaitForGpu();
    if (gpu == nullptr) {
        return 0;
    }

    std::vector<PAddr> pages;
    if (!BuildPhysicalPages(handle, pages)) {
        LOG_ERROR(Service_NVDRV,
                  "(remote) nvmap pin: handle {:#X} has no translated page list (IocAlloc "
                  "never ran)",
                  handle_id);
        return 0;
    }

    // Mirrors NvCore::NvMap::PinHandle: allocate the aligned run from the SMMU and fill the
    // device page table from the pages the backend resolved.
    auto& smmu = gpu->Host1x().MemoryManager();
    const u64 map_size = handle.aligned_size != 0 ? handle.aligned_size : handle.size;
    const u64 allocated_size = Common::AlignUp(map_size, kSmmuBigPageSize);

    const DAddr d_address = smmu.Allocate(allocated_size);
    if (d_address == 0) {
        LOG_ERROR(Service_NVDRV, "(remote) nvmap pin: the SMMU address space is full");
        return 0;
    }

    const std::size_t pages_to_map =
        (std::min)(pages.size(), static_cast<std::size_t>(map_size >> kPageBits));
    if (!smmu.MapRawPages(d_address, std::span<const PAddr>{pages.data(), pages_to_map})) {
        smmu.Free(d_address, allocated_size);
        return 0;
    }

    handle.d_address = d_address;
    handle.pins = 1;

    LOG_DEBUG(Service_NVDRV,
              "(remote) nvmap pin: handle={:#X} -> DAddr={:#X} ({} pages, allocated {:#X})",
              handle_id, d_address, pages_to_map, allocated_size);
    return d_address;
}

void NvdrvServer::UnpinNvmapHandle(u32 handle_id) {
    const auto it = nvmap_handles_.find(handle_id);
    if (it == nvmap_handles_.end()) {
        return;
    }

    NvmapHandle& handle = it->second;
    if (handle.pins <= 0) {
        return;
    }
    if (--handle.pins > 0) {
        return;
    }

    VideoCore::GpuBackend* const gpu = Gpu();
    if (gpu != nullptr && handle.d_address != 0) {
        auto& smmu = gpu->Host1x().MemoryManager();
        const u64 map_size = handle.aligned_size != 0 ? handle.aligned_size : handle.size;
        const u64 allocated_size = Common::AlignUp(map_size, kSmmuBigPageSize);
        smmu.Unmap(handle.d_address, map_size);
        smmu.Free(handle.d_address, allocated_size);
    }
    handle.d_address = 0;
}

bool NvdrvServer::ReadBacking(const GfxIpc::Nvdrv::TranslationAppendix& appendix,
                              std::size_t size, std::span<u8> destination) const {
    if (backing_base_ == nullptr || size > destination.size()) {
        return false;
    }

    std::size_t written = 0;
    u32 page_index = 0;
    u32 offset = appendix.start_offset;

    while (written < size) {
        if (page_index >= appendix.Count()) {
            return false;
        }
        const PAddr page_address = appendix.Page(page_index);
        const std::size_t chunk =
            (std::min)(static_cast<std::size_t>(kPageSize - offset), size - written);
        const PAddr source = page_address + offset;
        if (source + chunk > backing_size_) {
            LOG_ERROR(Frontend,
                      "suyu_gfx: translated physical range [{:#X},{:#X}) is outside the {} byte "
                      "backing",
                      source, source + chunk, backing_size_);
            return false;
        }
        std::memcpy(destination.data() + written, backing_base_ + source, chunk);
        written += chunk;
        offset = 0;
        ++page_index;
    }
    return true;
}

// ---------------------------------------------------------------------------------------------
// D10: nvhost-nvdec / nvhost-nvjpg / nvhost-vic
//
// The three device nodes the guest opens for video. Their command tables are
// nvhost_nvdec.cpp:23-58 and nvhost_vic.cpp:23-56, both implemented by nvhost_nvdec_common.cpp,
// plus nvhost_nvjpg.cpp:19-36, which has exactly one command.
// ---------------------------------------------------------------------------------------------

namespace {

/// Host1x::devices is a 1024-entry array; anything outside it would be an out-of-bounds write
/// inside StartDevice().
constexpr s32 kMaxHost1xDevices = 1024;

/// nvhost_nvdec_common::GetClkRate() answers this constant (nvhost_nvdec_common.cpp:171-176).
constexpr u32 kNvDecClockRate = 614400000;

/// Tags for the one-time reports below. Bit 62 keeps them out of UnsupportedCommand()'s key space
/// ((device kind << 32) | raw command).
constexpr u64 kFirstSubmitMalformed = 1ULL << 62;
constexpr u64 kFirstSyncpointUnallocated = 2ULL << 62;
constexpr u64 kFirstPinFailure = 3ULL << 62;

[[nodiscard]] const char* DeviceKindName(GfxIpc::Nvdrv::DeviceKind kind) {
    switch (kind) {
    case GfxIpc::Nvdrv::DeviceKind::NvDec:
        return "nvdec";
    case GfxIpc::Nvdrv::DeviceKind::NvJpg:
        return "nvjpg";
    case GfxIpc::Nvdrv::DeviceKind::Vic:
        return "vic";
    default:
        return "unknown";
    }
}

} // Anonymous namespace

NvResult NvdrvServer::HandleNvhostNvDec(u32 token, Ioctl command, std::span<const u8> input,
                                        std::span<u8> output, s32 method) {
    // Port of nvhost_nvdec::Ioctl1() (nvhost_nvdec.cpp:23-58). The command table itself is shared
    // with VIC and lives in HandleNvhostNvDecCommon().
    return HandleNvhostNvDecCommon(token, GfxIpc::Nvdrv::DeviceKind::NvDec, command, input, output,
                                   method);
}

NvResult NvdrvServer::HandleNvhostVic(u32 token, Ioctl command, std::span<const u8> input,
                                      std::span<u8> output, s32 method) {
    // Port of nvhost_vic::Ioctl1() (nvhost_vic.cpp:23-56).
    return HandleNvhostNvDecCommon(token, GfxIpc::Nvdrv::DeviceKind::Vic, command, input, output,
                                   method);
}

NvResult NvdrvServer::HandleNvhostNvJpg(u32 token, Ioctl command, std::span<const u8> input,
                                        std::span<u8> output, s32 method) {
    using namespace GfxIpc::Nvdrv;

    // nvhost_nvjpg.cpp:19-36: 'H'/0x1 is the only implemented command. Everything else - including
    // every Ioctl2/Ioctl3, which the device answers with UNIMPLEMENTED - is NotImplemented.
    if (method == kMethodIoctl1 && command.group == kNvhostNvMapFdGroup &&
        command.cmd == kNvhostNvDecCommonCmdSetNvmapFd) {
        const auto params = ReadFixed<SetNvmapFD>(input);
        // nvhost_nvjpg::SetNVMAPfd() only records the fd (nvhost_nvjpg.cpp:53-58); nothing in the
        // tree ever reads it back (docs/d2-ioctl-diff.md §E), so the value is kept for parity.
        StateFor(token).nvmap_fd = params.fd;
        WriteFixed(output, params);
        return NvResult::Success;
    }

    (void)UnsupportedCommand(static_cast<u32>(DeviceKind::NvJpg), command.raw,
                             "nvhost-nvjpg implements 'H'/0x1 (SetNVMAPfd) and nothing else",
                             NvResult::NotImplemented);
    return NvResult::NotImplemented;
}

NvResult NvdrvServer::HandleNvhostNvDecCommon(u32 token, GfxIpc::Nvdrv::DeviceKind kind,
                                              Ioctl command, std::span<const u8> input,
                                              std::span<u8> output, s32 method) {
    using namespace GfxIpc::Nvdrv;

    if (method != kMethodIoctl1) {
        // nvhost_nvdec::Ioctl2()/Ioctl3() and nvhost_vic's are plain "Unimplemented ioctl"
        // (nvhost_nvdec.cpp:60-70, nvhost_vic.cpp:58-68). Matching that is a code change as much
        // as a value change: Ioctl2's inline buffer is never an argument to any of these commands.
        return NvResult::NotImplemented;
    }

    const bool is_vic = kind == DeviceKind::Vic;

    // Group 'H' is the nvmap-fd handshake, shared by all three nodes.
    if (command.group == kNvhostNvMapFdGroup && command.cmd == kNvhostNvDecCommonCmdSetNvmapFd) {
        const auto params = ReadFixed<SetNvmapFD>(input);
        StateFor(token).nvmap_fd = params.fd;
        WriteFixed(output, params);
        return NvResult::Success;
    }

    if (command.group == kNvhostNvDecCommonGroup) {
        switch (command.cmd) {
        case kNvhostNvDecCommonCmdSubmit: {
            Host1xChannel* const channel = Host1xChannelFor(token, kind);
            if (channel == nullptr) {
                return NvResult::NotInitialized;
            }
            return NvDecSubmit(*channel, command.raw, input, output);
        }
        case kNvhostNvDecCommonCmdGetSyncpoint: {
            Host1xChannel* const channel = Host1xChannelFor(token, kind);
            if (channel == nullptr) {
                return NvResult::NotInitialized;
            }
            // nvhost_nvdec_common::GetSyncpoint() answers the channel syncpoint and ignores
            // `param` (nvhost_nvdec_common.cpp:131-135).
            auto params = ReadFixed<NvDecSyncpointValue>(input);
            params.value = channel->syncpoint;
            WriteFixed(output, params);
            return NvResult::Success;
        }
        case kNvhostNvDecCommonCmdGetWaitbase: {
            // nvhost_nvdec_common::GetWaitbase() answers 0 unconditionally (…:137-141).
            auto params = ReadFixed<NvDecSyncpointValue>(input);
            params.value = 0;
            WriteFixed(output, params);
            return NvResult::Success;
        }
        case kNvhostNvDecCommonCmdSetSubmitTimeout:
            if (!is_vic) {
                // (STUBBED) in-process as well: it logs and answers Success without storing the
                // timeout (nvhost_nvdec_common.cpp:166-169).
                const u32 timeout = ReadFixed<NvDecSubmitTimeout>(input);
                WriteFixed(output, timeout);
                return NvResult::Success;
            }
            break;
        case kNvhostNvDecCommonCmdMapBuffer:
            return NvDecMapBuffer(input, output);
        case kNvhostNvDecCommonCmdUnmapBuffer:
            return NvDecUnmapBuffer(input, output);
        case kNvhostNvDecCommonCmdGetClkRate:
            if (!is_vic) {
                // (STUBBED) fixed clock, module 0 (nvhost_nvdec_common.cpp:171-176). The input is
                // not echoed: the device overwrites both fields.
                NvDecClkRate params{};
                params.clk_rate = kNvDecClockRate;
                params.module_id = 0;
                WriteFixed(output, params);
                return NvResult::Success;
            }
            break;
        default:
            break;
        }
    }

    (void)UnsupportedCommand(static_cast<u32>(kind), command.raw,
                             is_vic ? "nvhost-vic does not implement this ioctl"
                                    : "nvhost-nvdec does not implement this ioctl",
                             NvResult::NotImplemented);
    return NvResult::NotImplemented;
}

NvResult NvdrvServer::NvDecSubmit(Host1xChannel& channel, u32 command_raw,
                                  std::span<const u8> input, std::span<u8> output) {
    using namespace GfxIpc::Nvdrv;
    // Qualified: the member function this body belongs to is called NvDecSubmit too, so an
    // unqualified use would resolve to the enclosing class scope and find the overload set.
    using SubmitParams = GfxIpc::Nvdrv::NvDecSubmitParams;

    constexpr std::size_t kFixedSize = sizeof(SubmitParams);
    const auto params = ReadFixed<SubmitParams>(input);

    // WrapFixedVariable() echoes the fixed block and then every variable slice into the output
    // buffer once the handler returns (ioctl_serialization.h:78-89). In-process that buffer *is*
    // the input buffer, so every byte the handler does not touch survives; reproducing that means
    // starting from a full copy of the request and patching only the fence thresholds below.
    const std::size_t echoed = (std::min)(output.size(), input.size());
    if (echoed != 0) {
        std::memcpy(output.data(), input.data(), echoed);
    }
    WriteFixed(output, params);

    // The four counts are guest-declared and, in-process, size the parameter vectors directly
    // (nvhost_nvdec_common.cpp:88-92). Bound them by what the request carries before allocating.
    const std::size_t available = input.size() > kFixedSize ? input.size() - kFixedSize : 0;
    const u64 needed = static_cast<u64>(params.cmd_buffer_count) * sizeof(NvDecCommandBuffer) +
                       static_cast<u64>(params.relocation_count) * sizeof(NvDecReloc) +
                       static_cast<u64>(params.relocation_count) * sizeof(u32) +
                       static_cast<u64>(params.syncpoint_count) * sizeof(NvDecSyncptIncr) +
                       static_cast<u64>(params.fence_count) * sizeof(u32);
    if (needed > available) {
        const u64 key = kFirstSubmitMalformed |
                        (static_cast<u64>(static_cast<u32>(channel.kind)) << 32) | command_raw;
        if (FirstTime(key)) {
            LOG_ERROR(Service_NVDRV,
                      "(remote) nvdec Submit: the request declares {} cmd buffers / {} relocations "
                      "/ {} syncpoints / {} fences ({} bytes) but carries {} bytes",
                      params.cmd_buffer_count, params.relocation_count, params.syncpoint_count,
                      params.fence_count, needed, available);
        }
        return NvResult::BadValue;
    }

    // The five vectors, in the order nvhost_nvdec_common.cpp:96-100 slices them. SliceVectors()
    // yields a zero-filled vector when the payload cannot fill it and leaves the offset alone;
    // `needed <= available` above guarantees that cannot happen here.
    std::vector<NvDecCommandBuffer> command_buffers(params.cmd_buffer_count);
    std::vector<NvDecReloc> relocs(params.relocation_count);
    std::vector<u32> reloc_shifts(params.relocation_count);
    std::vector<NvDecSyncptIncr> syncpt_increments(params.syncpoint_count);
    std::vector<u32> fence_thresholds(params.fence_count);

    std::size_t offset = kFixedSize;
    const auto slice = [&input, &offset](auto& destination) {
        if (destination.empty()) {
            return;
        }
        const std::size_t bytes = destination.size() * sizeof(destination[0]);
        if (input.size() < offset + bytes) {
            return;
        }
        std::memcpy(destination.data(), input.data() + offset, bytes);
        offset += bytes;
    };
    slice(command_buffers);
    slice(relocs);
    slice(reloc_shifts);
    slice(syncpt_increments);
    slice(fence_thresholds);

    // Every increment bumps a syncpoint *before* the command lists run, and the resulting maxima
    // are what the guest fences against (nvhost_nvdec_common.cpp:104-108). The counters are this
    // server's existing shadow pool - the same one nvhost-gpu submissions advance - so no second
    // counter is introduced (docs/d10-nvdec-bridge.md §5).
    for (std::size_t i = 0; i < syncpt_increments.size(); i++) {
        const NvDecSyncptIncr& increment = syncpt_increments[i];
        if (!syncpoints_.IsReserved(increment.id)) {
            // NvCore::SyncpointManager::IncrementSyncpointMaxExt() asserts and answers 0 for a
            // syncpoint nobody reserved (core/syncpoint_manager.cpp:87-96). Keep the value, name
            // the request once.
            if (FirstTime(kFirstSyncpointUnallocated | increment.id)) {
                LOG_WARNING(Service_NVDRV,
                            "(remote) nvdec Submit: increment of unallocated syncpoint {} by {}; "
                            "answering 0 like the in-process manager",
                            increment.id, increment.increments);
            }
            fence_thresholds[i] = 0;
            continue;
        }
        fence_thresholds[i] = syncpoints_.Increment(increment.id, increment.increments);
    }

    // Read every command list out of the shared backing before queueing anything, so a malformed
    // entry cannot leave the channel with half a submission. (The in-process Submit() pushes
    // inside its loop; the difference is only observable on an error path.)
    std::vector<std::vector<u32>> lists;
    lists.reserve(command_buffers.size());
    for (const NvDecCommandBuffer& cmd_buffer : command_buffers) {
        const u32 handle_id = static_cast<u32>(cmd_buffer.memory_id);
        const auto it = nvmap_handles_.find(handle_id);
        if (it == nvmap_handles_.end() || !it->second.allocated) {
            // ASSERT_OR_EXECUTE(object, return NvResult::InvalidState;) in
            // nvhost_nvdec_common.cpp:111-112.
            LOG_ERROR(Service_NVDRV,
                      "(remote) nvdec Submit: command buffer names nvmap handle {:#X}, which this "
                      "process does not have",
                      handle_id);
            return NvResult::InvalidState;
        }
        if (cmd_buffer.word_count < 0) {
            LOG_ERROR(Service_NVDRV,
                      "(remote) nvdec Submit: negative word count {} for nvmap handle {:#X}",
                      cmd_buffer.word_count, handle_id);
            return NvResult::InvalidState;
        }
        const u32 word_count = static_cast<u32>(cmd_buffer.word_count);
        if (word_count > kMaxNvDecCommandWords) {
            LOG_ERROR(Service_NVDRV,
                      "(remote) nvdec Submit: refusing a {} word command list (limit {}) for nvmap "
                      "handle {:#X}",
                      word_count, kMaxNvDecCommandWords, handle_id);
            return NvResult::InvalidSize;
        }

        std::vector<u32> list(word_count);
        std::vector<u8> raw(static_cast<std::size_t>(word_count) * sizeof(u32));
        if (!raw.empty() && !ReadNvmapRange(it->second, cmd_buffer.offset, raw)) {
            LOG_ERROR(Service_NVDRV,
                      "(remote) nvdec Submit: command list {:#X}+{:#X} ({} words) is not inside "
                      "the pages this process translated for that handle",
                      handle_id, cmd_buffer.offset, word_count);
            return NvResult::InvalidAddress;
        }
        if (!raw.empty()) {
            std::memcpy(list.data(), raw.data(), raw.size());
        }
        lists.push_back(std::move(list));
    }

    // Hand the lists to the channel's worker, in submission order. An empty list is legal and
    // executes nothing.
    for (auto& list : lists) {
        if (list.empty()) {
            continue;
        }
        {
            std::scoped_lock lk{channel.mutex};
            if (channel.stopping) {
                break;
            }
            channel.pending.push_back(std::move(list));
        }
        channel.cv.notify_one();
    }

    // Some games expect the vectors to be written back (nvhost_nvdec_common.cpp:120-126). Only the
    // fence thresholds changed, and the wire is little-endian like the build (frame.h refuses
    // anything else), so the host vector can be copied straight over the echoed bytes.
    const std::size_t fence_offset =
        kFixedSize + command_buffers.size() * sizeof(NvDecCommandBuffer) +
        relocs.size() * sizeof(NvDecReloc) + reloc_shifts.size() * sizeof(u32) +
        syncpt_increments.size() * sizeof(NvDecSyncptIncr);
    const std::size_t fence_bytes = fence_thresholds.size() * sizeof(u32);
    if (fence_bytes != 0 && fence_offset + fence_bytes <= output.size()) {
        std::memcpy(output.data() + fence_offset, fence_thresholds.data(), fence_bytes);
    } else if (fence_bytes != 0) {
        // WriteVectors() writes nothing when the output span is too small, and the wrapper does not
        // fail the ioctl for it either.
        LOG_WARNING(Service_NVDRV,
                    "(remote) nvdec Submit: {} bytes of fence thresholds do not fit the {}-byte "
                    "output buffer at offset {:#X}",
                    fence_bytes, output.size(), fence_offset);
    }

    return NvResult::Success;
}

NvResult NvdrvServer::NvDecMapBuffer(std::span<const u8> input, std::span<u8> output) {
    using namespace GfxIpc::Nvdrv;
    // See NvDecSubmit(): the enclosing class has a member function of the same name.
    using MapParams = GfxIpc::Nvdrv::NvDecMapBufferParams;

    constexpr std::size_t kFixedSize = sizeof(MapParams);
    const auto params = ReadFixed<MapParams>(input);

    const std::size_t echoed = (std::min)(output.size(), input.size());
    if (echoed != 0) {
        std::memcpy(output.data(), input.data(), echoed);
    }
    WriteFixed(output, params);

    // WrapGeneric() hands the handler exactly the entries the payload can hold, and the handler
    // clamps its own count to that span (nvhost_nvdec_common.cpp:143-152). Nothing is validated
    // here on purpose: a handle that cannot be pinned still answers Success with address 0.
    const std::size_t available = input.size() > kFixedSize ? input.size() - kFixedSize : 0;
    const std::size_t count = (std::min)(static_cast<std::size_t>(params.num_entries),
                                        available / sizeof(NvDecMapBufferEntry));
    for (std::size_t i = 0; i < count; i++) {
        const std::size_t entry_offset = kFixedSize + i * sizeof(NvDecMapBufferEntry);
        NvDecMapBufferEntry entry{};
        std::memcpy(&entry, input.data() + entry_offset, sizeof(entry));

        const DAddr address = PinNvmapHandleLowArea(entry.map_handle);
        entry.map_address = static_cast<u32>(address);
        if (address == 0 && FirstTime(kFirstPinFailure | entry.map_handle)) {
            LOG_WARNING(Service_NVDRV,
                        "(remote) nvdec MapBuffer: nvmap handle {:#X} could not be mapped into the "
                        "low area; reporting address 0 like the in-process device",
                        entry.map_handle);
        }

        if (entry_offset + sizeof(entry) <= output.size()) {
            std::memcpy(output.data() + entry_offset, &entry, sizeof(entry));
        }
    }

    return NvResult::Success;
}

NvResult NvdrvServer::NvDecUnmapBuffer(std::span<const u8> input, std::span<u8> output) {
    using namespace GfxIpc::Nvdrv;
    // See NvDecSubmit(): the enclosing class has a member function of the same name.
    using MapParams = GfxIpc::Nvdrv::NvDecMapBufferParams;

    constexpr std::size_t kFixedSize = sizeof(MapParams);
    const auto params = ReadFixed<MapParams>(input);

    const std::size_t echoed = (std::min)(output.size(), input.size());
    if (echoed != 0) {
        std::memcpy(output.data(), input.data(), echoed);
    }

    const std::size_t available = input.size() > kFixedSize ? input.size() - kFixedSize : 0;
    const std::size_t count = (std::min)(static_cast<std::size_t>(params.num_entries),
                                        available / sizeof(NvDecMapBufferEntry));
    for (std::size_t i = 0; i < count; i++) {
        const std::size_t entry_offset = kFixedSize + i * sizeof(NvDecMapBufferEntry);
        NvDecMapBufferEntry entry{};
        std::memcpy(&entry, input.data() + entry_offset, sizeof(entry));

        UnpinNvmapHandleLowArea(entry.map_handle);

        // The device zeroes every entry and then the fixed block (nvhost_nvdec_common.cpp:157-162).
        entry = {};
        if (entry_offset + sizeof(entry) <= output.size()) {
            std::memcpy(output.data() + entry_offset, &entry, sizeof(entry));
        }
    }
    const MapParams empty{};
    WriteFixed(output, empty);

    return NvResult::Success;
}

NvdrvServer::Host1xChannel* NvdrvServer::Host1xChannelFor(u32 token,
                                                          GfxIpc::Nvdrv::DeviceKind kind) {
    DeviceState& state = StateFor(token);
    if (!state.host1x) {
        state.host1x = std::make_unique<Host1xChannel>();
        state.host1x->kind = kind;
    }
    Host1xChannel& channel = *state.host1x;
    if (channel.started) {
        return &channel;
    }

    // RC1: the channel lives on the GPU's Host1x. Answering NotInitialized to a guest that opened
    // the device before CreateGPU() finished is the error that ends in PC=0, so wait for the
    // publish first, exactly like the B3/B4 handlers.
    VideoCore::GpuBackend* const gpu = WaitForGpu();
    if (gpu == nullptr) {
        LOG_ERROR(Frontend,
                  "suyu_gfx: (remote) nvhost-{} channel: no GPU even after the publish wait",
                  DeviceKindName(kind));
        return nullptr;
    }

    // nvhost_nvdec_common's constructor takes the first free syncpoint of the shared
    // NvCore::SyncpointManager (nvhost_nvdec_common.cpp:64-70); `syncpts_accumulated` starts out
    // empty, so that is AllocateSyncpoint(false) in every run. The shadow pool is that manager's
    // counterpart here, and it reserves the same ids (nvdrv_server.cpp SyncpointPool()).
    if (channel.syncpoint == 0) {
        channel.syncpoint = syncpoints_.Allocate();
        if (channel.syncpoint == 0) {
            LOG_ERROR(Frontend,
                      "suyu_gfx: (remote) nvhost-{} channel: the {}-entry syncpoint pool is full",
                      DeviceKindName(kind), Service::Nvidia::MaxSyncPoints);
            return nullptr;
        }
    }

    const s32 host1x_fd = AllocateHost1xFd();
    if (host1x_fd < 0) {
        LOG_ERROR(Frontend, "suyu_gfx: (remote) nvhost-{} channel: no free Host1x device slot",
                  DeviceKindName(kind));
        return nullptr;
    }
    channel.host1x_fd = host1x_fd;
    channel.type = kind == GfxIpc::Nvdrv::DeviceKind::Vic ? Tegra::Host1x::ChannelType::VIC
                                                          : Tegra::Host1x::ChannelType::NvDec;
    gpu->Host1x().StartDevice(host1x_fd, channel.type, channel.syncpoint);

    try {
        channel.worker = std::thread{[this, &channel] { Host1xWorkerMain(channel); }};
    } catch (const std::exception& exception) {
        // Without a worker the channel would accept submissions it can never execute, and the
        // guest would wait for decode fences that nothing produces. Fail the ioctl instead.
        LOG_ERROR(Frontend,
                  "suyu_gfx: (remote) nvhost-{} channel: could not start the command worker: {}",
                  DeviceKindName(kind), exception.what());
        gpu->Host1x().StopDevice(host1x_fd, channel.type);
        FreeHost1xFd(host1x_fd);
        channel.host1x_fd = -1;
        return nullptr;
    }
    channel.started = true;

    LOG_INFO(Frontend,
             "suyu_gfx: (remote) nvhost-{} channel: host1x fd={} type={} syncpoint={}",
             DeviceKindName(kind), host1x_fd, static_cast<u32>(channel.type), channel.syncpoint);
    return &channel;
}

s32 NvdrvServer::AllocateHost1xFd() {
    if (next_host1x_fd_ >= kMaxHost1xDevices) {
        return -1;
    }
    return next_host1x_fd_++;
}

void NvdrvServer::FreeHost1xFd(s32 fd) {
    // There is no free list: without a Close wire method a slot is normally never returned, and
    // only the most recent one can be handed back safely.
    if (fd >= 0 && fd == next_host1x_fd_ - 1) {
        next_host1x_fd_--;
    }
}

void NvdrvServer::Host1xWorkerMain(Host1xChannel& channel) {
    // Mirrors Tegra::CDmaPusher's thread (video_core/cdma_pusher.cpp:27-96). The parser state lives
    // in the channel, so it persists across submissions exactly as it persists across a
    // CDmaPusher's PushEntries() calls.
    for (;;) {
        std::vector<u32> words;
        {
            std::unique_lock lk{channel.mutex};
            channel.cv.wait(lk,
                            [&channel] { return channel.stopping || !channel.pending.empty(); });
            if (channel.pending.empty()) {
                if (channel.stopping) {
                    return;
                }
                continue;
            }
            words = std::move(channel.pending.front());
            channel.pending.pop_front();
        }

        for (std::size_t i = 0; i < words.size(); i++) {
            {
                std::scoped_lock lk{channel.mutex};
                if (channel.stopping) {
                    return;
                }
            }

            Tegra::ChCommandHeader value{};
            value.raw = words[i];

            if (channel.mask != 0) {
                const auto bit = static_cast<u32>(std::countr_zero(channel.mask));
                channel.mask &= ~(1U << bit);
                ExecuteHost1xCommand(channel, channel.method_offset + bit, value.raw);
                continue;
            }
            if (channel.count != 0) {
                --channel.count;
                ExecuteHost1xCommand(channel, channel.method_offset, value.raw);
                if (channel.incrementing) {
                    ++channel.method_offset;
                }
                continue;
            }

            const Tegra::ChSubmissionMode mode = value.submission_mode.Value();
            switch (mode) {
            case Tegra::ChSubmissionMode::SetClass:
                channel.mask = value.value & 0x3f;
                channel.method_offset = value.method_offset;
                channel.current_class = Tegra::ChClassId((value.value >> 6) & 0x3ff);
                break;
            case Tegra::ChSubmissionMode::Incrementing:
            case Tegra::ChSubmissionMode::NonIncrementing:
                channel.count = value.value;
                channel.method_offset = value.method_offset;
                channel.incrementing = mode == Tegra::ChSubmissionMode::Incrementing;
                break;
            case Tegra::ChSubmissionMode::Mask:
                channel.mask = value.value;
                channel.method_offset = value.method_offset;
                break;
            case Tegra::ChSubmissionMode::Immediate:
                channel.method_offset = value.method_offset;
                ExecuteHost1xCommand(channel, channel.method_offset, value.value & 0xfff);
                break;
            default:
                if (!channel.bad_mode_reported) {
                    channel.bad_mode_reported = true;
                    LOG_WARNING(Frontend,
                                "suyu_gfx: (remote) nvhost video channel: submission mode {} at "
                                "word {} of {} is not implemented; the rest of the word is "
                                "skipped, like the in-process pusher",
                                static_cast<u32>(mode), i, words.size());
                }
                break;
            }
        }
    }
}

void NvdrvServer::ExecuteHost1xCommand(Host1xChannel& channel, u32 method, u32 argument) {
    VideoCore::GpuBackend* const gpu = Gpu();
    if (gpu == nullptr) {
        return;
    }
    Tegra::Host1x::Host1x& host1x = gpu->Host1x();

    // CDmaPusher::ExecuteCommand() (video_core/cdma_pusher.cpp:101-127): class 0x1 is the host1x
    // control processor, every other class belongs to the device the channel was started for.
    if (channel.current_class == Tegra::ChClassId::Control) {
        channel.control.ProcessMethod(host1x, Tegra::Host1x::Control::Method(method), argument);
        return;
    }

    // The method offset is a 12-bit field and the in-process pusher stores it unguarded
    // (cdma_pusher.cpp:108), which is an out-of-bounds write above 0x1F. Only the two host1x
    // methods below are ever read back, so the bound changes nothing a valid stream relies on.
    if (method < Tegra::ThiRegisters::NUM_REGS) {
        channel.thi_regs.reg_array[method] = argument;
    }

    switch (static_cast<Tegra::ThiMethod>(method)) {
    case Tegra::ThiMethod::IncSyncpt: {
        // This is what actually advances the guest-visible syncpoint counter: Submit() only
        // advances the shadow maximum above (nvhost_nvdec_common.cpp:104-108 vs
        // cdma_pusher.cpp:110-117).
        const u32 syncpoint_id = argument & 0xFF;
        auto& syncpoints = host1x.GetSyncpointManager();
        syncpoints.IncrementGuest(syncpoint_id);
        syncpoints.IncrementHost(syncpoint_id);
        break;
    }
    case Tegra::ThiMethod::SetMethod1: {
        const u32 device_method = channel.thi_regs.method_0;
        const s32 host1x_fd = channel.host1x_fd;
        if (host1x_fd < 0 || static_cast<std::size_t>(host1x_fd) >= host1x.devices.size()) {
            return;
        }
        if (auto* const nvdec = std::get_if<Tegra::Host1x::Nvdec>(&host1x.devices[host1x_fd])) {
            nvdec->ProcessMethod(device_method, argument);
        } else if (auto* const vic =
                       std::get_if<Tegra::Host1x::Vic>(&host1x.devices[host1x_fd])) {
            vic->ProcessMethod(device_method, argument);
        }
        break;
    }
    default:
        break;
    }
}

bool NvdrvServer::ReadNvmapRange(const NvmapHandle& handle, u64 offset,
                                 std::span<u8> destination) const {
    if (backing_base_ == nullptr || handle.physical_pages.empty()) {
        return false;
    }

    std::size_t written = 0;
    u64 cursor = offset;
    while (written < destination.size()) {
        const u64 page_index = cursor >> kPageBits;
        const std::size_t page_offset = static_cast<std::size_t>(cursor & (kPageSize - 1));
        if (page_index >= handle.physical_pages.size()) {
            return false;
        }
        const std::size_t chunk =
            (std::min)(destination.size() - written, static_cast<std::size_t>(kPageSize) -
                                                       page_offset);
        const u64 source =
            (static_cast<u64>(handle.physical_pages[page_index]) << kPageBits) + page_offset;
        if (source + chunk > backing_size_) {
            LOG_ERROR(Frontend,
                      "suyu_gfx: translated physical range [{:#X},{:#X}) is outside the {} byte "
                      "backing",
                      source, source + chunk, backing_size_);
            return false;
        }
        std::memcpy(destination.data() + written, backing_base_ + source, chunk);
        written += chunk;
        cursor += chunk;
    }
    return true;
}

DAddr NvdrvServer::PinNvmapHandleLowArea(u32 handle_id) {
    const auto it = nvmap_handles_.find(handle_id);
    if (it == nvmap_handles_.end() || !it->second.allocated) {
        return 0;
    }
    NvmapHandle& handle = it->second;

    // Already mapped for a video channel: the SMMU address cannot change while the window is
    // pinned, and PinNvmapHandle() below only bumps the reference, so the low-area window still
    // points at it. This is NvMap::PinHandle()'s map_low_area lambda, which maps only when
    // `pin_virt_address == 0` (core/nvmap.cpp:170-176).
    if (handle.pin_virt_address != 0) {
        handle.low_area_pins++;
        return static_cast<DAddr>(handle.pin_virt_address);
    }

    // Mirrors NvMap::PinHandle(handle, low_area_pin = true) (core/nvmap.cpp:163-239): the SMMU
    // mapping is the one the B3 path already builds, and the extra step is a mapping in Host1x's
    // *low* GMMU. Its 32-bit GPUVAddr is what MapBuffer hands to the guest, and what the decoders
    // resolve their register offsets through (codecs/h264.cpp:54, host1x/vic.cpp:115).
    //
    // The window keeps the SMMU reference taken here until ReleaseLowAreaMapping() runs at
    // handle-free time: NvCore::NvMap::UnpinHandle() only decrements `pins` and parks the handle on
    // an unmap queue (core/nvmap.cpp:242-258), so the mapping has to outlive every UnmapBuffer().
    const DAddr d_address = PinNvmapHandle(handle_id);
    if (d_address == 0) {
        return 0;
    }

    VideoCore::GpuBackend* const gpu = Gpu();
    if (gpu == nullptr) {
        UnpinNvmapHandle(handle_id);
        return 0;
    }
    Tegra::Host1x::Host1x& host1x = gpu->Host1x();

    const u64 map_size = handle.aligned_size != 0 ? handle.aligned_size : handle.size;
    const u32 address = host1x.Allocator().Allocate(static_cast<u32>(map_size));
    if (address == 0) {
        UnpinNvmapHandle(handle_id);
        LOG_ERROR(Service_NVDRV,
                  "(remote) nvmap pin(low area): Host1x' low address space is full ({} bytes "
                  "needed for handle {:#X})",
                  map_size, handle_id);
        return 0;
    }
    host1x.gmmu_manager.Map(address, d_address, map_size);
    handle.pin_virt_address = address;
    handle.low_area_pins = 1;

    LOG_DEBUG(Service_NVDRV,
              "(remote) nvmap pin(low area): handle={:#X} -> GPUVAddr={:#X} (DAddr={:#X}, {} "
              "bytes)",
              handle_id, address, d_address, map_size);
    return static_cast<DAddr>(address);
}

void NvdrvServer::UnpinNvmapHandleLowArea(u32 handle_id) {
    const auto it = nvmap_handles_.find(handle_id);
    if (it == nvmap_handles_.end()) {
        // NvMap::UnpinHandle() ignores an unknown handle as well.
        return;
    }
    NvmapHandle& handle = it->second;

    // Deliberately does *not* tear the window down. NvCore::NvMap::UnpinHandle() only decrements
    // the pin count and parks the handle on the unmap queue; the mapping survives until the handle
    // is freed or the SMMU recycles it (core/nvmap.cpp:242-258, :211-223). That deferral is load
    // bearing here: the command-list worker runs asynchronously, so the guest can issue
    // UnmapBuffer() while its own list is still executing. An eager unmap pulls the low-area window
    // out from under Vic::Execute() / the Nvdec decoder, which then writes through an unmapped
    // GPUVAddr (observed as an access violation on a near-zero address).
    if (handle.low_area_pins > 0) {
        handle.low_area_pins--;
    }
}

void NvdrvServer::ReleaseLowAreaMapping(u32 handle_id) {
    const auto it = nvmap_handles_.find(handle_id);
    if (it == nvmap_handles_.end()) {
        return;
    }
    NvmapHandle& handle = it->second;
    const u32 address = handle.pin_virt_address;
    if (address == 0) {
        return;
    }

    if (VideoCore::GpuBackend* const gpu = Gpu(); gpu != nullptr) {
        Tegra::Host1x::Host1x& host1x = gpu->Host1x();
        const u64 map_size = handle.aligned_size != 0 ? handle.aligned_size : handle.size;
        host1x.gmmu_manager.Unmap(static_cast<GPUVAddr>(address), map_size);
        host1x.Allocator().Free(address, static_cast<u32>(map_size));
    }

    LOG_DEBUG(Service_NVDRV,
              "(remote) nvmap release(low area): handle={:#X} GPUVAddr={:#X} ({} MapBuffer "
              "references left over)",
              handle_id, address, handle.low_area_pins);

    handle.pin_virt_address = 0;
    handle.low_area_pins = 0;
    // Give back the SMMU reference PinNvmapHandleLowArea() took when it created the window.
    UnpinNvmapHandle(handle_id);
}

// ---------------------------------------------------------------------------------------------
// Transport
// ---------------------------------------------------------------------------------------------

bool NvdrvServer::SendFrame(s32 method, std::span<const u8> payload) {
    std::scoped_lock lk{send_mutex_};
    return channel_.Send(GfxIpc::MakeFrameHeader(method, payload.size()), payload);
}

bool NvdrvServer::SendResponse(s32 method, NvResult result, std::span<const u8> output,
                               std::span<const u8> inline_output) {
    const std::size_t total = output.size() + inline_output.size();
    if (!GfxIpc::IsValidFrameSize(GfxIpc::Nvdrv::kIoctlResponseHeaderSize + total)) {
        LOG_ERROR(Frontend, "suyu_gfx: ioctl response of {} bytes exceeds the frame limit", total);
        return false;
    }

    std::vector<u8> payload(GfxIpc::Nvdrv::kIoctlResponseHeaderSize + total);
    const std::span<u8> destination{payload};
    const bool stored = GfxIpc::StoreLE<u32>(destination.subspan(0, sizeof(u32)),
                                             static_cast<u32>(result));
    const bool size_stored = GfxIpc::StoreLE<u32>(destination.subspan(4, sizeof(u32)),
                                                  static_cast<u32>(total));
    if (!stored || !size_stored) {
        // Unreachable: the payload is sized from the same constants.
        LOG_ERROR(Frontend, "suyu_gfx: failed to serialize an ioctl response");
        return false;
    }

    if (!output.empty()) {
        std::memcpy(payload.data() + GfxIpc::Nvdrv::kIoctlResponseHeaderSize, output.data(),
                    output.size());
    }
    if (!inline_output.empty()) {
        std::memcpy(payload.data() + GfxIpc::Nvdrv::kIoctlResponseHeaderSize + output.size(),
                    inline_output.data(), inline_output.size());
    }

    if (!SendFrame(method, std::span<const u8>{payload})) {
        LOG_ERROR(Frontend, "suyu_gfx: failed to send an ioctl response");
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------------------------
// Diagnostics
// ---------------------------------------------------------------------------------------------

bool NvdrvServer::FirstTime(u64 key) {
    return reported_unsupported_.try_emplace(key, true).second;
}

NvResult NvdrvServer::UnsupportedCommand(u32 token_kind, u32 command_raw, const char* reason,
                                         NvResult failure) {
    const u64 key = (static_cast<u64>(token_kind) << 32) | command_raw;
    if (FirstTime(key)) {
        LOG_ERROR(Service_NVDRV,
                  "suyu_gfx: (remote) ioctl {:#010X} on device kind {} cannot run in this "
                  "process: {}",
                  command_raw, token_kind, reason);
    }
    return failure;
}

} // namespace SuyuGfx
