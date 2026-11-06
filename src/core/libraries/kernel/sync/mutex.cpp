// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "mutex.h"

#include <immintrin.h>
#include <thread>

#pragma comment(lib, "synchronization.lib")

namespace Libraries::Kernel {

void TimedMutex::Wait(DWORD ms) {
    u32 taken_with_waiters = 2;
    WaitOnAddress(&state, &taken_with_waiters, sizeof(taken_with_waiters), ms);
}

void TimedMutex::LockSlow() {
    // The game holds its locks briefly: a short spin saves the sleep and the wake-up. Shorter on
    // few threads, where the holder may be waiting for this core.
    static const u32 spins = std::thread::hardware_concurrency() > 8 ? 512 : 32;
    for (u32 i = 0; i < spins; ++i) {
        if (state.load(std::memory_order_relaxed) == 0 && try_lock()) {
            return;
        }
        _mm_pause();
    }
    while (state.exchange(2, std::memory_order_acquire) != 0) {
        Wait(INFINITE);
    }
}

} // namespace Libraries::Kernel
