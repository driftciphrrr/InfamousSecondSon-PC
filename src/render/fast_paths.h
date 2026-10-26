// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>

#include "common/ab_test.h"
#include "common/logging/log.h"

/// Shortcuts on the GPU command thread that skip work a draw would redo unchanged (remembered
/// render state, texture sets). On by default; the Home key switches them all off and on again
/// while playing, so their effect can be compared in one run (the 10 s Perf lines show both).
namespace VideoCore::FastPaths {

inline std::atomic<bool> enabled{true};

inline bool Enabled() {
    return enabled.load(std::memory_order_relaxed) && AB_TEST_ON("fast_paths");
}

inline void Toggle() {
    const bool now = !enabled.load(std::memory_order_relaxed);
    enabled.store(now, std::memory_order_relaxed);
    LOG_INFO(Render, "Fast paths switched {}", now ? "ON" : "OFF");
}

} // namespace VideoCore::FastPaths
