// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <fstream>
#include <regex>
#include <sstream>
#include <unordered_map>
#include "common/logging/log.h"
#include "common/path_util.h"
#include "common/scope_exit.h"
#include "common/types.h"
#include "core/file_sys/ifile.h"


#ifndef MAX_PATH
// This is the maximum number of UTF-16 code units permissible in Windows file paths
#define MAX_PATH 260
#include <Shlobj.h>
#include <windows.h>
#endif

namespace Common::FS {

namespace fs = std::filesystem;


/// Saves\<the game's version, its title ID>\<the game's save slots>: one folder per copy of the
/// game played, nothing else in Saves.
static fs::path SavesFolder(const fs::path& user_dir, std::string_view title) {
    return user_dir / SAVES_DIR / title;
}

/// A save slot or other entry right in Saves (the layout of 83a59db4): not a version folder.
static bool IsVersionFolder(const fs::path& entry) {
    const auto name = entry.filename().string();
    return name.size() == 9 && name.starts_with("CUSA");
}

/// Renames one folder, a change of case included (Windows sees "logs" and "Logs" as one).
static void RenameFolder(const fs::path& from, const fs::path& to) {
    std::error_code ec;
    if (!fs::exists(from, ec)) {
        return;
    }
    const auto step = fs::path(from).concat(".moving");
    fs::rename(from, step, ec);
    if (!ec) {
        fs::rename(step, to, ec);
    }
}

/// Moves every entry of `from` into `to` (made if missing), then removes `from` if left empty.
static void MoveEntries(const fs::path& from, const fs::path& to) {
    std::error_code ec;
    if (!fs::is_directory(from, ec) || fs::is_empty(from, ec)) {
        fs::remove(from, ec); // only if empty
        return;
    }
    fs::create_directories(to, ec);
    for (const auto& entry : fs::directory_iterator(from, ec)) {
        const auto target = to / entry.path().filename();
        if (!fs::exists(target, ec)) {
            fs::rename(entry.path(), target, ec);
        }
    }
    fs::remove(from, ec); // only if empty
}

/// From the first %LOCALAPPDATA% layout (11-08: system, saves\<user>\savedata\<title>,
/// input_config, logs, cache, screenshots) to this one, once, before anything opens a file.
/// Everything is moved (renamed on the same disk), nothing copied or deleted with content.
static void MigrateToGameLayout(const fs::path& dir) {
    std::error_code ec;
    try {
        if (!fs::exists(dir / SYSTEM_DIR / HOME_DIR, ec) && fs::exists(dir / "system", ec)) {
            RenameFolder(dir / "system", dir / SYSTEM_DIR);
            // The old per-user home was named "saves": out of the way before Saves is made.
            RenameFolder(dir / "saves", dir / SYSTEM_DIR / HOME_DIR);
            RenameFolder(dir / "input_config", dir / CONTROLS_DIR);
            RenameFolder(dir / "logs", dir / LOG_DIR);
            RenameFolder(dir / "screenshots", dir / SCREENSHOTS_DIR);
            RenameFolder(dir / "cache", dir / CACHE_DIR);
            RenameFolder(dir / CACHE_DIR / "shader", dir / CACHE_DIR / SHADER_DIR);
        }
        // The first player's saves out of the profile, a folder per game version.
        const auto savedata = dir / SYSTEM_DIR / HOME_DIR / "1000" / "savedata";
        for (const char* title : {"CUSA00223", "CUSA00004"}) {
            MoveEntries(savedata / title, SavesFolder(dir, title));
        }
        // Slots right in Saves belong to the game's main version (not if Saves is still the old
        // per-user home, its rename having failed).
        if (!fs::exists(dir / SAVES_DIR / "1000", ec))
        for (const auto& entry : fs::directory_iterator(dir / SAVES_DIR, ec)) {
            if (!IsVersionFolder(entry.path())) {
                fs::create_directories(SavesFolder(dir, "CUSA00223"), ec);
                fs::rename(entry.path(), SavesFolder(dir, "CUSA00223") / entry.path().filename(), ec);
            }
        }
    } catch (...) {
        // Runs before logging; whatever wasn't moved is made new.
    }
}

fs::path GetSavePath(u32 user_id, std::string_view title) {
    if (user_id == 1000) {
        return SavesFolder(GetUserPath(PathType::UserDir), title);
    }
    return GetUserPath(PathType::HomeDir) / std::to_string(user_id) / "savedata" / title;
}

static auto UserPaths = [] {
    // Try the portable user directory first.
    auto user_dir = std::filesystem::current_path() / PORTABLE_DIR;
    if (!std::filesystem::exists(user_dir)) {
        // If it doesn't exist, use the standard path for the platform instead.
        // %LOCALAPPDATA%\InfamousSecondSon, laid out as a PC game's: settings.ini, Saves (a
        // folder per game version with its save slots), Controls, Screenshots, Logs, Cache, and
        // Engine for everything the player never needs to open.
        TCHAR local_appdata[MAX_PATH] = {0};
        SHGetFolderPath(NULL, CSIDL_LOCAL_APPDATA, NULL, 0, local_appdata);
        user_dir = std::filesystem::path(local_appdata) / APP_DIR;
        MigrateToGameLayout(user_dir);
    }

    std::unordered_map<PathType, fs::path> paths;

    const auto create_path = [&](PathType path_type, const fs::path& new_path) {
        std::error_code ec;
        std::filesystem::create_directories(new_path, ec);
        paths.insert_or_assign(path_type, new_path);
    };

    const auto system_dir = user_dir / SYSTEM_DIR;
    create_path(PathType::UserDir, user_dir);
    create_path(PathType::SavesDir, user_dir / SAVES_DIR);
    create_path(PathType::ControlsDir, user_dir / CONTROLS_DIR);
    create_path(PathType::LogDir, user_dir / LOG_DIR);
    create_path(PathType::ScreenshotsDir, user_dir / SCREENSHOTS_DIR);
    create_path(PathType::CacheDir, user_dir / CACHE_DIR);
    create_path(PathType::ShaderDir, user_dir / CACHE_DIR / SHADER_DIR);
    create_path(PathType::HomeDir, system_dir / HOME_DIR);
    create_path(PathType::SystemDir, system_dir);
    create_path(PathType::GameDataDir, system_dir / GAMEDATA_DIR);
    create_path(PathType::TempDataDir, system_dir / TEMPDATA_DIR);
    create_path(PathType::SysModuleDir, system_dir / SYSMODULES_DIR);
    create_path(PathType::DownloadDir, system_dir / DOWNLOAD_DIR);
    create_path(PathType::CapturesDir, system_dir / CAPTURES_DIR);
    create_path(PathType::CheatsDir, system_dir / CHEATS_DIR);
    create_path(PathType::PatchesDir, system_dir / PATCHES_DIR);
    create_path(PathType::MetaDataDir, system_dir / METADATA_DIR);
    create_path(PathType::CustomTrophy, system_dir / CUSTOM_TROPHY);
    create_path(PathType::CustomConfigs, system_dir / CUSTOM_CONFIGS);
    create_path(PathType::FontsDir, system_dir / FONTS_DIR);
    create_path(PathType::TrophyDir, system_dir / TROPHY_DIR);
    create_path(PathType::CustomModulesDir, system_dir / CUSTOM_MODULES_DIR);
    create_path(PathType::LicensesDir, system_dir / LICENSES_DIR);

    return paths;
}();

bool ValidatePath(const fs::path& path) {
    if (path.empty()) {
        LOG_ERROR(Common_Filesystem, "Input path is empty, path={}", PathToUTF8String(path));
        return false;
    }

    if (path.u16string().size() >= MAX_PATH) {
        LOG_ERROR(Common_Filesystem, "Input path is too long, path={}", PathToUTF8String(path));
        return false;
    }

    return true;
}

std::string PathToUTF8String(const std::filesystem::path& path) {
    const auto u8_string = path.u8string();
    return std::string{u8_string.begin(), u8_string.end()};
}

const fs::path& GetUserPath(PathType path_type) {
    return UserPaths.at(path_type);
}

std::string GetUserPathString(PathType path_type) {
    return PathToUTF8String(GetUserPath(path_type));
}

void SetUserPath(PathType path_type, const fs::path& new_path) {
    if (!std::filesystem::is_directory(new_path)) {
        LOG_ERROR(Common_Filesystem, "Filesystem object at new_path={} is not a directory",
                  PathToUTF8String(new_path));
        return;
    }

    UserPaths.insert_or_assign(path_type, new_path);
}

std::optional<fs::path> FindGameByID(const fs::path& dir, const std::string& game_id,
                                     int max_depth) {
    if (max_depth < 0) {
        return std::nullopt;
    }

    const auto boot_path_for = [](const fs::path& root) -> std::optional<fs::path> {
        std::error_code ec;
        if (fs::is_directory(root, ec) && !ec) {
            if (!fs::exists(root / "sce_sys" / "param.sfo")) {
                return std::nullopt;
            }
            if (auto eboot_path = root / "eboot.bin"; fs::exists(eboot_path)) {
                return eboot_path;
            }
            return std::nullopt;
        }
        if (Core::FileSys::IsZArchiveFile(root) &&
            Core::FileSys::ReadGameFile(root, "sce_sys/param.sfo").has_value()) {
            return root;
        }
        return std::nullopt;
    };

    // Check if this is the game we're looking for
    if (dir.filename() == game_id) {
        if (auto found = boot_path_for(dir)) {
            return found;
        }
    }

    if (auto found = boot_path_for(dir / game_id)) {
        return found;
    }
    if (auto found = boot_path_for(dir / (game_id + ".zar"))) {
        return found;
    }

    // Recursively search subdirectories
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        std::error_code entry_ec;
        if (!entry.is_directory(entry_ec) || entry_ec) {
            continue;
        }
        if (auto found = FindGameByID(entry.path(), game_id, max_depth - 1)) {
            return found;
        }
    }

    return std::nullopt;
}

} // namespace Common::FS
