// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <fmt/format.h>

#include "common/ab_test.h"
#include "common/auto_quality.h"
#include "common/logging/log.h"
#include "common/perf_profiler.h"
#include "common/sampling_profiler.h"
#include "common/thread.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <unordered_map>
#include <windows.h>
#include <tlhelp32.h>
#include <intrin.h>

namespace Common::Perf {

namespace {

/// CPU time of every thread of the process since the last call, by thread name, as a share of
/// one core: on a 4-core laptop CPU at ~90% the game's job workers, its main thread and ours
/// compete, and this tells which take it (10-26 GTX 1650 PC). Cycle counts, not
/// GetThreadTimes: that is charged at timer ticks and misses threads that wake on a tick and
/// sleep before the next (the game's waits made to sleep), which read 65-89% of a core in all.
std::string ThreadCpuReport(double seconds) {
    static std::unordered_map<DWORD, u64> last;
    static u64 last_tsc = 0;
    static u64 last_idle = 0;
    const u64 tsc = __rdtsc();
    const u64 tsc_delta = last_tsc && tsc > last_tsc ? tsc - last_tsc : 0;
    const double tsc_hz = static_cast<double>(tsc_delta) / seconds;
    last_tsc = tsc;
    // Idle cycles too: GetSystemTimes is tick-charged as well and read 10% busy against this
    // process's 5.5 cores.
    double system_busy = 0.0;
    std::array<ULONG64, 64> idle_cycles{};
    ULONG idle_size = sizeof(idle_cycles);
    if (QueryIdleProcessorCycleTime(&idle_size, idle_cycles.data())) {
        const size_t processors = idle_size / sizeof(ULONG64);
        u64 idle = 0;
        for (size_t i = 0; i < processors; ++i) {
            idle += idle_cycles[i];
        }
        if (last_idle && tsc_delta && idle >= last_idle) {
            system_busy = 100.0 * (1.0 - static_cast<double>(idle - last_idle) /
                                             (static_cast<double>(tsc_delta) * processors));
        }
        last_idle = idle;
    }
    std::unordered_map<DWORD, u64> now;
    std::unordered_map<std::string, double> by_name;
    double total = 0.0;
    const DWORD pid = GetCurrentProcessId();
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return {};
    }
    THREADENTRY32 entry{.dwSize = sizeof(THREADENTRY32)};
    for (BOOL ok = Thread32First(snapshot, &entry); ok; ok = Thread32Next(snapshot, &entry)) {
        if (entry.th32OwnerProcessID != pid) {
            continue;
        }
        HANDLE thread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ThreadID);
        if (!thread) {
            continue;
        }
        ULONG64 cpu = 0;
        if (QueryThreadCycleTime(thread, &cpu)) {
            now[entry.th32ThreadID] = cpu;
            const auto it = last.find(entry.th32ThreadID);
            const u64 delta = it != last.end() && cpu >= it->second ? cpu - it->second : 0;
            std::string name = "?";
            PWSTR description = nullptr;
            if (SUCCEEDED(GetThreadDescription(thread, &description)) && description) {
                const int size = WideCharToMultiByte(CP_UTF8, 0, description, -1, nullptr, 0,
                                                     nullptr, nullptr);
                if (size > 1) {
                    name.assign(static_cast<size_t>(size - 1), '\0');
                    WideCharToMultiByte(CP_UTF8, 0, description, -1, name.data(), size, nullptr,
                                        nullptr);
                }
                LocalFree(description);
            }
            if (name.empty()) {
                name = "?";
            }
            const double share =
                tsc_hz > 0.0 ? static_cast<double>(delta) / tsc_hz / seconds * 100.0 : 0.0;
            by_name[name] += share;
            total += share;
        }
        CloseHandle(thread);
    }
    CloseHandle(snapshot);
    last = std::move(now);
    std::vector<std::pair<std::string, double>> sorted(by_name.begin(), by_name.end());
    std::ranges::sort(sorted, [](const auto& a, const auto& b) { return a.second > b.second; });
    std::string out = fmt::format(
        "{:.0f}% of a core in all ({} hardware threads, whole PC {:.0f}% busy):", total,
        std::thread::hardware_concurrency(), system_busy);
    for (size_t i = 0; i < std::min<size_t>(sorted.size(), 16); ++i) {
        out += fmt::format(" {} {:.0f}%,", sorted[i].first, sorted[i].second);
    }
    return out;
}

using Clock = std::chrono::steady_clock;
using Milliseconds = std::chrono::duration<double, std::milli>;

constexpr size_t NumStalls = static_cast<size_t>(Stall::Count);

constexpr size_t NumCounters = static_cast<size_t>(Counter::Count);

constexpr std::string_view StallNames[] = {
    "shader translate", "pipeline create", "pipeline wait",   "gpu wait",         "texture upload",
    "texture evict",    "buffer upload",   "buffer download", "readback wait",    "residency",
    "sparse bind",      "page faults",     "page protect",    "gpu page protect", "dma sync",
    "gpu thread busy",  "waiting on game", "present",         "frame wait",       "pipe drain",
    "fault buffers",    "fault images",    "fault ahead",
};
static_assert(std::size(StallNames) == NumStalls);

/// Frames this much longer than usual, and at least MinSpikeMs, are logged one by one.
constexpr double SpikeFactor = 1.75;
constexpr double MinSpikeMs = 30.0;
/// Frames this long are always logged.
constexpr double AlwaysLogMs = 100.0;
constexpr double HitchMs = 25.0;
constexpr u32 MaxSpikeLogsPerSecond = 4;
constexpr auto SummaryInterval = std::chrono::seconds{10};
/// Frames with this many draws count as gameplay for quality = auto.
constexpr u64 GameplayDraws = 1500;

/// Each counter gets a cache line of its own: the GPU thread counts things for every draw, and
/// sharing lines with counters the game's threads update on every page fault made each count
/// wait for the line to come back.
struct alignas(64) StallCounter {
    std::atomic<u64> nanoseconds{};
    std::atomic<u64> count{};
    std::atomic<u64> bytes{};
};

std::array<StallCounter, NumStalls> stall_counters{};
std::atomic<u64> frame_number{};
std::atomic<u64> last_frame_draws{};
/// See HostGpuBound. Only the flipping thread writes these.
std::atomic<bool> host_gpu_bound{};
double gpu_load_ema{};
u64 gpu_bound_frames{};

/// Every thread's event counters. Blocks are added the first time a thread counts and never
/// removed, so what ended threads counted stays in the totals.
std::mutex thread_counters_mutex;
std::deque<detail::ThreadCounters> all_thread_counters;

u64 SumThreadCounters(size_t counter) {
    u64 total = 0;
    for (const auto& counters : all_thread_counters) {
        total += counters.values[counter].load(std::memory_order_relaxed);
    }
    return total;
}

/// Time a thread spent in page faults and waiting for copies back. Which threads these hold up
/// tells whether the frame rate waits on them.
struct ThreadStalls {
    std::string name;
    std::atomic<u64> faults_ns{};
    std::atomic<u64> readbacks_ns{};
};

/// Threads are added the first time they stall and never removed, so entries stay put.
std::mutex thread_stalls_mutex;
std::deque<ThreadStalls> thread_stalls;

ThreadStalls& CurrentThreadStalls() {
    thread_local ThreadStalls* stalls = nullptr;
    if (!stalls) {
        std::string name = Common::GetCurrentThreadName();
        // Without the fiber the thread happens to run first, as the entry is for the thread.
        if (const auto fiber = name.find("@@"); fiber != std::string::npos) {
            name.resize(fiber);
        }
        std::scoped_lock lock{thread_stalls_mutex};
        stalls = &thread_stalls.emplace_back();
        stalls->name = std::move(name);
    }
    return *stalls;
}

/// Lists the threads that spent the most of the window in page faults, or waiting for copies
/// back, which they mostly do from within a fault, e.g. "Main 31% (24% waiting for copies back)".
std::string TakeThreadStalls(double window_ms) {
    struct Entry {
        const std::string* name;
        u64 faults_ns;
        u64 readbacks_ns;
    };
    std::vector<Entry> entries;
    {
        std::scoped_lock lock{thread_stalls_mutex};
        for (auto& stalls : thread_stalls) {
            const u64 faults_ns = stalls.faults_ns.exchange(0, std::memory_order_relaxed);
            const u64 readbacks_ns = stalls.readbacks_ns.exchange(0, std::memory_order_relaxed);
            if (faults_ns != 0 || readbacks_ns != 0) {
                entries.push_back({&stalls.name, faults_ns, readbacks_ns});
            }
        }
    }
    std::ranges::sort(entries, [](const Entry& a, const Entry& b) {
        return std::max(a.faults_ns, a.readbacks_ns) > std::max(b.faults_ns, b.readbacks_ns);
    });
    std::string text;
    const auto share = [window_ms](u64 ns) {
        return static_cast<double>(ns) / 1'000'000.0 * 100.0 / window_ms;
    };
    for (size_t i = 0; i < std::min<size_t>(entries.size(), 4); ++i) {
        if (!text.empty()) {
            text += ", ";
        }
        text += fmt::format("{} {:.0f}% ({:.0f}% waiting for copies back)", *entries[i].name,
                            share(entries[i].faults_ns), share(entries[i].readbacks_ns));
    }
    return text.empty() ? std::string{"none"} : text;
}

struct Totals {
    std::array<u64, NumStalls> nanoseconds{};
    std::array<u64, NumStalls> count{};
    std::array<u64, NumStalls> bytes{};
    std::array<u64, NumCounters> events{};

    void Add(const Totals& other) {
        for (size_t i = 0; i < NumStalls; ++i) {
            nanoseconds[i] += other.nanoseconds[i];
            count[i] += other.count[i];
            bytes[i] += other.bytes[i];
        }
        for (size_t i = 0; i < NumCounters; ++i) {
            events[i] += other.events[i];
        }
    }

    [[nodiscard]] u64 Events(Counter counter) const {
        return events[static_cast<size_t>(counter)];
    }
};

/// Only touched by the thread that flips.
struct FlipState {
    Clock::time_point last_flip{};
    Clock::time_point window_start{};
    Clock::time_point spike_second{};
    u32 spike_logs{};
    double usual_frame_ms{};
    u64 frames{};
    u64 hitches{};
    double worst_frame_ms{};
    Totals window{};
    /// What the frames over HitchMs in the window spent their time on, summed.
    Totals hitch_totals{};
};

FlipState flip_state{};

/// Event counters only go up, and each frame takes what they went up by since the last.
std::array<u64, NumCounters> taken_events{};

Totals TakeCounters() {
    Totals totals{};
    for (size_t i = 0; i < NumStalls; ++i) {
        totals.nanoseconds[i] =
            stall_counters[i].nanoseconds.exchange(0, std::memory_order_relaxed);
        totals.count[i] = stall_counters[i].count.exchange(0, std::memory_order_relaxed);
        totals.bytes[i] = stall_counters[i].bytes.exchange(0, std::memory_order_relaxed);
    }
    std::scoped_lock lock{thread_counters_mutex};
    for (size_t i = 0; i < NumCounters; ++i) {
        const u64 value = SumThreadCounters(i);
        totals.events[i] = value - taken_events[i];
        taken_events[i] = value;
    }
    return totals;
}

/// Lists the categories that took time, largest first, e.g.
/// "texture upload 12.3 ms x40 (31.2 MB), shader translate 4.1 ms x6".
std::string Describe(const Totals& totals) {
    std::array<size_t, NumStalls> order{};
    for (size_t i = 0; i < NumStalls; ++i) {
        order[i] = i;
    }
    std::ranges::sort(
        order, [&](size_t a, size_t b) { return totals.nanoseconds[a] > totals.nanoseconds[b]; });

    std::string text;
    for (const size_t i : order) {
        const double ms = static_cast<double>(totals.nanoseconds[i]) / 1'000'000.0;
        if (ms < 0.1 && totals.bytes[i] < 1_MB) {
            continue;
        }
        if (!text.empty()) {
            text += ", ";
        }
        text += fmt::format("{} {:.1f} ms x{}", StallNames[i], ms, totals.count[i]);
        if (totals.bytes[i] != 0) {
            text += fmt::format(" ({:.1f} MB)", static_cast<double>(totals.bytes[i]) / 1048576.0);
        }
    }
    return text.empty() ? std::string{"nothing recorded"} : text;
}

} // namespace

void Record(Stall stall, u64 nanoseconds, u64 bytes) {
    auto& counter = stall_counters[static_cast<size_t>(stall)];
    counter.nanoseconds.fetch_add(nanoseconds, std::memory_order_relaxed);
    counter.count.fetch_add(1, std::memory_order_relaxed);
    if (bytes != 0) {
        counter.bytes.fetch_add(bytes, std::memory_order_relaxed);
    }
    if (stall == Stall::PageFault) {
        CurrentThreadStalls().faults_ns.fetch_add(nanoseconds, std::memory_order_relaxed);
    } else if (stall == Stall::ReadbackWait) {
        CurrentThreadStalls().readbacks_ns.fetch_add(nanoseconds, std::memory_order_relaxed);
    }
}

u64 FrameNumber() {
    return frame_number.load(std::memory_order_relaxed);
}

bool HostGpuBound() {
    return host_gpu_bound.load(std::memory_order_relaxed);
}

u64 LastFrameDraws() {
    return last_frame_draws.load(std::memory_order_relaxed);
}

detail::ThreadCounters& detail::RegisterThreadCounters() {
    std::scoped_lock lock{thread_counters_mutex};
    detail::thread_counters = &all_thread_counters.emplace_back();
    return *detail::thread_counters;
}

u64 Total(Counter counter) {
    std::scoped_lock lock{thread_counters_mutex};
    return SumThreadCounters(static_cast<size_t>(counter));
}

void RunInBackground(std::function<void()> work) {
    struct Queue {
        std::mutex mutex;
        std::condition_variable cv;
        std::deque<std::function<void()>> jobs;
    };
    // Never freed, and its thread never joined: logging at exit may still post here.
    static Queue* const queue = [] {
        auto* q = new Queue;
        std::thread([q] {
            SetCurrentThreadName("InfamousSecondSon:PerfReports");
            SetCurrentThreadPriority(ThreadPriority::Low);
            while (true) {
                std::function<void()> job;
                {
                    std::unique_lock lock{q->mutex};
                    q->cv.wait(lock, [q] { return !q->jobs.empty(); });
                    job = std::move(q->jobs.front());
                    q->jobs.pop_front();
                }
                job();
            }
        }).detach();
        return q;
    }();
    {
        std::scoped_lock lock{queue->mutex};
        queue->jobs.push_back(std::move(work));
    }
    queue->cv.notify_one();
}

void OnFlip() {
    auto& state = flip_state;
    const auto now = Clock::now();
    if (state.last_flip == Clock::time_point{}) {
        state.last_flip = now;
        state.window_start = now;
        TakeCounters();
        return;
    }

    frame_number.fetch_add(1, std::memory_order_relaxed);
    const double frame_ms = Milliseconds(now - state.last_flip).count();
    state.last_flip = now;
    const Totals frame = TakeCounters();
    last_frame_draws.store(frame.Events(Counter::Draws), std::memory_order_relaxed);

    const bool is_spike =
        frame_ms >= AlwaysLogMs || (state.usual_frame_ms > 0.0 && frame_ms >= MinSpikeMs &&
                                    frame_ms >= state.usual_frame_ms * SpikeFactor);
    if (is_spike) {
        if (now - state.spike_second >= std::chrono::seconds{1}) {
            state.spike_second = now;
            state.spike_logs = 0;
        }
        if (state.spike_logs++ < MaxSpikeLogsPerSecond) {
            LOG_WARNING(Render,
                        "Perf: slow frame {:.1f} ms (usual {:.1f} ms), {} draws, {} "
                        "dispatches: {}",
                        frame_ms, state.usual_frame_ms, frame.Events(Counter::Draws),
                        frame.Events(Counter::Dispatches), Describe(frame));
            // Hitches: where the GPU thread was meanwhile, as the categories above may not
            // cover it.
            if (frame_ms >= AlwaysLogMs) {
                ReportSlowFrame(now - std::chrono::duration_cast<Clock::duration>(
                                          Milliseconds(frame_ms)));
            }
        }
    }
    // Follow the usual frame time without letting single spikes drag it up.
    const double sample = state.usual_frame_ms > 0.0
                              ? std::min(frame_ms, state.usual_frame_ms * SpikeFactor)
                              : frame_ms;
    state.usual_frame_ms =
        state.usual_frame_ms > 0.0 ? state.usual_frame_ms * 0.95 + sample * 0.05 : sample;

    // How much of the frame time the host GPU works, smoothed, and whether that makes it the
    // limit, with room between the marks so the answer doesn't flip from frame to frame.
    if (frame_ms > 0.0) {
        const double gpu_ms =
            static_cast<double>(frame.Events(Counter::GpuBusyNs)) / 1'000'000.0;
        const double load = std::min(gpu_ms / frame_ms, 1.5);
        gpu_load_ema = gpu_load_ema * 0.95 + load * 0.05;
        const bool bound = host_gpu_bound.load(std::memory_order_relaxed);
        if (!bound && gpu_load_ema > 0.85) {
            host_gpu_bound.store(true, std::memory_order_relaxed);
        } else if (bound && gpu_load_ema < 0.6) {
            host_gpu_bound.store(false, std::memory_order_relaxed);
        }
        gpu_bound_frames += host_gpu_bound.load(std::memory_order_relaxed) ? 1 : 0;
        // Menus, loading screens and movies have a few hundred draws at most; streets 3-12k.
        if (frame.Events(Counter::Draws) >= GameplayDraws) {
            AutoQuality::AddFrame(host_gpu_bound.load(std::memory_order_relaxed), load);
        }
    }

    ++state.frames;
    if (frame_ms >= HitchMs) {
        ++state.hitches;
        state.hitch_totals.Add(frame);
    }
    state.worst_frame_ms = std::max(state.worst_frame_ms, frame_ms);
    state.window.Add(frame);

    const auto window = now - state.window_start;
    if (window >= SummaryInterval) {
        const double window_ms = Milliseconds(window).count();
        const auto window_share = [&](Stall stall) {
            const double ms =
                static_cast<double>(state.window.nanoseconds[static_cast<size_t>(stall)]) /
                1'000'000.0;
            return ms * 100.0 / window_ms;
        };
        // The GPU thread spins while it waits on the game, and waits for presentation to free a
        // buffer for the next frame, so neither part is real work.
        const double waiting = window_share(Stall::GuestWait);
        const double presenting = window_share(Stall::FrameWait);
        const double busy = std::max(window_share(Stall::GpuThread) - waiting - presenting, 0.0);
        const double frames = static_cast<double>(std::max<u64>(state.frames, 1));
        const auto events_share = [&](Counter part, Counter whole) {
            const u64 total = state.window.Events(whole);
            return total == 0 ? 0.0
                              : static_cast<double>(state.window.Events(part)) * 100.0 /
                                    static_cast<double>(total);
        };
        const auto per_frame = [&](Counter counter) {
            return static_cast<double>(state.window.Events(counter)) / frames;
        };
        LOG_INFO(Render,
                 "Perf: {:.1f} fps over {:.1f} s, worst frame {:.1f} ms, {} frames over {:.0f} ms, "
                 "gpu thread {:.0f}% busy, {:.0f}% waiting on game and {:.0f}% on presentation, "
                 "host GPU busy {:.1f} ms a frame, "
                 "{:.0f} draws, {:.0f} dispatches, {:.0f} switches between them with {:.0f} "
                 "barriers right before, {:.0f} dispatches with shared memory in a buffer "
                 "({:.1f} MB cleared), {:.0f} submits, {:.0f} barriers, {:.0f} render passes, "
                 "{:.0f} buffer uploads and {:.0f} rewritten buffers copied per frame, "
                 "{:.0f}% of uploads recorded ahead, "
                 "{:.0f}% of shader lookups remembered, {:.0f}% of small buffers bound in place "
                 "| {}",
                 static_cast<double>(state.frames) * 1000.0 / window_ms, window_ms / 1000.0,
                 state.worst_frame_ms, state.hitches, HitchMs, busy, waiting, presenting,
                 per_frame(Counter::GpuBusyNs) / 1'000'000.0, per_frame(Counter::Draws),
                 per_frame(Counter::Dispatches), per_frame(Counter::WorkSwitches),
                 per_frame(Counter::SwitchBarriers), per_frame(Counter::SharedMemoryDispatches),
                 per_frame(Counter::SharedMemoryBytes) / 1'000'000.0, per_frame(Counter::Submits),
                 per_frame(Counter::Barriers), per_frame(Counter::RenderPasses),
                 per_frame(Counter::BufferUploads), per_frame(Counter::RewrittenBuffersCopied),
                 events_share(Counter::BufferUploadsAhead, Counter::BufferUploads),
                 events_share(Counter::ShaderLookupsRemembered, Counter::ShaderLookups),
                 events_share(Counter::SmallBuffersInPlace, Counter::SmallBuffers),
                 Describe(state.window));
        if (state.hitches != 0) {
            // What one frame over the mark took on average, next to the usual frame, to tell
            // heavier scenes from waits that only some frames meet.
            Totals hitch = state.hitch_totals;
            const u64 n = state.hitches;
            for (size_t i = 0; i < NumStalls; ++i) {
                hitch.nanoseconds[i] /= n;
                hitch.count[i] /= n;
                hitch.bytes[i] /= n;
            }
            LOG_INFO(Render,
                     "Perf: the {} frames over {:.0f} ms had {:.0f} draws and {:.0f} dispatches "
                     "each (usual {:.0f} and {:.0f}), host GPU {:.1f} ms; each took | {}",
                     n, HitchMs,
                     static_cast<double>(state.hitch_totals.Events(Counter::Draws)) / n,
                     static_cast<double>(state.hitch_totals.Events(Counter::Dispatches)) / n,
                     per_frame(Counter::Draws), per_frame(Counter::Dispatches),
                     static_cast<double>(state.hitch_totals.Events(Counter::GpuBusyNs)) / n /
                         1'000'000.0,
                     Describe(hitch));
        }
        LOG_INFO(Render,
                 "Perf: game threads made {:.0f} write and {:.0f} read faults per frame, {:.0f}% "
                 "of the write faults on pages that faulted in the same or the previous frame and "
                 "{:.0f}% on the page after one that did, {:.1f} dma syncs per frame",
                 per_frame(Counter::WriteFaults), per_frame(Counter::ReadFaults),
                 events_share(Counter::WriteFaultsRepeated, Counter::WriteFaults),
                 events_share(Counter::WriteFaultsFollowing, Counter::WriteFaults),
                 per_frame(Counter::DmaSyncs));
        LOG_INFO(Render, "Perf: threads that spent the most time in page faults: {}",
                 TakeThreadStalls(window_ms));
        LOG_INFO(Render,
                 "Perf: {:.0f} descriptor sets bound per frame, {:.0f}% skipped as unchanged; "
                 "{:.0f} texture lookups per frame, {:.0f}% remembered ({:.0f}% kept over images "
                 "changed elsewhere); {:.0f} draws made as repeats of the one before ({:.0f} "
                 "with their buffers bound anew, {:.0f} with buffers and textures, {:.0f} with "
                 "another pipeline; {:.0f} shader stages kept bound, {:.0f} of them by equal "
                 "descriptors; {:.0f} found by looking up the changed stages only; {:.0f} pushed no "
                 "descriptors; of rebound stages {:.0f} buffers and {:.0f} texture sets kept); "
                 "{:.0f} "
                 "draws of no vertices, {:.0f} small far shadow "
                 "casters, {:.0f} far cascade draws kept from the last pass and {:.0f} small "
                 "reflection draws (of {:.0f}) and {:.0f} small rain occlusion map draws skipped "
                 "per frame "
                 "(of {:.0f} shadow atlas draws, {:.0f} in far cascades, {:.1f} cascades); "
                 "{:.0f} "
                 "shader lookups missed per frame, {:.0f} of them in programs comparing all their "
                 "user data",
                 per_frame(Counter::DescriptorSets),
                 events_share(Counter::DescriptorSetsSkipped, Counter::DescriptorSets),
                 per_frame(Counter::TextureLookups),
                 events_share(Counter::TextureLookupsHit, Counter::TextureLookups),
                 events_share(Counter::TextureLookupsKept, Counter::TextureLookups),
                 per_frame(Counter::RepeatDraws), per_frame(Counter::RepeatBufferRebinds),
                 per_frame(Counter::RepeatFullRebinds), per_frame(Counter::RepeatPipelineSwitches),
                 per_frame(Counter::RepeatStagesKept),
                 per_frame(Counter::RepeatStagesSameDescriptors),
                 per_frame(Counter::RepeatStageLookups),
                 per_frame(Counter::RepeatDescriptorsKept),
                 per_frame(Counter::RepeatBuffersKept),
                 per_frame(Counter::RepeatTextureSetsKept),
                 per_frame(Counter::EmptyDrawsSkipped),
                 per_frame(Counter::ShadowCastersCulled),
                 per_frame(Counter::ShadowCascadeDrawsKept),
                 per_frame(Counter::ReflectionDrawsCulled),
                 per_frame(Counter::ReflectionViewDraws),
                 per_frame(Counter::OcclusionMapDrawsCulled), per_frame(Counter::ShadowAtlasDraws),
                 per_frame(Counter::ShadowFarCascadeDraws), per_frame(Counter::ShadowCascadeClears),
                 per_frame(Counter::ShaderLookups) - per_frame(Counter::ShaderLookupsRemembered),
                 per_frame(Counter::ShaderLookupMissesAllDwords));
        LOG_INFO(Render,
                 "Perf: {:.0f} CPU-modified buffers read per frame; not copied as rewritten: "
                 "{:.0f} too big ({:.1f} MB), {:.0f} only partly modified, {:.0f} not modified "
                 "lately, {:.0f} GPU modified, {:.0f} over the copy budget",
                 per_frame(Counter::RewriteCandidates), per_frame(Counter::RewriteTooBig),
                 per_frame(Counter::RewriteTooBigBytes) / 1048576.0,
                 per_frame(Counter::RewriteNotFull), per_frame(Counter::RewriteNotRecent),
                 per_frame(Counter::RewriteGpuModified), per_frame(Counter::RewriteOverBudget));
        LOG_INFO(Render,
                 "Perf: {:.2f} MB of CPU-written memory uploaded per frame for use, {:.2f} MB of "
                 "it for buffers the GPU writes and {:.2f} MB for texel buffers",
                 per_frame(Counter::SyncUploadBytes) / 1048576.0,
                 per_frame(Counter::SyncUploadBytesWritten) / 1048576.0,
                 per_frame(Counter::SyncUploadBytesTexel) / 1048576.0);
        LOG_INFO(Render,
                 "Perf: GPU thread page protection changes per frame: {:.0f} write protecting "
                 "({:.2f} MB), {:.0f} read protecting for readbacks ({:.2f} MB), {:.0f} "
                 "unprotecting ({:.2f} MB); small buffers of CPU-modified memory: {:.0f} "
                 "uploaded and protected, {:.0f} copied as rewritten ({:.0f} of them not the "
                 "first use of their page in the frame), {:.0f} copied as an "
                 "upload would have ended the render pass (and {:.0f} larger ones); {:.0f} stream "
                 "copies, {:.0f} reused",
                 per_frame(Counter::GpuProtectWrite),
                 per_frame(Counter::GpuProtectWriteBytes) / 1048576.0,
                 per_frame(Counter::GpuProtectRead),
                 per_frame(Counter::GpuProtectReadBytes) / 1048576.0,
                 per_frame(Counter::GpuProtectNone),
                 per_frame(Counter::GpuProtectNoneBytes) / 1048576.0,
                 per_frame(Counter::SmallBuffersSynced), per_frame(Counter::SmallBuffersRewritten),
                 per_frame(Counter::SmallBuffersRewrittenAgain),

                 per_frame(Counter::SmallBuffersStreamed),
                 per_frame(Counter::InOrderUploadsStreamed),
                 per_frame(Counter::StreamCopies), per_frame(Counter::StreamCopiesReused));
        {
            const double ended = per_frame(Counter::PassEndsTargets) +
                                 per_frame(Counter::PassEndsBufferBarrier) +
                                 per_frame(Counter::PassEndsFeedback) +
                                 per_frame(Counter::PassEndsDepth) +
                                 per_frame(Counter::PassEndsColor);
            LOG_INFO(Render,
                     "Perf: render passes ended per frame: {:.0f} by new render targets, {:.0f} "
                     "by buffer barriers, image barriers {:.0f} feedback, {:.0f} depth, {:.0f} "
                     "colour ({:.0f} of them changing access only); {:.0f} by copies, clears, "
                     "dispatches and submits",
                     per_frame(Counter::PassEndsTargets), per_frame(Counter::PassEndsBufferBarrier),
                     per_frame(Counter::PassEndsFeedback), per_frame(Counter::PassEndsDepth),
                     per_frame(Counter::PassEndsColor), per_frame(Counter::PassEndsSameLayout),
                     std::max(0.0, per_frame(Counter::RenderPasses) - ended));
        }
        LOG_INFO(Render, "Perf: host GPU the limit in {:.0f}% of frames (busy {:.0f}% of the time)",
                 static_cast<double>(gpu_bound_frames) * 100.0 / frames, gpu_load_ema * 100.0);
        gpu_bound_frames = 0;
        // The thread snapshot walks all threads of the PC, and on this thread it held the next
        // flip: one frame of ~50 ms in every 10 s window of the 11-04 log, right after this line,
        // 30 ms of it the GPU thread waiting to get a frame back. Timed where it runs, as it may
        // wait in the queue.
        RunInBackground([] {
            static Clock::time_point last_threads{};
            const auto now_threads = Clock::now();
            if (last_threads != Clock::time_point{}) {
                const double seconds =
                    std::chrono::duration<double>(now_threads - last_threads).count();
                LOG_INFO(Render, "Perf: thread CPU time: {}", ThreadCpuReport(seconds));
            } else {
                ThreadCpuReport(1.0);
            }
            last_threads = now_threads;
        });
        if (const char* ab = std::getenv("INFAMOUS_AB")) {
            // The window just summed ran in this phase; the next runs in the other.
            const bool was_b = AbTest::phase_b.load(std::memory_order_relaxed);
            const u64 spun = AbTest::spun_ns.exchange(0, std::memory_order_relaxed);
            LOG_INFO(Render, "A/B: the window above ran with {} {}, {} host pass runs, {:.2f} ms "
                     "spun a frame", ab, was_b ? "off" : "on",
                     state.window.Events(Counter::HostPassRuns),
                     state.frames ? static_cast<double>(spun) / 1e6 / state.frames : 0.0);
            AbTest::phase_b.store(!was_b, std::memory_order_relaxed);
        }
        state.window_start = now;
        state.frames = 0;
        state.hitches = 0;
        state.worst_frame_ms = 0.0;
        state.window = {};
        state.hitch_totals = {};
    }
}

} // namespace Common::Perf
