// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <filesystem>

namespace App::Platform {

/// Sets the process up as a native game's is, before anything else runs: timers that wake on
/// time, no power throttling, and the window drawn at the display's own resolution.
void ConfigureProcess();

/// Whether this is the only copy of the game running. If another has a window, it is brought to
/// the front and false is returned: two copies would share the saves and caches. If the other
/// has none or is frozen, the player is asked whether to end it.
bool ClaimSingleInstance();

/// A crash nothing else handled says so in a message box, naming the folder with the log and
/// dump, instead of the game just vanishing (it is a Windows app with no console).
void ShowCrashes(const std::filesystem::path& log_dir);

} // namespace App::Platform
