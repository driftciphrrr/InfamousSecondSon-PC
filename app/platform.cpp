// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#include "app/platform.h"

#ifdef _WIN32
#include <windows.h>
#include <timeapi.h>
#include <cstdio>
#include <cstdlib>
#pragma comment(lib, "winmm.lib")

#ifndef PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION
#define PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION 0x4
#endif

#ifdef INFAMOUS_PGO_GEN
#include <cstdlib>
#include <string>
#include <thread>
// Profile-guided optimisation, first step: a build made with INFAMOUS_PGO=gen counts what runs
// while the game is played, and the release build is then optimised for that (build_pgo.bat).
extern "C" int __llvm_profile_write_file(void);
extern "C" void __llvm_profile_set_filename(const char*);
#endif

// Laptops with both an integrated and a dedicated GPU run the game on the dedicated one.
extern "C" {
__declspec(dllexport) DWORD NvOptimusEnablement = 1;
__declspec(dllexport) int AmdPowerXpressRequestHighPerformance = 1;
}
#endif

namespace App::Platform {

void ConfigureProcess() {
#ifdef _WIN32
    // The exe is a Windows app (no console window, like any PC game). INFAMOUS_CONSOLE=1 opens
    // one for the log; started from a terminal, the log goes to that terminal.
    if (const char* console = std::getenv("INFAMOUS_CONSOLE"); console && console[0] == '1') {
        if (!AttachConsole(ATTACH_PARENT_PROCESS)) {
            AllocConsole();
        }
        FILE* out = nullptr;
        freopen_s(&out, "CONOUT$", "w", stdout);
        freopen_s(&out, "CONOUT$", "w", stderr);
    }

    // Since Windows 10 2004 each process gets the timer resolution it asks for, and the default
    // tick is 15.6 ms: without this the game's short sleeps and timed waits, which it paces its
    // threads with, overslept by up to a whole tick.
    timeBeginPeriod(1);

    // Windows 11 may run a process it judges in the background on the efficiency cores, at low
    // clocks, and stop honouring its timer resolution; a game is never one.
    PROCESS_POWER_THROTTLING_STATE throttling{};
    throttling.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    throttling.ControlMask =
        PROCESS_POWER_THROTTLING_EXECUTION_SPEED | PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
    throttling.StateMask = 0;
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &throttling,
                          sizeof(throttling));

    // Drawn at the display's own resolution, rather than scaled up by Windows on displays set
    // to more than 100% scaling.
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    SetConsoleOutputCP(CP_UTF8);

#ifdef INFAMOUS_PGO_GEN
    // Written next to the exe, every 10 s and on quitting: the game quits with quick_exit,
    // which skips the profile runtime's own write at exit.
    static std::string profile_path = [] {
        char path[MAX_PATH]{};
        GetModuleFileNameA(nullptr, path, MAX_PATH);
        std::string dir{path};
        return dir.substr(0, dir.find_last_of('\\')) + "\\infamous.profraw";
    }();
    __llvm_profile_set_filename(profile_path.c_str());
    std::at_quick_exit([] { __llvm_profile_write_file(); });
    std::thread{[] {
        for (;;) {
            Sleep(10'000);
            __llvm_profile_write_file();
        }
    }}.detach();
#endif
#endif
}

bool ClaimSingleInstance() {
#ifdef _WIN32
    // Held until the process ends.
    CreateMutexW(nullptr, TRUE, L"Local\\InfamousSecondSonPC.Running");
    if (GetLastError() != ERROR_ALREADY_EXISTS) {
        return true;
    }
    struct Search {
        DWORD own_pid;
        HWND found;
    } search{GetCurrentProcessId(), nullptr};
    EnumWindows(
        [](HWND window, LPARAM param) -> BOOL {
            auto* search = reinterpret_cast<Search*>(param);
            wchar_t title[128]{};
            GetWindowTextW(window, title, 128);
            DWORD pid = 0;
            GetWindowThreadProcessId(window, &pid);
            if (pid != search->own_pid && IsWindowVisible(window) &&
                wcsstr(title, L"Second Son") != nullptr) {
                search->found = window;
                return FALSE;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&search));
    if (search.found) {
        ShowWindow(search.found, SW_RESTORE);
        SetForegroundWindow(search.found);
    }
    return false;
#else
    return true;
#endif
}

} // namespace App::Platform
