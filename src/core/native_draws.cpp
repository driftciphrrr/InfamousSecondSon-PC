// SPDX-FileCopyrightText: Copyright 2026 InfamousSecondSon-PC
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <thread>
#include <fmt/format.h>
#include <windows.h>
#include <xbyak/xbyak.h>
#include "common/logging/log.h"
#include "core/cpu_patches.h"
#include "core/native_draws.h"

namespace Core::NativeDraws {
namespace {

constexpr u64 InstancedDraw = 0x43d480;
/// push rbp; mov rbp, rsp; push r15 - relocated into the cave.
constexpr u8 Prologue[] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57};

constexpr u64 DcWritePointer = 0x18; ///< dc +0x8 is the Gnm command buffer; +0x18 its write pointer
constexpr u64 ObjectProgram = 0x10;
constexpr u64 ProgramVs = 0x38;
constexpr u64 ProgramPs = 0x40;
constexpr u64 PartIndexAddress = 0x58;
constexpr u64 PartIndexCount = 0x68;
/// How far after the capture's start its draw packet may be: the constants, user data and
/// state packets the call writes first.
constexpr VAddr MaxPacketDistance = 0x2000;

struct Capture {
    VAddr index_address{};
    u32 index_count{};
    u32 instances{};
    VAddr vs_code{};
    VAddr ps_code{};
    u64 seq{}; ///< when captured, to drop the oldest
};

std::atomic<bool> g_active{};
std::mutex g_mutex;
/// By where their packets begin. Taken out when matched; old ones dropped as the map grows.
std::map<VAddr, Capture> g_captures;
/// Capture order: (packet start, seq), oldest first.
std::deque<std::pair<VAddr, u64>> g_order;
u64 g_seq{};

struct Stats {
    u64 captured{};
    u64 decoded{};          ///< indexed draws decoded
    u64 matched{};          ///< a capture found there, everything equal
    u64 mismatched{};       ///< a capture found there with the same index buffer, something else differs
    u64 index_differs{};    ///< the nearest capture before it has another index buffer
    u64 dropped{};          ///< captures never matched
    u64 diff_count{}, diff_instances{}, diff_vs{}, diff_ps{};
};
Stats g_stats;
std::jthread g_reporter;

/// The code address in a Gnmx VsShader / PsShader struct (dwords 2/3: SPI_SHADER_PGM_LO/HI).
VAddr ShaderCode(VAddr shader) {
    if (shader == 0) {
        return 0;
    }
    const auto* words = reinterpret_cast<const u32*>(shader);
    return (VAddr{words[2]} << 8) | (VAddr{words[3] & 0xff} << 40);
}

/// At 0x43d480's entry, on the game's render threads.
void PS4_SYSV_ABI OnInstancedDraw(u64 object, u64 dc, u64 /*instance_data*/, u64 instances,
                                  u64 part) {
    if (object == 0 || dc == 0 || part == 0) {
        return;
    }
    const VAddr begin = *reinterpret_cast<const VAddr*>(dc + DcWritePointer);
    const VAddr program = *reinterpret_cast<const VAddr*>(object + ObjectProgram);
    Capture capture{
        .index_address = *reinterpret_cast<const VAddr*>(part + PartIndexAddress),
        .index_count = *reinterpret_cast<const u32*>(part + PartIndexCount),
        .instances = static_cast<u32>(instances),
        .vs_code = program ? ShaderCode(*reinterpret_cast<const VAddr*>(program + ProgramVs)) : 0,
        .ps_code = program ? ShaderCode(*reinterpret_cast<const VAddr*>(program + ProgramPs)) : 0,
    };
    std::scoped_lock lock{g_mutex};
    ++g_stats.captured;
    capture.seq = ++g_seq;
    g_captures[begin] = capture;
    g_order.emplace_back(begin, capture.seq);
    // Unmatched ones (drawn some other way, or in a new command buffer chunk) don't pile up:
    // the oldest go. An entry whose capture was matched or replaced since is just skipped.
    while (g_order.size() > 65536) {
        const auto [old_begin, old_seq] = g_order.front();
        g_order.pop_front();
        if (const auto it = g_captures.find(old_begin);
            it != g_captures.end() && it->second.seq == old_seq) {
            g_captures.erase(it);
            ++g_stats.dropped;
        }
    }
}

class EntryCave : public Xbyak::CodeGenerator {
public:
    EntryCave(u8* code, size_t size, const u8* return_to) : Xbyak::CodeGenerator(size, code) {
        // rdi, rsi, rdx, rcx, r8 are the arguments; kept for the function itself. At the entry
        // rsp is 8 mod 16; nine pushes make it 0 for the call.
        for (const auto& reg : {rdi, rsi, rdx, rcx, r8, r9, rax, r10, r11}) {
            push(reg);
        }
        mov(rax, reinterpret_cast<u64>(&OnInstancedDraw));
        call(rax);
        for (const auto& reg : {r11, r10, rax, r9, r8, rcx, rdx, rsi, rdi}) {
            pop(reg);
        }
        push(rbp);
        mov(rbp, rsp);
        push(r15);
        jmp(return_to, T_NEAR);
    }
};

void Report() {
    Stats stats;
    size_t pending{};
    {
        std::scoped_lock lock{g_mutex};
        stats = std::exchange(g_stats, {});
        pending = g_captures.size();
    }
    LOG_INFO(Core,
             "Native draws (10 s): {} instanced draws captured; of {} indexed draws decoded, {} "
             "matched a capture and {} found one with something different (index count {}, "
             "instances {}, VS {}, PS {}), {} had another index buffer than the capture before "
             "them; {} captures dropped unmatched, {} waiting",
             stats.captured, stats.decoded, stats.matched, stats.mismatched, stats.diff_count,
             stats.diff_instances, stats.diff_vs, stats.diff_ps, stats.index_differs,
             stats.dropped, pending);
}

} // Anonymous namespace

bool Active() {
    return g_active.load(std::memory_order_relaxed);
}

void OnDecodedDraw(VAddr packet, VAddr index_address, u32 index_count, u32 instances,
                   VAddr vs_code, VAddr ps_code) {
    std::scoped_lock lock{g_mutex};
    ++g_stats.decoded;
    auto it = g_captures.upper_bound(packet);
    if (it == g_captures.begin()) {
        return;
    }
    --it;
    if (packet - it->first > MaxPacketDistance) {
        return;
    }
    const Capture& capture = it->second;
    if (capture.index_address != index_address) {
        ++g_stats.index_differs;
        return;
    }
    const bool count = capture.index_count == index_count;
    const bool inst = std::max<u32>(capture.instances, 1) == std::max<u32>(instances, 1);
    const bool vs = capture.vs_code == vs_code;
    const bool ps = capture.ps_code == ps_code;
    if (count && inst && vs && ps) {
        ++g_stats.matched;
    } else {
        ++g_stats.mismatched;
        g_stats.diff_count += count ? 0 : 1;
        g_stats.diff_instances += inst ? 0 : 1;
        g_stats.diff_vs += vs ? 0 : 1;
        g_stats.diff_ps += ps ? 0 : 1;
    }
    g_captures.erase(it);
}

void Install(VAddr eboot_base, u64 eboot_size) {
    const char* env = std::getenv("INFAMOUS_NATIVE_DRAWS");
    if (!env || env[0] != '1' || Active()) {
        return;
    }
    u8* const site = reinterpret_cast<u8*>(eboot_base + InstancedDraw);
    if (eboot_size <= InstancedDraw + sizeof(Prologue) ||
        std::memcmp(site, Prologue, sizeof(Prologue)) != 0) {
        LOG_WARNING(Core, "Native draws: the instanced draw is not at {:#x}", InstancedDraw);
        return;
    }
    constexpr size_t CaveSize = 128;
    u8* const cave = AllocateTrampolineSpace(site, CaveSize);
    if (cave == nullptr) {
        LOG_WARNING(Core, "Native draws: no trampoline space");
        return;
    }
    try {
        EntryCave gen(cave, CaveSize, site + sizeof(Prologue));
    } catch (const Xbyak::Error& e) {
        LOG_WARNING(Core, "Native draws: cave generation failed ({})", static_cast<int>(e));
        return;
    }
    const s64 rel = reinterpret_cast<s64>(cave) - reinterpret_cast<s64>(site + 5);
    if (rel < INT32_MIN || rel > INT32_MAX) {
        LOG_WARNING(Core, "Native draws: cave out of jump range");
        return;
    }
    u8 patch[sizeof(Prologue)] = {0xe9, 0, 0, 0, 0, 0x90};
    const s32 rel32 = static_cast<s32>(rel);
    std::memcpy(patch + 1, &rel32, sizeof(rel32));
    DWORD old_protect = 0;
    if (!VirtualProtect(site, sizeof(patch), PAGE_EXECUTE_READWRITE, &old_protect)) {
        LOG_WARNING(Core, "Native draws: VirtualProtect failed");
        return;
    }
    std::memcpy(site, patch, sizeof(patch));
    VirtualProtect(site, sizeof(patch), old_protect, &old_protect);
    FlushInstructionCache(GetCurrentProcess(), site, sizeof(patch));
    g_active.store(true, std::memory_order_relaxed);
    LOG_INFO(Core, "Native draws: capturing the instanced draw at {:#x}", eboot_base + InstancedDraw);
    g_reporter = std::jthread{[](std::stop_token token) {
        while (!token.stop_requested()) {
            std::this_thread::sleep_for(std::chrono::seconds{10});
            Report();
        }
    }};
}

} // namespace Core::NativeDraws
