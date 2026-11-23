// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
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

/// Label timing (logged with the waits): when the GPU command thread decoded a label write and
/// when the draw recording thread made it, by address, for the waits to tell which part of
/// their time went where.
namespace Detail {
/// The draw recording thread's time by what it made (TSC ticks, the slots of
/// Rasterizer::b_ticks: decode, repeat draws, full draws, runs, indirect draws, dispatches,
/// tasks), only ever growing; written by that thread alone.
inline std::array<std::atomic<u64>, 7> g_stage_b_ticks{};
struct LabelTrace {
    std::atomic<VAddr> addr{};
    std::atomic<s64> decoded{};
    std::atomic<s64> written{};
    std::array<std::atomic<u64>, 7> ticks_decoded{};
    std::array<std::atomic<u64>, 7> ticks_written{};
};
inline std::array<LabelTrace, 64> g_label_traces{};
s64 TraceNow();
inline LabelTrace& TraceSlot(VAddr addr) {
    return g_label_traces[(addr >> 3) & 63];
}
} // namespace Detail
inline void TraceDecoded(VAddr addr) {
    auto& slot = Detail::TraceSlot(addr);
    slot.addr.store(addr, std::memory_order_relaxed);
    for (size_t i = 0; i < Detail::g_stage_b_ticks.size(); ++i) {
        slot.ticks_decoded[i].store(Detail::g_stage_b_ticks[i].load(std::memory_order_relaxed),
                                    std::memory_order_relaxed);
    }
    slot.decoded.store(Detail::TraceNow(), std::memory_order_release);
}
inline void TraceWritten(VAddr addr) {
    auto& slot = Detail::TraceSlot(addr);
    if (slot.addr.load(std::memory_order_relaxed) == addr) {
        for (size_t i = 0; i < Detail::g_stage_b_ticks.size(); ++i) {
            slot.ticks_written[i].store(Detail::g_stage_b_ticks[i].load(std::memory_order_relaxed),
                                        std::memory_order_relaxed);
        }
        slot.written.store(Detail::TraceNow(), std::memory_order_release);
    }
}

/// Ceiling probe, unsafe (INFAMOUS_AB=particle_label_early): a write the GPU command thread
/// decodes to the particle compute context's label is made right away, not when the draw
/// recording thread gets to it, in every other 10 s window. Measures what the ~1 ms between
/// the two costs the game; the particle outputs may be read before they are made.
void EarlyParticleLabel(VAddr addr, u32 value);

/// A fence or label was written to the game's memory.
inline void NotifyLabelWritten() {
    Detail::g_label_epoch.fetch_add(1, std::memory_order_seq_cst);
    if (Detail::g_sleepers.load(std::memory_order_seq_cst) != 0) [[unlikely]] {
        Detail::WakeSleepers();
    }
}

} // namespace Core::GameWaits
