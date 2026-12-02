// SPDX-FileCopyrightText: Copyright 2026 suyu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

namespace SuyuGfx {

/**
 * Runs the GPU process side of the split GPU path.
 *
 * `argc`/`argv` are the process command line, unchanged: the launcher (src/core) passes
 * --gfx-channel/--gfx-backing/... and, on Android, --gfx-surface-fd. The return value is the
 * process exit code documented in main.cpp (0 shutdown, 2 usage, 3 channel, 4 backing, 5 window).
 *
 * Two entry points share this function:
 *  - the desktop `suyu_gfx` executable (gfx_main.cpp), and
 *  - the Android app image, which is re-executed with SUYU_GFX_CHILD=1 and dispatches here from
 *    libsuyu's main(). See docs/d13-multiplatform-process.md §3.3.
 */
int Run(int argc, char** argv);

} // namespace SuyuGfx
