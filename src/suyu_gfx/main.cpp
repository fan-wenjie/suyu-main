// SPDX-FileCopyrightText: Copyright 2026 suyu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
//
// suyu_gfx -- GPU process.
//
// The emulator backend spawns this executable with an inherited guest-memory handle and the name
// of the GfxIpc channel that carries the control protocol. This process maps the guest backing,
// brings up the GPU stack with a headless window by default (RendererNull/Vulkan as configured), or
// with a real Win32 presentation window when `--window` is given (P6), and serves:
//
//   0  Shutdown                 -- stop, release the GPU and the channel, exit 0
//   1001  Composite                -- decode layers/fences, call GpuBackend::RequestComposite()
//   1002  GetAppletCaptureBuffer   -- call GpuBackend::GetAppletCaptureBuffer(), reply with bytes
//   2000  Ioctl1                   -- nvdrv device ioctl forwarding (P5 B1, B2)
//   2001  Ioctl2                   -- same, with an inline input buffer
//   2002  Ioctl3                   -- same, with an inline output buffer
//   3000  EventSignal              -- frontend -> backend KEvent bridge (P5-B4)
//
// Every other method is logged and ignored. There is no Qt and no Core::System. The nvdrv handlers
// in nvdrv_server.* implement B1 (constants/queries), B2 (nvmap), B3 (nvhost-as-gpu address space
// + SMMU pinning through DeviceMemoryManager::MapRawPages) and B4 (GPFIFO submission plus the
// nvhost-ctrl event watcher that emits method 3000). See docs/p5-ioctl-bridge-status.md.
//
// All frames are received by one dedicated reader thread, started before the GPU exists, so the
// backend's first ioctls are answered during Vulkan initialisation instead of blocking on
// ExchangeIoctl() until this process enters its command loop.
//
// Channel role (P4 integration note)
// ----------------------------------
// The P4 task text says this process is the client end of the channel. The backend proxy that is
// currently in the tree (video_core/gpu_backend_remote.cpp, RemoteGpuBackend::Create) is *also*
// a client, so a strict client here would never connect to it. To keep the binary usable with
// both halves without touching src/video_core, the default is auto:
//
//   1. wait briefly for a contract-style backend to publish its server endpoint,
//   2. try the server role (what the backend proxy in the tree expects),
//   3. if a server already exists, step 2 fails immediately and we connect as the client
//      (what the task text describes).
//
// SUYU_GFX_CHANNEL_ROLE=server|client forces one role for testing. A contract-compliant backend
// that creates its server before spawning this process will always take the client path.

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#endif

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "common/host_memory.h"
#include "common/logging.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/device_memory.h"
#include "gfx_ipc/channel.h"
#include "gfx_ipc/frame.h"
#include "gfx_ipc/serialize.h"
#include "nvdrv_server.h"
#include "protocol.h"
#include "video_core/gpu_backend.h"
#include "video_core/gpu_backend_remote.h"
#include "video_core/gpu_platform.h"
#include "video_core/video_core.h"
#include "window.h"

// The method numbers are the wire contract with the backend proxy. If the backend's copy ever
// changes, fail the build here instead of silently dropping every frame in the field.
static_assert(SuyuGfx::kMethodShutdown == VideoCore::kRemoteGpuMethodShutdown,
              "suyu_gfx shutdown method drifted from video_core/gpu_backend_remote.h");
static_assert(SuyuGfx::kMethodComposite == VideoCore::kRemoteGpuMethodComposite,
              "suyu_gfx Composite method drifted from video_core/gpu_backend_remote.h");
static_assert(SuyuGfx::kMethodGetAppletCaptureBuffer ==
                  VideoCore::kRemoteGpuMethodGetAppletCaptureBuffer,
              "suyu_gfx capture method drifted from video_core/gpu_backend_remote.h");
static_assert(SuyuGfx::kMethodIoctl1 == VideoCore::kRemoteGpuMethodIoctl1,
              "suyu_gfx Ioctl1 method drifted from video_core/gpu_backend_remote.h");
static_assert(SuyuGfx::kMethodIoctl2 == VideoCore::kRemoteGpuMethodIoctl2,
              "suyu_gfx Ioctl2 method drifted from video_core/gpu_backend_remote.h");
static_assert(SuyuGfx::kMethodIoctl3 == VideoCore::kRemoteGpuMethodIoctl3,
              "suyu_gfx Ioctl3 method drifted from video_core/gpu_backend_remote.h");
static_assert(SuyuGfx::kMethodEventSignal == VideoCore::kRemoteGpuMethodEventSignal,
              "suyu_gfx event signal method drifted from video_core/gpu_backend_remote.h");

namespace {

// ---------------------------------------------------------------------------------------------
// Exit codes and validation bounds.
// ---------------------------------------------------------------------------------------------

constexpr int kExitSuccess = 0;
/// Missing/invalid command line, as required by the P4 startup contract.
constexpr int kExitUsage = 2;
/// The channel could not be created or the peer disappeared before shutdown.
constexpr int kExitChannel = 3;
/// The inherited backing could not be imported or adopted.
constexpr int kExitBacking = 4;
/// A real window was requested but could not be created.
constexpr int kExitWindow = 5;

constexpr u64 kPageSize = 4096;
constexpr u64 kMaxBackingSize = 64ull * 1024ull * 1024ull * 1024ull;
constexpr u64 kMaxVirtualSize = 1ull << 40;

/// Grace period for a contract-style backend (one that creates its server just after spawning
/// this process) before the auto role detection tries to become the server itself. The backend
/// proxy in the tree is a client and retries for ten seconds, so this delay is invisible to it.
constexpr std::chrono::milliseconds kRoleProbeDelay{100};

// ---------------------------------------------------------------------------------------------
// Command line.
// ---------------------------------------------------------------------------------------------

struct Options {
    std::string channel;
    u64 backing{};
    u64 backing_size{};
    u64 virtual_size{};
    bool has_channel{};
    bool has_backing{};
    bool has_backing_size{};
    bool has_virtual_size{};
    bool window{};
    bool show_help{};
};

void PrintUsage(std::FILE* stream) {
    std::fprintf(
        stream,
        "usage: suyu_gfx.exe --gfx-channel <name> --gfx-backing <handle-as-decimal>\n"
        "                    --gfx-backing-size <bytes> --gfx-virtual-size <bytes>\n"
        "                    [--window]\n"
        "\n"
        "  --gfx-channel <name>        GfxIpc channel name, [A-Za-z0-9_.-]{1,64}\n"
        "  --gfx-backing <decimal>     inherited Windows HANDLE / POSIX fd;\n"
        "                              0 means \"no backing\" and is only useful for the\n"
        "                              standalone bring-up/smoke test: the process allocates a\n"
        "                              private arena instead of importing the backend's guest\n"
        "                              memory.\n"
        "  --gfx-backing-size <bytes>  page-aligned size of the guest backing mapping\n"
        "  --gfx-virtual-size <bytes>  page-aligned virtual reserve for the guest arena\n"
        "  --window                    create a real Win32 presentation window (P6); without it\n"
        "                              the process stays headless exactly like P4\n"
        "  --help                      show this message\n"
        "\n"
        "Environment:\n"
        "  SUYU_GFX_RENDERER=null|vulkan\n"
        "      Override the renderer for this process (default: the process' Settings default).\n"
        "  SUYU_GFX_CHANNEL_ROLE=auto|server|client\n"
        "      Override the auto channel-role detection (see main.cpp).\n"
        "  SUYU_GFX_WINDOW=1\n"
        "      Same as --window. Temporary bridge until the backend's CreateProcess command line\n"
        "      (src/core) passes --window; the flag is the forward-compatible contract.\n"
        "  SUYU_BENCH_FRAME_LOG=<directory>\n"
        "      Benchmark only: append one 'present_ms' row per presented frame to\n"
        "      <directory>/frames_gfx.txt. Unset in normal runs.\n"
        "\n"
        "Exit codes: 0 shutdown received, 2 usage, 3 channel/transport, 4 backing,\n"
        "            5 window creation.\n");
}

bool ParseU64Decimal(std::string_view text, u64& value) {
    if (text.empty()) {
        return false;
    }
    for (const char ch : text) {
        if (ch < '0' || ch > '9') {
            return false;
        }
    }

    errno = 0;
    const std::string owned{text};
    char* end = nullptr;
    const unsigned long long parsed = std::strtoull(owned.c_str(), &end, 10);
    if (errno == ERANGE || end == nullptr || *end != '\0') {
        return false;
    }

    value = static_cast<u64>(parsed);
    return true;
}

bool TakeValue(int argc, char** argv, int& index, std::string_view& value) {
    if (index + 1 >= argc) {
        return false;
    }
    value = argv[++index];
    return true;
}

bool ParseOptions(int argc, char** argv, Options& options, std::string& error) {
    for (int index = 1; index < argc; ++index) {
        const std::string_view argument{argv[index]};

        if (argument == "--help" || argument == "-h") {
            options.show_help = true;
            return true;
        }

        if (argument == "--window") {
            options.window = true;
            continue;
        }

        if (argument != "--gfx-channel" && argument != "--gfx-backing" &&
            argument != "--gfx-backing-size" && argument != "--gfx-virtual-size") {
            error = "unknown option: " + std::string{argument};
            return false;
        }

        std::string_view value;
        if (!TakeValue(argc, argv, index, value)) {
            error = std::string{argument} + " needs a value";
            return false;
        }

        if (argument == "--gfx-channel") {
            if (value.empty()) {
                error = "--gfx-channel must not be empty";
                return false;
            }
            options.channel = std::string{value};
            options.has_channel = true;
            continue;
        }

        u64 parsed = 0;
        if (!ParseU64Decimal(value, parsed)) {
            error = std::string{argument} + " expects a decimal integer";
            return false;
        }

        if (argument == "--gfx-backing") {
            options.backing = parsed;
            options.has_backing = true;
        } else if (argument == "--gfx-backing-size") {
            options.backing_size = parsed;
            options.has_backing_size = true;
        } else {
            options.virtual_size = parsed;
            options.has_virtual_size = true;
        }
    }

    if (!options.has_channel) {
        error = "missing --gfx-channel";
        return false;
    }
    if (!options.has_backing) {
        error = "missing --gfx-backing";
        return false;
    }
    if (!options.has_backing_size) {
        error = "missing --gfx-backing-size";
        return false;
    }
    if (!options.has_virtual_size) {
        error = "missing --gfx-virtual-size";
        return false;
    }

    if (options.backing_size == 0) {
        error = "--gfx-backing-size must be non-zero";
        return false;
    }
    if (options.backing_size % kPageSize != 0) {
        error = "--gfx-backing-size must be a multiple of 4096";
        return false;
    }
    if (options.backing_size > kMaxBackingSize) {
        error = "--gfx-backing-size is unreasonably large";
        return false;
    }
    if (options.virtual_size == 0) {
        error = "--gfx-virtual-size must be non-zero";
        return false;
    }
    if (options.virtual_size % kPageSize != 0) {
        error = "--gfx-virtual-size must be a multiple of 4096";
        return false;
    }
    if (options.virtual_size < options.backing_size) {
        error = "--gfx-virtual-size must be at least --gfx-backing-size";
        return false;
    }
    if (options.virtual_size > kMaxVirtualSize) {
        error = "--gfx-virtual-size is unreasonably large";
        return false;
    }
    // Reject values that do not survive the cast to the platform's size_t / uintptr_t. On the
    // supported 64-bit builds these are no-ops; the round trip keeps the check meaningful on a
    // hypothetical 32-bit build without comparing against numeric_limits<>::max().
    const auto backing_size_native = static_cast<std::size_t>(options.backing_size);
    const auto virtual_size_native = static_cast<std::size_t>(options.virtual_size);
    if (static_cast<u64>(backing_size_native) != options.backing_size ||
        static_cast<u64>(virtual_size_native) != options.virtual_size) {
        error = "the requested backing does not fit this build's size_t";
        return false;
    }
    const auto backing_native = static_cast<std::uintptr_t>(options.backing);
    if (static_cast<u64>(backing_native) != options.backing) {
        error = "--gfx-backing does not fit this build's uintptr_t";
        return false;
    }

    return true;
}

// ---------------------------------------------------------------------------------------------
// Environment overrides.
// ---------------------------------------------------------------------------------------------

const char* RendererName(Settings::RendererBackend backend) {
    if (backend == Settings::RendererBackend::Null) {
        return "null";
    }
    if (backend == Settings::RendererBackend::Vulkan) {
        return "vulkan";
    }
    if (backend == Settings::RendererBackend::OpenGL_GLSL) {
        return "opengl_glsl";
    }
    if (backend == Settings::RendererBackend::OpenGL_GLASM) {
        return "opengl_glasm";
    }
    if (backend == Settings::RendererBackend::OpenGL_SPIRV) {
        return "opengl_spirv";
    }
    return "unknown";
}

void ApplyEnvironmentOverrides() {
    const char* const renderer = std::getenv("SUYU_GFX_RENDERER");
    if (renderer == nullptr || *renderer == '\0') {
        return;
    }

    if (std::strcmp(renderer, "null") == 0) {
        Settings::values.renderer_backend = Settings::RendererBackend::Null;
        LOG_INFO(Frontend, "suyu_gfx: renderer forced to null by SUYU_GFX_RENDERER");
    } else if (std::strcmp(renderer, "vulkan") == 0) {
        Settings::values.renderer_backend = Settings::RendererBackend::Vulkan;
        LOG_INFO(Frontend, "suyu_gfx: renderer forced to vulkan by SUYU_GFX_RENDERER");
    } else {
        LOG_WARNING(Frontend, "suyu_gfx: ignoring unknown SUYU_GFX_RENDERER='{}'", renderer);
    }
}

/// P4 has no settings transport yet. The one setting the GPU's address space really depends on is
/// the guest memory layout: the backend chooses it, and DeviceMemoryManager sizes its physical
/// address table from it. The inherited backing size identifies the layout (the backend exports
/// exactly 4/6/8/10/12 GiB), so infer it here instead of silently running with the 4 GiB default.
void ApplyMemoryLayoutFromBacking(u64 backing_size) {
    constexpr u64 gib = 1024ull * 1024ull * 1024ull;

    Settings::MemoryLayout layout = Settings::MemoryLayout::Memory_4Gb;
    if (backing_size > 10 * gib) {
        layout = Settings::MemoryLayout::Memory_12Gb;
    } else if (backing_size > 8 * gib) {
        layout = Settings::MemoryLayout::Memory_10Gb;
    } else if (backing_size > 6 * gib) {
        layout = Settings::MemoryLayout::Memory_8Gb;
    } else if (backing_size > 4 * gib) {
        layout = Settings::MemoryLayout::Memory_6Gb;
    }

    Settings::values.memory_layout_mode = layout;
    LOG_INFO(Frontend,
             "suyu_gfx: inferred the guest memory layout from the {} byte backing (P4 "
             "approximation; P5 should transport the explicit setting)",
             backing_size);
}

// ---------------------------------------------------------------------------------------------
// Host services for the GPU stack.
// ---------------------------------------------------------------------------------------------

class FrontendGfxPlatform final : public VideoCore::GpuPlatform {
public:
    FrontendGfxPlatform() = default;
    ~FrontendGfxPlatform() override = default;

    bool IsPoweredOn() override {
        // This process only exists while the backend keeps the gfx side alive. Shutdown is driven
        // by the channel's method 0, which stops the GPU thread explicitly.
        return true;
    }

    void GatherGPUDirtyMemory(std::function<void(PAddr, std::size_t)>& callback) override {
        // P4 has no CPU dirty-page source yet: guest writes still happen in the backend process,
        // and the ioctl split that would produce a dirty stream is P5. Keep a local queue and
        // drain it immediately so the call site is exercised, but it is empty for now. P5 replaces
        // the queue with the backend-written shared dirty ring.
        std::vector<DirtyRange> dirty;
        {
            std::scoped_lock dirty_lock{dirty_mutex};
            dirty.swap(dirty_ranges);
        }
        for (const DirtyRange& range : dirty) {
            callback(range.address, range.size);
        }
    }

    u64 GetGPUTicks() override {
        // P4 placeholder: there is no shared state block yet, so keep a local monotonic counter.
        // P5 replaces this with a read of the backend-written GPU tick field in the shared state
        // block; do not let guest-visible time go backwards in the meantime.
        return ticks.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    void EndGameFrame() override {
        // No PerfStats and no host frame accounting in this process. The presentation window (P6,
        // optional) is driven entirely by the renderer's OnFrameDisplayed() callback.
    }

    void RegisterHostThread() override {
        // The backend owns the host thread registry; a frontend-only process has nothing to
        // register. P4 keeps this a no-op instead of reintroducing a Core::System dependency.
    }

private:
    struct DirtyRange {
        PAddr address{};
        std::size_t size{};
    };

    std::atomic<u64> ticks{0};
    std::mutex dirty_mutex;
    std::vector<DirtyRange> dirty_ranges;
};

// ---------------------------------------------------------------------------------------------
// Channel setup.
// ---------------------------------------------------------------------------------------------

struct ChannelConnection {
    std::unique_ptr<GfxIpc::Channel> channel;
    const char* role{"client"};
};

ChannelConnection ConnectChannel(const std::string& channel_name) {
    const char* const role_env = std::getenv("SUYU_GFX_CHANNEL_ROLE");
    const std::string_view forced_role{role_env != nullptr ? role_env : ""};

    if (forced_role == "server") {
        LOG_INFO(Frontend, "suyu_gfx: channel role forced to server by SUYU_GFX_CHANNEL_ROLE");
        return {GfxIpc::CreateChannel(channel_name, /*is_server=*/true), "server"};
    }
    if (forced_role == "client") {
        LOG_INFO(Frontend, "suyu_gfx: channel role forced to client by SUYU_GFX_CHANNEL_ROLE");
        return {GfxIpc::CreateChannel(channel_name, /*is_server=*/false), "client"};
    }
    if (!forced_role.empty() && forced_role != "auto") {
        LOG_WARNING(Frontend, "suyu_gfx: ignoring unknown SUYU_GFX_CHANNEL_ROLE='{}'",
                    role_env);
    }

    // Auto. See the file header for why this is server-first rather than the literal client role.
    std::this_thread::sleep_for(kRoleProbeDelay);

    auto server = GfxIpc::CreateChannel(channel_name, /*is_server=*/true);
    if (server != nullptr) {
        return {std::move(server), "server"};
    }

    return {GfxIpc::CreateChannel(channel_name, /*is_server=*/false), "client"};
}

// ---------------------------------------------------------------------------------------------
// Backing handle cleanup.
// ---------------------------------------------------------------------------------------------

/// Closes a backing handle whose ownership was NOT taken by ImportBacking(). On failure
/// ImportBacking() deliberately leaves the handle open for the caller, so this is the only close.
void CloseRawHandle(u64 raw_handle) noexcept {
    if (raw_handle == 0) {
        return;
    }
#ifdef _WIN32
    ::CloseHandle(reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(raw_handle)));
#else
    if (raw_handle <= static_cast<u64>(std::numeric_limits<int>::max())) {
        const int fd = static_cast<int>(raw_handle);
        if (fd > 0) {
            ::close(fd);
        }
    }
#endif
}

// ---------------------------------------------------------------------------------------------
// Method handlers.
// ---------------------------------------------------------------------------------------------

void HandleComposite(std::span<const u8> payload, VideoCore::GpuBackend* gpu) {
    if (payload.size() < SuyuGfx::kCompositeCountsSize) {
        LOG_WARNING(Frontend, "suyu_gfx: dropping a {} byte Composite (missing counts)",
                    payload.size());
        return;
    }

    const auto layer_count = GfxIpc::LoadLE<u32>(payload.first(sizeof(u32)));
    const auto fence_count = GfxIpc::LoadLE<u32>(payload.subspan(sizeof(u32), sizeof(u32)));
    if (!layer_count || !fence_count) {
        LOG_WARNING(Frontend, "suyu_gfx: dropping a Composite with unreadable counts");
        return;
    }
    if (*layer_count > SuyuGfx::kMaxCompositeLayers ||
        *fence_count > SuyuGfx::kMaxCompositeFences) {
        LOG_WARNING(Frontend, "suyu_gfx: dropping a Composite with {} layers / {} fences",
                    *layer_count, *fence_count);
        return;
    }

    constexpr std::size_t layer_wire = GfxIpc::PodWireSize<Tegra::FramebufferConfig>;
    constexpr std::size_t fence_wire = GfxIpc::PodWireSize<Service::Nvidia::NvFence>;
    const std::size_t layer_bytes = static_cast<std::size_t>(*layer_count) * layer_wire;
    const std::size_t fence_bytes = static_cast<std::size_t>(*fence_count) * fence_wire;
    const std::size_t expected_size = SuyuGfx::kCompositeCountsSize + layer_bytes + fence_bytes;
    if (payload.size() != expected_size) {
        LOG_WARNING(Frontend,
                    "suyu_gfx: dropping a malformed Composite: {} bytes, expected {} ({} layers, "
                    "{} fences)",
                    payload.size(), expected_size, *layer_count, *fence_count);
        return;
    }

    std::vector<Tegra::FramebufferConfig> layers;
    layers.reserve(*layer_count);
    std::size_t offset = SuyuGfx::kCompositeCountsSize;
    for (u32 index = 0; index < *layer_count; ++index) {
        auto layer = GfxIpc::ReadPod<Tegra::FramebufferConfig>(payload.subspan(offset, layer_wire));
        if (!layer) {
            LOG_WARNING(Frontend, "suyu_gfx: dropping a Composite with unreadable layer {}", index);
            return;
        }
        layers.emplace_back(std::move(*layer));
        offset += layer_wire;
    }

    std::vector<Service::Nvidia::NvFence> fences;
    fences.reserve(*fence_count);
    for (u32 index = 0; index < *fence_count; ++index) {
        auto fence = GfxIpc::ReadPod<Service::Nvidia::NvFence>(payload.subspan(offset, fence_wire));
        if (!fence) {
            LOG_WARNING(Frontend, "suyu_gfx: dropping a Composite with unreadable fence {}", index);
            return;
        }
        fences.emplace_back(std::move(*fence));
        offset += fence_wire;
    }

    std::printf("SUYU_GFX COMPOSITE layers=%u fences=%u\n", static_cast<unsigned>(*layer_count),
                static_cast<unsigned>(*fence_count));
    std::fflush(stdout);

    if (gpu == nullptr) {
        LOG_WARNING(Frontend, "suyu_gfx: Composite received, but no GPU is available; dropping it");
        return;
    }

    gpu->RequestComposite(std::move(layers), std::move(fences));
}

bool SendCapture(SuyuGfx::NvdrvServer& nvdrv_server, VideoCore::GpuBackend* gpu) {
    std::vector<u8> capture;
    if (gpu != nullptr) {
        capture = gpu->GetAppletCaptureBuffer();
    } else {
        LOG_WARNING(Frontend,
                    "suyu_gfx: capture requested, but no GPU is available; replying empty");
    }

    if (!GfxIpc::IsValidFrameSize(capture.size())) {
        LOG_ERROR(Frontend, "suyu_gfx: capture is {} bytes, larger than the channel limit; "
                           "replying empty",
                  capture.size());
        capture.clear();
    }

    // SendFrame() serialises with the event-signal thread, which is the only other writer.
    if (!nvdrv_server.SendFrame(SuyuGfx::kMethodGetAppletCaptureBuffer,
                                std::span<const u8>{capture})) {
        LOG_ERROR(Frontend, "suyu_gfx: failed to send the applet capture response");
        return false;
    }

    std::printf("SUYU_GFX CAPTURE bytes=%zu\n", capture.size());
    std::fflush(stdout);
    return true;
}

// ---------------------------------------------------------------------------------------------
// Startup helpers.
// ---------------------------------------------------------------------------------------------

std::unique_ptr<Common::HostMemory> CreateBacking(const Options& options) {
    if (options.backing == 0) {
        LOG_WARNING(Frontend,
                    "suyu_gfx: --gfx-backing 0: no inherited guest memory; allocating a private "
                    "{} byte bring-up arena",
                    options.backing_size);
        return std::make_unique<Common::HostMemory>(static_cast<std::size_t>(options.backing_size),
                                                    static_cast<std::size_t>(options.virtual_size));
    }

    Common::BackingDescriptor descriptor{};
    descriptor.native_handle =
        reinterpret_cast<void*>(static_cast<std::uintptr_t>(options.backing));
    descriptor.size = static_cast<std::size_t>(options.backing_size);

    std::unique_ptr<Common::HostMemory> imported;
    try {
        imported = Common::HostMemory::ImportBacking(
            descriptor, static_cast<std::size_t>(options.virtual_size));
    } catch (const std::exception& exception) {
        CloseRawHandle(options.backing);
        LOG_ERROR(Frontend, "suyu_gfx: ImportBacking threw: {}", exception.what());
        return nullptr;
    } catch (...) {
        CloseRawHandle(options.backing);
        LOG_ERROR(Frontend, "suyu_gfx: ImportBacking threw an unknown exception");
        return nullptr;
    }

    if (imported == nullptr) {
        // Ownership did not transfer on failure; close our inherited copy so the handle does not
        // leak for the lifetime of the process.
        CloseRawHandle(options.backing);
        LOG_ERROR(Frontend,
                  "suyu_gfx: ImportBacking failed for handle {} ({} bytes, virtual {})",
                  options.backing, options.backing_size, options.virtual_size);
        return nullptr;
    }

    return imported;
}

std::unique_ptr<Core::DeviceMemory> AdoptDeviceMemory(
    std::unique_ptr<Common::HostMemory> backing) {
    // P6: Core::DeviceMemory now has an adopting constructor, so the imported section is handed
    // over directly. The P4 version default-constructed DeviceMemory first (allocating a private
    // multi-GiB arena) and replaced its public `buffer` member afterwards; this path never
    // allocates the temporary arena at all.
    return std::make_unique<Core::DeviceMemory>(std::move(*backing));
}

/// True for the renderers that can use the Win32 window. OpenGL needs a driver-level context that
/// GfxWindow deliberately does not create; running it here would fail inside RendererOpenGL with a
/// much less useful message.
#ifdef _WIN32
bool RendererSupportsWindow(Settings::RendererBackend backend) {
    return backend == Settings::RendererBackend::Vulkan ||
           backend == Settings::RendererBackend::Null;
}
#endif

} // namespace

int main(int argc, char** argv) {
    Options options{};
    std::string parse_error;
    if (!ParseOptions(argc, argv, options, parse_error)) {
        std::fprintf(stderr, "suyu_gfx: %s\n", parse_error.c_str());
        PrintUsage(stderr);
        return kExitUsage;
    }
    if (options.show_help) {
        PrintUsage(stdout);
        return kExitSuccess;
    }

    Common::Log::Initialize();
    Common::Log::Start();
    SCOPE_EXIT {
        Common::Log::Stop();
    };

    ApplyEnvironmentOverrides();

    std::printf("SUYU_GFX STARTUP channel=%s backing=%llu backing_size=%llu virtual_size=%llu\n",
                options.channel.c_str(),
                static_cast<unsigned long long>(options.backing),
                static_cast<unsigned long long>(options.backing_size),
                static_cast<unsigned long long>(options.virtual_size));
    std::fflush(stdout);

    // 0. Optional real presentation window. Created before the transport so a window failure exits
    // before the backend can attach to this process (which would otherwise look like a live
    // frontend that never answers). `--window` is the contract; SUYU_GFX_WINDOW=1 is the temporary
    // bridge for the backend spawn site (src/core), which does not pass the flag yet.
    const bool window_requested = options.window || SuyuGfx::WindowRequestedByEnvironment();
    std::unique_ptr<SuyuGfx::GfxWindow> window;
    if (window_requested) {
#ifdef _WIN32
        const auto renderer_backend = Settings::values.renderer_backend.GetValue();
        if (!RendererSupportsWindow(renderer_backend)) {
            LOG_WARNING(Frontend,
                        "suyu_gfx: --window is not supported by the {} renderer; staying "
                        "headless",
                        RendererName(renderer_backend));
        } else {
            std::string window_error;
            window = SuyuGfx::GfxWindow::Create(window_error);
            if (window == nullptr) {
                LOG_ERROR(Frontend, "suyu_gfx: failed to create the presentation window: {}",
                          window_error);
                return kExitWindow;
            }
            LOG_INFO(Frontend, "suyu_gfx: presentation window created (hwnd {})",
                     window->NativeHandle());
            std::printf("SUYU_GFX WINDOW mode=win32 hwnd=%p\n", window->NativeHandle());
            std::fflush(stdout);
        }
#else
        LOG_WARNING(Frontend,
                    "suyu_gfx: --window is implemented for Win32 only; staying headless on this "
                    "platform");
#endif
    }

    // 1. Guest memory. The backend passes the inherited host-memory handle on the command line.
    std::unique_ptr<Common::HostMemory> backing;
    try {
        backing = CreateBacking(options);
    } catch (const std::exception& exception) {
        LOG_ERROR(Frontend, "suyu_gfx: failed to create the guest backing: {}",
                  exception.what());
        return kExitBacking;
    } catch (...) {
        LOG_ERROR(Frontend, "suyu_gfx: failed to create the guest backing (unknown exception)");
        return kExitBacking;
    }
    if (backing == nullptr || backing->BackingBasePointer() == nullptr) {
        LOG_ERROR(Frontend, "suyu_gfx: the guest backing has no base pointer");
        return kExitBacking;
    }

    std::printf("SUYU_GFX BACKING mode=%s base=%p size=%zu virtual_size=%zu\n",
                options.backing == 0 ? "local" : "imported",
                static_cast<void*>(backing->BackingBasePointer()),
                static_cast<std::size_t>(options.backing_size),
                static_cast<std::size_t>(options.virtual_size));
    std::fflush(stdout);

    // 2. Transport. Connect before GPU creation: the backend's client half retries for ten
    // seconds, and Vulkan initialisation can take longer than that on a cold driver.
    ChannelConnection connection = ConnectChannel(options.channel);
    if (connection.channel == nullptr) {
        LOG_ERROR(Frontend,
                  "suyu_gfx: could not establish channel '{}' (name invalid, peer absent, or "
                  "both sides are clients)",
                  options.channel);
        return kExitChannel;
    }
    std::printf("SUYU_GFX CHANNEL role=%s name=%s\n", connection.role,
                options.channel.c_str());
    std::fflush(stdout);

    // 3. Host services and device memory. Declaration order is the destruction order in reverse:
    // the GPU must die before the window, device memory and platform it references.
    FrontendGfxPlatform platform;

    std::unique_ptr<Core::DeviceMemory> device_memory;
    try {
        device_memory = AdoptDeviceMemory(std::move(backing));
    } catch (const std::exception& exception) {
        LOG_ERROR(Frontend, "suyu_gfx: failed to adopt the guest backing: {}",
                  exception.what());
        return kExitBacking;
    } catch (...) {
        LOG_ERROR(Frontend, "suyu_gfx: failed to adopt the guest backing (unknown exception)");
        return kExitBacking;
    }

    std::printf("SUYU_GFX GUEST_MEMORY base=%p\n",
                static_cast<void*>(device_memory->buffer.BackingBasePointer()));
    std::fflush(stdout);

    // The GPU's DeviceMemoryManager sizes its physical address table from the memory layout.
    // P4 has no settings transport, so infer it from the backing the backend exported; P5 should
    // replace this with the explicit value carried by the shared state block.
    ApplyMemoryLayoutFromBacking(options.backing_size);

    // 4. nvdrv bridge and its reader thread.
    //
    // This runs *before* CreateGPU() on purpose. The backend keeps issuing nvdrv ioctls while this
    // process is still bringing Vulkan up, and B1 (constants/queries) and B2 (nvmap) need no GPU at
    // all. Receiving in a dedicated thread instead of the old command loop means those ioctls are
    // answered during initialisation rather than blocking on ExchangeIoctl() until the loop is
    // entered — the startup stall documented in docs/p5-ioctl-bridge-status.md §8.
    //
    // GfxIpc::Channel is not thread-safe (single reader *and* single writer), so this thread owns
    // every Receive(): ioctl responses and applet captures are both answered here. The only other
    // writer is NvdrvServer's signal thread (method 3000), and both go through SendFrame(), which
    // serialises them. The GPU pointer is published afterwards through `live_gpu`/SetGpu().
    SuyuGfx::NvdrvServer nvdrv_server{*connection.channel, *device_memory, options.backing_size};
    std::atomic<VideoCore::GpuBackend*> live_gpu{nullptr};

    std::atomic<bool> running{true};
    /// Set by the main thread when the presentation window is closed. The reader notices it after
    /// the next frame (the backend usually keeps sending composites at vsync), exits cleanly, and
    /// lets main() run the normal GPU/transport teardown. If the backend is idle and no frame
    /// arrives, the wait below falls back to exiting the process after a short grace period.
    std::atomic<bool> frontend_shutdown{false};
    std::atomic<int> reader_exit{kExitSuccess};
    std::mutex reader_done_mutex;
    std::condition_variable reader_done_cv;
    bool reader_done = false;

    std::thread reader{[&] {
        GfxIpc::FrameHeader header{};
        std::vector<u8> payload;

        while (running.load(std::memory_order_acquire) &&
               !frontend_shutdown.load(std::memory_order_acquire)) {
            if (!connection.channel->Receive(header, payload)) {
                LOG_ERROR(Frontend, "suyu_gfx: Receive() failed; the backend closed the channel");
                reader_exit.store(kExitChannel, std::memory_order_relaxed);
                break;
            }

            switch (header.method) {
            case SuyuGfx::kMethodShutdown:
                std::printf("SUYU_GFX SHUTDOWN size=%u\n", static_cast<unsigned>(header.size));
                std::fflush(stdout);
                if (!payload.empty()) {
                    LOG_WARNING(Frontend, "suyu_gfx: Shutdown carried {} unexpected payload bytes",
                                payload.size());
                }
                running.store(false, std::memory_order_release);
                break;

            case SuyuGfx::kMethodComposite:
                HandleComposite(std::span<const u8>{payload},
                                live_gpu.load(std::memory_order_acquire));
                break;

            case SuyuGfx::kMethodGetAppletCaptureBuffer:
                if (!SendCapture(nvdrv_server,
                                 live_gpu.load(std::memory_order_acquire))) {
                    reader_exit.store(kExitChannel, std::memory_order_relaxed);
                    running.store(false, std::memory_order_release);
                }
                break;

            case SuyuGfx::kMethodIoctl1:
            case SuyuGfx::kMethodIoctl2:
            case SuyuGfx::kMethodIoctl3:
                // B1/B2 are answered here even while the GPU is still being created; B3/B4 need
                // the GPU and fail with NotInitialized until SetGpu() publishes it.
                if (!nvdrv_server.HandleFrame(header, std::span<const u8>{payload})) {
                    reader_exit.store(kExitChannel, std::memory_order_relaxed);
                    running.store(false, std::memory_order_release);
                }
                break;

            default:
                LOG_WARNING(Frontend, "suyu_gfx: ignoring unknown method {} ({} bytes)",
                            header.method, header.size);
                std::printf("SUYU_GFX UNKNOWN method=%d size=%u\n",
                            static_cast<int>(header.method), static_cast<unsigned>(header.size));
                std::fflush(stdout);
                break;
            }
        }

        // Only this thread ever touches the reply payload buffer, and it has stopped receiving, so
        // the notification does not need to outlive the channel.
        {
            std::scoped_lock lk{reader_done_mutex};
            reader_done = true;
        }
        reader_done_cv.notify_all();
    }};

    // 5. GPU. A real window uses its own EmuWindow; the headless path uses CreateGPU(nullptr),
    // which installs video_core's internal process-lifetime headless adapter. There is no longer a
    // suyu_gfx-side EmuWindow subclass in either case.
    std::unique_ptr<VideoCore::GpuBackend> gpu;
    try {
        if (window != nullptr) {
            gpu = VideoCore::CreateGPU(*window, platform, *device_memory);
        } else {
            gpu = VideoCore::CreateGPU(nullptr, platform, *device_memory);
        }
    } catch (const std::exception& exception) {
        LOG_ERROR(Frontend, "suyu_gfx: CreateGPU threw: {}", exception.what());
        gpu.reset();
    } catch (...) {
        LOG_ERROR(Frontend, "suyu_gfx: CreateGPU threw an unknown exception");
        gpu.reset();
    }

    if (gpu == nullptr) {
        LOG_ERROR(Frontend,
                  "suyu_gfx: GPU creation failed; continuing transport-only (Composite frames "
                  "will be dropped and capture replies will be empty)");
        std::printf("SUYU_GFX GPU UNAVAILABLE\n");
        std::fflush(stdout);
    } else {
        bool started = false;
        try {
            gpu->Start();
            started = true;
        } catch (const std::exception& exception) {
            LOG_ERROR(Frontend, "suyu_gfx: GPU Start() threw: {}", exception.what());
        } catch (...) {
            LOG_ERROR(Frontend, "suyu_gfx: GPU Start() threw an unknown exception");
        }

        if (!started) {
            gpu->NotifyShutdown();
            gpu->ShutdownThread();
            gpu.reset();
            std::printf("SUYU_GFX GPU UNAVAILABLE\n");
            std::fflush(stdout);
        } else {
            LOG_INFO(Frontend, "suyu_gfx: GPU started with the {} renderer",
                     RendererName(Settings::values.renderer_backend.GetValue()));
            std::printf("SUYU_GFX GPU READY backend=%s\n",
                        RendererName(Settings::values.renderer_backend.GetValue()));
            std::fflush(stdout);
        }
    }

    // 6. Publish the GPU to the reader thread (nullptr when creation failed: Composite frames are
    // then dropped and captures reply empty, exactly like the P4 transport-only path).
    live_gpu.store(gpu.get(), std::memory_order_release);
    nvdrv_server.SetGpu(gpu.get());

    // 7. Wait for the reader to finish. The only ways out are the Shutdown frame (method 0), a
    // transport failure, or the user closing the presentation window.
    //
    // Headless keeps the exact P4 behaviour: one blocking wait, no timer, no message queue. Window
    // mode pumps the Win32 message queue while waiting so the window stays responsive and WM_CLOSE
    // is seen promptly.
    bool window_closed = false;
    bool abandoned_reader = false;
    if (window == nullptr) {
        std::unique_lock lk{reader_done_mutex};
        reader_done_cv.wait(lk, [&reader_done] { return reader_done; });
    } else {
        std::chrono::steady_clock::time_point close_deadline{};
        for (;;) {
            {
                std::unique_lock lk{reader_done_mutex};
                if (reader_done_cv.wait_for(lk, std::chrono::milliseconds(15),
                                            [&reader_done] { return reader_done; })) {
                    break;
                }
            }

            if (!window_closed && !window->PumpMessages()) {
                window_closed = true;
                // Ask the reader to stop after the frame it is about to receive; at vsync that is
                // within one frame, and the graceful join below then runs the normal teardown.
                frontend_shutdown.store(true, std::memory_order_release);
                close_deadline =
                    std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);

                // The only teardown frame the P4/P5 contract knows is method 0 (backend ->
                // frontend). Sending it back is advisory: the current backend logs an out-of-band
                // frame and continues, while the backend-side watchdog (src/suyu/main.cpp) notices
                // this process leaving and stops emulation. The SendFrame() mutex makes it safe
                // while the reader is blocked in Receive().
                LOG_INFO(Frontend,
                         "suyu_gfx: presentation window closed; telling the backend and stopping");
                if (!nvdrv_server.SendFrame(SuyuGfx::kMethodShutdown, std::span<const u8>{})) {
                    LOG_WARNING(Frontend,
                                "suyu_gfx: could not send the frontend shutdown frame");
                }
                std::printf("SUYU_GFX FRONTEND_CLOSE\n");
                std::fflush(stdout);
                continue;
            }

            if (window_closed && std::chrono::steady_clock::now() >= close_deadline) {
                // No frame arrived to wake the reader (paused game, transport gone). Joining would
                // block forever, so the GPU is stopped here and the process exits. The channel and
                // the reader are reclaimed by process termination.
                LOG_WARNING(Frontend,
                            "suyu_gfx: the reader did not observe the window close within 1.5 s "
                            "(no frame arrived); exiting without joining it");
                abandoned_reader = true;
                break;
            }
        }
    }

    if (abandoned_reader) {
        // The reader is still blocked inside Receive(), so touching the GPU or the device memory
        // here would race with it. std::exit() does not unwind this stack (the locals are reclaimed
        // by process termination), which is exactly what makes this fallback safe: print the
        // marker, flush the log, and let the OS close the pipe and the Vulkan device.
        live_gpu.store(nullptr, std::memory_order_release);
        nvdrv_server.SetGpu(nullptr);
        std::printf("SUYU_GFX EXIT code=0 reason=window-closed-unjoined\n");
        std::fflush(stdout);
        Common::Log::Stop();
        std::exit(kExitSuccess);
    }

    reader.join();

    // 8. Teardown. Stop the GPU thread before releasing the memory it reads and before the
    // channel object closes the pipe. The nvdrv device state (GMMUs, channel states, armed
    // syncpoint watchers) is dropped after the GPU thread is gone but while the GPU object and its
    // Host1x are still alive: those states are built on top of them.
    if (gpu != nullptr) {
        gpu->NotifyShutdown();
        gpu->ShutdownThread();
    }
    nvdrv_server.ReleaseGpuState();
    gpu.reset();
    window.reset();
    device_memory.reset();
    connection.channel.reset();

    const int exit_code = reader_exit.load(std::memory_order_relaxed);
    std::printf("SUYU_GFX EXIT code=%d\n", exit_code);
    std::fflush(stdout);
    return exit_code;
}
