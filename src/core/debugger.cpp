//  SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
//  SPDX-License-Identifier: GPL-2.0-or-later

#include "debugger.h"

#include <iostream>
#include <thread>

#include <Windows.h>
#include <debugapi.h>

bool Core::Debugger::IsDebuggerAttached() {
    return IsDebuggerPresent();
}

void Core::Debugger::WaitForDebuggerAttach() {
    int count = 0;
    while (!IsDebuggerAttached()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        if (--count <= 0) {
            count = 10;
            std::cerr << "Waiting for debugger to attach..." << std::endl;
        }
    }
}
int Core::Debugger::GetCurrentPid() {
    return GetCurrentProcessId();
}

void Core::Debugger::WaitForPid(int pid) {
    HANDLE process_handle = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (process_handle != nullptr) {
        std::cerr << "Waiting for process " << pid << " to exit..." << std::endl;
        WaitForSingleObject(process_handle, INFINITE);
        CloseHandle(process_handle);
    }
}
