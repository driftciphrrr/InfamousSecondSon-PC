// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <atomic>
#include <chrono>
#include <cstring>

#include <windows.h>
#include <xbyak/xbyak.h>

#include "common/logging/log.h"
#include "core/cpu_patches.h"
#include "core/pad_motion.h"

namespace Core::PadMotion {

namespace {

using Clock = std::chrono::steady_clock;

/// The script joystick's property getters (reflection entries 0xd3a310..0xd3a730, found in the
/// CUSA00223 eboot 2026-11-23): each is `mov rdi, [rdi + 0x28]; test rdi, rdi; cmove rdi, [default
/// joystick]; mov rax, [rdi]; jmp [rax + slot]`.
enum Getter { Roll, Pitch, Reticle, GyroX, GyroY, GyroZ, ResetHeading, NumGetters };
constexpr std::array<u64, NumGetters> Sites{0x24dee0, 0x24df00, 0x24e020, 0x24e040,
                                            0x24e060, 0x24e080, 0x24e0a0};
constexpr u8 Start[7] = {0x48, 0x8b, 0x7f, 0x28, 0x48, 0x85, 0xff};

struct Counters {
    u32 calls[NumGetters];
};
Counters* g_counters = nullptr;
std::atomic<Clock::rep> g_gyro_at{0};
std::atomic<Clock::rep> g_tilt_at{0};

class CountCave : public Xbyak::CodeGenerator {
public:
    CountCave(u8* code, size_t size, u32* counter, const u8* return_to)
        : Xbyak::CodeGenerator(size, code) {
        mov(rax, reinterpret_cast<u64>(counter));
        inc(dword[rax]);
        mov(rdi, qword[rdi + 0x28]);
        test(rdi, rdi); // the cmove after it takes its flags
        jmp(return_to, T_NEAR);
    }
};

bool Recent(const std::atomic<Clock::rep>& at) {
    const auto then = at.load(std::memory_order_relaxed);
    return then != 0 && Clock::now().time_since_epoch() - Clock::duration{then} <
                            std::chrono::milliseconds{400};
}

} // Anonymous namespace

void Install(VAddr eboot_base, u64 eboot_size) {
    if (g_counters || eboot_size <= Sites.back() + 32) {
        return;
    }
    for (const u64 at : Sites) {
        if (std::memcmp(reinterpret_cast<const void*>(eboot_base + at), Start, sizeof(Start)) != 0) {
            LOG_INFO(Core, "Pad motion: the getters aren't the code this was made for - graffiti "
                           "isn't noticed by itself");
            return;
        }
    }
    constexpr size_t CaveSize = 64;
    u8* const block = AllocateTrampolineSpace(reinterpret_cast<const void*>(eboot_base + Sites[0]),
                                              64 + CaveSize * NumGetters);
    if (!block) {
        return;
    }
    auto* counters = reinterpret_cast<Counters*>(block);
    std::memset(counters, 0, sizeof(*counters));
    for (size_t i = 0; i < NumGetters; ++i) {
        u8* const site = reinterpret_cast<u8*>(eboot_base + Sites[i]);
        u8* const cave = block + 64 + i * CaveSize;
        try {
            CountCave gen(cave, CaveSize, &counters->calls[i], site + sizeof(Start));
        } catch (const Xbyak::Error& e) {
            LOG_WARNING(Core, "Pad motion: cave failed ({})", static_cast<int>(e));
            return;
        }
        const s64 rel = reinterpret_cast<s64>(cave) - reinterpret_cast<s64>(site + 5);
        if (rel < INT32_MIN || rel > INT32_MAX) {
            return;
        }
        // jmp rel32 + a 2-byte nop over the first two instructions (the game has not started).
        u8 patch[sizeof(Start)] = {0xe9, 0, 0, 0, 0, 0x66, 0x90};
        const s32 rel32 = static_cast<s32>(rel);
        std::memcpy(patch + 1, &rel32, sizeof(rel32));
        DWORD old_protect = 0;
        if (!VirtualProtect(site, sizeof(patch), PAGE_EXECUTE_READWRITE, &old_protect)) {
            return;
        }
        std::memcpy(site, patch, sizeof(patch));
        VirtualProtect(site, sizeof(patch), old_protect, &old_protect);
        FlushInstructionCache(GetCurrentProcess(), site, sizeof(patch));
    }
    g_counters = counters;
    LOG_INFO(Core, "Pad motion: script getters counted");
}

void Tick() {
    if (!g_counters) {
        return;
    }
    static Counters last{};
    static Counters logged{};
    static auto logged_at = Clock::now();
    Counters now;
    for (size_t i = 0; i < NumGetters; ++i) {
        now.calls[i] = reinterpret_cast<const volatile u32&>(g_counters->calls[i]);
    }
    const auto time = Clock::now();
    const auto changed = [&](Getter g) { return now.calls[g] != last.calls[g]; };
    if (changed(Reticle) || changed(GyroX) || changed(GyroY) || changed(GyroZ) ||
        changed(ResetHeading)) {
        g_gyro_at.store(time.time_since_epoch().count(), std::memory_order_relaxed);
    }
    if (changed(Roll) || changed(Pitch)) {
        g_tilt_at.store(time.time_since_epoch().count(), std::memory_order_relaxed);
    }
    last = now;
    // What is read, whenever that changes (a line a second at most).
    static u32 logged_mask = 0;
    if (time - logged_at >= std::chrono::seconds{1}) {
        u32 mask = 0;
        for (size_t i = 0; i < NumGetters; ++i) {
            mask |= now.calls[i] != logged.calls[i] ? 1u << i : 0u;
        }
        if (mask != logged_mask) {
            logged_mask = mask;
            LOG_INFO(Core,
                     "Pad motion read by scripts in the last second: roll {} pitch {} reticle {} "
                     "gyro {} {} {} heading reset {}",
                     now.calls[0] - logged.calls[0], now.calls[1] - logged.calls[1],
                     now.calls[2] - logged.calls[2], now.calls[3] - logged.calls[3],
                     now.calls[4] - logged.calls[4], now.calls[5] - logged.calls[5],
                     now.calls[6] - logged.calls[6]);
        }
        logged = now;
        logged_at = time;
    }
}

bool GyroInUse() {
    return Recent(g_gyro_at);
}

bool TiltInUse() {
    return Recent(g_tilt_at);
}

} // namespace Core::PadMotion
