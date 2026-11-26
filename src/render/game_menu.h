// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>

#include "common/perf_profiler.h"
#include "common/types.h"

/// Whether the game's pause menu (opened with Escape) is on screen. Its text is drawn with this
/// vertex shader (~97 draws a frame on the pause screen), as are subtitles and HUD text. The PC
/// settings overlay shows its prompt in the menu's bottom bar while it is.
namespace Render::GameMenu {

constexpr u64 MenuVertexShader = 0xc60efc26;
/// The pause screen's panels and images (map, dossier, powers cards); loading screens use it
/// too. Kept for telling them apart later.
constexpr u64 MenuPanelVertexShader = 0xb94242a8;

/// Frame number (Common::Perf::FrameNumber) + 1 of the last such draws; 0 for none yet.
inline std::atomic<u64> last_menu_frame{0};
inline std::atomic<u64> last_panel_frame{0};
/// The window's menu mode (Escape opened the game's menu and its cursor shows; sdl_window.cpp).
/// Sub-pages such as Options draw no panel images, so this stands in for them.
inline std::atomic<bool> pause_mode{false};
/// The game's clock stands still (its pause menu), read each flip (GameMenuMouse::SyncPause), and
/// whether that was seen with the menu open this session: then it decides, not Escape guesses.
inline std::atomic<bool> game_paused{false};
inline std::atomic<bool> pause_signal_proven{false};
/// Frame number (Common::Perf::FrameNumber) of the last Escape sent to the game. A clock stop
/// shortly after it turns menu mode on; one without it (loading, title screen) doesn't.
inline std::atomic<u64> last_escape_frame{0};
/// Frame number the game's clock last stopped at. On the title screen and through the opening's
/// story text it stands still all along: stopped since before an Escape, it isn't that Escape's
/// menu.
inline std::atomic<u64> clock_stopped_frame{0};

/// A save / load dialog is up, over the menu.
inline std::atomic<bool> dialog_open{false};

inline void OnDraw(u64 vs_hash) {
    if (vs_hash == MenuVertexShader) {
        last_menu_frame.store(Common::Perf::FrameNumber() + 1, std::memory_order_relaxed);
    } else if (vs_hash == MenuPanelVertexShader) {
        last_panel_frame.store(Common::Perf::FrameNumber() + 1, std::memory_order_relaxed);
    }
}

/// A menu was drawn in the last couple of frames (one missed frame doesn't hide the prompt).
inline bool Visible() {
    const u64 frame = Common::Perf::FrameNumber();
    const auto recent = [frame](const std::atomic<u64>& last) {
        const u64 value = last.load(std::memory_order_relaxed);
        return value != 0 && frame <= value + 2;
    };
    // The main pause screen keeps the world drawn behind it (~7k draws a frame), and loading
    // screens draw the panel shader with few draws too, so neither draw counts nor panels tell
    // the menu apart; Escape having opened it does, with its text on screen.
    if (pause_signal_proven.load(std::memory_order_relaxed) &&
        !game_paused.load(std::memory_order_relaxed)) {
        return false;
    }
    return pause_mode.load(std::memory_order_relaxed) && recent(last_menu_frame);
}

} // namespace Render::GameMenu
