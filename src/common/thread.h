// SPDX-FileCopyrightText: 2013 Dolphin Emulator Project
// SPDX-FileCopyrightText: 2014 Citra Emulator Project
// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <chrono>
#include "common/types.h"

namespace Common {

enum class ThreadPriority : u32 {
    Low = 0,
    Normal = 1,
    High = 2,
    VeryHigh = 3,
    Critical = 4,
};

void SetCurrentThreadRealtime(std::chrono::nanoseconds period_ns);

void SetCurrentThreadPriority(ThreadPriority new_priority);

/// Keeps the thread off the efficiency cores and out of power saving throttling, for threads a
/// frame waits on. Done for High priority and above, and for realtime threads.
void SetCurrentThreadHighQos();

/// Restricts the thread to the fastest cores of a hybrid CPU (performance cores). Returns false
/// when all cores are alike or it couldn't be done.
bool PinCurrentThreadToPerformanceCores();

/// Restricts the thread to the slower cores of a hybrid CPU (efficiency cores). Returns false
/// when all cores are alike or it couldn't be done.
bool PinCurrentThreadToEfficiencyCores();

/// Whether the calling thread is running on one of the fastest cores right now. Always true on
/// CPUs whose cores are alike.
bool OnPerformanceCore();

/// Whether the CPU has 8 hardware threads or fewer (a 4-core laptop with hyper-threading). The
/// renderer's threads then share cores with each other, and a thread spinning while it waits
/// takes time from the one it waits for. INFAMOUS_FEW_CORES=0/1 overrides it.
bool FewCpuThreads();

/// On few hardware threads with hyper-threading (FewCpuThreads), asks Windows to run the calling
/// thread on its own physical core: `slot` 0, 1, 2... take cores 1, 2, 3... (core 0 gets the
/// most interrupts). A preference, not a pin. INFAMOUS_SPREAD_CORES=0 leaves it to Windows.
void PreferOwnPhysicalCore(u32 slot);

void SetCurrentThreadName(const char* name);

void SetThreadName(void* thread, const char* name);

bool AccurateSleep(std::chrono::nanoseconds duration, std::chrono::nanoseconds* remaining,
                   bool interruptible);

class AccurateTimer {
    std::chrono::nanoseconds target_interval{};
    std::chrono::nanoseconds total_wait{};

    std::chrono::high_resolution_clock::time_point start_time;

public:
    explicit AccurateTimer(std::chrono::nanoseconds target_interval);

    void Start();

    void End();

    std::chrono::nanoseconds GetTotalWait() const {
        return total_wait;
    }

    /// Counts time spent waiting before Start towards the interval, so Start sleeps that less.
    void Skip(std::chrono::nanoseconds elapsed) {
        total_wait -= elapsed;
    }
};

std::string GetCurrentThreadName();

} // namespace Common
