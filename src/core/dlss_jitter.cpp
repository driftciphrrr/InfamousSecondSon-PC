// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstring>

#include "common/logging/log.h"
#include "core/cpu_patches.h"
#include "core/dlss_jitter.h"

#include <windows.h>
#include <xbyak/xbyak.h>

namespace Core::DlssJitter {

namespace {

// Eboot vaddrs (CUSA00223). The frame's parity is at 0xe86ed0; 0x472994 picks the window's offset
// by it (x -0.5 and y +0.5 for parity 1, the other way for 0, then divided by the screen's size and
// added to the window -1, -1, 1, 1); 0x472252 stores the weights' subsample indices, (1, 1, 1, 0)
// for parity 0 and (2, 2, 2, 0) for 1, zeros with T2x off.
constexpr u64 OffsetSite = 0x472994;
constexpr u64 OffsetBack = 0x4729a8;
// cmp dword [rdx+8], 1; je; vmovaps xmm1, xmm2; jmp; vmovaps xmm1, xmm0; vmovaps xmm0, xmm2
constexpr std::array<u8, 20> OffsetBytes{0x83, 0x7a, 0x08, 0x01, 0x74, 0x06, 0xc5, 0xf8, 0x28, 0xca,
                                         0xeb, 0x08, 0xc5, 0xf8, 0x28, 0xc8, 0xc5, 0xf8, 0x28, 0xc2};
constexpr u64 IndicesSite = 0x472252;
constexpr u64 IndicesBack = 0x47225a;
// vmovdqu [rbp-0x820], xmm0
constexpr std::array<u8, 8> IndicesBytes{0xc5, 0xfa, 0x7f, 0x85, 0xe0, 0xf7, 0xff, 0xff};

constexpr u32 MaxPhases = 72;
constexpr float TagScale = 1.0f / 1024.0f;

/// Shared with the caves.
struct Shared {
    u32 count;       ///< Positions in use, 0 = the game's own.
    u32 index;       ///< The last position picked.
    u32 last_parity; ///< Of the last pick: a frame may ask more than once.
    u32 slot[2];     ///< By parity: the position, MaxPhases = the game's own.
    float tag[MaxPhases + 1];
    float offset[MaxPhases][2]; ///< Window offsets times the size: -2 x, +2 y of the picture's shift.
};
Shared* g_shared = nullptr;

float Halton(u32 index, u32 base) {
    float f = 1.0f;
    float r = 0.0f;
    while (index > 0) {
        f /= static_cast<float>(base);
        r += f * static_cast<float>(index % base);
        index /= base;
    }
    return r;
}

struct OffsetCave : Xbyak::CodeGenerator {
    OffsetCave(u8* code, size_t size, Shared* shared, const void* back)
        : Xbyak::CodeGenerator(size, code) {
        // Free here: rdx and rsi (both written again before they are read).
        Xbyak::Label halton, same, first, have, done;
        mov(edx, ptr[rdx + 8]);
        mov(rsi, reinterpret_cast<u64>(shared));
        cmp(dword[rsi + offsetof(Shared, count)], 0);
        jne(halton);
        cmp(edx, 1);
        sete(dl);
        movzx(edx, dl);
        mov(dword[rsi + rdx * 4 + offsetof(Shared, slot)], MaxPhases);
        mov(dword[rsi + offsetof(Shared, last_parity)], 2);
        test(edx, edx);
        jne(first);
        vmovaps(xmm1, xmm2);
        jmp(back, T_NEAR);
        L(first);
        vmovaps(xmm1, xmm0);
        vmovaps(xmm0, xmm2);
        jmp(back, T_NEAR);

        L(halton);
        cmp(edx, 1);
        sete(dl);
        movzx(edx, dl);
        cmp(dword[rsi + offsetof(Shared, last_parity)], edx);
        je(same);
        mov(dword[rsi + offsetof(Shared, last_parity)], edx);
        push(rax);
        mov(eax, ptr[rsi + offsetof(Shared, index)]);
        inc(eax);
        cmp(eax, ptr[rsi + offsetof(Shared, count)]);
        jb(have);
        xor_(eax, eax);
        L(have);
        mov(ptr[rsi + offsetof(Shared, index)], eax);
        mov(ptr[rsi + rdx * 4 + offsetof(Shared, slot)], eax);
        pop(rax);
        L(same);
        mov(edx, ptr[rsi + rdx * 4 + offsetof(Shared, slot)]);
        vmovss(xmm1, ptr[rsi + rdx * 8 + offsetof(Shared, offset)]);
        vmovss(xmm0, ptr[rsi + rdx * 8 + offsetof(Shared, offset) + 4]);
        jmp(back, T_NEAR);
    }
};

struct IndicesCave : Xbyak::CodeGenerator {
    IndicesCave(u8* code, size_t size, Shared* shared, const void* back)
        : Xbyak::CodeGenerator(size, code) {
        Xbyak::Label out;
        push(rsi);
        push(rdx);
        vmovd(edx, xmm0);
        test(edx, edx); // T2x off: zeros.
        je(out);
        mov(rsi, reinterpret_cast<u64>(shared));
        cmp(edx, 0x40000000); // 2.0f: parity 1.
        sete(dl);
        movzx(edx, dl);
        mov(edx, ptr[rsi + rdx * 4 + offsetof(Shared, slot)]);
        vpinsrd(xmm0, xmm0, dword[rsi + rdx * 4 + offsetof(Shared, tag)], 3);
        L(out);
        pop(rdx);
        pop(rsi);
        vmovdqu(ptr[rbp - 0x820], xmm0);
        jmp(back, T_NEAR);
    }
};

/// jmp rel32 over the site, the rest nops (the game has not started).
bool Patch(u8* site, size_t bytes, const u8* cave) {
    const s64 rel = reinterpret_cast<s64>(cave) - reinterpret_cast<s64>(site + 5);
    if (rel < INT32_MIN || rel > INT32_MAX) {
        return false;
    }
    DWORD old_protect = 0;
    if (!VirtualProtect(site, bytes, PAGE_EXECUTE_READWRITE, &old_protect)) {
        return false;
    }
    const s32 rel32 = static_cast<s32>(rel);
    site[0] = 0xe9;
    std::memcpy(site + 1, &rel32, sizeof(rel32));
    std::memset(site + 5, 0x90, bytes - 5);
    VirtualProtect(site, bytes, old_protect, &old_protect);
    FlushInstructionCache(GetCurrentProcess(), site, bytes);
    return true;
}

} // Anonymous namespace

void Install(VAddr eboot_base, u64 eboot_size) {
    if (eboot_size < OffsetBack) {
        return;
    }
    u8* const offset_site = reinterpret_cast<u8*>(eboot_base + OffsetSite);
    u8* const indices_site = reinterpret_cast<u8*>(eboot_base + IndicesSite);
    if (std::memcmp(offset_site, OffsetBytes.data(), OffsetBytes.size()) != 0 ||
        std::memcmp(indices_site, IndicesBytes.data(), IndicesBytes.size()) != 0) {
        LOG_INFO(Core, "DLSS jitter: not the expected game code, the game's own two positions stay");
        return;
    }
    auto* shared = static_cast<Shared*>(
        VirtualAlloc(nullptr, sizeof(Shared), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    u8* const offset_cave = AllocateTrampolineSpace(offset_site, 256);
    u8* const indices_cave = AllocateTrampolineSpace(indices_site, 128);
    if (!shared || !offset_cave || !indices_cave) {
        LOG_WARNING(Core, "DLSS jitter: no memory for the hooks");
        return;
    }
    shared->last_parity = 2;
    shared->slot[0] = shared->slot[1] = MaxPhases;
    for (u32 i = 0; i < MaxPhases; ++i) {
        shared->tag[i] = static_cast<float>(i + 1) * TagScale;
        shared->offset[i][0] = -2.0f * (Halton(i + 1, 2) - 0.5f);
        shared->offset[i][1] = 2.0f * (Halton(i + 1, 3) - 0.5f);
    }
    try {
        OffsetCave offset{offset_cave, 256, shared,
                          reinterpret_cast<void*>(eboot_base + OffsetBack)};
        IndicesCave indices{indices_cave, 128, shared,
                            reinterpret_cast<void*>(eboot_base + IndicesBack)};
    } catch (const Xbyak::Error& e) {
        LOG_WARNING(Core, "DLSS jitter: hooks failed ({})", static_cast<int>(e));
        return;
    }
    // The tag first: without it the positions would be drawn and not told.
    if (!Patch(indices_site, IndicesBytes.size(), indices_cave) ||
        !Patch(offset_site, OffsetBytes.size(), offset_cave)) {
        LOG_WARNING(Core, "DLSS jitter: the game's code couldn't be changed");
        return;
    }
    g_shared = shared;
    LOG_INFO(Core, "DLSS jitter: hooks in");
}

bool Installed() {
    return g_shared != nullptr;
}

void SetPhases(u32 count) {
    if (g_shared) {
        *static_cast<volatile u32*>(&g_shared->count) = std::min(count, MaxPhases);
    }
}

bool FromTag(float tag, std::pair<float, float>& out) {
    const float number = tag / TagScale;
    if (!g_shared || !(number >= 0.5f && number < MaxPhases + 0.5f)) {
        return false;
    }
    const u32 i = static_cast<u32>(std::lround(number)) - 1;
    out = {Halton(i + 1, 2) - 0.5f, Halton(i + 1, 3) - 0.5f};
    return true;
}

} // namespace Core::DlssJitter
