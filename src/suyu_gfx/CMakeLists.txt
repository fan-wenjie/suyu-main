# SPDX-FileCopyrightText: Copyright 2026 suyu Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later

# P4-A: the standalone GPU process. P6 adds the optional Win32 presentation window; D13 makes the
# same code build on POSIX desktops (as an executable) and on Android (as a static library linked
# into libsuyu, which re-executes its own image in the GPU role). See
# docs/d13-multiplatform-process.md §3.3 and §8.
#
# It links the GPU stack (video_core + shader_recompiler), the transport (gfx_ipc) and common
# utilities. It must NOT link `core` explicitly and must never pull in Qt. See the delivery notes
# for the current build-graph caveat: video_core still links core PUBLIC, so core is present
# transitively. P6 narrowed the *API* side (DeviceMemory adopt constructor + CreateGPU(nullptr)),
# but not the link interface; see docs/p6-window-and-performance.md §4.

add_library(suyu_gfx_core STATIC
    main.cpp
    entry.h
    protocol.h
    nvdrv_server.cpp
    nvdrv_server.h
    window.h
)

# `src` is the include root ("common/...", "gfx_ipc/...", "video_core/...", "core/..."). PUBLIC so
# the desktop executable and the Android libsuyu target inherit it.
target_include_directories(suyu_gfx_core PUBLIC "${PROJECT_SOURCE_DIR}/src")

target_link_libraries(suyu_gfx_core PUBLIC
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
    target_link_libraries(suyu_gfx_core PUBLIC
        iphlpapi
        dbghelp
    )
endif()

# Android: AImageReader (media) and AHardwareBuffer (android) implement the presentation path in
# window.h. `log` is also pulled in by common, but is kept explicit for the same reason as
# iphlpapi above.
if (ANDROID)
    target_link_libraries(suyu_gfx_core PUBLIC
        android
        log
        mediandk
    )
endif()

# Desktop: a real executable next to suyu. On Android the app image (libsuyu.so) is re-executed
# instead, so no second binary is packaged: libsuyu's main() dispatches to SuyuGfx::Run() when
# SUYU_GFX_CHILD=1 is set.
if (NOT ANDROID)
    add_executable(suyu_gfx gfx_main.cpp)
    target_link_libraries(suyu_gfx PRIVATE suyu_gfx_core)
endif()
