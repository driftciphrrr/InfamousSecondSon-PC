// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <chrono>

#include "common/types.h"

#include <windows.h>

namespace Libraries::Kernel {

/// The game's pthread mutexes. A Windows kernel mutex here made every lock and every unlock a
/// system call, taken or not: 37% of the game's main thread's samples and much of its job threads'
/// (11-06 profile). This stays in user space unless a thread really has to wait.
/// State: 0 free, 1 taken, 2 taken and someone may be waiting.
class TimedMutex {
public:
    void lock() {
        u32 expected = 0;
        if (!state.compare_exchange_strong(expected, 1, std::memory_order_acquire)) [[unlikely]] {
            LockSlow();
        }
    }

    bool try_lock() {
        u32 expected = 0;
        return state.compare_exchange_strong(expected, 1, std::memory_order_acquire);
    }

    void unlock() {
        if (state.exchange(0, std::memory_order_release) == 2) [[unlikely]] {
            WakeByAddressSingle(&state);
        }
    }

    template <class Rep, class Period>
    bool try_lock_for(const std::chrono::duration<Rep, Period>& rel_time) {
        constexpr auto zero = std::chrono::duration<Rep, Period>::zero();
        const auto now = std::chrono::steady_clock::now();

        std::chrono::steady_clock::time_point abs_time = now;
        if (rel_time > zero) {
            constexpr auto max = (std::chrono::steady_clock::time_point::max)();
            if (abs_time < max - rel_time) {
                abs_time += rel_time;
            } else {
                abs_time = max;
            }
        }

        return try_lock_until(abs_time);
    }

    template <class Clock, class Duration>
    bool try_lock_until(const std::chrono::time_point<Clock, Duration>& abs_time) {
        if (try_lock()) {
            return true;
        }
        for (;;) {
            if (state.exchange(2, std::memory_order_acquire) == 0) {
                return true;
            }
            const auto now = Clock::now();
            if (abs_time <= now) {
                return false;
            }
            const auto rel_ms = std::chrono::ceil<std::chrono::milliseconds>(abs_time - now);
            Wait(static_cast<DWORD>(std::min<s64>(rel_ms.count(), 0x7fffffff)));
        }
    }

private:
    void LockSlow();
    void Wait(DWORD ms);

    std::atomic<u32> state{0};
};

} // namespace Libraries::Kernel
