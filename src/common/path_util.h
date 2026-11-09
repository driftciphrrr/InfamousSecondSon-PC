// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <filesystem>
#include <optional>
#include <string_view>
#include <vector>
#include "common/types.h"

namespace Common::FS {

enum class PathType {
    UserDir,          // Where the app stores its data.
    LogDir,           // Where log files are stored.
    ScreenshotsDir,   // Where screenshots are stored.
    ShaderDir,        // Where shaders are stored.
    TempDataDir,      // Where game temp data is stored.
    GameDataDir,      // Where game data is stored.
    SysModuleDir,     // Where system modules are stored.
    DownloadDir,      // Where downloads/temp files are stored.
    CapturesDir,      // Where rdoc captures are stored.
    CheatsDir,        // Where cheats are stored.
    PatchesDir,       // Where patches are stored.
    MetaDataDir,      // Where game metadata (e.g. trophies and menu backgrounds) is stored.
    CustomTrophy,     // Where custom files for trophies are stored.
    CustomConfigs,    // Where custom files for different games are stored.
    CacheDir,         // Where pipeline and shader cache is stored.
    FontsDir,         // Where dumped system fonts are stored.
    TrophyDir,        // Where general trophy metadata is stored.
    HomeDir,          // PS4 home directory
    CustomModulesDir, // Where custom modules are stored.
    LicensesDir,      // Where license files are stored.
    SystemDir,        // The console's own files (users, keys, internal configs, dumps).
    SavesDir,         // The game's save slots.
    ControlsDir,      // Input bindings.
};

constexpr auto PORTABLE_DIR = "user";
/// The app's own data directory under the platform's application data directory.
constexpr auto APP_DIR = "InfamousSecondSon";

// Sub-directories contained within a user data directory
constexpr auto LOG_DIR = "Logs";
constexpr auto SCREENSHOTS_DIR = "Screenshots";
constexpr auto SHADER_DIR = "Shaders";
/// The game's save slots, as the game names them (infamousssAuto0, ...).
constexpr auto SAVES_DIR = "Saves";
/// Keyboard, mouse and controller bindings.
constexpr auto CONTROLS_DIR = "Controls";
constexpr auto GAMEDATA_DIR = "data";
constexpr auto TEMPDATA_DIR = "temp";
constexpr auto SYSMODULES_DIR = "sys_modules";
constexpr auto DOWNLOAD_DIR = "download";
constexpr auto CAPTURES_DIR = "captures";
constexpr auto CHEATS_DIR = "cheats";
constexpr auto PATCHES_DIR = "patches";
constexpr auto METADATA_DIR = "game_data";
constexpr auto CUSTOM_TROPHY = "custom_trophy";
constexpr auto CUSTOM_CONFIGS = "custom_configs";
constexpr auto CACHE_DIR = "Cache";
constexpr auto FONTS_DIR = "fonts";
constexpr auto TROPHY_DIR = "trophy";
/// The console's per-user folders (trophies, inputs; saves of other titles), under Engine.
constexpr auto HOME_DIR = "Profiles";
/// Everything the player never needs to open: the console's own files.
constexpr auto SYSTEM_DIR = "Engine";
constexpr auto CUSTOM_MODULES_DIR = "custom_modules";
constexpr auto LICENSES_DIR = "licenses";

// Filenames
constexpr auto LOG_FILE = "infamous_log.txt";

/**
 * Validates a given path.
 *
 * A given path is valid if it meets these conditions:
 * - The path is not empty
 * - The path is not too long
 *
 * @param path Filesystem path
 *
 * @returns True if the path is valid, false otherwise.
 */
[[nodiscard]] bool ValidatePath(const std::filesystem::path& path);

/**
 * Converts a filesystem path to a UTF-8 encoded std::string.
 *
 * @param path Filesystem path
 *
 * @returns UTF-8 encoded std::string.
 */
[[nodiscard]] std::string PathToUTF8String(const std::filesystem::path& path);

/**
 * Gets the filesystem path associated with the PathType enum.
 *
 * @param user_path PathType enum
 *
 * @returns The filesystem path associated with the PathType enum.
 */
[[nodiscard]] const std::filesystem::path& GetUserPath(PathType user_path);

/// Where a user's saves of a title live: the game's own in Saves, others under EngineProfiles.
[[nodiscard]] std::filesystem::path GetSavePath(u32 user_id, std::string_view title);

/**
 * Gets the filesystem path associated with the PathType enum as a UTF-8 encoded std::string.
 *
 * @param user_path PathType enum
 *
 * @returns The filesystem path associated with the PathType enum as a UTF-8 encoded std::string.
 */
[[nodiscard]] std::string GetUserPathString(PathType user_path);

/**
 * Sets a new filesystem path associated with the PathType enum.
 * If the filesystem object at new_path is not a directory, this function will not do anything.
 *
 * @param user_path PathType enum
 * @param new_path New filesystem path
 */
void SetUserPath(PathType user_path, const std::filesystem::path& new_path);

/**
 * Recursively searches for an installed game by its ID.
 * Limits search depth to prevent excessive filesystem traversal.
 *
 * @param dir Base directory to start the search from
 * @param game_id The game ID to search for
 * @param max_depth Maximum directory depth to search
 *
 * @returns A path to eboot.bin for an unpacked game, or the ".zar" archive itself for a
 *          packed one. std::nullopt if the game isn't found.
 */
[[nodiscard]] std::optional<std::filesystem::path> FindGameByID(const std::filesystem::path& dir,
                                                                const std::string& game_id,
                                                                int max_depth);

} // namespace Common::FS
