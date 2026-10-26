// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <filesystem>
#include <optional>
#include <string>

namespace App {

/// The title and id of the game this app runs.
inline constexpr const char* AppName = "inFAMOUS Second Son";
inline constexpr const char* GameId = "CUSA00004";

/// Whether a folder holds this game: its executable, and its id in its param.sfo.
bool IsGameFolder(const std::filesystem::path& folder);

/// The supported serial recorded in the folder's param.sfo, if it is a game folder.
std::optional<std::string> GameIdForFolder(const std::filesystem::path& folder);

/// Resolves a game folder, an eboot.bin path, or a parent containing one supported game folder.
std::optional<std::filesystem::path> ResolveGameFolder(const std::filesystem::path& path);

/// The folder of the user's game dump: the one remembered, or else one the user picks, which is
/// then remembered. Empty if the user gave up.
std::optional<std::filesystem::path> FindGameFolder();

} // namespace App
