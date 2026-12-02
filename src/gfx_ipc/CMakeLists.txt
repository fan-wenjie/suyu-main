# SPDX-FileCopyrightText: Copyright 2026 suyu Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later

# P3-C: the GfxIpc transport sources plus the two echo executables that verify a real
# two-process loopback (byte-exact echo and a shared HostMemory backing).
#
# These targets link `common` only. They must never link `core`: moving the gfx side into its own
# process is pointless if it drags kernel/HLE code along, and building the echo pair is the
# build-level guard for that -- if a core dependency ever sneaks into gfx_ipc, this target stops
# linking instead of shipping a backend that cannot be split out.
#
# D13: the transport itself is platform-neutral and must be part of the Android build too (the
# split GPU process uses it there). Only the desktop echo tools are desktop-only.

add_library(gfx_ipc STATIC
    channel.cpp
    channel.h
    frame.h
    nvdrv_wire.h
    serialize.h
)

# `src` is the include root (serialize.h includes "core/...", channel.h includes "gfx_ipc/...").
# The parent directory already adds `.` to the include path, but this keeps the target usable from
# a different subtree (for example the P4 backend executable).
target_include_directories(gfx_ipc PUBLIC "${PROJECT_SOURCE_DIR}/src")
target_link_libraries(gfx_ipc PUBLIC common)

# No extra system library is required on Windows (named pipes and handle duplication live in
# kernel32) or on POSIX (AF_UNIX sockets and SCM_RIGHTS live in libc).
if (NOT ANDROID)
    # Two-process loopback verification tool; Android has no second desktop-style binary to run.
    add_executable(gfx_ipc_echo_server echo_server.cpp)
    target_link_libraries(gfx_ipc_echo_server PRIVATE gfx_ipc common)

    add_executable(gfx_ipc_echo_client echo_client.cpp)
    target_link_libraries(gfx_ipc_echo_client PRIVATE gfx_ipc common)
endif()
