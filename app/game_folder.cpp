// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#include <fstream>
#include <iterator>
#include <string>
#include <vector>
#include <SDL3/SDL_messagebox.h>

#include "app/game_folder.h"
#include "common/game_serial.h"
#include "common/path_util.h"

#include <windows.h>
#include <shobjidl.h>
#pragma comment(lib, "ole32.lib")

namespace App {

namespace {

/// A game_path.txt beside the exe makes a copied build choose its own game without changing the
/// shared AppData settings used by other builds. Fall back to the regular per-user location.
std::filesystem::path ExecutableGamePathFile() {
    std::vector<wchar_t> buffer(512);
    while (buffer.size() < 32768) {
        const DWORD length = GetModuleFileNameW(nullptr, buffer.data(),
                                                static_cast<DWORD>(buffer.size()));
        if (length == 0) {
            break;
        }
        if (length < buffer.size() - 1) {
            return std::filesystem::path{std::wstring(buffer.data(), length)}.parent_path() /
                   "game_path.txt";
        }
        buffer.resize(buffer.size() * 2);
    }
    return {};
}

std::filesystem::path UserGamePathFile() {
    return Common::FS::GetUserPath(Common::FS::PathType::SystemDir) / "game_path.txt";
}

std::vector<std::filesystem::path> GamePathFiles() {
    std::vector<std::filesystem::path> paths;
    const auto beside_exe = ExecutableGamePathFile();
    std::error_code ec;
    if (!beside_exe.empty() && std::filesystem::is_regular_file(beside_exe, ec)) {
        paths.push_back(beside_exe);
    }
    paths.push_back(UserGamePathFile());
    return paths;
}

void RememberGameFolder(const std::filesystem::path& folder) {
    const auto u8 = folder.u8string();
    const std::string path{u8.begin(), u8.end()};
    const auto local = ExecutableGamePathFile();
    for (const auto& file : {local, UserGamePathFile()}) {
        if (file.empty()) {
            continue;
        }
        std::ofstream out{file, std::ios::trunc};
        if (out) {
            out << path;
            return;
        }
    }
}

/// Asks for the game's folder with the system folder picker. Empty if cancelled.
std::filesystem::path PickGameFolder() {
    std::filesystem::path picked;
    const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    IFileOpenDialog* dialog = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_ALL,
                                   IID_PPV_ARGS(&dialog)))) {
        DWORD options = 0;
        dialog->GetOptions(&options);
        dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
        dialog->SetTitle(L"Select your inFAMOUS Second Son game folder (the one with eboot.bin)");
        IShellItem* item = nullptr;
        if (SUCCEEDED(dialog->Show(nullptr)) && SUCCEEDED(dialog->GetResult(&item))) {
            PWSTR path = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
                picked = path;
                CoTaskMemFree(path);
            }
            item->Release();
        }
        dialog->Release();
    } else {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, AppName,
                                 "The folder picker could not be opened. Write the game folder's "
                                 "path into a file named game_path.txt next to "
                                 "InfamousSecondSon.exe, then start the game again.",
                                 nullptr);
    }
    if (SUCCEEDED(init)) {
        CoUninitialize();
    }
    return picked;
}

} // Anonymous namespace

bool IsGameFolder(const std::filesystem::path& folder) {
    return GameIdForFolder(folder).has_value();
}

std::optional<std::string> GameIdForFolder(const std::filesystem::path& folder) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(folder / "eboot.bin", ec)) {
        return std::nullopt;
    }
    std::ifstream sfo(folder / "sce_sys" / "param.sfo", std::ios::binary);
    const std::string data{std::istreambuf_iterator<char>(sfo), {}};
    for (const auto serial : {Common::InfamousSecondSonCusa00004,
                              Common::InfamousSecondSonCusa00223}) {
        if (data.find(serial) != std::string::npos) {
            return std::string{serial};
        }
    }
    return std::nullopt;
}

std::optional<std::filesystem::path> ResolveGameFolder(const std::filesystem::path& path) {
    std::error_code ec;
    if (std::filesystem::is_regular_file(path, ec)) {
        if (path.filename() == "eboot.bin") {
            const auto folder = path.parent_path();
            if (IsGameFolder(folder)) {
                return folder;
            }
            return std::nullopt;
        }
        return std::nullopt;
    }
    if (!std::filesystem::is_directory(path, ec)) {
        return std::nullopt;
    }
    if (IsGameFolder(path)) {
        return path;
    }

    // A parent directory such as E:\Games\infam2 may contain the serial-named game folder.
    std::optional<std::filesystem::path> found;
    std::filesystem::directory_iterator it{path, ec};
    for (const std::filesystem::directory_iterator end; !ec && it != end; it.increment(ec)) {
        if (!it->is_directory(ec) || ec || !IsGameFolder(it->path())) {
            continue;
        }
        if (found) {
            return std::nullopt;
        }
        found = it->path();
    }
    return found;
}

std::optional<std::filesystem::path> FindGameFolder() {
    for (const auto& path : GamePathFiles()) {
        if (std::ifstream file{path}) {
            std::string line;
            std::getline(file, line);
            const auto remembered = std::filesystem::path{std::u8string(line.begin(), line.end())};
            if (!line.empty()) {
                if (const auto folder = ResolveGameFolder(remembered)) {
                    return folder;
                }
            }
        }
    }
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_INFORMATION, AppName,
                             "Select the folder of your inFAMOUS Second Son game dump "
                             "(CUSA00004 or CUSA00223). Select the folder containing the game, "
                             "or its CUSA folder with eboot.bin inside.\n\n"
                             "This is asked only once for this build.",
                             nullptr);
    while (true) {
        const auto picked = PickGameFolder();
        if (picked.empty()) {
            return std::nullopt;
        }
        if (const auto folder = ResolveGameFolder(picked)) {
            RememberGameFolder(*folder);
            return folder;
        }
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_WARNING, AppName,
                                 "That folder doesn't contain an inFAMOUS Second Son "
                                 "(CUSA00004 or CUSA00223) dump with eboot.bin and sce_sys.",
                                 nullptr);
    }
}

} // namespace App
