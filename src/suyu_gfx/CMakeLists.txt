# SPDX-FileCopyrightText: Copyright 2026 suyu Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later

# P4-A: the standalone GPU process. P6 adds the optional Win32 presentation window.
#
# It links the GPU stack (video_core + shader_recompiler), the transport (gfx_ipc) and common
# utilities. It must NOT link `core` explicitly and must never pull in Qt. See the delivery notes
# for the current build-graph caveat: video_core still links core PUBLIC, so core is present
# transitively. P6 narrowed the *API* side (DeviceMemory adopt constructor + CreateGPU(nullptr)),
# but not the link interface; see docs/p6-window-and-performance.md §4.
#
# gfx_ipc is desktop-only (it returns early on Android), so this target cannot be defined there.
if (ANDROID)
    return()
endif()

add_executable(suyu_gfx
    main.cpp
    protocol.h
    nvdrv_server.cpp
    nvdrv_server.h
    window.h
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
#
# D6: dbghelp (Windows SDK, no vcpkg port) resolves SymFromAddr/SymGetLineFromAddr64 for the
# crash-forensics report in main.cpp. It is only linked here, never into video_core, so the
# single-process suyu target is unaffected.
if (WIN32)
    target_link_libraries(suyu_gfx PRIVATE
        iphlpapi
        dbghelp
    )
endif()
