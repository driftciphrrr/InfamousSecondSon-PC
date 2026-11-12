// SPDX-FileCopyrightText: 2013 Dolphin Emulator Project
// SPDX-FileCopyrightText: 2014 Citra Emulator Project
// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <ctime>
#include <string>
#include <thread>
#include <vector>
#include <fmt/format.h>

#include "core/libraries/fiber/fiber.h"
#include "core/libraries/kernel/threads/pthread.h"

#include "common/error.h"
#include "common/logging/log.h"
#include "common/thread.h"
#include "ntapi.h"
#include <windows.h>
#include "common/string_util.h"


namespace Common {


void SetCurrentThreadRealtime(const std::chrono::nanoseconds period_ns) {
    // The multimedia class scheduler's "Games" task runs the thread above the rest of the
    // system while it has work, as a native game's frame pacing thread is, so it keeps its
    // period under load. Loaded at run time, it needs no import library.
    using AvSetMmThreadCharacteristicsFn = HANDLE(WINAPI*)(LPCWSTR, LPDWORD);
    static const auto av_set_mm_thread_characteristics = [] {
        const HMODULE avrt = LoadLibraryW(L"avrt.dll");
        return avrt ? reinterpret_cast<AvSetMmThreadCharacteristicsFn>(
                          GetProcAddress(avrt, "AvSetMmThreadCharacteristicsW"))
                    : nullptr;
    }();
    DWORD task_index = 0;
    if (!av_set_mm_thread_characteristics ||
        !av_set_mm_thread_characteristics(L"Games", &task_index)) {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    }
    SetCurrentThreadHighQos();
}



void SetCurrentThreadHighQos() {
    // Windows can run threads it judges unimportant slowly, on the efficiency cores of hybrid
    // CPUs. The threads a frame waits on opt out, so they stay on the performance cores.
    THREAD_POWER_THROTTLING_STATE state{};
    state.Version = THREAD_POWER_THROTTLING_CURRENT_VERSION;
    state.ControlMask = THREAD_POWER_THROTTLING_EXECUTION_SPEED;
    state.StateMask = 0;
    SetThreadInformation(GetCurrentThread(), ThreadPowerThrottling, &state, sizeof(state));
}

namespace {

/// The CPU sets of the most performant efficiency class, and each logical processor's class.
struct CoreClasses {
    std::vector<ULONG> fast_sets;
    std::vector<ULONG> slow_sets;
    /// By group << 8 | number; true for the fastest class.
    std::array<bool, 4 * 256> fast{};
    bool hybrid{};

    CoreClasses() {
        ULONG length = 0;
        GetSystemCpuSetInformation(nullptr, 0, &length, GetCurrentProcess(), 0);
        std::vector<u8> buffer(length);
        auto* const base = reinterpret_cast<SYSTEM_CPU_SET_INFORMATION*>(buffer.data());
        if (length == 0 ||
            !GetSystemCpuSetInformation(base, length, &length, GetCurrentProcess(), 0)) {
            return;
        }
        BYTE fastest = 0, slowest = 0xFF;
        const auto for_each = [&](auto&& func) {
            for (ULONG offset = 0; offset < length;) {
                const auto* info =
                    reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION*>(buffer.data() + offset);
                if (info->Type == CpuSetInformation) {
                    func(info->CpuSet);
                }
                offset += info->Size;
            }
        };
        for_each([&](const auto& set) {
            fastest = std::max(fastest, set.EfficiencyClass);
            slowest = std::min(slowest, set.EfficiencyClass);
        });
        hybrid = fastest != slowest;
        // The efficiency cores: the class just below the fastest (not low-power cores, if any).
        BYTE below = slowest;
        for_each([&](const auto& set) {
            if (set.EfficiencyClass < fastest) {
                below = std::max(below, set.EfficiencyClass);
            }
        });
        for_each([&](const auto& set) {
            if (set.EfficiencyClass == fastest) {
                fast_sets.push_back(set.Id);
                const u32 index = (u32{set.Group} << 8) | set.LogicalProcessorIndex;
                if (index < fast.size()) {
                    fast[index] = true;
                }
            } else if (set.EfficiencyClass == below) {
                slow_sets.push_back(set.Id);
            }
        });
    }
};

const CoreClasses& GetCoreClasses() {
    static const CoreClasses classes;
    return classes;
}

} // Anonymous namespace

bool PinCurrentThreadToPerformanceCores() {
    const auto& classes = GetCoreClasses();
    if (!classes.hybrid || classes.fast_sets.empty()) {
        return false;
    }
    return SetThreadSelectedCpuSets(GetCurrentThread(), classes.fast_sets.data(),
                                    static_cast<ULONG>(classes.fast_sets.size())) != FALSE;
}

bool PinCurrentThreadToEfficiencyCores() {
    const auto& classes = GetCoreClasses();
    if (!classes.hybrid || classes.slow_sets.empty()) {
        return false;
    }
    return SetThreadSelectedCpuSets(GetCurrentThread(), classes.slow_sets.data(),
                                    static_cast<ULONG>(classes.slow_sets.size())) != FALSE;
}

bool OnPerformanceCore() {
    const auto& classes = GetCoreClasses();
    if (!classes.hybrid) {
        return true;
    }
    PROCESSOR_NUMBER number{};
    GetCurrentProcessorNumberEx(&number);
    const u32 index = (u32{number.Group} << 8) | number.Number;
    return index < classes.fast.size() && classes.fast[index];
}

bool FewCpuThreads() {
    static const bool few = [] {
        if (const char* env = std::getenv("INFAMOUS_FEW_CORES"); env && env[0]) {
            return env[0] != '0';
        }
        const unsigned threads = std::thread::hardware_concurrency();
        return threads != 0 && threads <= 8;
    }();
    return few;
}

void PreferOwnPhysicalCore(u32 slot) {
    if (const char* env = std::getenv("INFAMOUS_SPREAD_CORES"); env && env[0] == '0') {
        return;
    }
    if (!FewCpuThreads() || GetCoreClasses().hybrid) {
        return;
    }
    // The first logical processor of each physical core that runs two threads.
    static const std::vector<PROCESSOR_NUMBER> cores = [] {
        std::vector<PROCESSOR_NUMBER> firsts;
        DWORD length = 0;
        GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &length);
        std::vector<u8> buffer(length);
        auto* const base = reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buffer.data());
        if (length == 0 || !GetLogicalProcessorInformationEx(RelationProcessorCore, base, &length)) {
            return firsts;
        }
        for (DWORD offset = 0; offset < length;) {
            const auto* info = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(
                buffer.data() + offset);
            const auto& mask = info->Processor.GroupMask[0];
            if ((info->Processor.Flags & LTP_PC_SMT) != 0 && mask.Mask != 0) {
                unsigned long bit = 0;
                _BitScanForward64(&bit, mask.Mask);
                firsts.push_back({mask.Group, static_cast<BYTE>(bit), 0});
            }
            offset += info->Size;
        }
        return firsts;
    }();
    if (cores.size() < 2) {
        return;
    }
    PROCESSOR_NUMBER ideal = cores[1 + slot % (cores.size() - 1)];
    SetThreadIdealProcessorEx(GetCurrentThread(), &ideal, nullptr);
}

void SetCurrentThreadPriority(ThreadPriority new_priority) {
    auto handle = GetCurrentThread();
    int windows_priority = 0;
    switch (new_priority) {
    case ThreadPriority::Low:
        windows_priority = THREAD_PRIORITY_BELOW_NORMAL;
        break;
    case ThreadPriority::Normal:
        windows_priority = THREAD_PRIORITY_NORMAL;
        break;
    case ThreadPriority::High:
        windows_priority = THREAD_PRIORITY_ABOVE_NORMAL;
        break;
    case ThreadPriority::VeryHigh:
        windows_priority = THREAD_PRIORITY_HIGHEST;
        break;
    case ThreadPriority::Critical:
        windows_priority = THREAD_PRIORITY_TIME_CRITICAL;
        break;
    default:
        windows_priority = THREAD_PRIORITY_NORMAL;
        break;
    }
    SetThreadPriority(handle, windows_priority);
    if (new_priority >= ThreadPriority::High) {
        SetCurrentThreadHighQos();
    }
}

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

namespace {

/// The calling thread's timer for sleeps. A high resolution timer (Windows 10 1803 on) wakes
/// within about half a millisecond; a plain one only on the system timer tick, every 15.6 ms
/// unless the process raised it, so a game sleeping a millisecond slept a whole tick.
HANDLE ThreadSleepTimer() {
    thread_local struct Timer {
        HANDLE handle;
        Timer() {
            handle = CreateWaitableTimerExW(
                nullptr, nullptr,
                CREATE_WAITABLE_TIMER_MANUAL_RESET | CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                TIMER_ALL_ACCESS);
            if (!handle) {
                handle = CreateWaitableTimerExW(nullptr, nullptr,
                                                CREATE_WAITABLE_TIMER_MANUAL_RESET,
                                                TIMER_ALL_ACCESS);
            }
        }
        ~Timer() {
            if (handle) {
                CloseHandle(handle);
            }
        }
    } timer;
    return timer.handle;
}

} // Anonymous namespace

bool AccurateSleep(const std::chrono::nanoseconds duration, std::chrono::nanoseconds* remaining,
                   const bool interruptible) {
    const auto begin_sleep = std::chrono::high_resolution_clock::now();

    LARGE_INTEGER interval{
        .QuadPart = -1 * (duration.count() / 100u),
    };
    // Setting the timer again makes it unsignaled, so it is reused for every sleep.
    HANDLE timer = ThreadSleepTimer();
    SetWaitableTimer(timer, &interval, 0, NULL, NULL, 0);
    const auto ret = WaitForSingleObjectEx(timer, INFINITE, interruptible);

    if (remaining) {
        const auto end_sleep = std::chrono::high_resolution_clock::now();
        const auto sleep_time = end_sleep - begin_sleep;
        *remaining = duration > sleep_time ? duration - sleep_time : std::chrono::nanoseconds(0);
    }
    return ret == WAIT_OBJECT_0;
}



// Sets the debugger-visible name of the current thread.
void SetCurrentThreadName(const char* name) {
    if (Libraries::Kernel::g_curthread) {
        Libraries::Kernel::g_curthread->name = name;
    }
    SetThreadDescription(GetCurrentThread(), UTF8ToUTF16W(name).data());
}

void SetThreadName(void* thread, const char* name) {
    SetThreadDescription(thread, UTF8ToUTF16W(name).data());
}


AccurateTimer::AccurateTimer(std::chrono::nanoseconds target_interval)
    : target_interval(target_interval) {}

void AccurateTimer::Start() {
    const auto begin_sleep = std::chrono::high_resolution_clock::now();
    if (total_wait.count() > 0) {
        AccurateSleep(total_wait, nullptr, false);
    }
    start_time = std::chrono::high_resolution_clock::now();
    total_wait -= std::chrono::duration_cast<std::chrono::nanoseconds>(start_time - begin_sleep);
}

void AccurateTimer::End() {
    auto now = std::chrono::high_resolution_clock::now();
    total_wait +=
        target_interval - std::chrono::duration_cast<std::chrono::nanoseconds>(now - start_time);
}

std::string GetCurrentThreadName() {
    using namespace Libraries::Kernel;
    if (g_curthread && !g_curthread->name.empty()) {
        if (g_curthread->tcb->tcb_fiber) {
            return fmt::format("{}@@{}", g_curthread->name,
                               g_curthread->tcb->tcb_fiber->current_fiber->name);
        }
        return g_curthread->name;
    }
    PWSTR name{};
    if (FAILED(GetThreadDescription(GetCurrentThread(), &name)) || name == nullptr) {
        return "<unknown name>";
    }
    const auto result = Common::UTF16ToUTF8(name);
    LocalFree(name);
    return result;
}

} // namespace Common
