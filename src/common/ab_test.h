// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <cstdlib>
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

} // namespace Common::AbTest
