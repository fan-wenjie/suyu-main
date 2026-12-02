// SPDX-FileCopyrightText: Copyright 2026 suyu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Desktop entry point of the GPU process. The implementation lives in main.cpp as
// SuyuGfx::Run() because the Android build links the same code as a static library into libsuyu
// and dispatches to it by role instead of building this executable (D13).

#include "suyu_gfx/entry.h"

int main(int argc, char** argv) {
    return SuyuGfx::Run(argc, argv);
}
