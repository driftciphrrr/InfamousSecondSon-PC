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


static auto UserPaths = [] {
    // Try the portable user directory first.
    auto user_dir = std::filesystem::current_path() / PORTABLE_DIR;
    if (!std::filesystem::exists(user_dir)) {
        // If it doesn't exist, use the standard path for the platform instead.
        // NOTE: On Windows we currently just create the portable directory instead.
        // %LOCALAPPDATA%\InfamousSecondSon: the game's own layout. settings.ini and the
        // controls at the top, saves, logs, cache and screenshots beside them, and the console's
        // internal files under system.
        TCHAR local_appdata[MAX_PATH] = {0};
        SHGetFolderPath(NULL, CSIDL_LOCAL_APPDATA, NULL, 0, local_appdata);
        user_dir = std::filesystem::path(local_appdata) / APP_DIR;
        TCHAR appdata[MAX_PATH] = {0};
        SHGetFolderPath(NULL, CSIDL_APPDATA, NULL, 0, appdata);
        const auto old_dir = std::filesystem::path(appdata) / APP_DIR;
        std::error_code ec;
        // First start after the move from %APPDATA%: the player's own files come along (copied:
        // the old folder stays as it was), the console's internal ones are made new.
        if (!std::filesystem::exists(user_dir / "settings.ini", ec) &&
            std::filesystem::exists(old_dir / "settings.ini", ec)) try {
            std::filesystem::create_directories(user_dir / SYSTEM_DIR, ec);
            const auto copy_options = std::filesystem::copy_options::recursive |
                                      std::filesystem::copy_options::skip_existing;
            std::filesystem::copy(old_dir / "input_config", user_dir / "input_config",
                                  copy_options, ec);
            for (const char* name : {"game_path.txt", "game_path_CUSA00223.txt", "play_time.txt",
                                     "auto_quality.ini"}) {
                std::filesystem::copy(old_dir / name, user_dir / SYSTEM_DIR / name, copy_options,
                                      ec);
            }
            // Saves of this game only, byte for byte.
            for (const auto& entry : std::filesystem::directory_iterator(old_dir / "home", ec)) {
                const auto user_home = user_dir / HOME_DIR / entry.path().filename();
                for (const char* title : {"CUSA00223", "CUSA00004"}) {
                    const auto from = entry.path() / "savedata" / title;
                    if (std::filesystem::is_directory(from, ec)) {
                        const auto to =
                            user_dir / HOME_DIR / entry.path().filename() / "savedata" / title;
                        std::filesystem::create_directories(to, ec);
                        std::filesystem::copy(from, to, copy_options, ec);
                    }
                }
                if (std::filesystem::exists(user_home, ec)) {
                    // As a new user's folder is made (UserManager::CreateDefaultUsers).
                    std::filesystem::create_directories(user_home / "trophy", ec);
                    std::filesystem::create_directories(user_home / "inputs", ec);
                }
            }
            // Last: its presence marks the copy as made.
            std::filesystem::copy(old_dir / "settings.ini", user_dir / "settings.ini",
                                  copy_options, ec);
        } catch (...) {
            // Runs before logging: a failed copy just leaves the new folder to start fresh.
        }
    }

    std::unordered_map<PathType, fs::path> paths;

    const auto create_path = [&](PathType path_type, const fs::path& new_path) {
        std::error_code ec;
        std::filesystem::create_directories(new_path, ec);
        paths.insert_or_assign(path_type, new_path);
    };

    const auto system_dir = user_dir / SYSTEM_DIR;
    create_path(PathType::UserDir, user_dir);
    create_path(PathType::LogDir, user_dir / LOG_DIR);
    create_path(PathType::ScreenshotsDir, user_dir / SCREENSHOTS_DIR);
    create_path(PathType::CacheDir, user_dir / CACHE_DIR);
    create_path(PathType::ShaderDir, user_dir / CACHE_DIR / SHADER_DIR);
    create_path(PathType::HomeDir, user_dir / HOME_DIR);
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
