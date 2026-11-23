// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <cstdlib>
#include "common/types.h"
#include <string_view>

/// In-run A/B tests: INFAMOUS_AB=<feature> turns that feature off in every other 10 s Perf
/// window (Common::Perf::OnFlip flips the phase and logs it), so both halves of a run see the
/// same scene and the same machine. Run to run the frame rate moves by up to 10%, more than
/// most changes being measured.
namespace Common::AbTest {

/// Whether this run tests the feature.
inline bool Tests(std::string_view feature) {
    const char* env = std::getenv("INFAMOUS_AB");
    return env && feature == env;
}

/// Phase B: the feature under test is off.
inline std::atomic<bool> phase_b{false};

inline bool PhaseB() {
    return phase_b.load(std::memory_order_relaxed);
}

/// For a feature's own switch: false while the test has it off.
#define AB_TEST_ON(feature)                                                                       \
    ([] {                                                                                          \
        static const bool tested = ::Common::AbTest::Tests(feature);                              \
        return !(tested && ::Common::AbTest::PhaseB());                                            \
    }())

/// Sensitivity probe: with INFAMOUS_AB=<feature>, spins INFAMOUS_SPIN_US microseconds (default 3)
/// at the call in every other 10 s window. If fps falls by about what was added a frame, the
/// thread that spun holds the frame; if not, it has slack. Spun time is counted in spun_ns.
/// Through SPIN_PROBE, so each call site keeps its own test switch.
inline std::atomic<u64> spun_ns{0};
inline void Spin() {
    static const long long us = [] {
        const char* env = std::getenv("INFAMOUS_SPIN_US");
        return env ? std::atoll(env) : 3LL;
    }();
    const auto start = std::chrono::steady_clock::now();
    const auto until = start + std::chrono::microseconds{us};
    auto now = start;
    while (now < until) {
        now = std::chrono::steady_clock::now();
    }
    spun_ns.fetch_add(
        static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - start).count()),
        std::memory_order_relaxed);
}

#define SPIN_PROBE(feature)                                                                        \
    do {                                                                                           \
        static const bool spin_tested = ::Common::AbTest::Tests(feature);                         \
        if (spin_tested && !::Common::AbTest::PhaseB()) {                                          \
            ::Common::AbTest::Spin();                                                              \
        }                                                                                          \
    } while (false)

} // namespace Common::AbTest
