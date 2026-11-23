// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <immintrin.h>
#include <string>
#include <thread>
#include <intrin.h>
#include <fmt/format.h>
#include "common/ab_test.h"
#include "common/logging/log.h"
#include "common/thread.h"
#include "core/game_waits.h"
#include "core/memory.h"

#include <windows.h>
#include <xbyak/xbyak.h>
#include "core/cpu_patches.h"

namespace Core::GameWaits {

namespace {

// eboot vaddrs (CUSA00223 1.00, the same code as CUSA00004; llvm-objdump 2026-11-10).
constexpr u64 SpinFn = 0x53b2b0;      ///< void SpinMicroseconds(u32)
constexpr u64 LabelTable = 0xe17e80;  ///< u64*: the labels, 8 bytes each
constexpr u64 ContextWaitA = 0x16961a; ///< return address in WaitForLast(context)
constexpr u64 ContextWaitB = 0x1695ba; ///< return address in WaitFor(context, value)
constexpr u64 FrameWait = 0x1f270a;    ///< return address in the frame submit
constexpr u64 ContextLabelIndex = 0x1b8c; ///< s32 in the compute context
constexpr u64 FrameLabelIndex = 0x124;    ///< s32 in the frame context
/// The particle system's compute context: waited on (WaitForLast, 0x1695e0) by the particle
/// read 0x3edef0 and the collision join 0x3ee470 at the start of the next frame.
constexpr u64 ParticleContext = 0x7d3cf10;
constexpr u64 ContextLabelValue = 0x1b88; ///< u32 in the compute context: the last label value

/// push rbp; mov rbp, rsp; push rbx; push rax; mov ebx, edi; cmp ebx, 0x1f5
constexpr u8 SpinStart[14] = {0x55, 0x48, 0x89, 0xe5, 0x53, 0x50, 0x89,
                              0xfb, 0x81, 0xfb, 0xf5, 0x01, 0x00, 0x00};
/// mov edi, 0x32; call SpinFn; then the label index is loaded again.
constexpr u8 ContextWaitACode[12] = {0xbf, 0x32, 0x00, 0x00, 0x00, 0xe8,
                                     0x96, 0x1c, 0x3d, 0x00, 0x48, 0x63};
constexpr u8 ContextWaitBCode[12] = {0xbf, 0x32, 0x00, 0x00, 0x00, 0xe8,
                                     0xf6, 0x1c, 0x3d, 0x00, 0x48, 0x63};
constexpr u8 FrameWaitCode[12] = {0xbf, 0x32, 0x00, 0x00, 0x00, 0xe8,
                                  0xa6, 0x8b, 0x34, 0x00, 0x49, 0x8b};

enum class Mode : u32 { Off, Spin, Sleep };

VAddr g_base{};
std::atomic<Mode> g_mode{Mode::Off};
/// Sleeps that timed out with the label there and no write told of: the label is written
/// somewhere that doesn't notify, and sleeping on it costs up to a millisecond each time.
std::atomic<u32> g_missed{};
constexpr u32 MaxMissed = 16;

struct SiteStats {
    std::atomic<u64> waits{};
    std::atomic<u64> ns{};
    std::atomic<u64> sleeps{};
};
std::array<SiteStats, 2> g_stats; ///< particle compute, frame

/// Particle compute waits by where their time went (Detail::LabelTrace): before the GPU command
/// thread decoded the label write, between that and the draw recording thread making it, and
/// after it until the wait saw it.
struct GapStats {
    std::atomic<u64> traced{};
    std::atomic<u64> decoded_only{}; ///< the write was decoded but not seen made
    std::atomic<u64> untraced{};     ///< no write to the label was decoded
    std::atomic<u64> decode_ns{};
    std::atomic<u64> pipe_ns{};
    std::atomic<u64> notice_ns{};
    /// The draw recording thread's ticks between the decode and the write, by kind.
    std::array<std::atomic<u64>, 7> pipe_ticks{};
};
GapStats g_gaps;
std::atomic<s64> g_last_report_ns{};
std::atomic<u64> g_early_labels{}; ///< particle label writes made at decode (A/B probe)

s64 NowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

void Report(s64 now) {
    s64 last = g_last_report_ns.load(std::memory_order_relaxed);
    if (now - last < 10'000'000'000 ||
        !g_last_report_ns.compare_exchange_strong(last, now, std::memory_order_relaxed)) {
        return;
    }
    const double seconds = last == 0 ? 10.0 : static_cast<double>(now - last) / 1e9;
    const auto line = [&](SiteStats& stats) {
        const u64 waits = stats.waits.exchange(0, std::memory_order_relaxed);
        const u64 ns = stats.ns.exchange(0, std::memory_order_relaxed);
        const u64 sleeps = stats.sleeps.exchange(0, std::memory_order_relaxed);
        return fmt::format("{:.0f} a second, {:.1f}% of the time, {:.0f} sleeps a second",
                           static_cast<double>(waits) / seconds,
                           static_cast<double>(ns) / 1e7 / seconds,
                           static_cast<double>(sleeps) / seconds);
    };
    const std::string particles = line(g_stats[0]);
    {
        const u64 traced = g_gaps.traced.exchange(0, std::memory_order_relaxed);
        const auto ms = [&](std::atomic<u64>& ns) {
            return traced ? static_cast<double>(ns.exchange(0, std::memory_order_relaxed)) / 1e6 /
                                static_cast<double>(traced)
                          : 0.0;
        };
        const double decode = ms(g_gaps.decode_ns);
        const double pipe = ms(g_gaps.pipe_ns);
        const double notice = ms(g_gaps.notice_ns);
        LOG_INFO(Core,
                 "Game waits: particle compute waits traced {}: on average {:.3f} ms before the "
                 "GPU command thread decoded the label write, {:.3f} ms until the draw recording "
                 "thread made it, {:.3f} ms until the wait saw it ({} decoded only, {} not "
                 "decoded)",
                 traced, decode, pipe, notice,
                 g_gaps.decoded_only.exchange(0, std::memory_order_relaxed),
                 g_gaps.untraced.exchange(0, std::memory_order_relaxed));
        // TSC ticks to ms, from the steady clock over this report's span.
        static const double ticks_per_ms = [] {
            const u64 t0 = __rdtsc();
            const s64 n0 = NowNs();
            std::this_thread::sleep_for(std::chrono::milliseconds{20});
            return static_cast<double>(__rdtsc() - t0) / (static_cast<double>(NowNs() - n0) / 1e6);
        }();
        static constexpr const char* Kinds[] = {"decode", "repeat draws", "full draws", "runs",
                                                "indirect draws", "dispatches", "tasks"};
        std::string kinds;
        for (size_t i = 0; i < g_gaps.pipe_ticks.size(); ++i) {
            const u64 t = g_gaps.pipe_ticks[i].exchange(0, std::memory_order_relaxed);
            kinds += fmt::format("{}{} {:.3f}", i ? ", " : "", Kinds[i],
                                 traced ? static_cast<double>(t) / ticks_per_ms /
                                              static_cast<double>(traced)
                                        : 0.0);
        }
        LOG_INFO(Core, "Game waits: the draw recording thread's ms per wait between the label "
                       "write's decode and its making: {}", kinds);
    }
    if (Common::AbTest::Tests("particle_label_early")) {
        LOG_INFO(Core, "Game waits: {} particle label writes made at decode",
                 g_early_labels.exchange(0, std::memory_order_relaxed));
    }
    const std::string frame = line(g_stats[1]);
    LOG_INFO(Core,
             "Game waits: the game's main thread waited for particle compute labels {}; for the "
             "frame before {} ({})",
             particles, frame,
             g_mode.load(std::memory_order_relaxed) == Mode::Sleep ? "asleep until a label is written"
                                                                    : "looking between pauses");
}

/// The game's own wait, without the 50 us steps. True: the label is there, the caller's loop
/// ends at its next look. False: not one of the label loops, the game's code runs.
bool PS4_SYSV_ABI LabelWait(u64 return_address, u64 rbx, u64 r12, u64 r14) {
    const u64 site = return_address - g_base;
    const bool frame = site == FrameWait;
    if (!frame && site != ContextWaitA && site != ContextWaitB) {
        return false;
    }
    const Mode mode = g_mode.load(std::memory_order_relaxed);
    if (mode == Mode::Off) {
        return false;
    }
    const u64* const* const table = reinterpret_cast<const u64* const*>(g_base + LabelTable);
    // As the game looks: everything but the awaited value is read again each time.
    const auto there = [&]() -> bool {
        const volatile u64* const labels = *static_cast<const u64* const volatile*>(table);
        if (frame) {
            const s32 index = *reinterpret_cast<const volatile s32*>(r12 + FrameLabelIndex);
            return static_cast<s64>(labels[index]) >= static_cast<s64>(rbx);
        }
        const s32 index = *reinterpret_cast<const volatile s32*>(rbx + ContextLabelIndex);
        return *reinterpret_cast<const volatile u32*>(&labels[index]) >= static_cast<u32>(r14);
    };

    SiteStats& stats = g_stats[frame ? 1 : 0];
    const s64 start = NowNs();
    VAddr label_addr = 0;
    if (!frame) {
        const volatile u64* const labels = *static_cast<const u64* const volatile*>(table);
        const s32 index = *reinterpret_cast<const volatile s32*>(rbx + ContextLabelIndex);
        label_addr = reinterpret_cast<VAddr>(&labels[index]);
    }
    u64 sleeps = 0;
    while (!there()) {
        const u32 seen = Detail::g_label_epoch.load(std::memory_order_seq_cst);
        // Most waits on a CPU with cores to spare end within these.
        const u32 pauses = mode == Mode::Sleep ? 256 : 4096;
        bool done = false;
        for (u32 i = 0; i < pauses; ++i) {
            if (there()) {
                done = true;
                break;
            }
            _mm_pause();
        }
        if (done) {
            break;
        }
        if (mode != Mode::Sleep) {
            continue;
        }
        Detail::g_sleepers.fetch_add(1, std::memory_order_seq_cst);
        bool timed_out = false;
        if (!there()) {
            u32 compare = seen;
            ++sleeps;
            timed_out = !WaitOnAddress(&Detail::g_label_epoch, &compare, sizeof(compare), 1) &&
                        GetLastError() == ERROR_TIMEOUT;
        }
        Detail::g_sleepers.fetch_sub(1, std::memory_order_seq_cst);
        if (timed_out && there() &&
            Detail::g_label_epoch.load(std::memory_order_seq_cst) == seen &&
            g_missed.fetch_add(1, std::memory_order_relaxed) + 1 == MaxMissed) {
            g_mode.store(Mode::Spin, std::memory_order_relaxed);
            LOG_WARNING(Core, "Game waits: {} labels came with no write told of - no more "
                              "sleeping on them, looking between pauses instead",
                        MaxMissed);
            break;
        }
    }
    const s64 end = NowNs();
    if (label_addr != 0 && end > start) {
        auto& slot = Detail::TraceSlot(label_addr);
        const s64 decoded = slot.decoded.load(std::memory_order_acquire);
        const s64 written = slot.written.load(std::memory_order_acquire);
        if (slot.addr.load(std::memory_order_relaxed) != label_addr) {
            g_gaps.untraced.fetch_add(1, std::memory_order_relaxed);
        } else if (written < decoded) {
            g_gaps.decoded_only.fetch_add(1, std::memory_order_relaxed);
        } else if (written >= decoded &&
            written >= start - 1'000'000 && written <= end) {
            const s64 from = std::max(decoded, start);
            g_gaps.traced.fetch_add(1, std::memory_order_relaxed);
            g_gaps.decode_ns.fetch_add(static_cast<u64>(std::max<s64>(decoded - start, 0)),
                                       std::memory_order_relaxed);
            g_gaps.pipe_ns.fetch_add(static_cast<u64>(std::max<s64>(written - from, 0)),
                                     std::memory_order_relaxed);
            for (size_t i = 0; i < slot.ticks_written.size(); ++i) {
                const u64 a = slot.ticks_decoded[i].load(std::memory_order_relaxed);
                const u64 b = slot.ticks_written[i].load(std::memory_order_relaxed);
                g_gaps.pipe_ticks[i].fetch_add(b > a ? b - a : 0, std::memory_order_relaxed);
            }
            g_gaps.notice_ns.fetch_add(static_cast<u64>(std::max<s64>(end - std::max(written, start), 0)),
                                       std::memory_order_relaxed);
        }
    }
    stats.waits.fetch_add(1, std::memory_order_relaxed);
    stats.ns.fetch_add(static_cast<u64>(end - start), std::memory_order_relaxed);
    stats.sleeps.fetch_add(sleeps, std::memory_order_relaxed);
    Report(end);
    return true;
}

class SpinCave : public Xbyak::CodeGenerator {
public:
    SpinCave(u8* code, size_t size, const u8* return_to) : Xbyak::CodeGenerator(size, code) {
        Xbyak::Label original, done;
        // edi = microseconds; [rsp] = return address; rbx, r12, r14 are the caller's.
        cmp(edi, 0x32);
        jne(original, T_NEAR);
        push(rdi); // also aligns the stack for the call
        mov(rdi, qword[rsp + 8]);
        mov(rsi, rbx);
        mov(rdx, r12);
        mov(rcx, r14);
        mov(rax, reinterpret_cast<u64>(&LabelWait));
        call(rax);
        pop(rdi);
        test(al, al);
        jnz(done, T_NEAR);
        L(original);
        // The function's own first instructions, then back into it.
        push(rbp);
        mov(rbp, rsp);
        push(rbx);
        jmp(return_to, T_NEAR);
        L(done);
        ret();
    }
};

} // Anonymous namespace

s64 Detail::TraceNow() {
    return NowNs();
}

void Detail::WakeSleepers() {
    WakeByAddressAll(&g_label_epoch);
}

void Install(VAddr eboot_base, u64 eboot_size) {
    Mode mode = Common::FewCpuThreads() ? Mode::Sleep : Mode::Spin;
    if (const char* env = std::getenv("INFAMOUS_LABEL_WAIT"); env && env[0]) {
        mode = env[0] == '0' ? Mode::Off : env[0] == '2' ? Mode::Sleep : Mode::Spin;
    }
    if (mode == Mode::Off || g_base != 0) {
        return;
    }
    if (eboot_size < LabelTable + 8) {
        return;
    }
    u8* const site = reinterpret_cast<u8*>(eboot_base + SpinFn);
    const auto same = [&](u64 at, const u8* code, size_t size) {
        return std::memcmp(reinterpret_cast<const void*>(eboot_base + at), code, size) == 0;
    };
    if (!same(SpinFn, SpinStart, sizeof(SpinStart)) ||
        !same(ContextWaitA - 10, ContextWaitACode, sizeof(ContextWaitACode)) ||
        !same(ContextWaitB - 10, ContextWaitBCode, sizeof(ContextWaitBCode)) ||
        !same(FrameWait - 10, FrameWaitCode, sizeof(FrameWaitCode))) {
        LOG_INFO(Core, "Game waits: the label waits are not the expected code - left alone");
        return;
    }
    constexpr size_t CaveSize = 128;
    u8* const cave = AllocateTrampolineSpace(site, CaveSize);
    if (cave == nullptr) {
        LOG_WARNING(Core, "Game waits: no trampoline space - left alone");
        return;
    }
    try {
        SpinCave gen(cave, CaveSize, site + 5);
    } catch (const Xbyak::Error& e) {
        LOG_WARNING(Core, "Game waits: cave generation failed ({}) - left alone",
                    static_cast<int>(e));
        return;
    }
    const s64 rel = reinterpret_cast<s64>(cave) - reinterpret_cast<s64>(site + 5);
    if (rel < INT32_MIN || rel > INT32_MAX) {
        LOG_WARNING(Core, "Game waits: cave out of jump range - left alone");
        return;
    }
    // jmp rel32 over push rbp; mov rbp, rsp; push rbx (the game has not started).
    u8 patch[5] = {0xe9, 0, 0, 0, 0};
    const s32 rel32 = static_cast<s32>(rel);
    std::memcpy(patch + 1, &rel32, sizeof(rel32));
    g_base = eboot_base;
    g_mode.store(mode, std::memory_order_relaxed);
    DWORD old_protect = 0;
    if (!VirtualProtect(site, sizeof(patch), PAGE_EXECUTE_READWRITE, &old_protect)) {
        LOG_WARNING(Core, "Game waits: VirtualProtect failed - left alone");
        return;
    }
    std::memcpy(site, patch, sizeof(patch));
    VirtualProtect(site, sizeof(patch), old_protect, &old_protect);
    FlushInstructionCache(GetCurrentProcess(), site, sizeof(patch));
    LOG_INFO(Core, "Game waits: label waits hooked at {:#x} ({})", eboot_base + SpinFn,
             mode == Mode::Sleep ? "asleep until a label is written" : "looking between pauses");
}

void EarlyParticleLabel(VAddr addr, u32 value) {
    static const bool tested = Common::AbTest::Tests("particle_label_early");
    if (!tested || Common::AbTest::PhaseB() || g_base == 0) {
        return;
    }
    const auto* labels = *reinterpret_cast<u32* const*>(g_base + LabelTable);
    const s32 index = *reinterpret_cast<const s32*>(g_base + ParticleContext + ContextLabelIndex);
    if (labels == nullptr || index < 0) {
        return;
    }
    // Labels are 8 bytes apart; the game compares the low dword.
    auto* label = reinterpret_cast<u32*>(reinterpret_cast<VAddr>(labels) + index * 8);
    if (reinterpret_cast<VAddr>(label) != addr) {
        return;
    }
    const u32 current = std::atomic_ref<u32>(*label).load(std::memory_order_relaxed);
    if (static_cast<s32>(value - current) <= 0) {
        return;
    }
    if (!Core::Memory::Instance()->TryWriteBacking(label, &value, sizeof(value))) {
        return;
    }
    g_early_labels.fetch_add(1, std::memory_order_relaxed);
    NotifyLabelWritten();
}

} // namespace Core::GameWaits
