// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "mutex.h"

#include "common/assert.h"

namespace Libraries::Kernel {

TimedMutex::TimedMutex() {
    mtx = CreateMutex(nullptr, false, nullptr);
    ASSERT(mtx);
}

TimedMutex::~TimedMutex() {
    CloseHandle(mtx);
}

void TimedMutex::lock() {
    for (;;) {
        u64 res = WaitForSingleObjectEx(mtx, INFINITE, true);
        if (res == WAIT_OBJECT_0) {
            return;
        }
    }
}

bool TimedMutex::try_lock() {
    return WaitForSingleObjectEx(mtx, 0, true) == WAIT_OBJECT_0;
}

void TimedMutex::unlock() {
    ReleaseMutex(mtx);
}

} // namespace Libraries::Kernel