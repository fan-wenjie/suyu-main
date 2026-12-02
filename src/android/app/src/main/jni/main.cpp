// SPDX-FileCopyrightText: Copyright 2026 suyu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <sys/prctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>

#include <android/hardware_buffer.h>

#include "emu_window/backend_window.h"
#include "android_protocol.h"
#include "binder.h"
#include "frontend_client.h"
#include "ipc_transport.h"
#include "common/logging/log.h"
#include "input_common/drivers/android.h"
#include "suyu_gfx/entry.h"

static int hardwareBufferFd;
static int vibratorFd;

// D13: the GPU process only needs the presentation socket, not the control sockets. src/core reads
// this when it spawns the GPU process and passes the number on the command line; the descriptor
// itself is inherited across the execve() (the child clears FD_CLOEXEC before executing).
extern "C" int suyu_android_gfx_surface_fd() {
    return hardwareBufferFd;
}

static int socketpair(int fds[2]) {
    return socketpair(AF_UNIX, SOCK_STREAM, 0, fds);
}

static int createFileDescriptor(int sendFd, int(*func)(int*) = &socketpair) {
    int fds[2];
    if (func(fds)) return -1;
    sendFileDescriptor(sendFd, fds[0]);
    close(fds[0]);
    return fds[1];
}

int GetThreadMessageSocket() {
    static thread_local const int fd = [] {
        const int socket = createFileDescriptor(fileDescriptorFd);
        if (socket < 0) exit(socket);
        return socket;
    }();
    return fd;
}

Common::Input::DriverResult InputCommon::Android::SetVibration(
        const PadIdentifier& identifier,
        const Common::Input::VibrationStatus& vibration) {
    uint16_t value[4] = {
            (uint16_t)vibration.low_frequency,
            (uint16_t)vibration.high_frequency,
            (uint16_t)(vibration.low_amplitude * 0xFF),
            (uint16_t)(vibration.high_amplitude * 0xFF)
    };
    write(vibratorFd, value, sizeof(value));
    return Common::Input::DriverResult::Success;
}

void BackendWindow::OnImageUpdate(AHardwareBuffer *buffer) {
    AHardwareBuffer_sendHandleToUnixSocket(buffer, hardwareBufferFd);
}

// Writes the next file descriptor sent by the frontend over the bootstrap
// channel into the address the caller provides.
void Binder::NativeLibrary_syncFileDescriptor(int64_t addr) {
    *(int*)addr = recvFileDescriptor(fileDescriptorFd);
}

// Provided by libpreload; MAP_FAILED means the fixed guest address space
// reservation failed, in which case the backend cannot run.
extern void* virtual_base;

int main(int argc, char *argv[]) {
    int ret = 0;
    prctl(PR_SET_PDEATHSIG, SIGKILL);
    signal(SIGPIPE, SIG_IGN);
    if (MAP_FAILED == virtual_base)
        return -1;
    // D13: the split GPU process is this very image re-executed with SUYU_GFX_CHILD=1. It shares
    // the app sandbox, the linker environment (LD_PRELOAD, adrenotools variables) and the inherited
    // guest-memory/presentation descriptors, but none of the emulator's state: it runs the GPU
    // stack only. See docs/d13-multiplatform-process.md §3.3.
    const char* const gfx_role = std::getenv("SUYU_GFX_CHILD");
    if (gfx_role != nullptr && std::strcmp(gfx_role, "1") == 0) {
        return SuyuGfx::Run(argc, argv);
    }
    if (fcntl(fileDescriptorFd, F_GETFD) < 0)
        return -2;
    if ((hardwareBufferFd = createFileDescriptor(fileDescriptorFd)) < 0)
        return hardwareBufferFd;
    if ((vibratorFd = createFileDescriptor(fileDescriptorFd, &pipe)) < 0)
        return vibratorFd;
    FrontendClient::Instance().NativeLibrary_startMainLooper(&ret);
    return ret;
}
