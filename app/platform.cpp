// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#include "app/platform.h"

#include <windows.h>
#include <tlhelp32.h>
#include <timeapi.h>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <filesystem>
#include <vector>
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

namespace App::Platform {

void ConfigureProcess() {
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
}

namespace {
wchar_t g_log_dir[MAX_PATH * 2]{};

LONG WINAPI ShowCrash(EXCEPTION_POINTERS* info) {
    const auto* record = info->ExceptionRecord;
    wchar_t module[MAX_PATH]{L"unknown module"};
    unsigned long long offset = reinterpret_cast<unsigned long long>(record->ExceptionAddress);
    HMODULE handle = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           static_cast<LPCWSTR>(record->ExceptionAddress), &handle) &&
        handle) {
        wchar_t path[MAX_PATH]{};
        if (GetModuleFileNameW(handle, path, MAX_PATH)) {
            const wchar_t* name = wcsrchr(path, L'\\');
            wcsncpy_s(module, name ? name + 1 : path, _TRUNCATE);
        }
        offset -= reinterpret_cast<unsigned long long>(handle);
    }
    wchar_t text[2048];
    swprintf_s(text,
               L"The game stopped with an error (exception 0x%08lX in %s+0x%llX).\n\n"
               L"Please send the files in this folder to the developer:\n%s",
               record->ExceptionCode, module, offset,
               g_log_dir[0] ? g_log_dir : L"(the Logs folder)");
    MessageBoxW(nullptr, text, L"inFAMOUS Second Son", MB_OK | MB_ICONERROR | MB_SETFOREGROUND |
                                                            MB_TOPMOST);
    return EXCEPTION_EXECUTE_HANDLER;
}
} // Anonymous namespace

void ShowCrashes(const std::filesystem::path& log_dir) {
    wcsncpy_s(g_log_dir, log_dir.c_str(), _TRUNCATE);
    SetUnhandledExceptionFilter(ShowCrash);
}

bool ClaimSingleInstance() {
    // Held until the process ends.
    const HANDLE mutex = CreateMutexW(nullptr, TRUE, L"Local\\InfamousSecondSonPC.Running");
    if (GetLastError() != ERROR_ALREADY_EXISTS) {
        return true;
    }
    // The other copies (InfamousSecondSon.exe or InfamousSecondSon-compat.exe).
    const DWORD own_pid = GetCurrentProcessId();
    std::vector<DWORD> others;
    if (const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        snapshot != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W entry{};
        entry.dwSize = sizeof(entry);
        for (BOOL more = Process32FirstW(snapshot, &entry); more;
             more = Process32NextW(snapshot, &entry)) {
            if (entry.th32ProcessID != own_pid &&
                _wcsnicmp(entry.szExeFile, L"InfamousSecondSon", 17) == 0) {
                others.push_back(entry.th32ProcessID);
            }
        }
        CloseHandle(snapshot);
    }
    struct Search {
        DWORD own_pid;
        const std::vector<DWORD>* others;
        HWND found;
    } search{own_pid, &others, nullptr};
    EnumWindows(
        [](HWND window, LPARAM param) -> BOOL {
            auto* search = reinterpret_cast<Search*>(param);
            DWORD pid = 0;
            GetWindowThreadProcessId(window, &pid);
            if (pid == search->own_pid || !IsWindowVisible(window)) {
                return TRUE;
            }
            bool other = false;
            for (const DWORD p : *search->others) {
                other |= p == pid;
            }
            wchar_t title[128]{};
            GetWindowTextW(window, title, 128);
            if (other || (search->others->empty() && wcsstr(title, L"Second Son") != nullptr)) {
                search->found = window;
                return FALSE;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&search));
    if (search.found && !IsHungAppWindow(search.found)) {
        ShowWindow(search.found, SW_RESTORE);
        SetForegroundWindow(search.found);
        return false;
    }

    // A copy with no window, or a frozen one: one that hung while starting. Before, every later
    // start quit at once without a word, so the game seemed not to open at all, even as
    // administrator.
    if (others.empty() && mutex) {
        // Its process is already gone; the mutex is released as it ends.
        const DWORD wait = WaitForSingleObject(mutex, 3000);
        if (wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED) {
            return true;
        }
    }
    const int answer = MessageBoxW(
        nullptr,
        L"inFAMOUS Second Son is already running in the background and isn't responding (an "
        L"earlier start may have hung).\n\nEnd it and start the game?",
        L"inFAMOUS Second Son", MB_YESNO | MB_ICONWARNING | MB_SETFOREGROUND);
    if (answer != IDYES) {
        return false;
    }
    bool denied = false;
    for (const DWORD pid : others) {
        const HANDLE process = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid);
        if (!process) {
            denied = true;
            continue;
        }
        if (TerminateProcess(process, 1)) {
            WaitForSingleObject(process, 5000);
        } else {
            denied = true;
        }
        CloseHandle(process);
    }
    if (mutex) {
        // The other copy's end released the mutex as abandoned: this copy owns it now.
        const DWORD wait = WaitForSingleObject(mutex, 5000);
        if (wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED) {
            return true;
        }
    }
    MessageBoxW(nullptr,
                denied ? L"The copy running in the background could not be ended (it may have "
                         L"been started as administrator). End InfamousSecondSon.exe in Task "
                         L"Manager (Details tab), then start the game again."
                       : L"The copy running in the background did not end. End "
                         L"InfamousSecondSon.exe in Task Manager (Details tab), then start the "
                         L"game again.",
                L"inFAMOUS Second Son", MB_OK | MB_ICONERROR);
    return false;
}

} // namespace App::Platform
