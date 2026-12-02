// SPDX-FileCopyrightText: Copyright 2026 suyu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "game_settings.h"
#include "audio_core/audio_core.h"
#include "common/fs/fs.h"
#include "common/fs/fs_util.h"
#include "common/fs/path_util.h"
#include "common/logging.h"
#include "common/settings.h"
#include "common/settings_enums.h"
#include "common/string_util.h"
#include "core/arm/exclusive_monitor.h"
#include "core/core.h"
#include "core/arm/recomp/arm_recomp.h"

#include "launch_timestamp_cache.h"
#include "core/core_timing.h"
#include "core/cpu_manager.h"
#include "core/debugger/debugger.h"
#include "core/device_memory.h"
#include "core/file_sys/fs_filesystem.h"
#include "core/frontend/emu_window.h"
#include "core/file_sys/patch_manager.h"
#include "core/file_sys/registered_cache.h"
#include "core/file_sys/romfs_factory.h"
#include "core/file_sys/savedata_factory.h"
#include "core/file_sys/vfs/vfs_concat.h"
#include "core/file_sys/vfs/vfs_real.h"
#include "core/gpu_dirty_memory_manager.h"
#include "core/hle/kernel/k_memory_manager.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_resource_limit.h"
#include "core/hle/kernel/k_scheduler.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/physical_core.h"
#include "core/hle/service/acc/profile_manager.h"
#include "core/hle/service/am/applet_manager.h"
#include "core/hle/service/am/frontend/applets.h"
#include "core/hle/service/am/process_creation.h"
#include "core/hle/service/apm/apm_controller.h"
#include "core/hle/service/filesystem/filesystem.h"
#include "core/hle/service/glue/glue_manager.h"
#include "core/hle/service/glue/time/static.h"
#include "core/hle/service/psc/time/static.h"
#include "core/hle/service/psc/time/steady_clock.h"
#include "core/hle/service/psc/time/system_clock.h"
#include "core/hle/service/psc/time/time_zone_service.h"
#include "core/hle/service/service.h"
#include "core/hle/service/services.h"
#include "core/hle/service/set/system_settings_server.h"
#include "core/hle/service/sm/sm.h"
#include "core/internal_network/network.h"
#include "core/loader/loader.h"
#include "core/memory.h"
#include "core/memory/cheat_engine.h"
#include "core/perf_stats.h"
#include "core/reporter.h"
#include "core/tools/freezer.h"
#include "core/tools/renderdoc.h"
#include "hid_core/hid_core.h"
#include "network/network.h"
#include "video_core/gpu_backend.h"
#include "video_core/gpu_platform.h"
#include "video_core/host1x/host1x.h"
#include "video_core/renderer_base.h"
#include "video_core/video_core.h"

#ifdef _WIN32
// CreateProcessW() drives the split GPU path (SUYU_GFX_PROCESS). Deliberately included after the
// project headers, like main.cpp does: windows.h defines a pile of unprefixed macros (ERROR, IN,
// OUT, DELETE, CONST, interface, ...) that would otherwise rewrite the standard and project
// headers above. NOMINMAX keeps min/max out of the C++ library, and WIN32_LEAN_AND_MEAN stops
// windows.h from pulling in winsock.h behind asio's back.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
// POSIX process management for the split GPU path (D13). The child is started with fork+execve
// rather than posix_spawn because PR_SET_PDEATHSIG has to be set before exec; see
// docs/d13-multiplatform-process.md §3.2 and §6.4.
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/prctl.h>
#endif
#if defined(__ANDROID__)
#include <sys/system_properties.h>
#endif
#endif

#if defined(__ANDROID__)
// Implemented by the Android app image (src/android/app/src/main/jni/main.cpp). It returns the
// inherited write end of the socketpair the UI process reads presented AHardwareBuffer handles
// from. Weak so that Android builds without the app entry point (the libretro core) still link;
// without it the GPU process stays headless.
extern "C" int suyu_android_gfx_surface_fd() __attribute__((weak));
#endif

namespace Core {

namespace {

/// Virtual address space the guest arena reserves, and therefore the size the gfx process is told
/// to reserve for the imported guest memory. It must be at least as large as this process' own
/// reservation; 1 << 39 is the larger of the two layouts Core::DeviceMemory can pick
/// (device_memory.cpp: 1 << 38 with NCE, 1 << 39 otherwise). The gfx process only reserves address
/// space with it, so an over-estimate is free. HostMemory has no accessor for its virtual size and
/// adding one would touch src/common, which is outside P4: P5 should pass the exact value.
[[maybe_unused]] constexpr std::size_t kGuestVirtualReserveSize = 1ULL << 39;

/// Handle/pid of the `suyu_gfx` child started by the split GPU path.
///
/// The proxy owns the transport, not the process: the child has to be reaped after `gpu_core` is
/// gone, which is a different lifetime. `System::Impl` therefore declares this member before
/// `gpu_core`, so the proxy (and the shutdown frame it sends) is destroyed first.
///
/// The three phases -- Attach / IsAlive / Shutdown -- are the same on every platform; only the
/// primitive differs (process handle on Windows, pid elsewhere). D13 replaced the Windows-only
/// stub and the Toolhelp32 process scan with this one object.
class GfxChildProcess {
public:
    GfxChildProcess() = default;
    ~GfxChildProcess() {
        Shutdown();
    }

    GfxChildProcess(const GfxChildProcess&) = delete;
    GfxChildProcess& operator=(const GfxChildProcess&) = delete;

#ifdef _WIN32
    /// Takes ownership of the process handle returned by CreateProcess().
    void Attach(void* process_handle) {
        handle = process_handle;
    }

    /// True while the child is still running. False before a child was attached, after it exited,
    /// and after Shutdown() reaped it -- the watchdog must never stop emulation for a child this
    /// process already knows is gone.
    bool IsAlive() {
        if (handle == nullptr) {
            return false;
        }
        return WaitForSingleObject(static_cast<HANDLE>(handle), 0) == WAIT_TIMEOUT;
    }

    /// Waits for the child to exit, terminating it if it does not. Idempotent.
    void Shutdown() {
        if (handle == nullptr) {
            return;
        }
        HANDLE const process = static_cast<HANDLE>(handle);
        handle = nullptr;
        // The proxy has already sent kRemoteGpuMethodShutdown, so a healthy frontend leaves on
        // its own; the wait exists only so a wedged one cannot outlive the emulator.
        if (WaitForSingleObject(process, 3000) == WAIT_TIMEOUT) {
            LOG_WARNING(Core, "suyu_gfx did not exit within 3 s; terminating it");
            TerminateProcess(process, 1);
        }
        CloseHandle(process);
    }

private:
    void* handle{};
#else
    /// Takes ownership of the pid returned by fork(). Ownership means waitpid() is called exactly
    /// once, either from IsAlive() or from Shutdown().
    void Attach(int process_id) {
        std::scoped_lock lock{mutex};
        pid = process_id;
        reaped = process_id <= 0;
    }

    /// True while the child is still running. Reaps a child that has exited, so a later
    /// Shutdown() never waits on a recycled pid. Called from the frontend's watchdog thread, hence
    /// the lock: Attach()/Shutdown() run on the emulation thread.
    bool IsAlive() {
        std::scoped_lock lock{mutex};
        if (pid <= 0 || reaped) {
            return false;
        }
        for (;;) {
            int status = 0;
            const pid_t result = ::waitpid(pid, &status, WNOHANG);
            if (result == pid) {
                // Exited, and reaped here.
                reaped = true;
                return false;
            }
            if (result == 0) {
                return true;
            }
            if (errno == EINTR) {
                continue;
            }
            // ECHILD (already reaped elsewhere) or any other error: the pid cannot be observed
            // any more, so a broken waitpid must not keep a dead child "alive" in the watchdog.
            reaped = true;
            return false;
        }
    }

    /// Waits for the child to exit, killing it if it does not. Idempotent.
    void Shutdown() {
        std::scoped_lock lock{mutex};
        if (pid <= 0) {
            return;
        }
        if (!reaped) {
            // The proxy has already sent kRemoteGpuMethodShutdown, so a healthy frontend leaves on
            // its own; the wait exists only so a wedged one cannot outlive the emulator.
            constexpr int kWaitMs = 3000;
            constexpr int kStepMs = 10;
            for (int waited = 0; waited < kWaitMs; waited += kStepMs) {
                int status = 0;
                const pid_t result = ::waitpid(pid, &status, WNOHANG);
                if (result == pid || (result < 0 && errno != EINTR)) {
                    // Exited, or ECHILD (already reaped): either way there is nothing left to wait
                    // for.
                    reaped = true;
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(kStepMs));
            }
            if (!reaped) {
                LOG_WARNING(Core, "suyu_gfx (pid {}) did not exit within 3 s; killing it", pid);
                ::kill(pid, SIGKILL);
                int status = 0;
                // Reap the corpse so no zombie is left in the emulator's process table.
                while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
                }
                reaped = true;
            }
        }
        pid = 0;
        reaped = true;
    }

private:
    std::mutex mutex;
    int pid{};
    bool reaped{true};
#endif
};

#ifdef _WIN32

/// @brief Opens an inheritable handle the frontend can use for stdout and stderr.
///
/// The child keeps the handle open for its whole lifetime and the kernel keeps the file object
/// alive, so the parent only needs its copy during CreateProcess(). CREATE_ALWAYS gives every
/// launch a fresh archive instead of appending to a previous crash.
HANDLE OpenGfxStdoutArchive(const std::filesystem::path& path) {
    SECURITY_ATTRIBUTES security{};
    security.nLength = sizeof(security);
    security.bInheritHandle = TRUE;
    security.lpSecurityDescriptor = nullptr;

    return CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &security,
                       CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
}

/// @brief Opens an inheritable handle for the frontend's standard input.
///
/// The emulator is usually a GUI process with no usable stdin, but STARTF_USESTDHANDLES expects a
/// valid inheritable handle for all three slots; the NUL device is always readable and writable.
HANDLE OpenGfxStdInput() {
    SECURITY_ATTRIBUTES security{};
    security.nLength = sizeof(security);
    security.bInheritHandle = TRUE;
    security.lpSecurityDescriptor = nullptr;

    return CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                       &security, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
}

#else // ^^^ Windows ^^^ vvv POSIX vvv

/// @brief Starts the GPU process and returns its pid, or -1 (and fills `error`) on failure.
///
/// Everything the child needs is built before fork(); between fork() and execve() only
/// async-signal-safe functions are called. See docs/d13-multiplatform-process.md §6.4.
///
/// `arguments` excludes argv[0]; it is prepended here from `executable`. `backing_fd` and
/// `surface_fd` are inherited descriptors that must stay open across exec: the child clears their
/// FD_CLOEXEC itself, so the parent's flags are never modified. `set_gfx_role` adds
/// SUYU_GFX_CHILD=1 to the child's environment (Android: re-execute the app image in GPU role).
int SpawnGfxProcess(const std::filesystem::path& executable,
                    const std::vector<std::string>& arguments, bool set_gfx_role, int backing_fd,
                    int surface_fd, const std::filesystem::path& stdout_archive,
                    std::string& error) {
    // stdin: the emulator is usually a GUI process with no usable stdin, and the frontend never
    // reads it. /dev/null is the POSIX equivalent of the Windows NUL device.
    const int stdin_fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    // stdout/stderr: a crash that never reaches Log::Stop() still leaves its last markers behind.
    // O_TRUNC gives every launch a fresh archive instead of appending to a previous crash.
    const int stdout_fd =
        ::open(stdout_archive.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    // Read errno before any other call can overwrite it (Common::FS::PathToUTF8String allocates).
    const int stdout_error = stdout_fd < 0 ? errno : 0;
    if (stdout_fd < 0) {
        LOG_WARNING(Core,
                    "Could not open the suyu_gfx stdout archive ('{}', error {}); the process' "
                    "stdout/stderr stay unredirected",
                    Common::FS::PathToUTF8String(stdout_archive), stdout_error);
    }

    // argv is built here so the child never allocates. The strings live in this frame until
    // execve() has replaced the address space.
    std::vector<char*> argv;
    argv.reserve(arguments.size() + 2);
    argv.push_back(const_cast<char*>(executable.c_str()));
    for (const auto& argument : arguments) {
        argv.push_back(const_cast<char*>(argument.c_str()));
    }
    argv.push_back(nullptr);

    // envp: inherit the backend's environment (it carries LD_PRELOAD, the adrenotools variables,
    // the data directory overrides, ...), replacing only the role switch of a previous launch.
    std::string role_switch{"SUYU_GFX_CHILD=1"};
    std::vector<char*> envp;
    for (char** entry = environ; entry != nullptr && *entry != nullptr; ++entry) {
        if (set_gfx_role && std::strncmp(*entry, "SUYU_GFX_CHILD=", 15) == 0) {
            continue;
        }
        envp.push_back(*entry);
    }
    if (set_gfx_role) {
        envp.push_back(role_switch.data());
    }
    envp.push_back(nullptr);

    const pid_t child = ::fork();
    if (child < 0) {
        error = std::strerror(errno);
        if (stdin_fd >= 0) {
            ::close(stdin_fd);
        }
        if (stdout_fd >= 0) {
            ::close(stdout_fd);
        }
        return -1;
    }

    if (child == 0) {
        // Child: async-signal-safe calls only, then execve(). Any failure exits with 127, which
        // the parent observes as a failed handshake and turns into the in-process fallback.
        if (stdin_fd >= 0) {
            ::dup2(stdin_fd, STDIN_FILENO);
            ::close(stdin_fd);
        }
        if (stdout_fd >= 0) {
            ::dup2(stdout_fd, STDOUT_FILENO);
            ::dup2(stdout_fd, STDERR_FILENO);
            ::close(stdout_fd);
        }
        // The descriptors are passed by number on the command line, so they must survive exec.
        // Clearing the flag here (instead of in the parent) keeps the parent's descriptor table
        // untouched and leaves no window in which another thread could inherit the descriptor.
        if (backing_fd >= 0) {
            ::fcntl(backing_fd, F_SETFD, 0);
        }
        if (surface_fd >= 0) {
            ::fcntl(surface_fd, F_SETFD, 0);
        }
#if defined(__linux__)
        // Linux and Android: the GPU process must never outlive the emulator. macOS has no
        // PDEATHSIG; there the child notices the closed channel instead (docs §6.3).
        ::prctl(PR_SET_PDEATHSIG, SIGTERM);
#endif
        ::execve(executable.c_str(), argv.data(), envp.data());
        ::_exit(127);
    }

    // Parent: the child owns its inherited copies now.
    if (stdin_fd >= 0) {
        ::close(stdin_fd);
    }
    if (stdout_fd >= 0) {
        ::close(stdout_fd);
    }
    return static_cast<int>(child);
}

#endif // ^^^ POSIX ^^^

/// @brief Absolute path of the GPU process image this platform launches.
///
/// Desktop: `suyu_gfx` (`.exe` on Windows) next to the emulator binary. Android: the app image the
/// running process was started from, which is re-executed in the GPU role -- see
/// docs/d13-multiplatform-process.md §3.3. Returns an empty path when the platform cannot name it
/// (Android without the SUYU_NATIVE_LIB_DIR environment variable).
[[nodiscard]] std::filesystem::path GfxProcessExecutablePath() {
#if defined(__ANDROID__)
    const char* const native_lib_dir = std::getenv("SUYU_NATIVE_LIB_DIR");
    if (native_lib_dir == nullptr || *native_lib_dir == '\0') {
        return {};
    }
    return std::filesystem::path{native_lib_dir} / "libsuyu.so";
#elif defined(_WIN32)
    return Common::FS::GetExeDirectory() / L"suyu_gfx.exe";
#else
    return Common::FS::GetExeDirectory() / "suyu_gfx";
#endif
}

/// @brief Human-readable name of the GPU process image, for log messages.
[[nodiscard]] const char* GfxProcessExecutableName() {
#if defined(__ANDROID__)
    return "libsuyu.so";
#elif defined(_WIN32)
    return "suyu_gfx.exe";
#else
    return "suyu_gfx";
#endif
}

/// @brief This process' id as an unsigned 32-bit value.
///
/// Used for the per-launch channel name, which must stay inside [A-Za-z0-9_.-]. Windows'
/// GetCurrentProcessId() is already a DWORD; POSIX pids are int and always positive.
[[nodiscard]] u32 CurrentProcessId() {
#ifdef _WIN32
    return ::GetCurrentProcessId();
#else
    return static_cast<u32>(::getpid());
#endif
}

} // Anonymous namespace

/// The emulator core's implementation of the narrow host-service interface the GPU stack sees.
/// video_core never learns that a Core::System exists; everything it needs from the core is
/// forwarded from here.
class SystemGpuPlatform final : public VideoCore::GpuPlatform {
public:
    explicit SystemGpuPlatform(System& system_) : system{system_} {}
    ~SystemGpuPlatform() override = default;

    bool IsPoweredOn() override {
        return system.IsPoweredOn();
    }

    void GatherGPUDirtyMemory(std::function<void(PAddr, std::size_t)>& callback) override {
        system.GatherGPUDirtyMemory(callback);
    }

    u64 GetGPUTicks() override {
        u64 gpu_tick = system.CoreTiming().GetGPUTicks();
        const Settings::GpuOverclock overclock = Settings::values.fast_gpu_time.GetValue();
        if (Settings::values.use_fast_gpu_time.GetValue() &&
            overclock != Settings::GpuOverclock::Normal) {
            gpu_tick /= 256 * u64(overclock);
        }
        return gpu_tick;
    }

    void EndGameFrame() override {
        system.GetPerfStats().EndGameFrame();
    }

    void RegisterHostThread() override {
        system.RegisterHostThread();
    }

private:
    System& system;
};

FileSys::VirtualFile GetGameFileFromPath(const FileSys::VirtualFilesystem& vfs,
                                         const std::string& path) {
    // To account for split 00+01+etc files.
    std::string dir_name;
    std::string filename;
    Common::SplitPath(path, &dir_name, &filename, nullptr);

    if (filename == "00") {
        const auto dir = vfs->OpenDirectory(dir_name, FileSys::OpenMode::Read);
        std::vector<FileSys::VirtualFile> concat;

        for (u32 i = 0; i < 0x10; ++i) {
            const auto file_name = fmt::format("{:02X}", i);
            auto next = dir->GetFile(file_name);

            if (next != nullptr) {
                concat.push_back(std::move(next));
            } else {
                next = dir->GetFile(file_name);

                if (next == nullptr) {
                    break;
                }

                concat.push_back(std::move(next));
            }
        }

        return FileSys::ConcatenatedVfsFile::MakeConcatenatedFile(dir->GetName(),
                                                                  std::move(concat));
    }

    if (Common::FS::IsDir(path)) {
        return vfs->OpenFile(path + "/main", FileSys::OpenMode::Read);
    }

    return vfs->OpenFile(path, FileSys::OpenMode::Read);
}

struct System::Impl {
    explicit Impl(System& system)
        : kernel{system}, fs_controller{system}, hid_core{kernel}, cpu_manager{system},
          reporter{system}, applet_manager{system}, frontend_applets{system}, profile_manager{},
          gpu_platform{system} {}

    u64 program_id;

    void Initialize(System& system) {
        device_memory.emplace();

        is_multicore = Settings::values.use_multi_core.GetValue();
        extended_memory_layout = Settings::values.memory_layout_mode.GetValue() != Settings::MemoryLayout::Memory_4Gb;

        core_timing.SetMulticore(is_multicore);
        core_timing.Initialize([&system]() { system.RegisterHostThread(); });

        // Create a default fs if one doesn't already exist.
        if (virtual_filesystem == nullptr) {
            virtual_filesystem = std::make_shared<FileSys::RealVfsFilesystem>();
        }
        if (content_provider == nullptr) {
            content_provider = std::make_unique<FileSys::ContentProviderUnion>();
        }

        // Create default implementations of applets if one is not provided.
        frontend_applets.SetDefaultAppletsIfMissing();

        auto const is_async_gpu = Settings::values.use_asynchronous_gpu_emulation.GetValue();

        kernel.SetMulticore(is_multicore);
        cpu_manager.SetMulticore(is_multicore);
        cpu_manager.SetAsyncGpu(is_async_gpu);
    }

    void ReinitializeIfNecessary(System& system) {
        const bool must_reinitialize =
            !device_memory.has_value() ||
            is_multicore != Settings::values.use_multi_core.GetValue() ||
            extended_memory_layout != (Settings::values.memory_layout_mode.GetValue() !=
                                       Settings::MemoryLayout::Memory_4Gb);

        if (!must_reinitialize) {
            return;
        }

        LOG_DEBUG(Kernel, "Re-initializing");

        is_multicore = Settings::values.use_multi_core.GetValue();
        extended_memory_layout =
            Settings::values.memory_layout_mode.GetValue() != Settings::MemoryLayout::Memory_4Gb;

        Initialize(system);
    }

    void RefreshTime(System& system) {
        if (!system.IsPoweredOn()) {
            return;
        }

        auto settings_service =
            system.ServiceManager().GetService<Service::Set::ISystemSettingsServer>("set:sys",
                                                                                    true);
        auto static_service_a =
            system.ServiceManager().GetService<Service::Glue::Time::StaticService>("time:a", true);

        auto static_service_s =
            system.ServiceManager().GetService<Service::PSC::Time::StaticService>("time:s", true);

        std::shared_ptr<Service::PSC::Time::SystemClock> user_clock;
        static_service_a->GetStandardUserSystemClock(&user_clock);

        std::shared_ptr<Service::PSC::Time::SystemClock> local_clock;
        static_service_a->GetStandardLocalSystemClock(&local_clock);

        std::shared_ptr<Service::PSC::Time::SystemClock> network_clock;
        static_service_s->GetStandardNetworkSystemClock(&network_clock);

        std::shared_ptr<Service::Glue::Time::TimeZoneService> timezone_service;
        static_service_a->GetTimeZoneService(&timezone_service);

        Service::PSC::Time::LocationName name{};
        auto new_name = Settings::GetTimeZoneString(Settings::values.time_zone_index.GetValue());
        std::memcpy(name.data(), new_name.data(), (std::min)(name.size(), new_name.size()));

        timezone_service->SetDeviceLocationName(name);

        u64 time_offset = 0;
        if (Settings::values.custom_rtc_enabled) {
            time_offset = Settings::values.custom_rtc_offset.GetValue();
        }

        const auto posix_time = std::chrono::system_clock::now().time_since_epoch();
        const u64 current_time =
            +std::chrono::duration_cast<std::chrono::seconds>(posix_time).count();
        const u64 new_time = current_time + time_offset;

        Service::PSC::Time::SystemClockContext context{};
        settings_service->SetUserSystemClockContext(context);
        user_clock->SetCurrentTime(new_time);

        local_clock->SetCurrentTime(new_time);

        network_clock->GetSystemClockContext(&context);
        settings_service->SetNetworkSystemClockContext(context);
        network_clock->SetCurrentTime(new_time);
    }

    void Run() {
        std::unique_lock<std::mutex> lk(suspend_guard);

        kernel.SuspendEmulation(false);
        core_timing.SyncPause(false);
        is_paused.store(false, std::memory_order_relaxed);
    }

    void Pause() {
        std::unique_lock<std::mutex> lk(suspend_guard);

        core_timing.SyncPause(true);
        kernel.SuspendEmulation(true);
        is_paused.store(true, std::memory_order_relaxed);
    }

    bool IsPaused() const {
        return is_paused.load(std::memory_order_relaxed);
    }

    std::unique_lock<std::mutex> StallApplication() {
        std::unique_lock<std::mutex> lk(suspend_guard);
        kernel.SuspendEmulation(true);
        core_timing.SyncPause(true);
        return lk;
    }

    void UnstallApplication() {
        if (!IsPaused()) {
            core_timing.SyncPause(false);
            kernel.SuspendEmulation(false);
        }
    }

    void SetNVDECActive(bool is_nvdec_active) {
        nvdec_active = is_nvdec_active;
    }

    bool GetNVDECActive() {
        return nvdec_active;
    }

    void InitializeDebugger(System& system, u16 port) {
        debugger.emplace(system, port);
    }

    void InitializeKernel(System& system) {
        LOG_DEBUG(Core, "initialized OK");

        // Setting changes may require a full system reinitialization (e.g., disabling multicore).
        ReinitializeIfNecessary(system);

        kernel.Initialize();
        cpu_manager.Initialize();
    }

    /// P4's opt-in switch for the split GPU path. `Settings::values` has no `gfx_process_mode` yet
    /// (adding one means touching the Qt UI), so the environment drives it: SUYU_GFX_PROCESS=1
    /// enables it, unset / empty / "0" leaves the single-process path untouched, and any other
    /// value is refused with a warning rather than silently enabling a half-finished path. P5 is
    /// expected to replace this with the real setting.
    ///
    /// Android apps have no shell environment, so there the same opt-in is also accepted from the
    /// `debug.suyu.gfx_process` system property (adb shell setprop ... 1, then restart the app).
    /// The environment wins when it is set, so an explicit SUYU_GFX_PROCESS=0 disables the path.
    [[nodiscard]] static bool GfxProcessModeRequested() {
        const char* value = std::getenv("SUYU_GFX_PROCESS");
#if defined(__ANDROID__)
        char property[PROP_VALUE_MAX]{};
#endif
        if (value == nullptr || *value == '\0') {
#if defined(__ANDROID__)
            if (__system_property_get("debug.suyu.gfx_process", property) <= 0) {
                return false;
            }
            value = property;
#else
            return false;
#endif
        }
        if (std::strcmp(value, "0") == 0) {
            return false;
        }
        if (std::strcmp(value, "1") != 0) {
            LOG_WARNING(Core, "Ignoring SUYU_GFX_PROCESS='{}': only '1' enables the split GPU path",
                        value);
            return false;
        }
        return true;
    }

    /// Creates the application process' GPU. Every failure of the split path falls back to the
    /// in-process GPU here, so a bad launch can never turn a working single-process run into a
    /// startup failure.
    std::unique_ptr<VideoCore::GpuBackend> CreateGpuBackend(System& system,
                                                            Frontend::EmuWindow& emu_window) {
        // Always derived from this call, never carried over from a previous load.
        using_remote_gpu = false;
        if (GfxProcessModeRequested()) {
            if (auto remote = TryCreateRemoteGpu(system, emu_window)) {
                using_remote_gpu = true;
                return remote;
            }
            LOG_WARNING(Core, "SUYU_GFX_PROCESS is set but the split GPU path failed; "
                              "starting the in-process GPU instead");
        }
        return VideoCore::CreateGPU(emu_window, gpu_platform, *device_memory);
    }

    /// Spawns the GPU process and attaches the proxy to it. Returns nullptr on any failure, which
    /// the caller turns into the in-process fallback; the child, if it was started at all, is
    /// reaped before returning. `emu_window` supplies the presentation layout on Android.
    std::unique_ptr<VideoCore::GpuBackend> TryCreateRemoteGpu(
        System& system, [[maybe_unused]] Frontend::EmuWindow& emu_window) {
        // The frontend maps the very same guest physical memory, so the arena must be shareable.
        const Common::BackingDescriptor backing = device_memory->buffer.ExportBacking();
        if (backing.native_handle == nullptr || backing.size == 0) {
            LOG_ERROR(Core, "The guest memory arena has no shareable backing store; {} cannot map "
                            "it",
                      GfxProcessExecutableName());
            return nullptr;
        }

        // The image is expected next to the emulator binary on desktop, and is the app image
        // itself on Android. See docs/d13-multiplatform-process.md §3.3.
        const std::filesystem::path exe_path = GfxProcessExecutablePath();
        if (exe_path.empty()) {
            LOG_ERROR(Core, "Cannot locate {}: the platform did not report its directory",
                      GfxProcessExecutableName());
            return nullptr;
        }
        if (!Common::FS::IsFile(exe_path)) {
            LOG_ERROR(Core, "{} was not found ('{}')", GfxProcessExecutableName(),
                      Common::FS::PathToUTF8String(exe_path));
            return nullptr;
        }

        // Log layout for the split run. The GPU process gets its own file in the same directory as
        // this process' log; it must not be suyu_log.txt because Common::Log's FileBackend renames
        // an existing log to *.old.txt and then truncates the file, so a second writer would
        // rotate or destroy the backend's log while this process still has it open.
        //
        // The absolute path is passed on the command line: the GPU process resolves its own data
        // directory (portable "user" next to the binary, otherwise the platform's app data) and
        // would pick a different place than this process when a custom user directory is set.
        const std::filesystem::path log_dir =
            Common::FS::GetSuyuPath(Common::FS::SuyuPath::LogDir);
        const std::filesystem::path gfx_log_file = log_dir / "suyu_gfx_log.txt";
        const std::filesystem::path gfx_stdout_file = log_dir / "suyu_gfx_stdout.log";
        void(Common::FS::CreateDirs(log_dir));
        LOG_INFO(Core, "{} log: '{}' (stdout/stderr archive: '{}')", GfxProcessExecutableName(),
                 Common::FS::PathToUTF8String(gfx_log_file),
                 Common::FS::PathToUTF8String(gfx_stdout_file));

        // Unique per launch: a relaunch must not collide with the channel/socket of a frontend
        // that has not finished exiting yet. Channel names allow [A-Za-z0-9_.-] only.
        static std::atomic<u32> launch_index{};
        const std::string channel_name =
            fmt::format("suyu_gfx_{}_{}", CurrentProcessId(),
                        launch_index.fetch_add(1, std::memory_order_relaxed));

#ifdef _WIN32
        // The frontend receives the section handle by value on its command line, so the handle has
        // to be inheritable across CreateProcess() and only across it: leaving a host-owned handle
        // inheritable would leak it into every child the UI spawns later.
        HANDLE const backing_handle = static_cast<HANDLE>(backing.native_handle);
        if (SetHandleInformation(backing_handle, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT) ==
            FALSE) {
            LOG_ERROR(Core, "Failed to make the guest memory handle inheritable (error {})",
                      GetLastError());
            return nullptr;
        }

        // Launch contract shared with the frontend; the numbers are u64 decimals. The channel name
        // is restricted to [A-Za-z0-9_.-] by the transport, so a byte-wise widening is exact. The
        // log path is quoted: a custom user directory may contain spaces.
        const std::wstring command_line =
            L"\"" + exe_path.wstring() + L"\" --gfx-channel " +
            std::wstring(channel_name.begin(), channel_name.end()) + L" --gfx-backing " +
            std::to_wstring(reinterpret_cast<u64>(backing_handle)) + L" --gfx-backing-size " +
            std::to_wstring(static_cast<u64>(backing.size)) + L" --gfx-virtual-size " +
            std::to_wstring(static_cast<u64>(kGuestVirtualReserveSize)) + L" --gfx-log-file \"" +
            gfx_log_file.wstring() + L"\"";

        // The frontend's stdout/stderr are archived in the log directory: a crash that never
        // reaches Log::Stop() still leaves its startup markers and any stderr text behind, and
        // CREATE_NO_WINDOW means there is no console that could show them otherwise.
        HANDLE std_output = OpenGfxStdoutArchive(gfx_stdout_file);
        HANDLE std_input = INVALID_HANDLE_VALUE;
        bool close_std_input = false;
        const DWORD stdout_archive_error =
            std_output == INVALID_HANDLE_VALUE ? GetLastError() : 0;
        if (std_output == INVALID_HANDLE_VALUE) {
            LOG_WARNING(Core, "Could not open the {} stdout archive ('{}', error {}); the "
                              "frontend's stdout/stderr stay unredirected",
                        GfxProcessExecutableName(),
                        Common::FS::PathToUTF8String(gfx_stdout_file), stdout_archive_error);
        }

        STARTUPINFOW startup_info{};
        startup_info.cb = sizeof(startup_info);
        if (std_output != INVALID_HANDLE_VALUE) {
            std_input = OpenGfxStdInput();
            close_std_input = std_input != INVALID_HANDLE_VALUE;
            if (!close_std_input) {
                const DWORD std_input_error = GetLastError();
                // The NUL device never fails in practice, but STARTF_USESTDHANDLES wants a valid
                // handle in every slot. Borrow this process' stdin, and the archive handle as a
                // last resort: the frontend never reads stdin. A borrowed handle is not closed.
                std_input = GetStdHandle(STD_INPUT_HANDLE);
                if (std_input == nullptr || std_input == INVALID_HANDLE_VALUE) {
                    std_input = std_output;
                }
                LOG_WARNING(Core, "Could not open NUL for the {} stdin (error {}); using the "
                                  "inherited standard handle instead",
                            GfxProcessExecutableName(), std_input_error);
            }
            startup_info.dwFlags |= STARTF_USESTDHANDLES;
            startup_info.hStdInput = std_input;
            startup_info.hStdOutput = std_output;
            startup_info.hStdError = std_output;
        }

        PROCESS_INFORMATION process_info{};
        // CreateProcessW() may write into the command line buffer, so it cannot be a temporary.
        std::wstring mutable_command_line = command_line;
        // The default frontend is headless, so its console must not pop up; P6's window is created
        // by the child itself, which CREATE_NO_WINDOW does not prevent.
        const BOOL created =
            CreateProcessW(exe_path.c_str(), mutable_command_line.data(), nullptr, nullptr,
                           /*bInheritHandles=*/TRUE, CREATE_NO_WINDOW, nullptr, nullptr,
                           &startup_info, &process_info);
        const DWORD create_error = created != FALSE ? 0 : GetLastError();
        // Restore the handle's flag whether or not the spawn worked.
        SetHandleInformation(backing_handle, HANDLE_FLAG_INHERIT, 0);
        // The child owns its inherited copies now; the parent's handles are not needed.
        if (close_std_input) {
            CloseHandle(std_input);
        }
        if (std_output != INVALID_HANDLE_VALUE) {
            CloseHandle(std_output);
        }
        if (created == FALSE) {
            LOG_ERROR(Core, "Failed to start {} (error {})", GfxProcessExecutableName(),
                      create_error);
            return nullptr;
        }
        CloseHandle(process_info.hThread);
        gfx_child.Attach(process_info.hProcess);
        LOG_INFO(Core, "Started {} (pid {}) on channel '{}'", GfxProcessExecutableName(),
                 process_info.dwProcessId, channel_name);
#else
        const int backing_fd =
            static_cast<int>(reinterpret_cast<std::intptr_t>(backing.native_handle));
        if (backing_fd <= 0) {
            LOG_ERROR(Core, "The guest memory backing has no usable descriptor (fd {})", backing_fd);
            return nullptr;
        }

        // Launch contract shared with the frontend; the numbers are decimal. execve() takes the
        // argv array as-is, so paths with spaces need no quoting here.
        std::vector<std::string> arguments{
            "--gfx-channel",      channel_name,
            "--gfx-backing",      std::to_string(backing_fd),
            "--gfx-backing-size", std::to_string(static_cast<u64>(backing.size)),
            "--gfx-virtual-size", std::to_string(static_cast<u64>(kGuestVirtualReserveSize)),
            "--gfx-log-file",     Common::FS::PathToUTF8String(gfx_log_file),
        };

        int surface_fd = -1;
#if defined(__ANDROID__)
        // Android re-executes the app image and switches role through the environment; the
        // desktop POSIX executable has its own main() and needs no switch.
        constexpr bool kAndroidRoleSwitch = true;

        // Presentation: the UI process reads AHardwareBuffer handles from a socket this process
        // already owns, so the GPU process only has to inherit it and render at the same layout.
        if (suyu_android_gfx_surface_fd != nullptr) {
            surface_fd = suyu_android_gfx_surface_fd();
        }
        if (surface_fd < 0) {
            LOG_WARNING(Core,
                        "No Android hardware-buffer socket is available; the GPU process will be "
                        "headless and nothing will be presented");
        } else {
            const u32 layout_width = emu_window.GetFramebufferLayout().width;
            const u32 layout_height = emu_window.GetFramebufferLayout().height;
            arguments.insert(arguments.end(),
                             {"--gfx-surface-fd", std::to_string(surface_fd),
                              "--gfx-surface-width",
                              std::to_string(layout_width == 0 ? 1280 : layout_width),
                              "--gfx-surface-height",
                              std::to_string(layout_height == 0 ? 720 : layout_height)});
        }
#else
        constexpr bool kAndroidRoleSwitch = false;
#endif
        std::string spawn_error;
        const int child = SpawnGfxProcess(exe_path, arguments, kAndroidRoleSwitch, backing_fd,
                                         surface_fd, gfx_stdout_file, spawn_error);
        if (child < 0) {
            LOG_ERROR(Core, "Failed to start {}: {}", GfxProcessExecutableName(), spawn_error);
            return nullptr;
        }
        gfx_child.Attach(child);
        LOG_INFO(Core, "Started {} (pid {}) on channel '{}'", GfxProcessExecutableName(), child,
                 channel_name);
#endif

        // Handshake. The proxy retries for ~10 s, which also covers a child that failed in exec
        // (it exits with 127 and never answers).
        auto remote =
            VideoCore::CreateRemoteGPU(channel_name, system.GetApplicationProcessBuildID());
        if (!remote) {
            LOG_ERROR(Core, "{} started but did not answer on channel '{}'; stopping it",
                      GfxProcessExecutableName(), channel_name);
            gfx_child.Shutdown();
            return nullptr;
        }
        return remote;
    }

    SystemResultStatus SetupForApplicationProcess(System& system, Frontend::EmuWindow& emu_window) {
        // The GPU backend owns Host1x (and therefore the GMMU/SMMU), so creating the GPU creates
        // the Host1x instance too. There is no separate host1x_core member any more.
        LOG_INFO(Core, "SetupForApplicationProcess: CreateGPU (owns Host1x)");
        gpu_core = CreateGpuBackend(system, emu_window);
        if (!gpu_core)
            return SystemResultStatus::ErrorVideoCore;
        LOG_INFO(Core, "SetupForApplicationProcess: CreateGPU done");

        audio_core.emplace(system);
        LOG_INFO(Core, "SetupForApplicationProcess: audio_core done");

        service_manager = std::make_shared<Service::SM::ServiceManager>(kernel);
        LOG_INFO(Core, "SetupForApplicationProcess: service_manager done");
        services.emplace(service_manager, system, stop_event.get_token());
        LOG_INFO(Core, "SetupForApplicationProcess: services done");

        is_powered_on = true;
        exit_locked = false;
        exit_requested = false;

        if (Settings::values.enable_renderdoc_hotkey) {
            renderdoc_api.emplace();
        }

        LOG_DEBUG(Core, "Initialized OK");

        return SystemResultStatus::Success;
    }

    SystemResultStatus Load(System& system, Frontend::EmuWindow& emu_window,
                            const std::string& filepath,
                            Service::AM::FrontendAppletParameters& params,
                            FileSys::VirtualFile game_file = nullptr) {
        InitializeKernel(system);

        // A caller-supplied file (such as a decrypting view) replaces the one at filepath,
        // for the game card as well.
        const auto file =
            game_file ? game_file : GetGameFileFromPath(virtual_filesystem, filepath);

        // Create the application process
        Loader::ResultStatus load_result{};
        std::vector<u8> control;
        auto process = Service::AM::CreateApplicationProcess(control, app_loader, load_result, system, file, params.program_id, params.program_index);
        if (load_result != Loader::ResultStatus::Success) {
            LOG_CRITICAL(Core, "Failed to load ROM (Error {})!", load_result);
            // A service process finalizes its kernel process when it is destroyed, and that
            // touches the kernel's object containers - so it has to be released while they still
            // exist, i.e. before ShutdownMainProcess() tears the kernel down.
            process.reset();
            ShutdownMainProcess();
            return SystemResultStatus(u32(SystemResultStatus::ErrorLoader) + u32(load_result));
        }

        if (!app_loader) {
            LOG_CRITICAL(Core, "Failed to obtain loader for {}!", filepath);
            return SystemResultStatus::ErrorGetLoader;
        }

        if (app_loader->ReadProgramId(params.program_id) != Loader::ResultStatus::Success) {
            LOG_ERROR(Core, "Failed to find program id for ROM!");
        }

        std::string name = "Unknown program";
        if (app_loader->ReadTitle(name) != Loader::ResultStatus::Success) {
            LOG_ERROR(Core, "Failed to read title for ROM!");
        }

        LOG_INFO(Core, "Loading {} ({:016X}) ...", name, params.program_id);

        // Expose program id to dump sites and other global readers.
        Settings::SetCurrentProgramID(params.program_id);

        // Track launch time for frontend launches
        LaunchTimestampCache::SaveLaunchTimestamp(params.program_id);

        // Make the process created be the application
        LOG_INFO(Core, "Load: calling kernel.MakeApplicationProcess");
        kernel.MakeApplicationProcess(process->GetHandle());
        LOG_INFO(Core, "Load: kernel.MakeApplicationProcess returned");

        // Loader inventory is complete here; publication below may immediately
        // make guest threads runnable on the window-system thread.
        if (HasRecompPrepareCallback()) {
            Loader::AppLoader::Modules modules;
            if (app_loader->ReadNSOModules(modules) != Loader::ResultStatus::Success) {
                LOG_CRITICAL(Core, "Static-image preparation failed before process publication");
                ShutdownMainProcess();
                return SystemResultStatus::ErrorLoader;
            }
            RecompModules recomp_modules;
            for (const auto& [addr, info] : modules) {
                recomp_modules.emplace(addr, info.name);
            }
            if (!PrepareRecompProcess(*process->GetHandle(), recomp_modules)) {
                LOG_CRITICAL(Core, "Static-image preparation failed before process publication");
                ShutdownMainProcess();
                return SystemResultStatus::ErrorLoader;
            }
        }

        // Set up the rest of the system.
        SystemResultStatus init_result{SetupForApplicationProcess(system, emu_window)};
        if (init_result != SystemResultStatus::Success) {
            LOG_CRITICAL(Core, "Failed to initialize system (Error {})!", int(init_result));
            process.reset();
            ShutdownMainProcess();
            return init_result;
        }

        // Initialize cheat engine
        if (cheat_engine) {
            cheat_engine->Initialize();
        }

        // Register with applet manager
        // All threads are started, begin main process execution, now that we're in the clear
        LOG_INFO(Core, "SetupForApplicationProcess: calling CreateAndInsertByFrontendAppletParameters");
        applet_manager.CreateAndInsertByFrontendAppletParameters(std::move(process), params);
        LOG_INFO(Core, "SetupForApplicationProcess: CreateAndInsertByFrontendAppletParameters returned");

        if (Settings::values.gamecard_inserted) {
            if (Settings::values.gamecard_current_game) {
                fs_controller.SetGameCard(game_file ? game_file
                                                    : GetGameFileFromPath(virtual_filesystem,
                                                                          filepath));
            } else if (!Settings::values.gamecard_path.GetValue().empty()) {
                const auto& gamecard_path = Settings::values.gamecard_path.GetValue();
                fs_controller.SetGameCard(GetGameFileFromPath(virtual_filesystem, gamecard_path));
            }
        }

        perf_stats.emplace(params.program_id);
        // Reset counters and set time origin to current frame
        GetAndResetPerfStats();
        perf_stats->BeginSystemFrame();

        const FileSys::PatchManager pm(params.program_id, system.GetFileSystemController(), system.GetContentProvider());
        auto const metadata = pm.GetControlMetadata();
        std::string title_version = metadata.first != nullptr ? metadata.first->GetVersionString() : "";

        if (app_loader->ReadProgramId(program_id) != Loader::ResultStatus::Success) {
            LOG_ERROR(Core, "Failed to find program id for ROM");
        }

        // The environment (renderer vendor and OS) has to be read from the renderer's own process.
        // In split mode the renderer lives in suyu_gfx, so this process cannot apply per-game
        // overrides; P5 forwards the vendor string over the channel. Logged instead of silently
        // skipped so a missing override in split mode is explainable from the log.
        if (using_remote_gpu) {
            LOG_WARNING(Core, "Split GPU mode: per-game overrides are not applied, the renderer "
                              "lives in suyu_gfx");
        } else {
            GameSettings::LoadOverrides(program_id, gpu_core->Renderer());
        }
        if (auto room_member = Network::GetRoomMember().lock()) {
            Network::GameInfo game_info;
            game_info.name = name;
            game_info.id = params.program_id;
            game_info.version = title_version;
            room_member->SendGameInfo(game_info);
        }
        return SystemResultStatus::Success;
    }

    void ShutdownMainProcess() {
        SetShuttingDown(true);

        // Reset per-game flags
        Settings::values.use_squashed_iterated_blend = false;

        is_powered_on = false;
        exit_locked = false;
        exit_requested = false;
        if (gpu_core)
            gpu_core->NotifyShutdown();

        stop_event.request_stop();
        core_timing.SyncPause(false);
        Network::CancelPendingSocketOperations();
        kernel.SuspendEmulation(true);
        // Closing the nvdrv sessions unmaps their buffers from device memory, so the GPU
        // thread must be done with queued command lists before the services go away.
        if (gpu_core) {
            gpu_core->ShutdownThread();
        }
        kernel.CloseServices();
        kernel.ShutdownCores();
        services.reset();
        service_manager.reset();
        fs_controller.Reset();
        cheat_engine.reset();
        core_timing.ClearPendingEvents();
        app_loader.reset();
        audio_core.reset();
        gpu_core.reset();
        // Destroying the proxy above sent kRemoteGpuMethodShutdown and dropped the channel; this
        // waits for the gfx process to follow (and terminates it if it does not). No-op unless the
        // split path was used.
        gfx_child.Shutdown();
        using_remote_gpu = false;
        perf_stats.reset();
        cpu_manager.Shutdown();
        debugger.reset();
        kernel.Shutdown();
        stop_event = {};
        Network::RestartSocketOperations();

        if (auto room_member = Network::GetRoomMember().lock()) {
            Network::GameInfo game_info{};
            room_member->SendGameInfo(game_info);
        }

        // Reset all glue registrations
        arp_manager.ResetAll();

        LOG_DEBUG(Core, "Shutdown OK");
    }

    bool IsShuttingDown() const {
        return is_shutting_down;
    }

    void SetShuttingDown(bool shutting_down) {
        is_shutting_down = shutting_down;
    }

    Loader::ResultStatus GetGameName(std::string& out) const {
        return app_loader ? app_loader->ReadTitle(out) : Loader::ResultStatus::ErrorNotInitialized;
    }

    PerfStatsResults GetAndResetPerfStats() {
        return perf_stats->GetAndResetStats(core_timing.GetGlobalTimeUs());
    }

    Timing::CoreTiming core_timing;
    Kernel::KernelCore kernel;
    /// RealVfsFilesystem instance
    FileSys::VirtualFilesystem virtual_filesystem;
    Service::FileSystem::FileSystemController fs_controller;
    Core::HID::HIDCore hid_core;
    CpuManager cpu_manager;
    Reporter reporter;
    /// Applets
    Service::AM::AppletManager applet_manager;
    Service::AM::Frontend::FrontendAppletHolder frontend_applets;
    /// APM (Performance) services
    Service::APM::Controller apm_controller{core_timing};
    /// Service State
    Service::Glue::ARPManager arp_manager;
    Service::Account::ProfileManager profile_manager;
    /// Network instance
    Network::NetworkInstance network_instance;
    Core::SpeedLimiter speed_limiter;
    ExecuteProgramCallback execute_program_callback;
    ExitCallback exit_callback;

    std::optional<Service::Services> services;
    std::optional<Core::Debugger> debugger;
    std::optional<Service::KernelHelpers::ServiceContext> general_channel_context;
    std::optional<Service::Event> general_channel_event;
    std::optional<Core::PerfStats> perf_stats;
    std::optional<Core::DeviceMemory> device_memory;
    std::optional<AudioCore::AudioCore> audio_core;
    std::optional<Memory::CheatEngine> cheat_engine;
    std::optional<Tools::Freezer> memory_freezer;
    std::optional<Tools::RenderdocAPI> renderdoc_api;

    /// Host services handed to the GPU stack. Declared before `gpu_core` so that it outlives the
    /// GPU backend that references it.
    SystemGpuPlatform gpu_platform;
    /// Child process of the split GPU path. Declared before `gpu_core` so that the proxy -- and
    /// the shutdown frame it sends -- is destroyed before the child is reaped.
    GfxChildProcess gfx_child;
    std::unique_ptr<VideoCore::GpuBackend> gpu_core;
    /// True only while `gpu_core` is the remote proxy. Never set on the single-process path.
    bool using_remote_gpu{};

    std::array<Core::GPUDirtyMemoryManager, Core::Hardware::NUM_CPU_CORES> gpu_dirty_memory_managers;
    std::vector<std::vector<u8>> user_channel;
    std::vector<std::vector<u8>> general_channel;

    std::array<u64, Core::Hardware::NUM_CPU_CORES> dynarmic_ticks{};
    std::array<u8, 0x20> build_id{};

    /// Service manager
    std::shared_ptr<Service::SM::ServiceManager> service_manager;
    /// ContentProviderUnion instance
    std::unique_ptr<FileSys::ContentProviderUnion> content_provider;
    std::optional<u32> application_version_override;
    std::string application_display_version_override;
    /// AppLoader used to load the current executing application
    std::unique_ptr<Loader::AppLoader> app_loader;
    std::stop_source stop_event;

    mutable std::mutex suspend_guard;
    std::mutex general_channel_mutex;
    std::atomic_bool is_paused{};
    std::atomic_bool is_shutting_down{};
    std::atomic_bool is_powered_on{};
    bool is_multicore : 1 = false;
    bool extended_memory_layout : 1 = false;
    bool exit_locked : 1 = false;
    bool exit_requested : 1 = false;
    bool nvdec_active : 1 = false;

    void EnsureGeneralChannelInitialized(System& system) {
        if (!general_channel_event) {
            general_channel_context.emplace(system, "GeneralChannel");
            general_channel_event.emplace(*general_channel_context);
        }
    }
};

System::System() : impl{std::make_unique<Impl>(*this)} {}

System::~System() {
    // Timing callbacks use the kernel, which is destroyed before core_timing
    // during the default Impl member teardown.
    impl->core_timing.Reset();
}

CpuManager& System::GetCpuManager() {
    return impl->cpu_manager;
}

const CpuManager& System::GetCpuManager() const {
    return impl->cpu_manager;
}

void System::Initialize() {
    impl->Initialize(*this);
}

void System::Run() {
    impl->Run();
}

void System::Pause() {
    impl->Pause();
}

bool System::IsPaused() const {
    return impl->IsPaused();
}

void System::ShutdownMainProcess() {
    impl->ShutdownMainProcess();
}

bool System::IsSplitGpuProcessRequested() {
    return Impl::GfxProcessModeRequested();
}

bool System::IsGfxProcessAvailable() {
    const std::filesystem::path exe_path = GfxProcessExecutablePath();
    return !exe_path.empty() && Common::FS::IsFile(exe_path);
}

bool System::IsGfxChildProcessAlive() {
    return impl->gfx_child.IsAlive();
}

bool System::IsShuttingDown() const {
    return impl->IsShuttingDown();
}

void System::SetShuttingDown(bool shutting_down) {
    impl->SetShuttingDown(shutting_down);
}

void System::DetachDebugger() {
    if (impl->debugger) {
        impl->debugger->NotifyShutdown();
    }
}

std::unique_lock<std::mutex> System::StallApplication() {
    return impl->StallApplication();
}

void System::UnstallApplication() {
    impl->UnstallApplication();
}

void System::SetNVDECActive(bool is_nvdec_active) {
    impl->SetNVDECActive(is_nvdec_active);
}

bool System::GetNVDECActive() {
    return impl->GetNVDECActive();
}

void System::InitializeDebugger() {
    impl->InitializeDebugger(*this, Settings::values.gdbstub_port.GetValue());
}

SystemResultStatus System::Load(Frontend::EmuWindow& emu_window, const std::string& filepath,
                                Service::AM::FrontendAppletParameters& params) {
    return impl->Load(*this, emu_window, filepath, params);
}

SystemResultStatus System::Load(Frontend::EmuWindow& emu_window, FileSys::VirtualFile game_file,
                                Service::AM::FrontendAppletParameters& params) {
    if (game_file == nullptr) {
        return SystemResultStatus::ErrorGetLoader;
    }
    const std::string name = game_file->GetName();
    return impl->Load(*this, emu_window, name, params, std::move(game_file));
}

bool System::IsPoweredOn() const {
    return impl->is_powered_on.load(std::memory_order::relaxed);
}

void System::PrepareReschedule(const u32 core_index) {
    impl->kernel.PrepareReschedule(core_index);
}

size_t System::GetCurrentHostThreadID() const {
    return impl->kernel.GetCurrentHostThreadID();
}

std::span<GPUDirtyMemoryManager> System::GetGPUDirtyMemoryManager() {
    return impl->gpu_dirty_memory_managers;
}

void System::GatherGPUDirtyMemory(std::function<void(PAddr, size_t)>& callback) {
    for (auto& manager : impl->gpu_dirty_memory_managers) {
        manager.Gather(callback);
    }
}

PerfStatsResults System::GetAndResetPerfStats() {
    return impl->GetAndResetPerfStats();
}

Kernel::PhysicalCore& System::CurrentPhysicalCore() {
    return impl->kernel.CurrentPhysicalCore();
}

const Kernel::PhysicalCore& System::CurrentPhysicalCore() const {
    return impl->kernel.CurrentPhysicalCore();
}

/// Gets the global scheduler
Kernel::GlobalSchedulerContext& System::GlobalSchedulerContext() {
    return impl->kernel.GlobalSchedulerContext();
}

/// Gets the global scheduler
const Kernel::GlobalSchedulerContext& System::GlobalSchedulerContext() const {
    return impl->kernel.GlobalSchedulerContext();
}

Kernel::KProcess* System::ApplicationProcess() {
    return impl->kernel.ApplicationProcess();
}

Core::DeviceMemory& System::DeviceMemory() {
    return *impl->device_memory;
}

const Core::DeviceMemory& System::DeviceMemory() const {
    return *impl->device_memory;
}

const Kernel::KProcess* System::ApplicationProcess() const {
    return impl->kernel.ApplicationProcess();
}

Memory::Memory& System::ApplicationMemory() {
    return impl->kernel.ApplicationProcess()->GetMemory();
}

const Core::Memory::Memory& System::ApplicationMemory() const {
    return impl->kernel.ApplicationProcess()->GetMemory();
}

VideoCore::GpuBackend& System::GPU() {
    return *impl->gpu_core;
}

const VideoCore::GpuBackend& System::GPU() const {
    return *impl->gpu_core;
}

Tegra::Host1x::Host1x& System::Host1x() {
    return impl->gpu_core->Host1x();
}

const Tegra::Host1x::Host1x& System::Host1x() const {
    return impl->gpu_core->Host1x();
}

VideoCore::RendererBase& System::Renderer() {
    return impl->gpu_core->Renderer();
}

const VideoCore::RendererBase& System::Renderer() const {
    return impl->gpu_core->Renderer();
}

Kernel::KernelCore& System::Kernel() {
    return impl->kernel;
}

const Kernel::KernelCore& System::Kernel() const {
    return impl->kernel;
}

HID::HIDCore& System::HIDCore() {
    return impl->hid_core;
}

const HID::HIDCore& System::HIDCore() const {
    return impl->hid_core;
}

AudioCore::AudioCore& System::AudioCore() {
    return *impl->audio_core;
}

const AudioCore::AudioCore& System::AudioCore() const {
    return *impl->audio_core;
}

Timing::CoreTiming& System::CoreTiming() {
    return impl->core_timing;
}

const Timing::CoreTiming& System::CoreTiming() const {
    return impl->core_timing;
}

Core::PerfStats& System::GetPerfStats() {
    return *impl->perf_stats;
}

const Core::PerfStats& System::GetPerfStats() const {
    return *impl->perf_stats;
}

Core::SpeedLimiter& System::SpeedLimiter() {
    return impl->speed_limiter;
}

const Core::SpeedLimiter& System::SpeedLimiter() const {
    return impl->speed_limiter;
}

u64 System::GetApplicationProcessProgramID() const {
    return impl->kernel.ApplicationProcess()->GetProgramId();
}

Loader::ResultStatus System::GetGameName(std::string& out) const {
    return impl->GetGameName(out);
}

Loader::AppLoader& System::GetAppLoader() {
    return *impl->app_loader;
}

const Loader::AppLoader& System::GetAppLoader() const {
    return *impl->app_loader;
}

void System::SetFilesystem(FileSys::VirtualFilesystem vfs) {
    impl->virtual_filesystem = std::move(vfs);
}

FileSys::VirtualFilesystem System::GetFilesystem() const {
    return impl->virtual_filesystem;
}

void System::RegisterCheatList(const std::vector<Memory::CheatEntry>& list,
                               const std::array<u8, 32>& build_id, u64 main_region_begin,
                               u64 main_region_size) {
    impl->cheat_engine.emplace(*this, list, build_id);
    impl->cheat_engine->SetMainMemoryParameters(main_region_begin, main_region_size);
}

void System::SetFrontendAppletSet(Service::AM::Frontend::FrontendAppletSet&& set) {
    impl->frontend_applets.SetFrontendAppletSet(std::move(set));
}

Service::AM::Frontend::FrontendAppletHolder& System::GetFrontendAppletHolder() {
    return impl->frontend_applets;
}

const Service::AM::Frontend::FrontendAppletHolder& System::GetFrontendAppletHolder() const {
    return impl->frontend_applets;
}

Service::AM::AppletManager& System::GetAppletManager() {
    return impl->applet_manager;
}

void System::SetContentProvider(std::unique_ptr<FileSys::ContentProviderUnion> provider) {
    impl->content_provider = std::move(provider);
}

void System::SetApplicationVersionOverride(u32 version, std::string display_version) {
    if (version == 0 && display_version.empty()) {
        impl->application_version_override.reset();
    } else {
        impl->application_version_override = version;
    }
    impl->application_display_version_override = std::move(display_version);
}

std::optional<u32> System::GetApplicationVersionOverride() const {
    return impl->application_version_override;
}

const std::string& System::GetApplicationDisplayVersionOverride() const {
    return impl->application_display_version_override;
}

FileSys::ContentProvider& System::GetContentProvider() {
    return *impl->content_provider;
}

const FileSys::ContentProvider& System::GetContentProvider() const {
    return *impl->content_provider;
}

FileSys::ContentProviderUnion& System::GetContentProviderUnion() {
    return *impl->content_provider;
}

const FileSys::ContentProviderUnion& System::GetContentProviderUnion() const {
    return *impl->content_provider;
}

Service::FileSystem::FileSystemController& System::GetFileSystemController() {
    return impl->fs_controller;
}

const Service::FileSystem::FileSystemController& System::GetFileSystemController() const {
    return impl->fs_controller;
}

void System::RegisterContentProvider(FileSys::ContentProviderUnionSlot slot,
                                     FileSys::ContentProvider* provider) {
    impl->content_provider->SetSlot(slot, provider);
}

const Reporter& System::GetReporter() const {
    return impl->reporter;
}

Service::Glue::ARPManager& System::GetARPManager() {
    return impl->arp_manager;
}

const Service::Glue::ARPManager& System::GetARPManager() const {
    return impl->arp_manager;
}

Service::APM::Controller& System::GetAPMController() {
    return impl->apm_controller;
}

const Service::APM::Controller& System::GetAPMController() const {
    return impl->apm_controller;
}

Service::Account::ProfileManager& System::GetProfileManager() {
    return impl->profile_manager;
}

const Service::Account::ProfileManager& System::GetProfileManager() const {
    return impl->profile_manager;
}

void System::SetExitLocked(bool locked) {
    impl->exit_locked = locked;
}

bool System::GetExitLocked() const {
    return impl->exit_locked;
}

void System::SetExitRequested(bool requested) {
    impl->exit_requested = requested;
}

bool System::GetExitRequested() const {
    return impl->exit_requested;
}

void System::SetApplicationProcessBuildID(const CurrentBuildProcessID& id) {
    impl->build_id = id;
}

const System::CurrentBuildProcessID& System::GetApplicationProcessBuildID() const {
    return impl->build_id;
}

Service::SM::ServiceManager& System::ServiceManager() {
    return *impl->service_manager;
}

const Service::SM::ServiceManager& System::ServiceManager() const {
    return *impl->service_manager;
}

void System::RegisterCoreThread(std::size_t id) {
    impl->kernel.RegisterCoreThread(id);
}

void System::RegisterHostThread() {
    impl->kernel.RegisterHostThread();
}

bool System::IsMulticore() const {
    return impl->is_multicore;
}

bool System::DebuggerEnabled() const {
    return Settings::values.use_gdbstub.GetValue();
}

Core::Debugger& System::GetDebugger() {
    return *impl->debugger;
}

const Core::Debugger& System::GetDebugger() const {
    return *impl->debugger;
}

Tools::RenderdocAPI& System::GetRenderdocAPI() {
    return *impl->renderdoc_api;
}

void System::RunServer(std::unique_ptr<Service::ServerManager>&& server_manager) {
    return impl->kernel.RunServer(std::move(server_manager));
}

void System::RegisterExecuteProgramCallback(ExecuteProgramCallback&& callback) {
    impl->execute_program_callback = std::move(callback);
}

void System::ExecuteProgram(std::size_t program_index) {
    if (impl->execute_program_callback) {
        impl->execute_program_callback(program_index);
    } else {
        LOG_CRITICAL(Core, "execute_program_callback must be initialized by the frontend");
    }
}

/// @brief Gets a reference to the user channel stack.
/// It is used to transfer data between programs.
std::vector<std::vector<u8>>& System::GetUserChannel() {
    return impl->user_channel;
}

std::vector<std::vector<u8>>& System::GetGeneralChannel() {
    return impl->general_channel;
}

void System::PushGeneralChannelData(std::vector<u8>&& data) {
    std::scoped_lock lk{impl->general_channel_mutex};
    impl->EnsureGeneralChannelInitialized(*this);
    const bool was_empty = impl->general_channel.empty();
    impl->general_channel.push_back(std::move(data));
    if (was_empty) {
        impl->general_channel_event->Signal(impl->kernel);
    }
}

bool System::TryPopGeneralChannel(std::vector<u8>& out_data) {
    std::scoped_lock lk{impl->general_channel_mutex};
    if (!impl->general_channel_event || impl->general_channel.empty()) {
        return false;
    }
    out_data = std::move(impl->general_channel.back());
    impl->general_channel.pop_back();
    if (impl->general_channel.empty()) {
        impl->general_channel_event->Clear(impl->kernel);
    }
    return true;
}

Service::Event& System::GetGeneralChannelEvent() {
    std::scoped_lock lk{impl->general_channel_mutex};
    impl->EnsureGeneralChannelInitialized(*this);
    return *impl->general_channel_event;
}

void System::RegisterExitCallback(ExitCallback&& callback) {
    impl->exit_callback = std::move(callback);
}

void System::Exit() {
    if (impl->exit_callback) {
        impl->exit_callback();
    } else {
        LOG_CRITICAL(Core, "exit_callback must be initialized by the frontend");
    }
}

void System::ApplySettings() {
    impl->RefreshTime(*this);

    if (IsPoweredOn()) {
        // In split mode the renderer lives in suyu_gfx, so there is nothing here to refresh and
        // asking the proxy for it would abort. P5 forwards settings over the channel.
        if (impl->using_remote_gpu) {
            LOG_DEBUG(Core,
                      "ApplySettings: renderer settings are not forwarded in split GPU mode");
        } else {
            Renderer().RefreshBaseSettings();
        }
    }
}

Network::RoomNetwork& System::GetRoomNetwork() {
    static Network::RoomNetwork room_network_compat;
    return room_network_compat;
}

} // namespace Core
