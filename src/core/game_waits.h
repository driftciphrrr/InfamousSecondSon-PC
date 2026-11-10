// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include "common/types.h"

// The game's main thread polls GPU labels in three loops, sleeping 50 us between looks with a
// busy loop on the time stamp counter (eboot 0x53b2b0): twice a frame for the particle system's
// compute submissions (0x1695e0, before it reads their results and before the frame is
// submitted) and once for the previous frame's last label (0x1f2700). A third of that thread's
// time in the 11-09 logs, all of it a core kept busy and each wait ending up to 50 us late.
// The hook waits on the label itself: looking at it between pauses, and on CPUs with few
// hardware threads asleep until the draw recording thread writes a label.
namespace Core::GameWaits {

/// Before the game's entry runs. INFAMOUS_LABEL_WAIT=0 leaves the game's loop alone, =1 only
/// spins, =2 sleeps (the default on 8 hardware threads or fewer).
void Install(VAddr eboot_base, u64 eboot_size);

namespace Detail {
inline std::atomic<u32> g_label_epoch{};
inline std::atomic<u32> g_sleepers{};
void WakeSleepers();
} // namespace Detail

/// A fence or label was written to the game's memory.
inline void NotifyLabelWritten() {
    Detail::g_label_epoch.fetch_add(1, std::memory_order_seq_cst);
    if (Detail::g_sleepers.load(std::memory_order_seq_cst) != 0) [[unlikely]] {
        Detail::WakeSleepers();
    }
}

} // namespace Core::GameWaits
