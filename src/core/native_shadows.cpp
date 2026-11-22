// SPDX-FileCopyrightText: Copyright 2026 InfamousSecondSon-PC
// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <chrono>
#include <cstring>
#include <iterator>
#include <string>
#include <fmt/format.h>
#include <thread>
#include <windows.h>
#include <xbyak/xbyak.h>
#include "common/ab_test.h"
#include "common/logging/log.h"
#include "core/cpu_patches.h"
#include "core/native_shadows.h"

namespace Core::NativeShadows {
namespace {

/// push rbp; mov rbp, rsp; push r15 - every probed function starts so; relocated into the cave.
constexpr u8 Prologue[] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57};
constexpr size_t RelocatedBytes = sizeof(Prologue);

/// Functions on the shadow path (RESEARCH_NOTES, from CUSA00004; the same code in CUSA00223),
/// counted to confirm which ones this build runs. Only the caster draw may be skipped.
struct Probe {
    u64 offset;
    const char* name;
    bool skippable;
    /// Skipped only when called from here (the call's return address, eboot offset); 0: any.
    u64 skip_caller = 0;
};
constexpr Probe Probes[] = {
    // In CUSA00223 the cascade loop (0x43c490) and its caster draw (0x198bc0) don't run: the
    // cascades go through 0x442ba0, which draws between its target bind and unbind with 0x198670.
    {0x442ba0, "cascade pass", false},   {0x198670, "list draw", true, 0x442d3e},
    {0x1ef4e0, "cascade 0x1ef4e0", false}, {0x442da0, "cascade 0x442da0", false},
    {0x191100, "frame", false},          {0x439ab0, "cascade target bind", false},
    {0x198bc0, "old caster draw", false},
};
constexpr size_t NumProbes = std::size(Probes);

struct Counts {
    u32 calls[NumProbes]; ///< calls per probe
    u32 skipped;          ///< caster draws skipped in the A/B's off half
};

class ProbeCave : public Xbyak::CodeGenerator {
public:
    ProbeCave(u8* code, size_t size, u32* calls, u32* skipped, const void* skip_flag,
              u64 skip_caller, const u8* return_to)
        : Xbyak::CodeGenerator(size, code) {
        Xbyak::Label original;
        // At the entry: rdi, rsi, rdx, rcx, r8, r9 are the arguments; rax, r10, r11 are free.
        mov(rax, reinterpret_cast<u64>(calls));
        lock();
        inc(dword[rax]);
        if (skip_flag) {
            mov(r10, reinterpret_cast<u64>(skip_flag));
            cmp(byte[r10], 0);
            je(original, T_NEAR);
            if (skip_caller != 0) {
                // The list draw is the game's general one: only the cascade pass's call.
                mov(r11, skip_caller);
                cmp(qword[rsp], r11);
                jne(original, T_NEAR);
            }
            mov(rax, reinterpret_cast<u64>(skipped));
            lock();
            inc(dword[rax]);
            ret();
        }
        L(original);
        push(rbp);
        mov(rbp, rsp);
        push(r15);
        jmp(return_to, T_NEAR);
    }
};

Counts* g_counts = nullptr;
std::jthread g_reporter;

bool Hook(u8* site, u8* cave_code, size_t cave_size, u32* calls, u32* skipped,
          const void* skip_flag, u64 skip_caller) {
    try {
        ProbeCave cave(cave_code, cave_size, calls, skipped, skip_flag, skip_caller,
                       site + RelocatedBytes);
    } catch (const Xbyak::Error& e) {
        LOG_WARNING(Core, "Native shadows: cave generation failed ({})", static_cast<int>(e));
        return false;
    }
    const s64 rel = reinterpret_cast<s64>(cave_code) - reinterpret_cast<s64>(site + 5);
    if (rel < INT32_MIN || rel > INT32_MAX) {
        return false;
    }
    u8 patch[RelocatedBytes] = {0xe9, 0, 0, 0, 0, 0x90};
    const s32 rel32 = static_cast<s32>(rel);
    std::memcpy(patch + 1, &rel32, sizeof(rel32));
    DWORD old_protect = 0;
    if (!VirtualProtect(site, sizeof(patch), PAGE_EXECUTE_READWRITE, &old_protect)) {
        return false;
    }
    std::memcpy(site, patch, sizeof(patch));
    VirtualProtect(site, sizeof(patch), old_protect, &old_protect);
    FlushInstructionCache(GetCurrentProcess(), site, sizeof(patch));
    return true;
}

} // Anonymous namespace

void Install(VAddr eboot_base, u64 eboot_size) {
    if (!Common::AbTest::Tests("shadow_casters") || g_counts != nullptr) {
        return;
    }
    constexpr size_t CaveSize = 96;
    u8* const block = AllocateTrampolineSpace(reinterpret_cast<u8*>(eboot_base + Probes[0].offset),
                                              64 + CaveSize * NumProbes);
    if (block == nullptr) {
        LOG_WARNING(Core, "Native shadows: no trampoline space");
        return;
    }
    auto* counts = reinterpret_cast<Counts*>(block);
    std::memset(counts, 0, sizeof(Counts));
    static_assert(sizeof(Counts) <= 64);
    for (size_t i = 0; i < NumProbes; ++i) {
        const auto& probe = Probes[i];
        u8* const site = reinterpret_cast<u8*>(eboot_base + probe.offset);
        if (eboot_size <= probe.offset + RelocatedBytes ||
            std::memcmp(site, Prologue, sizeof(Prologue)) != 0) {
            LOG_WARNING(Core, "Native shadows: {} not found at {:#x}", probe.name, probe.offset);
            continue;
        }
        // The A/B's off half (Common::AbTest::phase_b) skips the casters.
        const void* flag = probe.skippable ? &Common::AbTest::phase_b : nullptr;
        const u64 caller = probe.skip_caller ? eboot_base + probe.skip_caller : 0;
        if (!Hook(site, block + 64 + CaveSize * i, CaveSize, &counts->calls[i], &counts->skipped,
                  flag, caller)) {
            LOG_WARNING(Core, "Native shadows: {} not hooked", probe.name);
        }
    }
    g_counts = counts;
    LOG_INFO(Core, "Native shadows: probes in at eboot {:#x}", eboot_base);
    g_reporter = std::jthread{[counts](std::stop_token token) {
        while (!token.stop_requested()) {
            std::this_thread::sleep_for(std::chrono::seconds{10});
            std::string text;
            for (size_t i = 0; i < NumProbes; ++i) {
                text += fmt::format("{}{} {}", i ? ", " : "", Probes[i].name,
                                    std::atomic_ref{counts->calls[i]}.exchange(0));
            }
            LOG_INFO(Core, "Native shadows: calls in 10 s: {}; casters skipped {}", text,
                     std::atomic_ref{counts->skipped}.exchange(0));
        }
    }};
}

} // namespace Core::NativeShadows
