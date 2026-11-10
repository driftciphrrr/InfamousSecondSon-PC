// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

// inFAMOUS Second Son for PC. The game's own x86-64 code runs natively on the engine
// (src/), which provides the PS4 system libraries and turns the GPU's commands into Vulkan. This
// app is what the player starts: it finds the game, sets the process up like a native game, and
// puts its own settings over the core's.

#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include <CLI/CLI.hpp>
#include <SDL3/SDL_messagebox.h>
#include <fmt/ranges.h>

#include "app/app_settings.h"
#include "app/game_folder.h"
#include "app/launcher.h"
#include "app/platform.h"
#include "common/key_manager.h"
#include "common/logging/log.h"
#include "common/memory_patcher.h"
#include "common/path_util.h"
#include "common/singleton.h"
#include "core/debugger.h"
#include "core/emulator_settings.h"
#include "core/file_sys/fs.h"

#include "core/user_settings.h"
#include "emulator.h"

int main(int argc, char* argv[]) {
    App::Platform::ConfigureProcess();

    // The game starts with no arguments, like any PC game. The options are those the core
    // relaunches the game with when it restarts itself, and a few for testing.
    CLI::App cli{App::AppName};
    std::optional<std::string> game_path;
    std::optional<std::filesystem::path> override_root;
    std::optional<int> wait_pid;
    std::optional<std::string> patch_file;
    bool wait_for_debugger = false;
    bool ignore_game_patch = false;
    bool append_log = false;
    cli.add_option("-g,--game", game_path, "The game's folder or its eboot.bin");
    cli.add_option("--override-root", override_root)->check(CLI::ExistingDirectory);
    cli.add_option("--wait-for-pid", wait_pid);
    cli.add_option("-p,--patch", patch_file, "Patch file to apply");
    cli.add_flag("--wait-for-debugger", wait_for_debugger);
    cli.add_flag("-i,--ignore-game-patch", ignore_game_patch);
    cli.add_flag("--log-append", append_log);
    cli.allow_extras();

    // Arguments after `--` go to the game.
    std::vector<std::string> game_args;
    int num_app_args = argc;
    for (int i = 1; i < argc; ++i) {
        if (std::string_view{argv[i]} == "--") {
            num_app_args = i;
            game_args.assign(argv + i + 1, argv + argc);
            break;
        }
    }
    try {
        cli.parse(num_app_args, argv);
    } catch (const CLI::ParseError& e) {
        return cli.exit(e);
    }

    if (wait_pid) {
        Core::Debugger::WaitForPid(*wait_pid);
    }
    // A relaunch waits for the old process above, so by now it is the only one.
    if (!App::Platform::ClaimSingleInstance()) {
        return 0;
    }

    // The game's log is opened once the game's settings are read; this one is for before.
    Common::Log::Setup("startup.log");
    App::Platform::ShowCrashes(Common::FS::GetUserPath(Common::FS::PathType::LogDir));
    LOG_INFO(Debug, "Run: {}", fmt::join(std::span(argv, argc), " "));

    std::filesystem::path game_folder;
    if (game_path) {
        const auto resolved = App::ResolveGameFolder(std::filesystem::path{*game_path});
        if (!resolved) {
            SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, App::AppName,
                                     "The selected path must be the game's folder, its "
                                     "eboot.bin, or a parent with one supported CUSA folder.",
                                     nullptr);
            return 1;
        }
        game_folder = *resolved;
    } else {
        const auto selected_folder = App::FindGameFolder();
        if (!selected_folder) {
            LOG_INFO(Debug, "No game folder selected");
            return 0;
        }
        game_folder = *selected_folder;
    }
    const auto eboot_path = game_folder / "eboot.bin";
    const auto game_id = App::GameIdForFolder(game_folder).value_or(App::GameId);
    LOG_INFO(Debug, "Game folder: {}", game_folder.string());

    KeyManager::GetInstance()->LoadFromFile();
    EmulatorSettings.Load();
    UserSettings.Load();

    if (patch_file) {
        MemoryPatcher::patch_file = *patch_file;
    }
    if (ignore_game_patch) {
        Core::FileSys::MntPoints::ignore_game_patches = true;
    }

    // The launcher, when the player started the game (not a relaunch): settings, then Play.
    if (!game_path && App::LauncherWanted()) {
        LOG_INFO(Debug, "Launcher shown");
        if (!App::RunLauncher(game_folder)) {
            LOG_INFO(Debug, "Launcher closed without playing");
            return 0;
        }
    }

    App::Settings settings;
    settings.Load();

    auto* game = Common::Singleton<Core::Emulator>::Instance();
    game->executableName = argv[0];
    game->waitForDebuggerBeforeRun = wait_for_debugger;
    game->after_settings_load = [&settings, &game_id] { settings.Apply(game_id); };
    game->Run(eboot_path, game_args, override_root, {}, {}, append_log);
    return 0;
}
