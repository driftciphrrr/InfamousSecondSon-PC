// SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>
#include <windows.h>

#include <fmt/format.h>

#include "common/assert.h"
#include "common/debug.h"
#include "common/logging/log.h"
#include "common/perf_profiler.h"
#include "common/thread.h"
#include "imgui/renderer/texture_manager.h"
#include "render/vulkan/vk_instance.h"
#include "render/deferred_free.h"
#include "render/vulkan/vk_scheduler.h"
#include "render/texture_cache/image.h"
#include "render/vulkan/vk_staging_buffer_pool.h"

#include <vk_mem_alloc.h>

namespace Render::Vk {

namespace {

/// The NVIDIA GPU's clock, temperature, power and why it is held back, from the driver's NVML
/// (nvml.dll, loaded only for this); empty without an NVIDIA GPU. On a GTX 1650 laptop host GPU
/// time per frame went from ~15 ms to 83-109 ms minutes into play with the same draws, which
/// throttling (heat, power) would explain.
std::string NvidiaGpuState() {
    struct Nvml {
        using Device = void*;
        int (*init)();
        int (*get_handle)(unsigned, Device*);
        int (*clock)(Device, int, unsigned*);
        int (*temperature)(Device, int, unsigned*);
        int (*power)(Device, unsigned*);
        int (*reasons)(Device, unsigned long long*);
        int (*utilization)(Device, unsigned*);
        Device device{};
        bool ok{};
    };
    static Nvml nvml = [] {
        Nvml n{};
        const HMODULE lib = LoadLibraryW(L"nvml.dll");
        if (!lib) {
            return n;
        }
        const auto get = [&](const char* name) { return GetProcAddress(lib, name); };
        n.init = reinterpret_cast<int (*)()>(get("nvmlInit_v2"));
        n.get_handle = reinterpret_cast<int (*)(unsigned, Nvml::Device*)>(
            get("nvmlDeviceGetHandleByIndex_v2"));
        n.clock = reinterpret_cast<int (*)(Nvml::Device, int, unsigned*)>(
            get("nvmlDeviceGetClockInfo"));
        n.temperature = reinterpret_cast<int (*)(Nvml::Device, int, unsigned*)>(
            get("nvmlDeviceGetTemperature"));
        n.power = reinterpret_cast<int (*)(Nvml::Device, unsigned*)>(
            get("nvmlDeviceGetPowerUsage"));
        n.reasons = reinterpret_cast<int (*)(Nvml::Device, unsigned long long*)>(
            get("nvmlDeviceGetCurrentClocksThrottleReasons"));
        // nvmlUtilization_t is {gpu, memory} percent.
        n.utilization = reinterpret_cast<int (*)(Nvml::Device, unsigned*)>(
            get("nvmlDeviceGetUtilizationRates"));
        n.ok = n.init && n.get_handle && n.clock && n.temperature && n.power && n.reasons &&
               n.utilization && n.init() == 0 && n.get_handle(0, &n.device) == 0;
        return n;
    }();
    if (!nvml.ok) {
        return {};
    }
    unsigned clock{}, memory_clock{}, temperature{}, milliwatts{};
    unsigned utilization[2]{};
    unsigned long long reasons{};
    nvml.clock(nvml.device, 0, &clock);        // NVML_CLOCK_GRAPHICS
    nvml.clock(nvml.device, 2, &memory_clock); // NVML_CLOCK_MEM
    nvml.temperature(nvml.device, 0, &temperature);
    nvml.power(nvml.device, &milliwatts);
    nvml.reasons(nvml.device, &reasons);
    nvml.utilization(nvml.device, utilization);
    std::string held;
    for (const auto& [bit, name] : {std::pair{0x4ULL, "power limit"},
                                    std::pair{0x8ULL, "hardware slowdown"},
                                    std::pair{0x40ULL, "too hot (driver)"},
                                    std::pair{0x80ULL, "too hot (hardware)"},
                                    std::pair{0x100ULL, "power brake"}}) {
        if (reasons & bit) {
            held += held.empty() ? name : fmt::format(", {}", name);
        }
    }
    return fmt::format("GPU {} MHz (memory {} MHz), {} C, {:.0f} W, {}% busy; held back by: {}",
                       clock, memory_clock, temperature, milliwatts / 1000.0, utilization[0],
                       held.empty() ? "nothing" : held);
}

/// Draws, dispatches, barriers, render passes, switches between draws and dispatches and barriers
/// right before them counted so far, what the GPU time of command buffers is fit to.
Scheduler::CostCounts CountCosts() {
    using Common::Perf::Counter;
    return {
        Common::Perf::Total(Counter::Draws),        Common::Perf::Total(Counter::Dispatches),
        Common::Perf::Total(Counter::Barriers),     Common::Perf::Total(Counter::RenderPasses),
        Common::Perf::Total(Counter::WorkSwitches), Common::Perf::Total(Counter::SwitchBarriers)};
}

} // Anonymous namespace

std::mutex Scheduler::submit_mutex;

std::mutex& Scheduler::PresentQueueMutex(const Instance& instance) {
    static std::mutex present_submit_mutex;
    return instance.HasSeparatePresentQueue() ? present_submit_mutex : submit_mutex;
}

Scheduler::Scheduler(const Instance& instance, bool for_present)
    : instance{instance},
      queue{for_present ? instance.GetPresentQueue() : instance.GetGraphicsQueue()},
      queue_mutex{for_present ? PresentQueueMutex(instance) : submit_mutex},
      submits_to_present_queue{for_present || !instance.HasSeparatePresentQueue()},
      checkpoints{instance.HasGpuCheckpoints()}, work_semaphore{instance},
      command_pool{instance, &work_semaphore} {
#if TRACY_GPU_ENABLED
    profiler_scope = reinterpret_cast<tracy::VkCtxScope*>(std::malloc(sizeof(tracy::VkCtxScope)));
#endif
    BeginSession();
    priority_pending_ops_thread =
        std::jthread(std::bind_front(&Scheduler::PriorityPendingOpsThread, this));
    if (!for_present) {
        // Frees of GPU memory wait for this timeline (see DeferredFree).
        DeferredFree::Instance().SetGpuTimeline([this] { return CurrentTick(); },
                                                [this](u64 tick) { return IsFree(tick); });
        owns_free_timeline = true;
    }
}

Scheduler::~Scheduler() {
    if (owns_free_timeline) {
        DeferredFree::Instance().ClearGpuTimeline();
    }
#if TRACY_GPU_ENABLED
    std::free(profiler_scope);
#endif
}

void Scheduler::MeasureGpuTime() {
    const auto physical_device = instance.GetPhysicalDevice();
    const auto families = physical_device.getQueueFamilyProperties();
    const u32 family = instance.GetGraphicsQueueFamilyIndex();
    const u32 valid_bits = family < families.size() ? families[family].timestampValidBits : 0;
    if (valid_bits == 0) {
        return;
    }
    const vk::QueryPoolCreateInfo pool_ci = {
        .queryType = vk::QueryType::eTimestamp,
        .queryCount = NumTimestampPairs * 2,
    };
    auto [result, pool] = instance.GetDevice().createQueryPoolUnique(pool_ci);
    if (result != vk::Result::eSuccess) {
        return;
    }
    timestamp_pool = std::move(pool);
    {
        const vk::QueryPoolCreateInfo span_ci = {
            .queryType = vk::QueryType::eTimestamp,
            .queryCount = NumSpanPairs * 2,
        };
        if (auto [span_result, span] = instance.GetDevice().createQueryPoolUnique(span_ci);
            span_result == vk::Result::eSuccess) {
            span_pool = std::move(span);
        }
    }
    timestamp_period_ns = physical_device.getProperties().limits.timestampPeriod;
    timestamp_mask = valid_bits >= 64 ? ~u64{0} : (u64{1} << valid_bits) - 1;

    const char* profile = std::getenv("INFAMOUS_GPU_PROFILE");
    if (!profile || (profile[0] != '1' && profile[0] != '2')) {
        return;
    }
    work_sampled = profile[0] == '2';
    const vk::QueryPoolCreateInfo work_pool_ci = {
        .queryType = vk::QueryType::eTimestamp,
        .queryCount = NumWorkChunks * WorkChunkQueries,
    };
    auto [work_result, new_work_pool] = instance.GetDevice().createQueryPoolUnique(work_pool_ci);
    if (work_result != vk::Result::eSuccess) {
        LOG_WARNING(Render_Vulkan, "GPU work profiling: no query pool ({})",
                    vk::to_string(work_result));
        return;
    }
    work_pool = std::move(new_work_pool);
    for (u32 chunk = NumWorkChunks; chunk-- > 0;) {
        free_work_chunks.push_back(chunk);
    }
    work_profile = true;
    if (work_sampled) {
        LOG_INFO(Render_Vulkan, "GPU work profiling: one frame in {} (INFAMOUS_GPU_PROFILE=2)",
                 SampleEveryFrames);
    } else {
        LOG_INFO(Render_Vulkan, "GPU work profiling: on (INFAMOUS_GPU_PROFILE); it slows the GPU");
    }
}

void Scheduler::BeginWorkTiming() {
    auto& session = sessions.back();
    // A command buffer that ran out of queries, or got none, goes untimed.
    if (session.work_chunk == NoTimestamps || session.work_queries + 2 > WorkChunkQueries) {
        session.work_open = false;
        if (session.work_chunk != NoTimestamps || !work_sampled) {
            ++unmeasured_work;
        }
        return;
    }
    // All commands: written once everything recorded before is done, so the time from the one
    // after the previous command to this one is what came in between.
    // Through the recording thread, which may be recording into the command buffer meanwhile:
    // written directly, the two threads corrupted it (device lost).
    Cmd().writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, *work_pool,
                                    session.work_chunk * WorkChunkQueries + session.work_queries++);
    session.work_open = true;
    session.pending_gap = std::exchange(gap, {});
}

void Scheduler::EndWorkTiming(u8 kind, u64 hash) {
    auto& session = sessions.back();
    if (!std::exchange(session.work_open, false)) {
        return;
    }
    // Through the recording thread, which may be recording into the command buffer meanwhile:
    // written directly, the two threads corrupted it (device lost).
    Cmd().writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, *work_pool,
                                    session.work_chunk * WorkChunkQueries + session.work_queries++);
    session.work_labels.emplace_back(kind, hash);
    session.work_gaps.push_back(session.pending_gap);
    gap = {};
}

void Scheduler::CollectWorkTimes() {
    std::vector<u64> times;
    while (!submitted_work.empty() && work_semaphore.IsFree(submitted_work.front().tick)) {
        auto work = std::move(submitted_work.front());
        submitted_work.pop_front();
        times.assign(work.queries, 0);
        const auto result = instance.GetDevice().getQueryPoolResults(
            *work_pool, work.chunk * WorkChunkQueries, work.queries, times.size() * sizeof(u64),
            times.data(), sizeof(u64), vk::QueryResultFlagBits::e64);
        free_work_chunks.push_back(work.chunk);
        if (result != vk::Result::eSuccess) {
            continue;
        }
        if (work.frame != last_sampled_frame) {
            last_sampled_frame = work.frame;
            ++sampled_frames;
        }
        const auto to_us = [this](u64 from, u64 to) {
            from &= timestamp_mask;
            to &= timestamp_mask;
            return to > from ? static_cast<double>(to - from) * timestamp_period_ns / 1000.0 : 0.0;
        };
        for (size_t i = 0; i < work.labels.size(); ++i) {
            const auto [kind, hash] = work.labels[i];
            auto& cost = work_costs[(u64{kind} << 56) ^ hash];
            ++cost.count;
            cost.gpu_us += to_us(times[2 * i], times[2 * i + 1]);
            if (i < work.gaps.size()) {
                const auto& g = work.gaps[i];
                auto& sum = cost.gaps;
                sum.barriers += g.barriers;
                sum.image_barriers += g.image_barriers;
                sum.layout_changes += g.layout_changes;
                sum.full_waits += g.full_waits;
                sum.pass_begins += g.pass_begins;
                sum.pass_ends += g.pass_ends;
                sum.copies += g.copies;
                sum.direct += g.direct;
            }
            if (i > 0) {
                cost.before_us += to_us(times[2 * i - 1], times[2 * i]);
            }
        }
    }

    const auto now = std::chrono::steady_clock::now();
    if (last_work_report == std::chrono::steady_clock::time_point{}) {
        last_work_report = now;
        work_report_frame = Common::Perf::FrameNumber();
    }
    if (work_sampled ? sampled_frames < 2 : now - last_work_report < std::chrono::seconds{10}) {
        return;
    }
    last_work_report = now;
    const u64 frame = Common::Perf::FrameNumber();
    const double frames =
        work_sampled ? static_cast<double>(sampled_frames)
                     : static_cast<double>(std::max<u64>(frame - work_report_frame, 1));
    work_report_frame = frame;
    sampled_frames = 0;

    const auto is_dispatch = [](u64 key) {
        const auto kind = static_cast<CheckpointKind>(key >> 56);
        return kind == CheckpointKind::Dispatch || kind == CheckpointKind::DispatchIndirect;
    };
    double draw_us = 0.0, dispatch_us = 0.0, between_us = 0.0;
    u64 draws = 0, dispatches = 0;
    std::vector<std::pair<u64, WorkCost>> entries(work_costs.begin(), work_costs.end());
    for (const auto& [key, cost] : entries) {
        (is_dispatch(key) ? dispatch_us : draw_us) += cost.gpu_us;
        (is_dispatch(key) ? dispatches : draws) += cost.count;
        between_us += cost.before_us;
    }
    std::ranges::sort(entries, [](const auto& a, const auto& b) {
        return a.second.gpu_us + a.second.before_us > b.second.gpu_us + b.second.before_us;
    });
    std::string top;
    for (size_t i = 0; i < std::min<size_t>(entries.size(), 25); ++i) {
        const auto& [key, cost] = entries[i];
        const auto count = static_cast<double>(cost.count);
        top += fmt::format("\n  {} {:#018x}: {:.2f} ms a frame, x{:.1f} a frame, {:.1f} us each, "
                           "{:.1f} us before each (with {:.1f} barriers of {:.1f} images, {:.1f} "
                           "layout changes, {:.1f} full waits, {:.1f} pass ends, {:.1f} begins, "
                           "{:.1f} copies, {:.1f} direct)",
                           is_dispatch(key) ? "dispatch" : "draw    ", key & ((u64{1} << 56) - 1),
                           (cost.gpu_us + cost.before_us) / 1000.0 / frames, count / frames,
                           cost.gpu_us / count, cost.before_us / count,
                           cost.gaps.barriers / count, cost.gaps.image_barriers / count,
                           cost.gaps.layout_changes / count, cost.gaps.full_waits / count,
                           cost.gaps.pass_ends / count, cost.gaps.pass_begins / count,
                           cost.gaps.copies / count, cost.gaps.direct / count);
    }
    LOG_INFO(Render_Vulkan,
             "GPU work a frame over {:.0f} frames: draws {:.2f} ms (x{:.0f}), dispatches {:.2f} ms "
             "(x{:.0f}), in between them {:.2f} ms, {:.0f} commands untimed; costliest shaders "
             "(fragment for draws):{}",
             frames, draw_us / 1000.0 / frames, static_cast<double>(draws) / frames,
             dispatch_us / 1000.0 / frames, static_cast<double>(dispatches) / frames,
             between_us / 1000.0 / frames, static_cast<double>(unmeasured_work) / frames, top);
    work_costs.clear();
    unmeasured_work = 0;
}

void Scheduler::CollectGpuTimes() {
    if (recorder) {
        const auto now = std::chrono::steady_clock::now();
        if (now - last_recorder_report >= std::chrono::seconds{10}) {
            const double seconds =
                last_recorder_report == std::chrono::steady_clock::time_point{}
                    ? 10.0
                    : std::chrono::duration<double>(now - last_recorder_report).count();
            last_recorder_report = now;
            const u64 frame = Common::Perf::FrameNumber();
            const double frames =
                static_cast<double>(std::max<u64>(frame - recorder_report_frame, 1));
            recorder_report_frame = frame;
            const auto stats = recorder->TakeStats();
            LOG_INFO(Render_Vulkan,
                     "Command recording thread: {:.0f} commands a frame, {:.0f}% busy; the GPU "
                     "command thread waited for it {:.1f} times a frame, {:.2f} ms a frame; {:.0f} "
                     "draws a frame made {:.0f} at a time by multi-draw (runs ended in 10 s by another "
                     "command {}, index buffer {}, instances {}, end of published {}, most per "
                     "call {})",
                     static_cast<double>(stats.commands) / frames,
                     static_cast<double>(stats.busy_ns) / 1e7 / seconds,
                     static_cast<double>(stats.waits) / frames,
                     static_cast<double>(stats.wait_ns) / 1e6 / frames,
                     static_cast<double>(stats.multi_draws) / frames,
                     stats.multi_draw_calls
                         ? static_cast<double>(stats.multi_draws) /
                               static_cast<double>(stats.multi_draw_calls)
                         : 0.0,
                     stats.run_stops[0], stats.run_stops[1], stats.run_stops[2],
                     stats.run_stops[3], stats.run_stops[4]);
            std::string breakers;
            for (const auto& b : stats.breakers) {
                if (b.before_draw + b.after_draw != 0) {
                    breakers += fmt::format("{}{:#x} {} before a draw {} after",
                                            breakers.empty() ? "" : ", ", b.rva, b.before_draw,
                                            b.after_draw);
                }
            }
            if (!breakers.empty()) {
                LOG_INFO(Render_Vulkan,
                         "Commands ending multi-draw runs in 10 s (code offset in the executable, "
                         "runs ended before their first draw and after one): {}",
                         breakers);
            }
        }
    }
    // Host GPU time per frame went from 12-17 ms to 25-125 ms in a mission with the same draws.
    // Running out of video memory, which makes the driver page to system memory, is one cause.
    if (instance.CanReportMemoryUsage()) {
        const auto now = std::chrono::steady_clock::now();
        if (now - last_vram_report >= std::chrono::seconds{10}) {
            last_vram_report = now;
            LOG_INFO(Render_Vulkan,
                     "VRAM: {} MB used of a {} MB budget ({} MB at startup); the game's "
                     "images {} MB",
                     instance.GetDeviceMemoryUsage() >> 20, instance.GetLiveMemoryBudget() >> 20,
                     instance.GetTotalMemoryBudget() >> 20,
                     Render::g_image_bytes.load(std::memory_order_relaxed) >> 20);
            // Where the rest is: what VMA took from the driver in video memory and how much of
            // it holds anything (the difference is free space inside its blocks); the staging
            // pool's buffers by type. "used" minus VMA's blocks is outside VMA (driver, DLSS and
            // frame generation, the swapchain).
            const VmaAllocator allocator = instance.GetAllocator();
            const VkPhysicalDeviceMemoryProperties* props{};
            vmaGetMemoryProperties(allocator, &props);
            VmaTotalStatistics stats{};
            vmaCalculateStatistics(allocator, &stats);
            u64 block_bytes = 0, allocation_bytes = 0;
            for (u32 heap = 0; heap < props->memoryHeapCount; ++heap) {
                if (props->memoryHeaps[heap].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) {
                    block_bytes += stats.memoryHeap[heap].statistics.blockBytes;
                    allocation_bytes += stats.memoryHeap[heap].statistics.allocationBytes;
                }
            }
            LOG_INFO(Render_Vulkan,
                     "VRAM split: VMA blocks {} MB, {} MB of them in use; staging device {} MB, "
                     "upload {} MB, readback {} MB",
                     block_bytes >> 20, allocation_bytes >> 20,
                     g_staging_bytes[0].load(std::memory_order_relaxed) >> 20,
                     g_staging_bytes[1].load(std::memory_order_relaxed) >> 20,
                     g_staging_bytes[2].load(std::memory_order_relaxed) >> 20);
            LOG_INFO(Render_Vulkan, "VRAM texture pools: {}",
                     Render::DescribeTexturePools(allocator));
            LOG_INFO(Render_Vulkan, "VRAM buffers: {}", Render::DescribeBufferVram());
            LOG_INFO(Render_Vulkan, "VRAM images: {}", Render::DescribeImageVram());
            // Freed but not given back yet: memory waiting for the GPU (DeferredFree) and the
            // images whose destruction waits in this scheduler's deferred operations.
            const auto [free_items, free_bytes] = DeferredFree::Instance().Pending();
            LOG_INFO(Render_Vulkan,
                     "VRAM waiting to be freed: {} allocations, {} MB; {} deferred operations",
                     free_items, free_bytes >> 20,
                     num_pending_ops.load(std::memory_order_relaxed));
            // NVML's six driver queries: not on a thread the frame waits for.
            Common::Perf::RunInBackground([] {
                if (const auto state = NvidiaGpuState(); !state.empty()) {
                    LOG_INFO(Render_Vulkan, "{}", state);
                }
            });
        }
    }
    while (!submitted_timestamps.empty() &&
           work_semaphore.IsFree(submitted_timestamps.front().tick)) {
        const u32 pair = submitted_timestamps.front().pair;
        const auto counts = submitted_timestamps.front().counts;
        submitted_timestamps.pop_front();
        std::array<u64, 2> times{};
        const auto result = instance.GetDevice().getQueryPoolResults(
            *timestamp_pool, pair * 2, 2, sizeof(times), times.data(), sizeof(u64),
            vk::QueryResultFlagBits::e64);
        const u64 start = times[0] & timestamp_mask;
        const u64 end = times[1] & timestamp_mask;
        if (result != vk::Result::eSuccess || end <= start) {
            continue;
        }
        // Command buffers can overlap on the GPU, so only the time past the latest end counted
        // is added.
        const u64 counted_start = std::max(start, counted_gpu_end);
        if (end > counted_start) {
            Common::Perf::Count(
                Common::Perf::Counter::GpuBusyNs,
                static_cast<u64>(static_cast<double>(end - counted_start) * timestamp_period_ns));
        }
        counted_gpu_end = std::max(counted_gpu_end, end);
        if (counts) {
            FitGpuCost(static_cast<double>(end - start) * timestamp_period_ns / 1000.0, *counts);
        }
    }
}

void Scheduler::FitGpuCost(double gpu_us, const CostCounts& counts) {
    // The GPU is busy most of a frame, and what in a command buffer takes its time decides what
    // would shorten it.
    static constexpr size_t NumTerms = NumCostTerms;
    std::array<double, NumTerms> x{};
    for (size_t i = 0; i < counts.size(); ++i) {
        x[i] = static_cast<double>(counts[i]);
    }
    x[NumTerms - 1] = 1.0;
    for (size_t i = 0; i < NumTerms; ++i) {
        for (size_t j = 0; j < NumTerms; ++j) {
            cost_xx[i][j] += x[i] * x[j];
        }
        cost_xy[i] += x[i] * gpu_us;
    }
    cost_yy += gpu_us * gpu_us;
    ++cost_samples;

    const auto now = std::chrono::steady_clock::now();
    if (last_cost_report == std::chrono::steady_clock::time_point{}) {
        last_cost_report = now;
    }
    if (now - last_cost_report < std::chrono::seconds{10} || cost_samples < 100) {
        return;
    }
    last_cost_report = now;

    // Solves the normal equations by elimination. A little ridge keeps a term that didn't vary,
    // like dispatches in a scene without any, from leaving them singular.
    auto a = cost_xx;
    auto b = cost_xy;
    double max_diagonal = 0.0;
    for (size_t i = 0; i < NumTerms; ++i) {
        max_diagonal = std::max(max_diagonal, a[i][i]);
    }
    for (size_t i = 0; i < NumTerms; ++i) {
        a[i][i] += max_diagonal * 1e-9 + 1e-12;
    }
    for (size_t col = 0; col < NumTerms; ++col) {
        size_t pivot = col;
        for (size_t row = col + 1; row < NumTerms; ++row) {
            if (std::abs(a[row][col]) > std::abs(a[pivot][col])) {
                pivot = row;
            }
        }
        std::swap(a[col], a[pivot]);
        std::swap(b[col], b[pivot]);
        for (size_t row = col + 1; row < NumTerms; ++row) {
            const double factor = a[row][col] / a[col][col];
            for (size_t k = col; k < NumTerms; ++k) {
                a[row][k] -= factor * a[col][k];
            }
            b[row] -= factor * b[col];
        }
    }
    std::array<double, NumTerms> cost{};
    for (size_t i = NumTerms; i-- > 0;) {
        double sum = b[i];
        for (size_t k = i + 1; k < NumTerms; ++k) {
            sum -= a[i][k] * cost[k];
        }
        cost[i] = sum / a[i][i];
    }

    // How much of the GPU time each part accounts for, and how well the fit follows it.
    const double samples = static_cast<double>(cost_samples);
    const double total_us = cost_xy[NumTerms - 1];
    std::array<double, NumTerms> share{};
    double explained = 0.0;
    double fitted_squares = 0.0;
    for (size_t i = 0; i < NumTerms; ++i) {
        share[i] = total_us > 0.0 ? cost[i] * cost_xx[i][NumTerms - 1] * 100.0 / total_us : 0.0;
        explained += cost[i] * cost_xy[i];
        for (size_t k = 0; k < NumTerms; ++k) {
            fitted_squares += cost[i] * cost_xx[i][k] * cost[k];
        }
    }
    const double residual = cost_yy - 2.0 * explained + fitted_squares;
    const double variation = cost_yy - total_us * total_us / samples;
    const double fit = variation > 0.0 ? 100.0 * (1.0 - residual / variation) : 0.0;
    LOG_INFO(Render_Vulkan,
             "Host GPU time of command buffers: {:.2f} us a draw ({:.0f}%), {:.2f} us a dispatch "
             "({:.0f}%), {:.2f} us a barrier ({:.0f}%), {:.2f} us a render pass ({:.0f}%), {:.2f} "
             "us a switch between draws and dispatches ({:.0f}%), {:.2f} us more if a barrier came "
             "right before it ({:.0f}%) and {:.0f} us each ({:.0f}%), following {:.0f}% of its "
             "variation over {} command buffers of {:.0f} us on average",
             cost[0], share[0], cost[1], share[1], cost[2], share[2], cost[3], share[3], cost[4],
             share[4], cost[5], share[5], cost[6], share[6], fit, cost_samples, total_us / samples);

    cost_xx = {};
    cost_xy = {};
    cost_yy = 0.0;
    cost_samples = 0;
}

void Scheduler::BeginRendering(const RenderState& new_state) {
    if (is_rendering && render_state == new_state) {
        return;
    }
    NoteGap(&GapCounts::pass_begins);
    if (is_rendering) {
        Common::Perf::Count(Common::Perf::Counter::PassEndsTargets);
    }
    EndRendering();
    Common::Perf::Count(Common::Perf::Counter::RenderPasses);
    is_rendering = true;
    ++render_pass_serial;
    render_state = new_state;

    std::array<vk::RenderingAttachmentInfo, 8> color_attachments;
    for (u32 i = 0; i < render_state.num_color_attachments; ++i) {
        const auto& cb = render_state.color_attachments[i];
        color_attachments[i] = vk::RenderingAttachmentInfo{
            .imageView = cb.image_view,
            .imageLayout = cb.image_layout,
            .loadOp = cb.is_clear ? vk::AttachmentLoadOp::eClear : vk::AttachmentLoadOp::eLoad,
            .storeOp = vk::AttachmentStoreOp::eStore,
            .clearValue = vk::ClearValue{.color = vk::ClearColorValue{.uint32 = cb.clear_value}},
        };
    }

    const auto& db = render_state.depth_stencil_attachment;
    const vk::RenderingAttachmentInfo depth_attachment = {
        .imageView = db.image_view,
        .imageLayout = db.image_layout,
        .loadOp = db.depth_clear ? vk::AttachmentLoadOp::eClear : vk::AttachmentLoadOp::eLoad,
        .storeOp = vk::AttachmentStoreOp::eStore,
        .clearValue =
            vk::ClearValue{.depthStencil = vk::ClearDepthStencilValue{.depth = std::bit_cast<float>(
                                                                          db.clear_value[0])}},
    };
    const vk::RenderingAttachmentInfo stencil_attachment = {
        .imageView = db.image_view,
        .imageLayout = db.image_layout,
        .loadOp = db.stencil_clear ? vk::AttachmentLoadOp::eClear : vk::AttachmentLoadOp::eLoad,
        .storeOp = vk::AttachmentStoreOp::eStore,
        .clearValue = vk::ClearValue{.depthStencil =
                                         vk::ClearDepthStencilValue{.stencil = db.clear_value[1]}},
    };

    const vk::RenderingInfo rendering_info = {
        .renderArea =
            {
                .offset = {0, 0},
                .extent = {render_state.width, render_state.height},
            },
        .layerCount = render_state.num_layers,
        .colorAttachmentCount = render_state.num_color_attachments,
        .pColorAttachments = color_attachments.data(),
        .pDepthAttachment = db.has_depth ? &depth_attachment : nullptr,
        .pStencilAttachment = db.has_stencil ? &stencil_attachment : nullptr,
    };

    if (!recorder || direct_recording) {
        CommandBuffer().beginRendering(rendering_info);
        return;
    }
    // The attachments are made again from the state on the recording thread.
    recorder->Push([state = render_state](RecordContext& ctx) {
        std::array<vk::RenderingAttachmentInfo, 8> colors;
        for (u32 i = 0; i < state.num_color_attachments; ++i) {
            const auto& cb = state.color_attachments[i];
            colors[i] = vk::RenderingAttachmentInfo{
                .imageView = cb.image_view,
                .imageLayout = cb.image_layout,
                .loadOp = cb.is_clear ? vk::AttachmentLoadOp::eClear : vk::AttachmentLoadOp::eLoad,
                .storeOp = vk::AttachmentStoreOp::eStore,
                .clearValue =
                    vk::ClearValue{.color = vk::ClearColorValue{.uint32 = cb.clear_value}},
            };
        }
        const auto& db = state.depth_stencil_attachment;
        const vk::RenderingAttachmentInfo depth = {
            .imageView = db.image_view,
            .imageLayout = db.image_layout,
            .loadOp = db.depth_clear ? vk::AttachmentLoadOp::eClear : vk::AttachmentLoadOp::eLoad,
            .storeOp = vk::AttachmentStoreOp::eStore,
            .clearValue = vk::ClearValue{.depthStencil = vk::ClearDepthStencilValue{
                                             .depth = std::bit_cast<float>(db.clear_value[0])}},
        };
        const vk::RenderingAttachmentInfo stencil = {
            .imageView = db.image_view,
            .imageLayout = db.image_layout,
            .loadOp =
                db.stencil_clear ? vk::AttachmentLoadOp::eClear : vk::AttachmentLoadOp::eLoad,
            .storeOp = vk::AttachmentStoreOp::eStore,
            .clearValue = vk::ClearValue{.depthStencil =
                                             vk::ClearDepthStencilValue{.stencil = db.clear_value[1]}},
        };
        ctx.cmd.beginRendering(vk::RenderingInfo{
            .renderArea = {.offset = {0, 0}, .extent = {state.width, state.height}},
            .layerCount = state.num_layers,
            .colorAttachmentCount = state.num_color_attachments,
            .pColorAttachments = colors.data(),
            .pDepthAttachment = db.has_depth ? &depth : nullptr,
            .pStencilAttachment = db.has_stencil ? &stencil : nullptr,
        });
    });
    if (occlusion_active) {
        StartOcclusionSegment();
    }
}

namespace {
constexpr u32 OcclusionPoolSize = 2048;
constexpr u32 OcclusionResetChunk = 64;
} // Anonymous namespace

void Scheduler::StartOcclusionSegment() {
    if (occlusion_next >= occlusion_reset_end) {
        // None reset ahead and a pass is open (no reset in one): this pass goes uncounted.
        occlusion_incomplete = true;
        return;
    }
    const u32 query = occlusion_next++ % OcclusionPoolSize;
    Cmd().beginQuery(occlusion_pool, query);
    occlusion_segments.push_back(query);
    occlusion_open = true;
}

void Scheduler::OcclusionBegin() {
    if (!occlusion_pool) {
        auto [result, pool] = instance.GetDevice().createQueryPool(vk::QueryPoolCreateInfo{
            .queryType = vk::QueryType::eOcclusion,
            .queryCount = OcclusionPoolSize,
        });
        if (result != vk::Result::eSuccess) {
            return;
        }
        occlusion_pool = pool;
    }
    if (!is_rendering && occlusion_reset_end - occlusion_next < OcclusionResetChunk) {
        Cmd().resetQueryPool(occlusion_pool, occlusion_reset_end % OcclusionPoolSize,
                             OcclusionResetChunk);
        occlusion_reset_end += OcclusionResetChunk;
    }
    occlusion_active = true;
    occlusion_incomplete = false;
    occlusion_segments.clear();
    if (is_rendering) {
        StartOcclusionSegment();
    }
}

Scheduler::OcclusionQueries Scheduler::OcclusionEnd() {
    if (occlusion_open) {
        Cmd().endQuery(occlusion_pool, occlusion_segments.back());
        occlusion_open = false;
    }
    const bool was_active = occlusion_active;
    occlusion_active = false;
    return {occlusion_pool, std::move(occlusion_segments), occlusion_incomplete || !was_active};
}

void Scheduler::EndRendering() {
    if (!is_rendering) {
        return;
    }
    NoteGap(&GapCounts::pass_ends);
    is_rendering = false;
    if (occlusion_open) {
        Cmd().endQuery(occlusion_pool, occlusion_segments.back());
        occlusion_open = false;
    }
    Cmd().endRendering();
    // Occlusion queries are reset ahead here, outside a render pass, for passes begun later.
    if (occlusion_pool && occlusion_reset_end - occlusion_next < OcclusionResetChunk) {
        Cmd().resetQueryPool(occlusion_pool, occlusion_reset_end % OcclusionPoolSize,
                             OcclusionResetChunk);
        occlusion_reset_end += OcclusionResetChunk;
    }
    // INFAMOUS_PASS_STATS=1 logs where render passes are ended from, by the three callers on the
    // stack, every 10 s: each pass begun again costs the GPU 10-17 us and the frame had ~290.
    static const bool pass_stats = [] {
        const char* env = std::getenv("INFAMOUS_PASS_STATS");
        return env && env[0] == '1';
    }();
    if (pass_stats) {
        static std::map<std::array<uintptr_t, 3>, u64> ends;
        static auto last_log = std::chrono::steady_clock::now();
        static const auto exe_base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        void* frames[3]{};
        RtlCaptureStackBackTrace(1, 3, frames, nullptr);
        std::array<uintptr_t, 3> key{};
        for (size_t i = 0; i < 3; ++i) {
            key[i] = reinterpret_cast<uintptr_t>(frames[i]) - exe_base;
        }
        ++ends[key];
        if (const auto now = std::chrono::steady_clock::now();
            now - last_log >= std::chrono::seconds{10}) {
            last_log = now;
            std::vector<std::pair<u64, std::array<uintptr_t, 3>>> sorted;
            for (const auto& [callers, count] : ends) {
                sorted.emplace_back(count, callers);
            }
            std::ranges::sort(sorted, std::greater{});
            for (size_t i = 0; i < std::min<size_t>(sorted.size(), 12); ++i) {
                const auto& [count, callers] = sorted[i];
                LOG_INFO(Render_Vulkan, "Pass ends: {} from exe+{:#x} <- exe+{:#x} <- exe+{:#x}",
                         count, callers[0], callers[1], callers[2]);
            }
            ends.clear();
        }
    }
}

void Scheduler::EnableRecordingThread() {
    if (recorder) {
        return;
    }
    recorder = std::make_unique<CommandRecorder>(*this);
    // Only with the function loaded (the DLSS interposer sits in the device's call chain).
    if (instance.MaxMultiDrawCount() != 0 &&
        !VULKAN_HPP_DEFAULT_DISPATCHER.vkCmdDrawMultiIndexedEXT) {
        LOG_WARNING(Render_Vulkan, "vkCmdDrawMultiIndexedEXT not loaded, multi-draw off");
    } else {
        recorder->SetMultiDrawMax(instance.MaxMultiDrawCount());
    }
    recorder->SetTarget(sessions.back().primary);
}

vk::CommandBuffer Scheduler::UploadCommandBuffer() {
    SyncRecorder();
    direct_recording = true;
    return UploadCommandBufferHere();
}

vk::CommandBuffer Scheduler::UploadCommandBufferHere() {
    auto& upload_cmdbuf = sessions.back().upload;
    if (upload_cmdbuf) {
        return upload_cmdbuf;
    }
    const vk::CommandBufferBeginInfo begin_info = {
        .flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit,
    };
    upload_cmdbuf = command_pool.Commit();
    Check(upload_cmdbuf.begin(begin_info));
    // Work submitted before may still read or write what is copied to.
    const vk::MemoryBarrier2 barrier = {
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eCopy,
        .dstAccessMask = vk::AccessFlagBits2::eTransferRead | vk::AccessFlagBits2::eTransferWrite,
    };
    upload_cmdbuf.pipelineBarrier2(vk::DependencyInfo{
        .memoryBarrierCount = 1,
        .pMemoryBarriers = &barrier,
    });
    return upload_cmdbuf;
}

void Scheduler::Flush(SubmitInfo& info) {
    // When flushing, we only send data to the driver; no waiting is necessary.
    SubmitExecution(info);
}

void Scheduler::Flush() {
    SubmitInfo info{};
    Flush(info);
}

void Scheduler::Finish() {
    // When finishing, we need to wait for the submission to have executed on the device.
    const u64 presubmit_tick = CurrentTick();
    SubmitInfo info{};
    SubmitExecution(info);
    Wait(presubmit_tick);
}

void Scheduler::Wait(u64 tick) {
    if (tick >= work_semaphore.CurrentTick()) {
        // Make sure we are not waiting for the current tick without signalling
        SubmitInfo info{};
        Flush(info);
    }
    if (work_semaphore.IsFree(tick)) {
        return;
    }
    Common::Perf::ScopedStall stall{Common::Perf::Stall::GpuWait};
    work_semaphore.Wait(tick);
}

void Scheduler::PopPendingOperations() {
    // Called for every draw, so neither the lock nor the driver is asked when nothing waits. An
    // operation deferred meanwhile is run by a later call.
    if (num_pending_ops.load(std::memory_order_acquire) == 0) {
        return;
    }
    std::unique_lock lk(pending_ops_mutex);
    if (pending_ops.empty()) {
        return;
    }
    work_semaphore.Refresh();
    while (!pending_ops.empty() && work_semaphore.IsFree(pending_ops.front().gpu_tick)) {
        pending_ops.front().callback();
        pending_ops.pop();
    }
    num_pending_ops.store(pending_ops.size(), std::memory_order_release);
}

void Scheduler::BeginSession(bool on_recording_thread) {
    EndSession();

    auto& session = sessions.emplace_back();
    ++session_id;

    const vk::CommandBufferBeginInfo begin_info = {
        .flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit,
    };
    session.primary = command_pool.Commit();
    Check(session.primary.begin(begin_info));
    // Pairs are used in turn, so the next one is free unless all are waiting for results.
    if (timestamp_pool && submitted_timestamps.size() + 1 < NumTimestampPairs) {
        const u32 pair = next_timestamp_pair;
        next_timestamp_pair = (next_timestamp_pair + 1) % NumTimestampPairs;
        session.primary.resetQueryPool(*timestamp_pool, pair * 2, 2);
        session.primary.writeTimestamp2(vk::PipelineStageFlagBits2::eTopOfPipe, *timestamp_pool,
                                        pair * 2);
        session.timestamp_pair = pair;
        session.counts = CountCosts();
        session.thread = std::this_thread::get_id();
    }
    session.work_frame = Common::Perf::FrameNumber();
    // What was recorded before the first timed command counts from here.
    gap = {};
    if (work_profile && !free_work_chunks.empty() &&
        (!work_sampled || session.work_frame % SampleEveryFrames == 0)) {
        session.work_chunk = free_work_chunks.back();
        free_work_chunks.pop_back();
        session.primary.resetQueryPool(*work_pool, session.work_chunk * WorkChunkQueries,
                                       WorkChunkQueries);
    }

    if (recorder) {
        // EndSession let the recording thread finish the command buffer before.
        recorder->SetTarget(session.primary);
    }

    Checkpoint(static_cast<u8>(CheckpointKind::CommandBuffer), session_id);

    // Invalidate dynamic state so it gets applied to the new command buffer. The thread that
    // deferred the submit did, as its state is what comes after it in the ring.
    if (!on_recording_thread) {
        dynamic_state.Invalidate();
    }

#if TRACY_GPU_ENABLED
    auto* profiler_ctx = instance.GetProfilerContext();
    if (profiler_ctx) {
        static const auto scope_loc =
            GPU_SCOPE_LOCATION("Guest Frame", MarkersPalette::GpuMarkerColor);
        new (profiler_scope) tracy::VkCtxScope{profiler_ctx, &scope_loc, current_cmdbuf, true};
    }
#endif
}

void Scheduler::EndSession() {
    if (sessions.empty()) {
        return;
    }

    if (on_session) {
        on_session();
    }
    EndRendering();
    // Everything handed to the recording thread goes in this command buffer, before it ends.
    SyncRecorder();
    FinishSession();
}

void Scheduler::FinishSession() {
    const auto& session = sessions.back();
    if (session.upload) {
        // The work recorded after the uploads reads and writes what they copied to.
        const vk::MemoryBarrier2 barrier = {
            .srcStageMask = vk::PipelineStageFlagBits2::eCopy,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
        };
        session.upload.pipelineBarrier2(vk::DependencyInfo{
            .memoryBarrierCount = 1,
            .pMemoryBarriers = &barrier,
        });
        Check(session.upload.end());
    }

    if (session.timestamp_pair != NoTimestamps) {
        session.primary.writeTimestamp2(vk::PipelineStageFlagBits2::eBottomOfPipe, *timestamp_pool,
                                        session.timestamp_pair * 2 + 1);
    }
    Check(session.primary.end());
}

bool Scheduler::CanDeferSubmit(const SubmitInfo& info) const {
#if TRACY_GPU_ENABLED
    return false;
#else
    return recorder && async_submit && !direct_recording && !work_profile && !checkpoints &&
           info.num_wait_semas == 0 && info.num_signal_semas == 0 && !info.fence &&
           !(submit_needs_queue && submit_needs_queue());
#endif
}

void Scheduler::RotateSession(u64 signal_value) {
    std::scoped_lock lk{queue_mutex};
    FinishSession();
    SubmitInfo info{};
    SubmitSessions(info, signal_value);
    BeginSession(true);
}

void Scheduler::SubmitExecution(SubmitInfo& info) {
    std::unique_lock lk{queue_mutex, std::defer_lock};
    bool defer = CanDeferSubmit(info);
    if (!defer) {
        // A submit left to the recording thread goes first, and it takes this lock.
        SyncRecorder();
        lk.lock();
    }
    const u64 signal_value = work_semaphore.NextTick();
    work_since_submit = 0;
    Common::Perf::Count(Common::Perf::Counter::Submits);

#if TRACY_GPU_ENABLED
    auto* profiler_ctx = instance.GetProfilerContext();
    if (profiler_ctx) {
        profiler_scope->~VkCtxScope();
        TracyVkCollect(profiler_ctx, current_cmdbuf);
    }
#endif

    if (on_submit) {
        on_submit(info);
    }

    // The callback recorded through the ring, as nothing asked for the command buffer directly.
    if (defer && direct_recording) {
        defer = false;
        SyncRecorder();
        lk.lock();
    }
    if (defer) {
        if (on_session) {
            on_session();
        }
        EndRendering();
        // What is recorded after this goes in the next command buffer.
        dynamic_state.Invalidate();
        recorder->Push([this, signal_value](RecordContext&) { RotateSession(signal_value); });
        recorder->PublishAll();
        PopPendingOperations();
        return;
    }

    EndSession();
    SubmitSessions(info, signal_value);
    BeginSession();

    // Apply pending operations
    PopPendingOperations();
}

void Scheduler::SubmitSessions(SubmitInfo& info, u64 signal_value) {
    std::vector<vk::CommandBuffer> cmd_buffers;
    cmd_buffers.reserve(sessions.size() * 2);

    for (auto& session : sessions) {
        if (session.upload) {
            cmd_buffers.push_back(session.upload);
        }
        cmd_buffers.push_back(session.primary);
        if (session.work_chunk != NoTimestamps) {
            if (session.work_labels.empty()) {
                session.work_gaps.clear();
                free_work_chunks.push_back(session.work_chunk);
            } else {
                submitted_work.push_back({signal_value, session.work_chunk, session.work_queries,
                                          std::move(session.work_labels), session.work_frame,
                                          std::move(session.work_gaps)});
            }
        }
        if (session.timestamp_pair != NoTimestamps) {
            // Counts are only told apart for the command buffer when one thread recorded it all.
            std::optional<CostCounts> counts;
            if (session.thread == std::this_thread::get_id()) {
                counts = CountCosts();
                for (size_t i = 0; i < counts->size(); ++i) {
                    (*counts)[i] -= session.counts[i];
                }
            }
            submitted_timestamps.push_back({signal_value, session.timestamp_pair, counts});
        }
    }
    sessions.clear();

    const vk::Semaphore timeline = work_semaphore.Handle();
    info.AddSignal(timeline, signal_value);

    static constexpr std::array<vk::PipelineStageFlags, 2> wait_stage_masks = {
        vk::PipelineStageFlagBits::eAllCommands,
        vk::PipelineStageFlagBits::eColorAttachmentOutput,
    };

    const vk::TimelineSemaphoreSubmitInfo timeline_si = {
        .waitSemaphoreValueCount = info.num_wait_semas,
        .pWaitSemaphoreValues = info.wait_ticks.data(),
        .signalSemaphoreValueCount = info.num_signal_semas,
        .pSignalSemaphoreValues = info.signal_ticks.data(),
    };

    const vk::SubmitInfo submit_info = {
        .pNext = &timeline_si,
        .waitSemaphoreCount = info.num_wait_semas,
        .pWaitSemaphores = info.wait_semas.data(),
        .pWaitDstStageMask = wait_stage_masks.data(),
        .commandBufferCount = static_cast<u32>(cmd_buffers.size()),
        .pCommandBuffers = cmd_buffers.data(),
        .signalSemaphoreCount = info.num_signal_semas,
        .pSignalSemaphores = info.signal_semas.data(),
    };

    // ImGui uploads its textures on the present queue, so only with that queue's lock held.
    if (submits_to_present_queue) {
        ImGui::Core::TextureManager::Submit();
    }
    const auto submit_start = std::chrono::steady_clock::now();
    auto submit_result = queue.submit(submit_info, info.fence);
    if (const auto took = std::chrono::steady_clock::now() - submit_start;
        took >= std::chrono::milliseconds{50}) [[unlikely]] {
        LOG_WARNING(Render_Vulkan, "Slow submit: the driver took {} ms",
                    std::chrono::duration_cast<std::chrono::milliseconds>(took).count());
    }
    if (submit_result == vk::Result::eErrorDeviceLost) {
        ReportDeviceLost();
    }
    ASSERT_MSG(submit_result != vk::Result::eErrorDeviceLost, "Device lost during submit");

    work_semaphore.Refresh();
    CollectGpuTimes();
    CollectGpuSpans();
    if (work_profile) {
        CollectWorkTimes();
    }
}

void Scheduler::RecordCheckpoint(u8 kind, u64 detail, u64 extra) {
    const u64 marker =
        NoteCheckpoint(static_cast<CheckpointKind>(kind), session_id, detail, extra);
    CommandBuffer().setCheckpointNV(reinterpret_cast<const void*>(marker));
}

void Scheduler::PriorityPendingOpsThread(std::stop_token stoken) {
    Common::SetCurrentThreadName("InfamousSecondSon:GpuSchedPriorityPendingOpsRunner");

    while (!stoken.stop_requested()) {
        PendingOp op;
        {
            std::unique_lock lk(priority_pending_ops_mutex);
            priority_pending_ops_cv.wait(lk, stoken,
                                         [this] { return !priority_pending_ops.empty(); });
            if (stoken.stop_requested()) {
                break;
            }

            op = std::move(priority_pending_ops.front());
            priority_pending_ops.pop();
        }

        work_semaphore.Wait(op.gpu_tick);
        if (stoken.stop_requested()) {
            break;
        }

        op.callback();
    }
}

void DynamicState::Commit(const Instance& instance, const RecordCmd& cmdbuf) {
    if (dirty_state.viewports) {
        dirty_state.viewports = false;
        cmdbuf.setViewportWithCount(viewports);
    }
    if (dirty_state.scissors) {
        dirty_state.scissors = false;
        cmdbuf.setScissorWithCount(scissors);
    }
    if (dirty_state.depth_test_enabled) {
        dirty_state.depth_test_enabled = false;
        cmdbuf.setDepthTestEnable(depth_test_enabled);
    }
    if (dirty_state.depth_write_enabled) {
        dirty_state.depth_write_enabled = false;
        // Note that this must be set in a command buffer even if depth test is disabled.
        cmdbuf.setDepthWriteEnable(depth_write_enabled);
    }
    if (depth_test_enabled && dirty_state.depth_compare_op) {
        dirty_state.depth_compare_op = false;
        cmdbuf.setDepthCompareOp(depth_compare_op);
    }
    if (dirty_state.depth_bounds_test_enabled) {
        dirty_state.depth_bounds_test_enabled = false;
        if (instance.IsDepthBoundsSupported()) {
            cmdbuf.setDepthBoundsTestEnable(depth_bounds_test_enabled);
        }
    }
    if (depth_bounds_test_enabled && dirty_state.depth_bounds) {
        dirty_state.depth_bounds = false;
        if (instance.IsDepthBoundsSupported()) {
            cmdbuf.setDepthBounds(depth_bounds_min, depth_bounds_max);
        }
    }
    if (dirty_state.depth_bias_enabled) {
        dirty_state.depth_bias_enabled = false;
        cmdbuf.setDepthBiasEnable(depth_bias_enabled);
    }
    if (depth_bias_enabled && dirty_state.depth_bias) {
        dirty_state.depth_bias = false;
        cmdbuf.setDepthBias(depth_bias_constant, depth_bias_clamp, depth_bias_slope);
    }
    if (dirty_state.stencil_test_enabled) {
        dirty_state.stencil_test_enabled = false;
        cmdbuf.setStencilTestEnable(stencil_test_enabled);
    }
    if (stencil_test_enabled) {
        if (dirty_state.stencil_front_ops && dirty_state.stencil_back_ops &&
            stencil_front_ops == stencil_back_ops) {
            dirty_state.stencil_front_ops = false;
            dirty_state.stencil_back_ops = false;
            cmdbuf.setStencilOp(vk::StencilFaceFlagBits::eFrontAndBack, stencil_front_ops.fail_op,
                                stencil_front_ops.pass_op, stencil_front_ops.depth_fail_op,
                                stencil_front_ops.compare_op);
        } else {
            if (dirty_state.stencil_front_ops) {
                dirty_state.stencil_front_ops = false;
                cmdbuf.setStencilOp(vk::StencilFaceFlagBits::eFront, stencil_front_ops.fail_op,
                                    stencil_front_ops.pass_op, stencil_front_ops.depth_fail_op,
                                    stencil_front_ops.compare_op);
            }
            if (dirty_state.stencil_back_ops) {
                dirty_state.stencil_back_ops = false;
                cmdbuf.setStencilOp(vk::StencilFaceFlagBits::eBack, stencil_back_ops.fail_op,
                                    stencil_back_ops.pass_op, stencil_back_ops.depth_fail_op,
                                    stencil_back_ops.compare_op);
            }
        }
        if (dirty_state.stencil_front_reference && dirty_state.stencil_back_reference &&
            stencil_front_reference == stencil_back_reference) {
            dirty_state.stencil_front_reference = false;
            dirty_state.stencil_back_reference = false;
            cmdbuf.setStencilReference(vk::StencilFaceFlagBits::eFrontAndBack,
                                       stencil_front_reference);
        } else {
            if (dirty_state.stencil_front_reference) {
                dirty_state.stencil_front_reference = false;
                cmdbuf.setStencilReference(vk::StencilFaceFlagBits::eFront,
                                           stencil_front_reference);
            }
            if (dirty_state.stencil_back_reference) {
                dirty_state.stencil_back_reference = false;
                cmdbuf.setStencilReference(vk::StencilFaceFlagBits::eBack, stencil_back_reference);
            }
        }
        if (dirty_state.stencil_front_write_mask && dirty_state.stencil_back_write_mask &&
            stencil_front_write_mask == stencil_back_write_mask) {
            dirty_state.stencil_front_write_mask = false;
            dirty_state.stencil_back_write_mask = false;
            cmdbuf.setStencilWriteMask(vk::StencilFaceFlagBits::eFrontAndBack,
                                       stencil_front_write_mask);
        } else {
            if (dirty_state.stencil_front_write_mask) {
                dirty_state.stencil_front_write_mask = false;
                cmdbuf.setStencilWriteMask(vk::StencilFaceFlagBits::eFront,
                                           stencil_front_write_mask);
            }
            if (dirty_state.stencil_back_write_mask) {
                dirty_state.stencil_back_write_mask = false;
                cmdbuf.setStencilWriteMask(vk::StencilFaceFlagBits::eBack, stencil_back_write_mask);
            }
        }
        if (dirty_state.stencil_front_compare_mask && dirty_state.stencil_back_compare_mask &&
            stencil_front_compare_mask == stencil_back_compare_mask) {
            dirty_state.stencil_front_compare_mask = false;
            dirty_state.stencil_back_compare_mask = false;
            cmdbuf.setStencilCompareMask(vk::StencilFaceFlagBits::eFrontAndBack,
                                         stencil_front_compare_mask);
        } else {
            if (dirty_state.stencil_front_compare_mask) {
                dirty_state.stencil_front_compare_mask = false;
                cmdbuf.setStencilCompareMask(vk::StencilFaceFlagBits::eFront,
                                             stencil_front_compare_mask);
            }
            if (dirty_state.stencil_back_compare_mask) {
                dirty_state.stencil_back_compare_mask = false;
                cmdbuf.setStencilCompareMask(vk::StencilFaceFlagBits::eBack,
                                             stencil_back_compare_mask);
            }
        }
    }
    if (dirty_state.primitive_restart_enable) {
        dirty_state.primitive_restart_enable = false;
        cmdbuf.setPrimitiveRestartEnable(primitive_restart_enable);
    }
    if (dirty_state.rasterizer_discard_enable) {
        dirty_state.rasterizer_discard_enable = false;
        cmdbuf.setRasterizerDiscardEnable(rasterizer_discard_enable);
    }
    if (dirty_state.cull_mode) {
        dirty_state.cull_mode = false;
        cmdbuf.setCullMode(cull_mode);
    }
    if (dirty_state.front_face) {
        dirty_state.front_face = false;
        cmdbuf.setFrontFace(front_face);
    }
    if (dirty_state.blend_constants) {
        dirty_state.blend_constants = false;
        cmdbuf.setBlendConstants(blend_constants.data());
    }
    if (dirty_state.color_write_masks) {
        dirty_state.color_write_masks = false;
        if (instance.IsDynamicColorWriteMaskSupported()) {
            cmdbuf.setColorWriteMaskEXT(0, color_write_masks);
        }
    }
    if (dirty_state.line_width) {
        dirty_state.line_width = false;
        cmdbuf.setLineWidth(line_width);
    }
    if (dirty_state.feedback_loop_enabled && instance.IsAttachmentFeedbackLoopDynamic()) {
        dirty_state.feedback_loop_enabled = false;
        cmdbuf.setAttachmentFeedbackLoopEnableEXT(feedback_loop_enabled
                                                      ? vk::ImageAspectFlagBits::eColor
                                                      : vk::ImageAspectFlagBits::eNone);
        // Pipelines don't take this state dynamically, and binding one after it sets it back to
        // theirs, as draws always did before binding only pipelines that changed.
        dirty_state.graphics_pipeline = true;
    }
}

} // namespace Render::Vk

namespace Render::Vk {

u32 Scheduler::BeginGpuSpan(vk::CommandBuffer cmdbuf) {
    std::scoped_lock lock{span_mutex};
    if (!span_pool || pending_spans.size() + 1 >= NumSpanPairs) {
        return NoSpan;
    }
    const u32 pair = next_span_pair;
    next_span_pair = (next_span_pair + 1) % NumSpanPairs;
    cmdbuf.resetQueryPool(*span_pool, pair * 2, 2);
    // Written once everything recorded before is done: the span is its own work only.
    cmdbuf.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, *span_pool, pair * 2);
    return pair;
}

void Scheduler::EndGpuSpan(vk::CommandBuffer cmdbuf, u32 pair, u32 kind) {
    if (pair == NoSpan || kind >= NumSpanKinds) {
        return;
    }
    std::scoped_lock lock{span_mutex};
    cmdbuf.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, *span_pool, pair * 2 + 1);
    pending_spans.push_back({CurrentTick(), pair, kind});
}

void Scheduler::CollectGpuSpans() {
    std::scoped_lock lock{span_mutex};
    while (!pending_spans.empty() && work_semaphore.IsFree(pending_spans.front().tick)) {
        const auto span = pending_spans.front();
        pending_spans.pop_front();
        std::array<u64, 2> times{};
        const auto result = instance.GetDevice().getQueryPoolResults(
            *span_pool, span.pair * 2, 2, sizeof(times), times.data(), sizeof(u64),
            vk::QueryResultFlagBits::e64);
        const u64 start = times[0] & timestamp_mask;
        const u64 end = times[1] & timestamp_mask;
        if (result == vk::Result::eSuccess && end > start) {
            span_us[span.kind] += static_cast<double>(end - start) * timestamp_period_ns / 1000.0;
            ++span_count[span.kind];
        }
    }
    const auto now = std::chrono::steady_clock::now();
    if (last_span_report == std::chrono::steady_clock::time_point{}) {
        last_span_report = now;
        span_report_frame = Common::Perf::FrameNumber();
        return;
    }
    if (now - last_span_report < std::chrono::seconds{10}) {
        return;
    }
    last_span_report = now;
    const u64 frame = Common::Perf::FrameNumber();
    const double frames = static_cast<double>(std::max<u64>(frame - span_report_frame, 1));
    span_report_frame = frame;
    static constexpr std::array<const char*, NumSpanKinds> names{"DLSS evaluate",
                                                                 "DLSS composite and post pass"};
    for (u32 kind = 0; kind < NumSpanKinds; ++kind) {
        if (span_count[kind] != 0) {
            LOG_INFO(Render_Vulkan, "GPU span a frame: {} {:.2f} ms ({:.2f} ms each)", names[kind],
                     span_us[kind] / 1000.0 / frames,
                     span_us[kind] / 1000.0 / static_cast<double>(span_count[kind]));
        }
    }
    span_us = {};
    span_count = {};
}

} // namespace Render::Vk
