# SPDX-FileCopyrightText: Copyright 2026 suyu Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later

# P4-A: the standalone, headless GPU process.
#
# It links the GPU stack (video_core + shader_recompiler), the transport (gfx_ipc) and common
# utilities. It must NOT link `core` explicitly and must never pull in Qt: the whole point of this
# executable is to run the GPU without the kernel/HLE or the UI. See the delivery notes for the
# current build-graph caveat (video_core currently links core PUBLIC, so it is still present
# transitively until that interface is narrowed).
#
# gfx_ipc is desktop-only (it returns early on Android), so this target cannot be defined there.
if (ANDROID)
    return()
endif()

add_executable(suyu_gfx
    main.cpp
    headless_window.h
    protocol.h
    nvdrv_server.cpp
    nvdrv_server.h
)

# `src` is the include root ("common/...", "gfx_ipc/...", "video_core/...", "core/...").
target_include_directories(suyu_gfx PRIVATE "${PROJECT_SOURCE_DIR}/src")

target_link_libraries(suyu_gfx PRIVATE
    common
    gfx_ipc
    video_core
    shader_recompiler
    frontend_common
)

# video_core links core PUBLIC, which drags in Network::GetAvailableNetworkInterfaces();
# the latter needs iphlpapi on Windows. Keep this explicit rather than hoping a transitive
# link interface happens to supply it.
if (WIN32)
    target_link_libraries(suyu_gfx PRIVATE iphlpapi)
endif()
