// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <filesystem>

namespace App {

/// Whether the launcher is to be shown before the game: settings.ini [Launcher] show_launcher
/// (default true). Never for a relaunch or a scripted test run.
bool LauncherWanted();

/// The launcher window: the game's art, its settings (written to settings.ini) and Play. True
/// when the player pressed Play, false when the window was closed.
bool RunLauncher(const std::filesystem::path& game_folder);

} // namespace App
