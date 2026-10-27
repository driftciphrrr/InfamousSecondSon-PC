// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/alignment.h"
#include "common/arch.h"
#include "core/libraries/kernel/threads/pthread.h"
#include "thread.h"
#include <windows.h>
#include "common/ntapi.h"

namespace Core {

static constexpr u32 ORBIS_MXCSR = 0x9fc0;
static constexpr u32 ORBIS_FPUCW = 0x037f;

NativeThread::NativeThread() : native_handle{0} {}

NativeThread::~NativeThread() {}

int NativeThread::Create(ThreadFunc func, void* arg) {
    native_handle = CreateThread(nullptr, 0, func, arg, 0, nullptr);
    if (native_handle == nullptr) {
        return GetLastError();
    }
    return 0;
}

void NativeThread::Exit() {
    if (!native_handle) {
        return;
    }

    tid = 0;

    native_handle = nullptr;
    ExitThread(0);
}

void NativeThread::Initialize() {
    // Set MXCSR and FPUCW registers to the values used by Orbis.
    _mm_setcsr(ORBIS_MXCSR);
    asm volatile("fldcw %0" : : "m"(ORBIS_FPUCW));
    tid = GetCurrentThreadId();
}

} // namespace Core
