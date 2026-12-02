// SPDX-FileCopyrightText: Copyright 2026 suyu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
//
// DEPRECATED (P6): superseded by VideoCore::CreateGPU(nullptr, ...), which installs video_core's
// own process-lifetime headless EmuWindow. suyu_gfx no longer includes or builds this header; it is
// kept only as a reference for the P4/P5 delivery notes and can be deleted once no branch needs it.

#pragma once

#include <memory>

#include "core/frontend/emu_window.h"
#include "core/frontend/graphics_context.h"

namespace SuyuGfx {

/**
 * Minimal EmuWindow for the headless gfx process.
 *
 * video_core already knows how to render without a real window: WindowSystemInfo::type ==
 * Headless with a null render_surface is a supported configuration (the libretro core runs the
 * whole GPU stack that way through RetroEmuWindow). The only missing piece is that CreateGPU()
 * still takes a `Core::Frontend::EmuWindow&`, so "no window" cannot be expressed as nullptr.
 *
 * P4 therefore passes this object instead of a null reference. It deliberately does the least
 * possible: advertise a headless window, give RendererBase a 1280x720 layout to read during
 * construction, and supply the base GraphicsContext, whose virtual methods are all no-ops. The GPU
 * thread only needs a MakeCurrent()/DoneCurrent() pair, which the base class provides; this is the
 * same headless context shape the libretro core uses.
 *
 * This mirrors libretro_core/retro_emu_window.{h,cpp}; it is a deliberate P4 workaround, not a
 * permanent window abstraction. Delete it once CreateGPU() accepts a null window (the required
 * video_core null checks are listed in the P4 delivery notes).
 *
 * Dependency note: this subclass needs EmuWindow's out-of-line constructor/destructor from the
 * `core` library. The current build graph already links `core` transitively (video_core PUBLIC
 * links core) and Core::DeviceMemory, required by CreateGPU(), is itself a core type, so this
 * does not add a new library dependency. If video_core is ever decoupled from core, the nullable
 * CreateGPU() overload must replace this class.
 */
class HeadlessWindow final : public Core::Frontend::EmuWindow {
public:
    HeadlessWindow() {
        window_info.type = Core::Frontend::WindowSystemType::Headless;
        window_info.render_surface = nullptr;
        // RendererBase's constructor reads GetFramebufferLayout() and then recomputes the layout
        // from its width/height. The capture path is 1280x720, so use that instead of the
        // zero-initialised default.
        UpdateCurrentFramebufferLayout(1280u, 720u);
    }

    ~HeadlessWindow() override = default;

    std::unique_ptr<Core::Frontend::GraphicsContext> CreateSharedContext() const override {
        return std::make_unique<Core::Frontend::GraphicsContext>();
    }

    bool IsShown() const override {
        // There is no window to minimise; report visible so the renderer does not pause itself.
        return true;
    }
};

} // namespace SuyuGfx
