// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

namespace App::Platform {

/// Sets the process up as a native game's is, before anything else runs: timers that wake on
/// time, no power throttling, and the window drawn at the display's own resolution.
void ConfigureProcess();

/// Whether this is the only copy of the game running. If another is, it is brought to the front
/// and false is returned: two copies would share the saves and caches.
bool ClaimSingleInstance();

} // namespace App::Platform
