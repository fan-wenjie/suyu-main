// SPDX-FileCopyrightText: Copyright 2026 suyu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <chrono>
#include <cstring>
#include <span>
#include <thread>
#include <utility>

#include "common/assert.h"
#include "common/hex_util.h"
#include "common/logging.h"
#include "gfx_ipc/channel.h"
#include "gfx_ipc/frame.h"
#include "gfx_ipc/serialize.h"
#include "video_core/gpu_backend_remote.h"
// BindRenderer() takes a std::unique_ptr<VideoCore::RendererBase> by value, so this translation
// unit has to know the complete type: the parameter is destroyed on the (unreachable) normal exit
// and on unwinding out of the method, which odr-uses ~unique_ptr even though the body only aborts.
#include "video_core/renderer_base.h"

namespace VideoCore {

namespace {

/// Two little-endian u32 counts precede the variable part of a Composite payload.
constexpr std::size_t kCompositeCountsSize = 2 * sizeof(u32);

/// Wire sizes come from gfx_ipc's codecs, never from sizeof(), so that in-memory padding cannot
/// make the two processes disagree about the layout.
constexpr std::size_t kLayerWireSize = GfxIpc::PodWireSize<Tegra::FramebufferConfig>;
constexpr std::size_t kFenceWireSize = GfxIpc::PodWireSize<Service::Nvidia::NvFence>;

} // Anonymous namespace

std::unique_ptr<RemoteGpuBackend> RemoteGpuBackend::Create(std::string channel_name,
                                                           const std::array<u8, 0x20>& build_id) {
    // Client half of the handshake. This blocks until the frontend's server side answers or the
    // transport gives up, so the caller must have spawned suyu_gfx before calling this.
    auto channel = GfxIpc::CreateChannel(channel_name, /*is_server=*/false);
    if (!channel) {
        LOG_ERROR(HW_GPU, "Remote GPU backend: no gfx process answered on channel '{}'",
                  channel_name);
        return nullptr;
    }

    return std::unique_ptr<RemoteGpuBackend>{
        new RemoteGpuBackend{std::move(channel), std::move(channel_name), build_id}};
}

RemoteGpuBackend::RemoteGpuBackend(std::unique_ptr<GfxIpc::Channel> channel_,
                                   std::string channel_name_,
                                   const std::array<u8, 0x20>& build_id_)
    : channel{std::move(channel_)}, channel_name{std::move(channel_name_)}, build_id{build_id_} {
    // P4 only logs the build id (P5 keys the frontend's shader cache on it), so the first eight
    // bytes are enough to tell two titles apart in a log.
    const std::span<const u8> id_prefix{build_id.data(), 8};
    bool id_is_zero = true;
    for (const u8 byte : id_prefix) {
        id_is_zero = id_is_zero && byte == 0;
    }
    LOG_INFO(HW_GPU, "Remote GPU backend attached to channel '{}' (build id {}{})", channel_name,
             Common::HexToString(id_prefix), id_is_zero ? ", all zero" : "");

    // nvdrv asks From() during Module construction. There is exactly one live proxy in a process;
    // a second one would mean the gfx process was replaced without tearing the first one down.
    const RemoteGpuBackend* const previous = active_instance.exchange(this, std::memory_order_acq_rel);
    if (previous != nullptr && previous != this) {
        LOG_WARNING(HW_GPU, "Remote GPU backend: replacing a previous proxy instance");
    }

    StartEventPump();
}

RemoteGpuBackend::~RemoteGpuBackend() {
    // The pump owns a reference to the transport, so it has to be joined before the channel (and
    // the pipe it wraps) is dropped. It only polls for a couple of milliseconds at a time.
    StopEventPump();

    // Both halves of the teardown happen here, in this order: the shutdown frame lets the frontend
    // leave gracefully, then dropping the transport is what makes its Receive() return false.
    std::scoped_lock lk{channel_mutex};
    SendShutdownLocked();
    channel.reset();

    const RemoteGpuBackend* expected = this;
    active_instance.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
}

void RemoteGpuBackend::StartEventPump() {
    std::shared_ptr<GfxIpc::Channel> pump = channel;
    if (!pump) {
        return;
    }
    event_pump_stop.store(false, std::memory_order_relaxed);
    event_pump = std::thread{[this, pump = std::move(pump)]() mutable {
        EventPumpMain(std::move(pump));
    }};
}

void RemoteGpuBackend::StopEventPump() {
    event_pump_stop.store(true, std::memory_order_release);
    if (event_pump.joinable()) {
        event_pump.join();
    }
}

void RemoteGpuBackend::DispatchEventSignalFrame(std::span<const u8> payload) {
    if (payload.size() != GfxIpc::Nvdrv::kEventSignalPayloadSize) {
        static std::atomic_bool reported{false};
        if (!reported.exchange(true, std::memory_order_relaxed)) {
            LOG_ERROR(HW_GPU,
                      "Remote GPU backend: malformed event signal ({} bytes, expected {})",
                      payload.size(), GfxIpc::Nvdrv::kEventSignalPayloadSize);
        }
        return;
    }
    GfxIpc::Nvdrv::DispatchEventSignal(GfxIpc::Nvdrv::LoadU32LE(payload));
}

void RemoteGpuBackend::EventPumpMain(std::shared_ptr<GfxIpc::Channel> pump_channel) {
    while (!event_pump_stop.load(std::memory_order_acquire)) {
        // Never wait for readability while holding channel_mutex: an exchange would be stalled
        // for the whole timeout. This only blocks when the stream is idle.
        if (!pump_channel->WaitReadable(std::chrono::milliseconds(2))) {
            // A channel that cannot poll returns immediately; keep the loop from spinning.
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }

        std::unique_lock lk{channel_mutex, std::try_to_lock};
        if (!lk.owns_lock()) {
            // An ioctl exchange or a capture owns the stream; it will consume this frame.
            continue;
        }
        if (!channel) {
            break;
        }

        GfxIpc::FrameHeader header{};
        std::vector<u8> payload;
        const bool received = pump_channel->Receive(header, payload);
        if (!received) {
            LOG_ERROR(HW_GPU,
                      "Remote GPU backend: the event pump lost the channel (method {})",
                      header.method);
            channel.reset();
            break;
        }

        if (header.method == GfxIpc::Nvdrv::kMethodEventSignal) {
            DispatchEventSignalFrame(std::span<const u8>{payload});
            continue;
        }

        // A response with no outstanding request (possible only after an exchange gave up) or a
        // frame the protocol does not expect out of band. It has already been consumed, so the
        // stream stays in sync; the caller that gave up has already reported its own failure.
        static std::atomic_bool reported{false};
        if (!reported.exchange(true, std::memory_order_relaxed)) {
            LOG_WARNING(HW_GPU,
                        "Remote GPU backend: dropping an out-of-band frame with method {}",
                        header.method);
        }
    }
}

void RemoteGpuBackend::Unsupported(const char* method) const {
    // One warning for the whole process: none of these methods is reachable in a correct P4 run,
    // so the log exists to name the first stray caller, not to trace it. Several of them sit on
    // per-command paths, so the repeated case must stay a single relaxed load.
    static std::atomic_bool reported{false};
    if (reported.load(std::memory_order_relaxed) ||
        reported.exchange(true, std::memory_order_relaxed)) {
        return;
    }
    LOG_WARNING(HW_GPU,
                "Remote GPU backend: {}() is local-only and was called; only Composite, "
                "GetAppletCaptureBuffer, GetTicks, Shutdown and the nvdrv ioctl transport cross "
                "the channel",
                method);
}

void RemoteGpuBackend::SendShutdownLocked() {
    if (shutdown_sent) {
        return;
    }
    shutdown_sent = true;
    if (!channel) {
        return;
    }
    if (!channel->Send(GfxIpc::MakeFrameHeader(kRemoteGpuMethodShutdown, 0),
                       std::span<const u8>{})) {
        // The frontend is gone or the stream is desynchronised; either way there is nothing left
        // to tell it and the channel must not be reused.
        LOG_WARNING(HW_GPU, "Remote GPU backend: failed to send the shutdown frame");
        channel.reset();
    }
}

// -----------------------------------------------------------------------------------------------
// BackendBoundary::CrossProcess
// -----------------------------------------------------------------------------------------------

void RemoteGpuBackend::RequestComposite(std::vector<Tegra::FramebufferConfig>&& layers,
                                        std::vector<Service::Nvidia::NvFence>&& fences) {
    const std::size_t payload_size =
        kCompositeCountsSize + layers.size() * kLayerWireSize + fences.size() * kFenceWireSize;
    if (!GfxIpc::IsValidFrameSize(payload_size)) {
        LOG_ERROR(HW_GPU,
                  "Remote GPU backend: dropping a composite of {} bytes ({} layers, {} fences); "
                  "the channel limit is {} bytes",
                  payload_size, layers.size(), fences.size(), GfxIpc::kMaxFramePayloadSize);
        return;
    }

    std::vector<u8> payload(payload_size);
    const std::span<u8> dst{payload};

    bool ok = GfxIpc::StoreLE<u32>(dst.first(sizeof(u32)), static_cast<u32>(layers.size()));
    ok = GfxIpc::StoreLE<u32>(dst.subspan(sizeof(u32), sizeof(u32)),
                              static_cast<u32>(fences.size())) &&
         ok;

    std::size_t offset = kCompositeCountsSize;
    for (const auto& layer : layers) {
        ok = GfxIpc::WritePod(dst.subspan(offset, kLayerWireSize), layer) && ok;
        offset += kLayerWireSize;
    }
    for (const auto& fence : fences) {
        ok = GfxIpc::WritePod(dst.subspan(offset, kFenceWireSize), fence) && ok;
        offset += kFenceWireSize;
    }
    if (!ok) {
        // Unreachable: every write targets a span sized from the same constants used above.
        LOG_ERROR(HW_GPU, "Remote GPU backend: failed to serialize a composite request");
        return;
    }

    std::scoped_lock lk{channel_mutex};
    if (!channel) {
        // The transport was already dropped; the frame is lost by definition.
        return;
    }
    if (!channel->Send(GfxIpc::MakeFrameHeader(kRemoteGpuMethodComposite, payload_size),
                       std::span<const u8>{payload})) {
        LOG_ERROR(HW_GPU,
                  "Remote GPU backend: failed to send a composite request; dropping the channel");
        channel.reset();
        return;
    }

    // P4 has no response frame here: presentation is fire-and-forget, unlike the in-process
    // backend, which waits for the fences to be reached. P5 adds the acknowledgement that frame
    // pacing needs.
    tick_counter.fetch_add(1, std::memory_order_relaxed);
}

std::vector<u8> RemoteGpuBackend::GetAppletCaptureBuffer() {
    std::scoped_lock lk{channel_mutex};
    if (!channel) {
        return {};
    }

    if (!channel->Send(GfxIpc::MakeFrameHeader(kRemoteGpuMethodGetAppletCaptureBuffer, 0),
                       std::span<const u8>{})) {
        LOG_ERROR(HW_GPU,
                  "Remote GPU backend: failed to send an applet capture request; dropping the "
                  "channel");
        channel.reset();
        return {};
    }

    GfxIpc::FrameHeader header{};
    std::vector<u8> payload;
    for (std::size_t unexpected = 0;; ++unexpected) {
        if (!channel->Receive(header, payload)) {
            LOG_ERROR(HW_GPU,
                      "Remote GPU backend: the gfx process stopped answering while an applet "
                      "capture was pending");
            channel.reset();
            return {};
        }
        if (header.method == kRemoteGpuMethodGetAppletCaptureBuffer) {
            return payload;
        }
        if (header.method == GfxIpc::Nvdrv::kMethodEventSignal) {
            // An event signal may arrive while the capture is pending; it must not be dropped or
            // it would wake the guest only on some later exchange.
            DispatchEventSignalFrame(std::span<const u8>{payload});
            continue;
        }
        // Anything else is a frame this side did not ask for; skipping it keeps the request /
        // response ordering intact instead of handing the caller the wrong bytes. The cap keeps a
        // peer that answers with a different stream forever from spinning this thread.
        if (unexpected >= 8) {
            LOG_ERROR(HW_GPU,
                      "Remote GPU backend: giving up on the applet capture after {} unexpected "
                      "frames; dropping the channel",
                      unexpected);
            channel.reset();
            return {};
        }
        LOG_WARNING(HW_GPU,
                    "Remote GPU backend: ignoring a frame with method {} while waiting for the "
                    "applet capture",
                    header.method);
    }
}

u64 RemoteGpuBackend::GetTicks() const {
    // P5: read the frontend's GPU tick counter from the shared state block instead.
    return tick_counter.load(std::memory_order_relaxed);
}

// -----------------------------------------------------------------------------------------------
// P5 ioctl forwarding
// -----------------------------------------------------------------------------------------------

Service::Nvidia::NvResult RemoteGpuBackend::ExchangeIoctl(
    s32 method, u32 fd_token, Service::Nvidia::Ioctl command, std::span<const u8> input,
    std::span<const u8> inline_input, std::span<u8> output, std::span<u8> inline_output) {
    // The in-process ioctl trace is logged at Debug level, which an Info-level filter drops, so
    // this trace is the only record of which ioctls the guest issued and what came back for them.
    // Every line below uses LOG_INFO_UNTHROTTLED: a throttled trace goes silent exactly when the
    // guest starts looping, which is when it is needed most (docs/gpu-split-debug-log.md §9).
    const u32 group_value = static_cast<u32>(command.group);
    const char group_char = (group_value >= 0x20 && group_value < 0x7F)
                                ? static_cast<char>(group_value)
                                : '?';
    const u32 cmd_value = static_cast<u32>(command.cmd);

    const std::size_t header_size = GfxIpc::Nvdrv::IoctlRequestHeaderSize(method);
    if (header_size == 0) {
        LOG_ERROR(HW_GPU, "Remote GPU backend: invalid ioctl method {}", method);
        LOG_INFO_UNTHROTTLED(HW_GPU,
                 "ioctl-trace: method={} fd=0x{:X} raw=0x{:08X} group=0x{:02X}('{}') "
                 "cmd=0x{:02X} in={} out={} result=0x{:08X}",
                 method, fd_token, command.raw, group_value, group_char, cmd_value, input.size(),
                 output.size() + inline_output.size(),
                 static_cast<u32>(Service::Nvidia::NvResult::BadParameter));
        return Service::Nvidia::NvResult::BadParameter;
    }
    if (method != GfxIpc::Nvdrv::kMethodIoctl2 && !inline_input.empty()) {
        LOG_ERROR(HW_GPU, "Remote GPU backend: inline input on method {}", method);
        LOG_INFO_UNTHROTTLED(HW_GPU,
                 "ioctl-trace: method={} fd=0x{:X} raw=0x{:08X} group=0x{:02X}('{}') "
                 "cmd=0x{:02X} in={} out={} result=0x{:08X}",
                 method, fd_token, command.raw, group_value, group_char, cmd_value, input.size(),
                 output.size() + inline_output.size(),
                 static_cast<u32>(Service::Nvidia::NvResult::BadParameter));
        return Service::Nvidia::NvResult::BadParameter;
    }
    if (method != GfxIpc::Nvdrv::kMethodIoctl3 && !inline_output.empty()) {
        LOG_ERROR(HW_GPU, "Remote GPU backend: inline output on method {}", method);
        LOG_INFO_UNTHROTTLED(HW_GPU,
                 "ioctl-trace: method={} fd=0x{:X} raw=0x{:08X} group=0x{:02X}('{}') "
                 "cmd=0x{:02X} in={} out={} result=0x{:08X}",
                 method, fd_token, command.raw, group_value, group_char, cmd_value, input.size(),
                 output.size() + inline_output.size(),
                 static_cast<u32>(Service::Nvidia::NvResult::BadParameter));
        return Service::Nvidia::NvResult::BadParameter;
    }

    const std::size_t inline_bytes =
        method == GfxIpc::Nvdrv::kMethodIoctl2 ? inline_input.size() : inline_output.size();
    const std::size_t payload_size = header_size + input.size() + inline_input.size();
    const std::size_t output_bytes = output.size() + inline_output.size();
    if (input.size() > GfxIpc::Nvdrv::kMaxIoctlBufferSize ||
        inline_bytes > GfxIpc::Nvdrv::kMaxIoctlBufferSize || output.size() > 0xFFFFFFFFULL ||
        output_bytes > 0xFFFFFFFFULL || !GfxIpc::IsValidFrameSize(payload_size) ||
        output_bytes + GfxIpc::Nvdrv::kIoctlResponseHeaderSize > GfxIpc::kMaxFramePayloadSize) {
        LOG_ERROR(HW_GPU,
                  "Remote GPU backend: refusing an ioctl with in={} inline={} out={} inline_out={}",
                  input.size(), inline_bytes, output.size(), inline_output.size());
        LOG_INFO_UNTHROTTLED(HW_GPU,
                 "ioctl-trace: method={} fd=0x{:X} raw=0x{:08X} group=0x{:02X}('{}') "
                 "cmd=0x{:02X} in={} out={} result=0x{:08X}",
                 method, fd_token, command.raw, group_value, group_char, cmd_value, input.size(),
                 output_bytes, static_cast<u32>(Service::Nvidia::NvResult::BadParameter));
        return Service::Nvidia::NvResult::BadParameter;
    }

    std::vector<u8> payload(payload_size);
    const std::span<u8> destination{payload};
    bool stored = GfxIpc::StoreLE<u32>(destination.subspan(0, sizeof(u32)), fd_token);
    stored = GfxIpc::StoreLE<u32>(destination.subspan(4, sizeof(u32)), command.raw) && stored;
    stored = GfxIpc::StoreLE<u32>(destination.subspan(8, sizeof(u32)),
                                  static_cast<u32>(input.size())) &&
             stored;
    stored = GfxIpc::StoreLE<u32>(destination.subspan(12, sizeof(u32)),
                                  static_cast<u32>(output.size())) &&
             stored;
    if (header_size == GfxIpc::Nvdrv::kIoctlRequestHeaderSize2) {
        stored = GfxIpc::StoreLE<u32>(destination.subspan(16, sizeof(u32)),
                                      static_cast<u32>(inline_bytes)) &&
                 stored;
    }
    if (!input.empty()) {
        std::memcpy(payload.data() + header_size, input.data(), input.size());
    }
    if (method == GfxIpc::Nvdrv::kMethodIoctl2 && !inline_input.empty()) {
        std::memcpy(payload.data() + header_size + input.size(), inline_input.data(),
                    inline_input.size());
    }
    if (!stored) {
        // Unreachable: every store above targets a span sized from the same constants.
        LOG_ERROR(HW_GPU, "Remote GPU backend: failed to serialize an ioctl request");
        LOG_INFO_UNTHROTTLED(HW_GPU,
                 "ioctl-trace: method={} fd=0x{:X} raw=0x{:08X} group=0x{:02X}('{}') "
                 "cmd=0x{:02X} in={} out={} result=0x{:08X}",
                 method, fd_token, command.raw, group_value, group_char, cmd_value, input.size(),
                 output_bytes, static_cast<u32>(Service::Nvidia::NvResult::NotImplemented));
        return Service::Nvidia::NvResult::NotImplemented;
    }

    std::scoped_lock lk{channel_mutex};
    if (!channel) {
        LOG_INFO_UNTHROTTLED(HW_GPU,
                 "ioctl-trace: method={} fd=0x{:X} raw=0x{:08X} group=0x{:02X}('{}') "
                 "cmd=0x{:02X} in={} out={} result=0x{:08X}",
                 method, fd_token, command.raw, group_value, group_char, cmd_value, input.size(),
                 output_bytes, static_cast<u32>(Service::Nvidia::NvResult::NotImplemented));
        return Service::Nvidia::NvResult::NotImplemented;
    }
    if (!channel->Send(GfxIpc::MakeFrameHeader(method, payload_size),
                       std::span<const u8>{payload})) {
        LOG_ERROR(HW_GPU, "Remote GPU backend: failed to send ioctl 0x{:08X}; dropping the channel",
                  command.raw);
        LOG_INFO_UNTHROTTLED(HW_GPU,
                 "ioctl-trace: method={} fd=0x{:X} raw=0x{:08X} group=0x{:02X}('{}') "
                 "cmd=0x{:02X} in={} out={} result=0x{:08X}",
                 method, fd_token, command.raw, group_value, group_char, cmd_value, input.size(),
                 output_bytes, static_cast<u32>(Service::Nvidia::NvResult::NotImplemented));
        channel.reset();
        return Service::Nvidia::NvResult::NotImplemented;
    }

    // The capture and composite paths use the same mutex, so the only frames that can arrive while
    // an ioctl is outstanding are the response itself and (from B4 on) event signals. Anything else
    // is logged and skipped with a bound, exactly like GetAppletCaptureBuffer() does.
    std::size_t event_signals = 0;
    for (std::size_t unexpected = 0;; ++unexpected) {
        GfxIpc::FrameHeader header{};
        std::vector<u8> response;
        if (!channel->Receive(header, response)) {
            LOG_ERROR(HW_GPU,
                      "Remote GPU backend: the gfx process stopped answering ioctl 0x{:08X}",
                      command.raw);
            LOG_INFO_UNTHROTTLED(HW_GPU,
                     "ioctl-trace: method={} fd=0x{:X} raw=0x{:08X} group=0x{:02X}('{}') "
                     "cmd=0x{:02X} in={} out={} result=0x{:08X}",
                     method, fd_token, command.raw, group_value, group_char, cmd_value,
                     input.size(), output_bytes,
                     static_cast<u32>(Service::Nvidia::NvResult::NotImplemented));
            channel.reset();
            return Service::Nvidia::NvResult::NotImplemented;
        }

        if (header.method == method) {
            const auto parsed = GfxIpc::Nvdrv::ParseIoctlResponse(
                std::span<const u8>{response}, output_bytes);
            if (!parsed) {
                LOG_ERROR(HW_GPU,
                          "Remote GPU backend: malformed response to ioctl 0x{:08X} ({} bytes, "
                          "expected {})",
                          command.raw, response.size(), output_bytes);
                LOG_INFO_UNTHROTTLED(HW_GPU,
                         "ioctl-trace: method={} fd=0x{:X} raw=0x{:08X} group=0x{:02X}('{}') "
                         "cmd=0x{:02X} in={} out={} result=0x{:08X}",
                         method, fd_token, command.raw, group_value, group_char, cmd_value,
                         input.size(), output_bytes,
                         static_cast<u32>(Service::Nvidia::NvResult::NotImplemented));
                return Service::Nvidia::NvResult::NotImplemented;
            }

            if (!output.empty()) {
                std::memcpy(output.data(), parsed->output.data(), output.size());
            }
            if (!inline_output.empty()) {
                std::memcpy(inline_output.data(), parsed->output.data() + output.size(),
                            inline_output.size());
            }
            const u32 result_value = static_cast<u32>(parsed->result);
            LOG_INFO_UNTHROTTLED(HW_GPU,
                     "ioctl-trace: method={} fd=0x{:X} raw=0x{:08X} group=0x{:02X}('{}') "
                     "cmd=0x{:02X} in={} out={} result=0x{:08X}",
                     method, fd_token, command.raw, group_value, group_char, cmd_value,
                     input.size(), output.size() + inline_output.size(), result_value);
            return static_cast<Service::Nvidia::NvResult>(static_cast<u32>(parsed->result));
        }

        if (header.method == GfxIpc::Nvdrv::kMethodEventSignal) {
            // P5-B4 wake-up path: the frontend reached a syncpoint a guest KEvent is waiting on.
            // The frame is out of band with respect to this exchange (it may arrive while any
            // ioctl is outstanding), so it is consumed here and never handed to the caller.
            if (++event_signals > 1024u) {
                LOG_ERROR(HW_GPU,
                          "Remote GPU backend: too many event signals while waiting for ioctl "
                          "0x{:08X}",
                          command.raw);
                LOG_INFO_UNTHROTTLED(HW_GPU,
                         "ioctl-trace: method={} fd=0x{:X} raw=0x{:08X} group=0x{:02X}('{}') "
                         "cmd=0x{:02X} in={} out={} result=0x{:08X}",
                         method, fd_token, command.raw, group_value, group_char, cmd_value,
                         input.size(), output_bytes,
                         static_cast<u32>(Service::Nvidia::NvResult::NotImplemented));
                channel.reset();
                return Service::Nvidia::NvResult::NotImplemented;
            }
            DispatchEventSignalFrame(std::span<const u8>{response});
            continue;
        }

        if (unexpected >= 8) {
            LOG_ERROR(HW_GPU,
                      "Remote GPU backend: giving up on ioctl 0x{:08X} after {} unexpected frames",
                      command.raw, unexpected);
            LOG_INFO_UNTHROTTLED(HW_GPU,
                     "ioctl-trace: method={} fd=0x{:X} raw=0x{:08X} group=0x{:02X}('{}') "
                     "cmd=0x{:02X} in={} out={} result=0x{:08X}",
                     method, fd_token, command.raw, group_value, group_char, cmd_value,
                     input.size(), output_bytes,
                     static_cast<u32>(Service::Nvidia::NvResult::NotImplemented));
            channel.reset();
            return Service::Nvidia::NvResult::NotImplemented;
        }
        LOG_WARNING(HW_GPU,
                    "Remote GPU backend: ignoring a frame with method {} while waiting for ioctl "
                    "0x{:08X}",
                    header.method, command.raw);
    }
}

Service::Nvidia::NvResult RemoteGpuBackend::Ioctl1(u32 fd_token,
                                                   Service::Nvidia::Ioctl command,
                                                   std::span<const u8> input,
                                                   std::span<u8> output) {
    return ExchangeIoctl(GfxIpc::Nvdrv::kMethodIoctl1, fd_token, command, input,
                         std::span<const u8>{}, output, std::span<u8>{});
}

Service::Nvidia::NvResult RemoteGpuBackend::Ioctl2(u32 fd_token,
                                                   Service::Nvidia::Ioctl command,
                                                   std::span<const u8> input,
                                                   std::span<const u8> inline_input,
                                                   std::span<u8> output) {
    return ExchangeIoctl(GfxIpc::Nvdrv::kMethodIoctl2, fd_token, command, input, inline_input,
                         output, std::span<u8>{});
}

Service::Nvidia::NvResult RemoteGpuBackend::Ioctl3(u32 fd_token,
                                                   Service::Nvidia::Ioctl command,
                                                   std::span<const u8> input,
                                                   std::span<u8> output,
                                                   std::span<u8> inline_output) {
    return ExchangeIoctl(GfxIpc::Nvdrv::kMethodIoctl3, fd_token, command, input,
                         std::span<const u8>{}, output, inline_output);
}

Tegra::Host1x::Host1x& RemoteGpuBackend::Host1x() {
    // P4 阶段后端不得调用: Host1x is owned by the GPU in the gfx process, and a reference cannot
    // cross a process boundary. Returning a stand-in would hide a real startup-order bug.
    UNREACHABLE_MSG("RemoteGpuBackend::Host1x(): Host1x lives in the gfx process (P4)");
}

const Tegra::Host1x::Host1x& RemoteGpuBackend::Host1x() const {
    UNREACHABLE_MSG("RemoteGpuBackend::Host1x() const: Host1x lives in the gfx process (P4)");
}

void RemoteGpuBackend::NotifyShutdown() {
    std::scoped_lock lk{channel_mutex};
    SendShutdownLocked();
}

void RemoteGpuBackend::ShutdownThread() {
    // No wire method in the P4 contract: the frontend stops its own GPU thread when it processes
    // kRemoteGpuMethodShutdown. This process has no thread to join.
}

// -----------------------------------------------------------------------------------------------
// BackendBoundary::ChannelAndAddressSpace
//
// B3/B4 ioctl landing points. The nvdrv ioctls themselves now reach the frontend through
// Ioctl1/2/3(); these GpuBackend methods remain local-only until the B3/B4 batches run their
// channel and address-space work in the frontend. A call here is still a bug; the default keeps
// the host alive long enough to report it.
// -----------------------------------------------------------------------------------------------

std::shared_ptr<Tegra::Control::ChannelState> RemoteGpuBackend::AllocateChannel() {
    Unsupported(__func__);
    return {};
}

void RemoteGpuBackend::InitChannel(Tegra::Control::ChannelState&, u64) {
    Unsupported(__func__);
}

void RemoteGpuBackend::BindChannel(s32) {
    Unsupported(__func__);
}

void RemoteGpuBackend::ReleaseChannel(Tegra::Control::ChannelState&) {
    Unsupported(__func__);
}

void RemoteGpuBackend::InitAddressSpace(Tegra::MemoryManager&) {
    Unsupported(__func__);
}

void RemoteGpuBackend::PushGPUEntries(s32, Tegra::CommandList&&) {
    Unsupported(__func__);
}

void RemoteGpuBackend::FlushCommands() {
    Unsupported(__func__);
}

void RemoteGpuBackend::OnCommandListEnd() {
    Unsupported(__func__);
}

void RemoteGpuBackend::TickWork() {
    Unsupported(__func__);
}

u64 RemoteGpuBackend::RequestFlush(DAddr, std::size_t) {
    Unsupported(__func__);
    return 0;
}

u64 RemoteGpuBackend::CurrentSyncRequestFence() const {
    Unsupported(__func__);
    return 0;
}

void RemoteGpuBackend::WaitForSyncOperation(u64) {
    Unsupported(__func__);
}

// -----------------------------------------------------------------------------------------------
// BackendBoundary::FrontendLocal
// -----------------------------------------------------------------------------------------------

void RemoteGpuBackend::BindRenderer(std::unique_ptr<VideoCore::RendererBase>) {
    // P4 阶段后端不得调用: a renderer can only be bound by the process that creates it.
    UNREACHABLE_MSG("RemoteGpuBackend::BindRenderer(): the renderer lives in the gfx process (P4)");
}

void RemoteGpuBackend::Start() {
    // P4 阶段后端不得调用: starting the GPU thread happens in the gfx process.
    UNREACHABLE_MSG("RemoteGpuBackend::Start(): the GPU thread lives in the gfx process (P4)");
}

void RemoteGpuBackend::ObtainContext() {
    // P4 阶段后端不得调用: the CPU context belongs to the frontend's window.
    UNREACHABLE_MSG("RemoteGpuBackend::ObtainContext(): no render context in this process (P4)");
}

void RemoteGpuBackend::ReleaseContext() {
    UNREACHABLE_MSG("RemoteGpuBackend::ReleaseContext(): no render context in this process (P4)");
}

Tegra::DmaPusher& RemoteGpuBackend::DmaPusher() {
    // P4 阶段后端不得调用: the DMA pusher lives in the gfx process.
    UNREACHABLE_MSG("RemoteGpuBackend::DmaPusher(): the pusher lives in the gfx process (P4)");
}

const Tegra::DmaPusher& RemoteGpuBackend::DmaPusher() const {
    UNREACHABLE_MSG("RemoteGpuBackend::DmaPusher() const: the pusher lives in the gfx process (P4)");
}

bool RemoteGpuBackend::IsAsync() const {
    Unsupported(__func__);
    return false;
}

bool RemoteGpuBackend::UseNvdec() const {
    Unsupported(__func__);
    return false;
}

void RemoteGpuBackend::FlushRegion(DAddr, u64) {
    // Guest CPU coherence hook: called at access rate from core/memory.cpp, so it is a silent
    // no-op. Nothing in this process owns a renderer cache to flush in P4.
}

RasterizerDownloadArea RemoteGpuBackend::OnCPURead(DAddr, u64) {
    // A zero-sized "already downloaded" area: memory.cpp re-queries instead of skipping the range,
    // which is always safe. Silent for the same reason as FlushRegion().
    return {};
}

bool RemoteGpuBackend::OnCPUWrite(DAddr, u64) {
    // false == "do not collect this write for the GPU", the only answer that cannot lose data.
    return false;
}

void RemoteGpuBackend::InvalidateRegion(DAddr, u64) {
    // Shared_buffer_manager.cpp invalidates the applet capture range through this; the frontend's
    // renderer is the one that has to drop it, and P4 does not forward it. No-op, not a failure.
}

void RemoteGpuBackend::FlushAndInvalidateRegion(DAddr, u64) {
    // See FlushRegion(): silent no-op on the guest CPU path.
}

void RemoteGpuBackend::InvalidateGPUCache() {
    // P4 阶段后端不得调用: only a renderer can invalidate its own caches.
    Unsupported(__func__);
}

void RemoteGpuBackend::RendererFrameEndNotify() {
    // P4 阶段后端不得调用: the frontend's renderer reports its own frame end, and the host's
    // PerfStats is not driven by the frontend until P5 shares the state block.
    Unsupported(__func__);
}

// -----------------------------------------------------------------------------------------------
// BackendBoundary::DeviceObjectAccessor
// -----------------------------------------------------------------------------------------------

Tegra::Engines::Maxwell3D& RemoteGpuBackend::Maxwell3D() {
    // P4 阶段后端不得调用: the engine lives in the gfx process; no mock object is returned.
    UNREACHABLE_MSG("RemoteGpuBackend::Maxwell3D(): the engine lives in the gfx process (P4)");
}

const Tegra::Engines::Maxwell3D& RemoteGpuBackend::Maxwell3D() const {
    UNREACHABLE_MSG("RemoteGpuBackend::Maxwell3D() const: the engine lives in the gfx process (P4)");
}

Tegra::Engines::KeplerCompute& RemoteGpuBackend::KeplerCompute() {
    UNREACHABLE_MSG("RemoteGpuBackend::KeplerCompute(): the engine lives in the gfx process (P4)");
}

const Tegra::Engines::KeplerCompute& RemoteGpuBackend::KeplerCompute() const {
    UNREACHABLE_MSG(
        "RemoteGpuBackend::KeplerCompute() const: the engine lives in the gfx process (P4)");
}

VideoCore::RendererBase& RemoteGpuBackend::Renderer() {
    // P4 阶段后端不得调用: core.cpp and the Qt UI must read cached values instead (see P1 doc).
    UNREACHABLE_MSG("RemoteGpuBackend::Renderer(): the renderer lives in the gfx process (P4)");
}

const VideoCore::RendererBase& RemoteGpuBackend::Renderer() const {
    UNREACHABLE_MSG("RemoteGpuBackend::Renderer() const: the renderer lives in the gfx process (P4)");
}

VideoCore::ShaderNotify& RemoteGpuBackend::ShaderNotify() {
    UNREACHABLE_MSG("RemoteGpuBackend::ShaderNotify(): lives in the gfx process (P4)");
}

const VideoCore::ShaderNotify& RemoteGpuBackend::ShaderNotify() const {
    UNREACHABLE_MSG("RemoteGpuBackend::ShaderNotify() const: lives in the gfx process (P4)");
}

} // namespace VideoCore
