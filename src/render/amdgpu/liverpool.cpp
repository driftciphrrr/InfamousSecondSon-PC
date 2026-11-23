// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <immintrin.h>

#include <boost/preprocessor/stringize.hpp>

#include "common/assert.h"
#include "common/debug.h"
#include "common/perf_profiler.h"
#include "common/polyfill_thread.h"
#include "common/sampling_profiler.h"
#include "common/scope_exit.h"
#include "common/thread.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "core/game_waits.h"
#include "core/native_draws.h"
#include "core/libraries/kernel/process.h"
#include "core/libraries/videoout/driver.h"
#include "core/memory.h"
#include "core/platform.h"
#include "render/amdgpu/liverpool.h"
#include "render/amdgpu/pm4_cmds.h"
#include "render/buffer_cache/region_manager.h"
#include "render/renderdoc.h"
#include "render/vulkan/vk_instance.h"
#include "render/vulkan/vk_rasterizer.h"

namespace AmdGpu {

static const char* dcb_task_name{"DCB_TASK"};
static const char* ccb_task_name{"CCB_TASK"};

#define MAX_NAMES 56
static_assert(Liverpool::NumComputeRings <= MAX_NAMES);

#define NAME_NUM(z, n, name) BOOST_PP_STRINGIZE(name) BOOST_PP_STRINGIZE(n),
#define NAME_ARRAY(name, num) {BOOST_PP_REPEAT(num, NAME_NUM, name)}

static const char* acb_task_name[] = NAME_ARRAY(ACB_TASK, MAX_NAMES);

namespace {

/// INFAMOUS_COMMANDS_IN_ORDER=0: commands from other threads and flips wait for the draw
/// recording thread to run dry and run on the GPU command thread, as before.
bool CommandsInOrder() {
    static const bool enabled = [] {
        const char* env = std::getenv("INFAMOUS_COMMANDS_IN_ORDER");
        return !(env && env[0] == '0');
    }();
    return enabled;
}

/// Times the GPU command thread had to wait for the draw recording thread, by what it was about
/// to do, logged every 10 s. GPU command thread only.
struct DrainStats {
    std::array<u32, 256> graphics{};
    std::array<u32, 256> compute{};
    u32 commands{};
    u32 commands_in_order{};
    u32 submit_done{};
    /// WaitRegMem waits that weren't met at once: on a label or fence the draw recording thread
    /// had yet to write, or on memory the game writes.
    u32 label_waits{};
    u32 memory_waits{};
    u64 label_wait_ns{};
    u64 memory_wait_ns{};
    /// Label waits by what wrote the label (Liverpool::PendingKind), and whether its value was
    /// known up front (and didn't meet the wait) or only learnt by the draw recording thread.
    std::array<std::array<u32, 2>, 8> label_waits_by_kind{};
    std::array<std::array<u64, 2>, 8> label_wait_ns_by_kind{};
    std::chrono::steady_clock::time_point last_report = std::chrono::steady_clock::now();
    std::array<u32, 256> between_draws{};

    void Report(Render::Vk::Rasterizer* rasterizer) {
        const auto now = std::chrono::steady_clock::now();
        if (now - last_report < std::chrono::seconds{10}) {
            return;
        }
        last_report = now;
        std::vector<std::pair<u32, std::string>> counts;
        const auto add = [&](const std::array<u32, 256>& by_opcode, std::string_view queue) {
            for (u32 op = 0; op < by_opcode.size(); ++op) {
                if (by_opcode[op] != 0) {
                    const auto name = magic_enum::enum_name(static_cast<PM4ItOpcode>(op));
                    counts.emplace_back(by_opcode[op],
                                        fmt::format("{} {}", queue,
                                                    name.empty() ? fmt::format("{:#x}", op)
                                                                 : std::string{name}));
                }
            }
        };
        add(graphics, "gfx");
        add(compute, "asc");
        if (commands != 0) {
            counts.emplace_back(commands, "commands from other threads");
        }
        if (submit_done != 0) {
            counts.emplace_back(submit_done, "submissions done");
        }
        {
            std::vector<std::pair<u32, std::string>> between;
            for (u32 op = 0; op < between_draws.size(); ++op) {
                if (between_draws[op] != 0) {
                    const auto name = magic_enum::enum_name(static_cast<PM4ItOpcode>(op));
                    between.emplace_back(between_draws[op], name.empty()
                                                                ? fmt::format("{:#x}", op)
                                                                : std::string{name});
                }
            }
            std::ranges::sort(between, std::greater{}, &std::pair<u32, std::string>::first);
            std::string listed;
            for (size_t i = 0; i < std::min<size_t>(between.size(), 10); ++i) {
                listed += fmt::format("{}{} x{}", i == 0 ? "" : ", ", between[i].second,
                                      between[i].first);
            }
            LOG_INFO(Render, "Graphics packets other than draws and registers over 10 s: {}",
                     listed);
        }
        std::ranges::sort(counts, std::greater{}, &std::pair<u32, std::string>::first);
        std::string text;
        for (size_t i = 0; i < std::min<size_t>(counts.size(), 10); ++i) {
            text += fmt::format("{}{} x{}", i == 0 ? "" : ", ", counts[i].second, counts[i].first);
        }
        if (!text.empty()) {
            LOG_INFO(Render, "Draw pipe waits over 10 s, by what came next: {}", text);
        }
        if (rasterizer) {
            if (const auto traffic = rasterizer->DrawPipeTraffic(); !traffic.empty()) {
                LOG_INFO(Render, "Draw pipe: {}", traffic);
            }
        }
        if (commands_in_order != 0) {
            LOG_INFO(Render,
                     "Commands from other threads over 10 s: {} handed to the draw recording "
                     "thread in order, not waited for",
                     commands_in_order);
        }
        if (label_waits != 0 || memory_waits != 0) {
            LOG_INFO(Render,
                     "Wait-for-memory commands over 10 s: {} on labels the draw recording thread "
                     "had yet to write ({:.1f} ms), {} on memory the game writes ({:.1f} ms)",
                     label_waits, static_cast<double>(label_wait_ns) / 1e6, memory_waits,
                     static_cast<double>(memory_wait_ns) / 1e6);
        }
        static constexpr std::array<std::string_view, 8> kind_names{
            "end of pipe", "release mem", "eos fence", "eos gds", "write data", "dma data",
            "?",           "?"};
        std::string by_kind;
        for (u32 kind = 0; kind < label_waits_by_kind.size(); ++kind) {
            for (u32 known = 0; known < 2; ++known) {
                if (const u32 n = label_waits_by_kind[kind][known]) {
                    by_kind += fmt::format(
                        "{}{} {} x{} ({:.1f} ms)", by_kind.empty() ? "" : ", ", kind_names[kind],
                        known ? "known value" : "value unknown", n,
                        static_cast<double>(label_wait_ns_by_kind[kind][known]) / 1e6);
                }
            }
        }
        if (!by_kind.empty()) {
            LOG_INFO(Render, "Label waits over 10 s, by what writes the label: {}", by_kind);
        }

        *this = {};
        last_report = now;
    }
};
DrainStats drain_stats;

} // Anonymous namespace

#define YIELD(name)                                                                                \
    FIBER_EXIT;                                                                                    \
    co_yield {};                                                                                   \
    FIBER_ENTER(name);

#define YIELD_CE() YIELD(ccb_task_name)
// Frames in flight (Liverpool::WaitFramesRetired): how often the graphics queue gave way
// waiting on a condition.
static std::atomic<u64> g_gfx_yields{0};
static std::atomic<bool> g_gfx_vo_wait{false}; ///< asleep in a video out label wait

#define YIELD_GFX()                                                                                \
    g_gfx_yields.fetch_add(1, std::memory_order_relaxed);                                          \
    YIELD(dcb_task_name)
#define YIELD_ASC(id) YIELD(acb_task_name[id])

#define RESUME(task, name)                                                                         \
    FIBER_EXIT;                                                                                    \
    task.handle.resume();                                                                          \
    FIBER_ENTER(name);

#define RESUME_CE(task) RESUME(task, ccb_task_name)
#define RESUME_GFX(task) RESUME(task, dcb_task_name)
#define RESUME_ASC(task, id) RESUME(task, acb_task_name[id])

std::array<u8, 48_KB> Liverpool::ConstantEngine::constants_heap;

static std::span<const u32> NextPacket(std::span<const u32> span, size_t offset) {
    if (offset > span.size()) {
        LOG_ERROR(
            Lib_GnmDriver,
            ": packet length exceeds remaining submission size. Packet dword count={}, remaining "
            "submission dwords={}",
            offset, span.size());
        // Return empty subspan so check for next packet bails out
        return {};
    }

    return span.subspan(offset);
}

Liverpool::Liverpool() : guest_markers_enabled{EmulatorSettings.IsVkGuestMarkersEnabled()} {
    num_counter_pairs = Libraries::Kernel::sceKernelIsNeoMode() ? 16 : 8;
    process_thread = std::jthread{std::bind_front(&Liverpool::Process, this)};
}

Liverpool::~Liverpool() {
    process_thread.request_stop();
    process_thread.join();
}


void Liverpool::ProcessCommands(bool top_level) {
    // Process incoming commands with high priority
    while (num_commands) {
        Common::UniqueFunction<void> callback{};
        {
            std::scoped_lock lk{submit_mutex};
            if (!command_queue.empty()) {
                callback = std::move(command_queue.front());
                command_queue.pop();
            } else {
                callback = std::move(ordered_command_queue.front());
                ordered_command_queue.pop();
            }
            --num_commands;
        }

        // Commands from other threads (flips, copies back) work on the caches and the scheduler.
        // They run on the draw recording thread, in order after every draw handed over before,
        // where draining this thread for them put them too: this thread goes on with the
        // game's packets instead of waiting (~1 a frame, ~1.2 ms each, the draw thread then
        // idle for want of packets, 11-09). INFAMOUS_COMMANDS_IN_ORDER=0: drained as before.
        if (rasterizer && CommandsInOrder()) {
            auto* heap = new Common::UniqueFunction<void>(std::move(callback));
            const bool handed = rasterizer->RunInOrder(
                [](Render::Vk::Rasterizer&, const u8* data, u32) {
                    Common::UniqueFunction<void>* command;
                    std::memcpy(&command, data, sizeof(command));
                    (*command)();
                    delete command;
                },
                &heap, static_cast<u32>(sizeof(heap)));
            drain_stats.commands_in_order += handed ? 1 : 0;
            continue;
        }
        // Drained right before each: a command sent between a check up front and the loop ran
        // while the draw recording thread was recording, and its flush handed that thread a
        // command buffer of null.
        if (rasterizer && rasterizer->DrainDrawPipe()) {
            ++drain_stats.commands;
        }
        callback();
    }
}

void Liverpool::NotePendingWrite(VAddr addr, u32 value, bool known, PendingKind kind) {
    Core::GameWaits::TraceDecoded(addr);
    if (known) {
        Core::GameWaits::EarlyParticleLabel(addr, value);
    }
    std::erase_if(pending_writes, [&](const PendingWrite& write) {
        return write.addr == addr || rasterizer->DrawPipeReached(write.position);
    });
    pending_writes.push_back({addr, value, known, kind, rasterizer->DrawPipeHead()});
}

void Liverpool::NotePendingFence(VAddr addr, DataSelect data_sel, u64 data, PendingKind kind) {
    switch (data_sel) {
    case DataSelect::None:
        break;
    case DataSelect::Data32Low:
        NotePendingWrite(addr, static_cast<u32>(data), true, kind);
        break;
    case DataSelect::Data64:
        NotePendingWrite(addr, static_cast<u32>(data), true, kind);
        NotePendingWrite(addr + sizeof(u32), static_cast<u32>(data >> 32), true, kind);
        break;
    default:
        // Clocks and GDS contents: only the draw recording thread learns them.
        NotePendingWrite(addr, 0, false, kind);
        NotePendingWrite(addr + sizeof(u32), 0, false, kind);
        break;
    }
}

void Liverpool::NotePendingWriteData(const PM4CmdWriteData& write_data) {
    // Labels are a dword or two; longer writes are data no one waits on.
    const u32 num_dwords = std::min(write_data.header.count.Value() - 2, 4u);
    const VAddr addr = write_data.addr64;
    for (u32 i = 0; i < num_dwords; ++i) {
        NotePendingWrite(addr + i * sizeof(u32), write_data.data[i]);
    }
}

void Liverpool::NotePendingDma(const PM4DmaData& dma_data) {
    if (dma_data.dst_sel != DmaDataDst::Memory && dma_data.dst_sel != DmaDataDst::MemoryUsingL2) {
        return;
    }
    const auto addr = dma_data.DstAddress<VAddr>();
    const u32 num_dwords = std::min(dma_data.NumBytes() / u32{sizeof(u32)}, 2u);
    // A fill with a value in the packet writes that value to every dword: known up front, so a
    // wait on it is met without waiting for the draw recording thread to get there.
    const bool immediate = dma_data.src_sel == DmaDataSrc::Data;
    for (u32 i = 0; i < num_dwords; ++i) {
        NotePendingWrite(addr + i * sizeof(u32), immediate ? dma_data.data : 0, immediate,
                         PendingKind::Dma);
    }
}

bool Liverpool::TestWait(const PM4CmdWaitRegMem& wait) {
    if (wait.mem_space.Value() == PM4CmdWaitRegMem::MemSpace::Memory) {
        const auto addr = wait.Address<VAddr>();
        const auto it = std::ranges::find(pending_writes, addr, &PendingWrite::addr);
        if (it != pending_writes.end()) {
            if (!rasterizer->DrawPipeReached(it->position)) {
                // Memory still holds what was there before: it is about to change.
                return it->known && wait.TestValue(it->value);
            }
            pending_writes.erase(it);
        }
    }
    return wait.Test(regs.reg_array);
}

void Liverpool::Process(std::stop_token stoken) {
    Common::SetCurrentThreadName("InfamousSecondSon:GpuCommandProcessor");
    // Kept on the performance cores: the frame rate in heavy scenes is this thread's.
    Common::SetCurrentThreadPriority(Common::ThreadPriority::High);
    // Lowering the throttling isn't a promise: on a CPU with performance and efficiency cores
    // Windows may still run it on an efficiency core, a third slower. INFAMOUS_PIN_GPU_THREAD=0
    // leaves it to Windows.
    const char* pin_env = std::getenv("INFAMOUS_PIN_GPU_THREAD");
    const bool pinned =
        !(pin_env && pin_env[0] == '0') && Common::PinCurrentThreadToPerformanceCores();
    LOG_INFO(Render, "GPU command thread {}", pinned ? "kept on the performance cores"
                                                     : "left to Windows to place");
    Common::PreferOwnPhysicalCore(1);
    u64 core_checks = 0, fast_core_checks = 0;
    auto core_report = std::chrono::steady_clock::now();
    // This thread limits the frame rate in heavy scenes, so log where its time goes.
    Common::Perf::SampleCurrentThread("gpu");
    SCOPE_EXIT {
        Common::Perf::StopSamplingCurrentThread();
    };
    gpu_id = std::this_thread::get_id();
    Render::Vk::SetCheckpointThread(Render::Vk::CheckpointThread::GpuCommand);

    while (!stoken.stop_requested()) {
        {
            std::unique_lock lk{submit_mutex};
            Common::CondvarWait(submit_cv, lk, stoken,
                                [this] { return num_commands || num_submits || submit_done; });
        }
        if (stoken.stop_requested()) {
            break;
        }

        Common::Perf::ScopedStall busy{Common::Perf::Stall::GpuThread};
        Render::StartCapture();

        curr_qid = -1;

        while (num_submits || num_commands) {
            busy.Checkpoint(std::chrono::milliseconds{1});
            ++core_checks;
            fast_core_checks += Common::OnPerformanceCore() ? 1 : 0;
            if (const auto now = std::chrono::steady_clock::now();
                now - core_report >= std::chrono::seconds{10}) {
                core_report = now;
                LOG_INFO(Render, "GPU command thread was on a performance core {:.0f}% of the time",
                         100.0 * static_cast<double>(fast_core_checks) /
                             static_cast<double>(std::max<u64>(core_checks, 1)));
                core_checks = fast_core_checks = 0;
            }
            ProcessCommands(true);

            curr_qid = (curr_qid + 1) % num_mapped_queues;

            auto& queue = mapped_queues[curr_qid];

            Task::Handle task{};
            {
                std::scoped_lock lock{queue.m_access};
                if (queue.submits.empty()) {
                    continue;
                }
                task = queue.submits.front();
            }
            task.resume();

            if (task.done()) {
                task.destroy();
                // The guest hears of submissions being done only when none is left
                // (WaitGpuIdle, IsGpuIdle), and takes that for leave to reuse the memory their
                // draws read, so they are made before. Fences and labels drain on their own.
                // With frames in flight, frames retire in order on the draw recording thread
                // (RetireDecodedFrames) and the guest waits for those, not for idle: no drain.
                if (rasterizer && num_submits == 1 && FramesInFlight() == 0 &&
                    rasterizer->DrainDrawPipe()) {
                    ++drain_stats.submit_done;
                }
                drain_stats.Report(rasterizer);

                {
                    std::scoped_lock lock{queue.m_access};
                    queue.submits.pop();
                }
                if (curr_qid == GfxQueueId) {
                    gfx_submits_done.fetch_add(1, std::memory_order_release);
                    RetireDecodedFrames();
                }

                --num_submits;
                std::scoped_lock lock2{submit_mutex};
                submit_cv.notify_all();
            }
        }

        // Every draw handed over is made before the guest hears the GPU is idle. Its labels and
        // fences are written in order on the draw recording thread.
        // With frames in flight the guest's next frame waits for an earlier one retired in order
        // (WaitFramesRetired), not for this: this thread takes the next submission at once while
        // the draw recording thread still makes this one. Drained here, the two threads took
        // turns every frame (GPU command thread 47% waiting, draw thread 29% idle, 11-09).
        const bool overlap = rasterizer && FramesInFlight() > 0;
        if (rasterizer && !overlap) {
            rasterizer->DrainDrawPipe();
        }
        if (submit_done) {
            Render::EndCapture();
            if (rasterizer) {
                const u8 none = 0;
                rasterizer->RunInOrder(
                    [](Render::Vk::Rasterizer& r, const u8*, u32) {
                        r.OnSubmit();
                        r.Flush();
                    },
                    &none, 1);
            }
            submit_done = false;
        }
        // A frame whose last graphics submission was decoded before its sceGnmSubmitDone. After
        // submit_done is cleared: a SubmitDone that set it before queued its frame end already,
        // a later one wakes this thread again.
        RetireDecodedFrames();

        if (overlap) {
            // Idle once the draw recording thread has made everything handed to it.
            const u8 none = 0;
            rasterizer->RunInOrder(
                [](Render::Vk::Rasterizer&, const u8*, u32) {
                    Platform::IrqC::Instance()->Signal(Platform::InterruptId::GpuIdle);
                },
                &none, 1);
        } else {
            Platform::IrqC::Instance()->Signal(Platform::InterruptId::GpuIdle);
        }
    }
}

u32 Liverpool::FramesInFlight() noexcept {
    static const u32 frames = [] {
        const char* env = std::getenv("INFAMOUS_FRAMES_IN_FLIGHT");
        if (!env || EmulatorSettings.IsCopyGpuBuffers()) {
            return 0u;
        }
        const u32 n = std::min<u32>(static_cast<u32>(std::strtoul(env, nullptr, 10)), 2u);
        LOG_INFO(Render, "Frames in flight: {}", n);
        return n;
    }();
    return frames;
}

void Liverpool::RetireDecodedFrames() {
    if (FramesInFlight() == 0) {
        return;
    }
    const u64 decoded = gfx_submits_done.load(std::memory_order_acquire);
    std::unique_lock lk{frame_ends_mutex};
    while (!frame_ends.empty() && frame_ends.front() <= decoded) {
        frame_ends.pop_front();
        struct Retire {
            Liverpool* liverpool;
            u64 frame;
        } retire{this, ++frames_decoded};
        lk.unlock();
        // The frame's draws, fences and labels may still be with the draw recording thread:
        // retired after them, in order.
        if (rasterizer) {
            rasterizer->RunInOrder(
                [](Render::Vk::Rasterizer&, const u8* data, u32) {
                    Retire r;
                    std::memcpy(&r, data, sizeof(r));
                    r.liverpool->MarkFrameRetired(r.frame);
                },
                &retire, sizeof(retire));
        } else {
            MarkFrameRetired(retire.frame);
        }
        lk.lock();
    }
}

void Liverpool::MarkFrameRetired(u64 frame) {
    {
        std::scoped_lock lk{retired_mutex};
        frames_retired.store(frame, std::memory_order_release);
    }
    retired_cv.notify_all();
}

void Liverpool::WaitFramesRetired(u64 count) {
    if (FramesRetired() >= count) {
        return;
    }
    using Clock = std::chrono::steady_clock;
    std::unique_lock lk{retired_mutex};
    // The guest goes on regardless when the graphics queue has decoded nothing for 50 ms while
    // it waits on a condition (yields): that may be memory the guest writes after this
    // submission, which a wait here would never let it write. A queue busy without yielding (a
    // pipeline compile inside a draw) is waited for up to 0.5 s.
    const auto start = Clock::now();
    u64 last_yields = g_gfx_yields.load(std::memory_order_relaxed);
    u64 stuck_decoded = gfx_submits_done.load(std::memory_order_acquire);
    auto stuck_since = start;
    u64 progress_decoded = stuck_decoded;
    auto progress_since = start;
    while (!retired_cv.wait_for(lk, std::chrono::milliseconds{5},
                                [&] { return FramesRetired() >= count; })) {
        const auto now = Clock::now();
        const u64 decoded = gfx_submits_done.load(std::memory_order_acquire);
        const u64 yields = g_gfx_yields.load(std::memory_order_relaxed);
        const bool waiting =
            g_gfx_vo_wait.load(std::memory_order_acquire) || yields != last_yields;
        last_yields = yields;
        if (decoded != progress_decoded) {
            progress_decoded = decoded;
            progress_since = now;
        }
        if (!waiting || decoded != stuck_decoded) {
            stuck_decoded = decoded;
            stuck_since = now;
        }
        const bool stuck = now - stuck_since >= std::chrono::milliseconds{50};
        if (stuck || now - progress_since >= std::chrono::milliseconds{500}) {
            static std::atomic<u64> releases{0};
            if (const u64 n = ++releases; n <= 20 || n % 1000 == 0) {
                LOG_WARNING(Render,
                            "Frame wait: guest let go after {:.0f} ms (frame {} wanted, {} "
                            "retired), the graphics queue {} ({} so far)",
                            std::chrono::duration<double, std::milli>(now - start).count(), count,
                            FramesRetired(), stuck ? "waiting on a condition" : "not progressing",
                            n);
            }
            return;
        }
    }
}

namespace {

/// DmaData to this address is skipped by its handler (thousands a frame), so it need not wait for
/// the draw recording thread.
bool SkippedDmaData(const PM4Header* header) {
    return reinterpret_cast<const PM4DmaData*>(header)->dst_addr_lo == 0x3022C;
}

/// Packets the GPU command thread handles while the draw recording thread may still be making
/// earlier draws: register writes, the draws and dispatches it hands over, and packets that
/// touch neither the caches nor the scheduler. Every other packet first waits for the draw
/// recording thread to run dry. Adapted from bbport's PipelinedOpcode.
bool PipelinedOpcode(PM4ItOpcode opcode, const PM4Header* header, bool guest_markers) {
    switch (opcode) {
    case PM4ItOpcode::Nop: {
        // Flips and guest markers go to the presenter and the scheduler.
        const auto* nop = reinterpret_cast<const PM4CmdNop*>(header);
        if (nop->header.count.Value() == 0) {
            return true;
        }
        const auto payload = nop->data_block[0];
        if (payload == PM4CmdNop::PayloadType::PatchedFlip) {
            // Signalled in order on the draw recording thread (CommandsInOrder).
            return CommandsInOrder();
        }
        return !guest_markers;
    }
    case PM4ItOpcode::DmaData:       // In order on the draw recording thread (RunInOrder).
    case PM4ItOpcode::EventWriteEos:
    case PM4ItOpcode::EventWriteEop:
    case PM4ItOpcode::WriteData:
    case PM4ItOpcode::WaitRegMem:    // Waits for the draw recording thread only while unmet.
    case PM4ItOpcode::ContextControl:
    case PM4ItOpcode::ClearState:
    case PM4ItOpcode::SetConfigReg:
    case PM4ItOpcode::SetContextReg:
    case PM4ItOpcode::SetShReg:
    case PM4ItOpcode::SetUconfigReg:
    case PM4ItOpcode::IndexType:
    case PM4ItOpcode::NumInstances:
    case PM4ItOpcode::IndexBase:
    case PM4ItOpcode::IndexBufferSize:
    case PM4ItOpcode::SetBase:
    case PM4ItOpcode::DrawIndex2:
    case PM4ItOpcode::DrawIndexOffset2:
    case PM4ItOpcode::DrawIndexAuto:
    case PM4ItOpcode::DrawIndirect: // Arguments read by the GPU, handed over like the others.
    case PM4ItOpcode::DrawIndirectMulti:
    case PM4ItOpcode::DrawIndexIndirect:
    case PM4ItOpcode::DrawIndexIndirectMulti:
    case PM4ItOpcode::DrawIndexIndirectCountMulti:
    case PM4ItOpcode::DispatchDirect:
    case PM4ItOpcode::IndirectBuffer:
    case PM4ItOpcode::AcquireMem:
    case PM4ItOpcode::PfpSyncMe:
    case PM4ItOpcode::IncrementDeCounter:
    case PM4ItOpcode::WaitOnCeCounter:
    case PM4ItOpcode::EventWrite: // Occlusion results and stream out flags only.
        return true;
    default:
        return false;
    }
}

/// Packets that neither wait, flush caches nor write memory, so dispatches with only these
/// between them could run at the same time on the console (Liverpool::GuestSyncEpoch).
bool UnorderedOpcode(PM4ItOpcode opcode) {
    switch (opcode) {
    case PM4ItOpcode::Nop:
    case PM4ItOpcode::SetShReg:
    case PM4ItOpcode::SetContextReg:
    case PM4ItOpcode::SetConfigReg:
    case PM4ItOpcode::SetUconfigReg:
    case PM4ItOpcode::SetQueueReg:
    case PM4ItOpcode::SetBase:
    case PM4ItOpcode::DispatchDirect:
    case PM4ItOpcode::DispatchIndirect:
    case PM4ItOpcode::IndirectBuffer:
        return true;
    default:
        return false;
    }
}

/// Draws neither wait nor flush caches: only other packets can make what a draw wrote visible
/// to the texture reads of the next (Liverpool::GuestFlushEpoch).
bool DrawOpcode(PM4ItOpcode opcode) {
    switch (opcode) {
    case PM4ItOpcode::DrawIndex2:
    case PM4ItOpcode::DrawIndexOffset2:
    case PM4ItOpcode::DrawIndexAuto:
    case PM4ItOpcode::DrawIndirect:
    case PM4ItOpcode::DrawIndirectMulti:
    case PM4ItOpcode::DrawIndexIndirect:
    case PM4ItOpcode::DrawIndexIndirectMulti:
    case PM4ItOpcode::DrawIndexIndirectCountMulti:
        return true;
    default:
        return false;
    }
}

/// Packets that can flush the colour caches, which makes what a draw wrote visible to the
/// texture reads of the next (Liverpool::GuestFlushEpoch).
bool CacheOpcode(PM4ItOpcode opcode) {
    switch (opcode) {
    case PM4ItOpcode::SurfaceSync:
    case PM4ItOpcode::AcquireMem:
    case PM4ItOpcode::EventWrite:
    case PM4ItOpcode::EventWriteEop:
    case PM4ItOpcode::EventWriteEos:
    case PM4ItOpcode::ReleaseMem:
        return true;
    default:
        return false;
    }
}

// Fences, labels and DMA run in order with the draws and dispatches before them
// (Rasterizer::RunInOrder): on the draw recording thread when the draw pipeline is in use, so
// the guest sees a fence only once the work before it was recorded, as it did when the GPU
// command thread waited for that thread first.

u32 PacketBytes(const PM4Header* header) {
    return (header->type3.NumWords() + 1) * sizeof(u32);
}

void WriteFence(Render::Vk::Rasterizer& rasterizer, void* address, u64 data, u32 num_bytes) {
    auto* memory = Core::Memory::Instance();
    ASSERT(memory->TryWriteBacking(address, &data, num_bytes));
    rasterizer.OnBackingWritten(reinterpret_cast<VAddr>(address), num_bytes);
    Core::GameWaits::TraceWritten(reinterpret_cast<VAddr>(address));
    Core::GameWaits::NotifyLabelWritten();
}

void RunEventWriteEos(Render::Vk::Rasterizer& rasterizer, const u8* data, u32) {
    const auto* event_eos = reinterpret_cast<const PM4CmdEventWriteEos*>(data);
    rasterizer.OnFence();
    event_eos->SignalFence([&](void* address, u64 value, u32 num_bytes) {
        WriteFence(rasterizer, address, value, num_bytes);
    });
    if (event_eos->command == PM4CmdEventWriteEos::Command::GdsStore) {
        ASSERT(event_eos->size == 1);
        rasterizer.Finish();
        const u32 value = rasterizer.ReadDataFromGds(event_eos->gds_index);
        *event_eos->Address() = value;
        Core::GameWaits::NotifyLabelWritten();
    }
}

/// ZPASS_DONE: data = the dump's address, extra = render backend count.
void RunOcclusionEvent(Render::Vk::Rasterizer& rasterizer, const u8* data, u32 pairs) {
    VAddr address;
    std::memcpy(&address, data, sizeof(address));
    rasterizer.OcclusionEvent(address, pairs);
}

void RunEventWriteEop(Render::Vk::Rasterizer& rasterizer, const u8* data, u32) {
    const auto* event_eop = reinterpret_cast<const PM4CmdEventWriteEop*>(data);
    rasterizer.OnFence();
    event_eop->SignalFence(
        [&](void* address, u64 value, u32 num_bytes) {
            WriteFence(rasterizer, address, value, num_bytes);
        },
        [] { Platform::IrqC::Instance()->Signal(Platform::InterruptId::GfxEop); });
}

/// `extra` is the compute pipe whose interrupt to raise.
void RunReleaseMem(Render::Vk::Rasterizer& rasterizer, const u8* data, u32 pipe_id) {
    const auto* release_mem = reinterpret_cast<const PM4CmdReleaseMem*>(data);
    rasterizer.OnFence();
    release_mem->SignalFence(
        [pipe_id] {
            Platform::IrqC::Instance()->Signal(static_cast<Platform::InterruptId>(pipe_id));
        },
        [&](VAddr dst, u16 gds_index, u16 num_dwords) {
            rasterizer.CopyBuffer(dst, gds_index, num_dwords * sizeof(u32), false, true);
        });
    Core::GameWaits::TraceWritten(release_mem->Address<VAddr>());
}

void RunWriteData(Render::Vk::Rasterizer& rasterizer, const u8* data, u32) {
    Render::BumpStreamWriteEpoch();
    const auto* header = reinterpret_cast<const PM4Header*>(data);
    const auto* write_data = reinterpret_cast<const PM4CmdWriteData*>(data);
    rasterizer.OnFence();
    std::memcpy(write_data->Address<void*>(), write_data->data,
                (header->type3.count.Value() - 2) * sizeof(u32));
    Core::GameWaits::TraceWritten(reinterpret_cast<VAddr>(write_data->Address<void*>()));
}

void RunDmaData(Render::Vk::Rasterizer& rasterizer, const u8* data, u32) {
    Render::BumpStreamWriteEpoch();
    const auto* dma_data = reinterpret_cast<const PM4DmaData*>(data);
    if (dma_data->src_sel == DmaDataSrc::Data && dma_data->dst_sel == DmaDataDst::Gds) {
        rasterizer.FillBuffer(dma_data->dst_addr_lo, dma_data->NumBytes(), dma_data->data, true);
    } else if ((dma_data->src_sel == DmaDataSrc::Memory ||
                dma_data->src_sel == DmaDataSrc::MemoryUsingL2) &&
               dma_data->dst_sel == DmaDataDst::Gds) {
        rasterizer.CopyBuffer(dma_data->dst_addr_lo, dma_data->SrcAddress<VAddr>(),
                              dma_data->NumBytes(), true, false);
    } else if (dma_data->src_sel == DmaDataSrc::Data &&
               (dma_data->dst_sel == DmaDataDst::Memory ||
                dma_data->dst_sel == DmaDataDst::MemoryUsingL2)) {
        rasterizer.FillBuffer(dma_data->DstAddress<VAddr>(), dma_data->NumBytes(), dma_data->data,
                              false);
    } else if (dma_data->src_sel == DmaDataSrc::Gds &&
               (dma_data->dst_sel == DmaDataDst::Memory ||
                dma_data->dst_sel == DmaDataDst::MemoryUsingL2)) {
        rasterizer.CopyBuffer(dma_data->DstAddress<VAddr>(), dma_data->src_addr_lo,
                              dma_data->NumBytes(), false, true);
    } else if ((dma_data->src_sel == DmaDataSrc::Memory ||
                dma_data->src_sel == DmaDataSrc::MemoryUsingL2) &&
               (dma_data->dst_sel == DmaDataDst::Memory ||
                dma_data->dst_sel == DmaDataDst::MemoryUsingL2)) {
        rasterizer.CopyBuffer(dma_data->DstAddress<VAddr>(), dma_data->SrcAddress<VAddr>(),
                              dma_data->NumBytes(), false, false);
    } else {
        UNREACHABLE_MSG("WriteData src_sel = {}, dst_sel = {}", u32(dma_data->src_sel),
                        u32(dma_data->dst_sel));
    }
}

} // Anonymous namespace

Liverpool::Task Liverpool::ProcessCeUpdate(std::span<const u32> ccb) {
    FIBER_ENTER(ccb_task_name);

    while (!ccb.empty()) {
        // Resumed from within a packet of the draw command buffer.
        ProcessCommands(false);

        const auto* header = reinterpret_cast<const PM4Header*>(ccb.data());
        const u32 type = header->type;
        if (type != 3) {
            // No other types of packets were spotted so far
            UNREACHABLE_MSG("Invalid PM4 type {}", type);
        }

        const PM4ItOpcode opcode = header->type3.opcode;
        const auto* it_body = reinterpret_cast<const u32*>(header) + 1;
        switch (opcode) {
        case PM4ItOpcode::Nop: {
            // const auto* nop = reinterpret_cast<const PM4CmdNop*>(header);
            break;
        }
        case PM4ItOpcode::WriteConstRam: {
            const auto* write_const = reinterpret_cast<const PM4WriteConstRam*>(header);
            memcpy(cblock.constants_heap.data() + write_const->Offset(), &write_const->data,
                   write_const->Size());
            break;
        }
        case PM4ItOpcode::DumpConstRam: {
            // Earlier draws on the draw recording thread may still read the memory written.
            if (rasterizer) {
                rasterizer->DrainDrawPipe();
            }
            const auto* dump_const = reinterpret_cast<const PM4DumpConstRam*>(header);
            memcpy(dump_const->Address<void*>(),
                   cblock.constants_heap.data() + dump_const->Offset(), dump_const->Size());
            break;
        }
        case PM4ItOpcode::IncrementCeCounter: {
            ++cblock.ce_count;
            break;
        }
        case PM4ItOpcode::WaitOnDeCounterDiff: {
            const auto diff = it_body[0];
            while ((cblock.de_count - cblock.ce_count) >= diff) {
                YIELD_CE();
            }
            break;
        }
        case PM4ItOpcode::IndirectBufferConst: {
            const auto* indirect_buffer = reinterpret_cast<const PM4CmdIndirectBuffer*>(header);
            auto task =
                ProcessCeUpdate({indirect_buffer->Address<const u32>(), indirect_buffer->ib_size});
            RESUME_CE(task);

            while (!task.handle.done()) {
                YIELD_CE();
                RESUME_CE(task);
            }
            break;
        }
        default:
            const u32 count = header->type3.NumWords();
            UNREACHABLE_MSG("Unknown PM4 type 3 opcode {:#x} with count {}",
                            static_cast<u32>(opcode), count);
        }
        ccb = NextPacket(ccb, header->type3.NumWords() + 1);
    }

    FIBER_EXIT;
}

void Liverpool::PrefetchCompute(std::span<const u32> cb, const ComputeProgram& start_state) {
    if (!rasterizer || !rasterizer->WantsComputePrefetch()) {
        return;
    }
    const auto start_time = std::chrono::steady_clock::now();
    ComputeProgram state = start_state;
    // Dispatches mostly come in runs with the same shader and user data; told once per run.
    u64 told_address = 0;
    decltype(state.user_data) told_user_data{};
    while (!cb.empty()) {
        const auto* header = reinterpret_cast<const PM4Header*>(cb.data());
        if (header->type == 2) {
            cb = cb.subspan(1);
            continue;
        }
        if (header->type != 3) {
            break;
        }
        const u32 words = header->type3.NumWords() + 1;
        if (words > cb.size()) {
            break;
        }
        switch (header->type3.opcode) {
        case PM4ItOpcode::SetShReg: {
            const auto* set_data = reinterpret_cast<const PM4CmdSetData*>(header);
            const u32 count = header->type3.NumWords() - 1;
            if (set_data->reg_offset >= 0x200 &&
                set_data->reg_offset + count <= 0x200 + sizeof(ComputeProgram) / sizeof(u32)) {
                std::memcpy(reinterpret_cast<u32*>(&state) + (set_data->reg_offset - 0x200),
                            header + 2, count * sizeof(u32));
            }
            break;
        }
        case PM4ItOpcode::DispatchDirect:
        case PM4ItOpcode::DispatchIndirect:
            if (state.address != told_address || state.user_data != told_user_data) {
                told_address = state.address;
                told_user_data = state.user_data;
                rasterizer->PrefetchCompute(state);
            }
            break;
        default:
            break;
        }
        cb = cb.subspan(words);
    }
    const auto now = std::chrono::steady_clock::now();
    prefetch_scan_ns +=
        std::chrono::duration_cast<std::chrono::nanoseconds>(now - start_time).count();
    ++prefetch_scans;
    if (now - prefetch_log_time >= std::chrono::seconds{10}) {
        if (prefetch_log_time != std::chrono::steady_clock::time_point{}) {
            LOG_INFO(Render, "Shader prefetch: {} command buffers scanned in {:.1f} ms over 10 s",
                     prefetch_scans, prefetch_scan_ns / 1e6);
        }
        prefetch_log_time = now;
        prefetch_scan_ns = 0;
        prefetch_scans = 0;
    }
}

void Liverpool::ApplyShRegs(u32 reg_offset, const u32* values, u32 n) {
    const auto set_size = n * sizeof(u32);
    if (reg_offset >= 0x200 && reg_offset <= (0x200 + sizeof(ComputeProgram) / 4)) {
        ASSERT(set_size <= sizeof(ComputeProgram));
        auto* addr = reinterpret_cast<u32*>(&mapped_queues[GfxQueueId].cs_state) +
                     (reg_offset - 0x200);
        std::memcpy(addr, values, set_size);
    } else {
        std::memcpy(&regs.reg_array[Regs::ShRegWordOffset + reg_offset], values, set_size);
        pipe_dirty.Mark(Regs::ShRegWordOffset + reg_offset, n);
    }
}

void Liverpool::ApplyUconfigRegs(u32 reg_offset, const u32* values, u32 n) {
    u32* const dst = &regs.reg_array[Regs::UconfigRegWordOffset + reg_offset];
    const bool changed = std::memcmp(dst, values, n * sizeof(u32)) != 0;
    std::memcpy(dst, values, n * sizeof(u32));
    pipe_dirty.Mark(Regs::UconfigRegWordOffset + reg_offset, n, changed);
}

/// `header`: the SET_CONTEXT_REG packet, whose trailing NOP hints the render and depth target
/// setup reads; null for a native draw.
void Liverpool::ApplyContextRegs(u32 reg_offset, const u32* payload, u32 n,
                                 const PM4Header* header) {
    const auto reg_addr = Regs::ContextRegWordOffset + reg_offset;

    const bool changed = std::memcmp(&regs.reg_array[reg_addr], payload,
                                     (n) * sizeof(u32)) != 0;
    // Write masks changing with the same targets written to (~40 a frame): a run
    // of draws goes on with another pipeline. INFAMOUS_MASK_KEEP_RUN=0 off.
    static const bool mask_keep_run = [] {
        const char* env = std::getenv("INFAMOUS_MASK_KEEP_RUN");
        return !(env && env[0] == '0');
    }();
    const bool keeps_targets =
        mask_keep_run && reg_addr >> 1 == RegDirty::TargetMaskWord >> 1 &&
        RegDirty::KeepsTargets(reg_addr, n,
                               regs.reg_array[RegDirty::TargetMaskWord], payload);
    std::memcpy(&regs.reg_array[reg_addr], payload, (n) * sizeof(u32));
    // VGT_INDX_OFFSET (the base vertex) set alone is per draw: nothing worked out
    // from the state serial reads it (GetDrawOffsets reads it for each draw), and
    // objects drawn one after another mostly differ by it alone.
    static constexpr u32 IndexOffsetWord =
        static_cast<u32>(offsetof(Regs, index_offset) / sizeof(u32));
    if (n == 1 && reg_addr == IndexOffsetWord) {
        pipe_dirty.MarkBlocks(reg_addr, 1);
    } else if (keeps_targets) {
        pipe_dirty.MarkPipelineOnly(reg_addr, n, changed);
    } else {
        pipe_dirty.Mark(reg_addr, n, changed);
    }

    // In the case of HW, render target memory has alignment as color block operates on
    // tiles. There is no information of actual resource extents stored in CB context
    // regs, so any deduction of it from slices/pitch will lead to a larger surface
    // created. The same applies to the depth targets. Fortunately, the guest always
    // sends a trailing NOP packet right after the context regs setup, so we can use the
    // heuristic below and extract the hint to determine actual resource dims.

    // Without the packet (a native draw) there are no hints to read; those registers stay in
    // the stream (core/native_draws.cpp).
    if (header == nullptr) {
        return;
    }
    switch (reg_addr) {
    case ContextRegs::CbColor0Base:
    case ContextRegs::CbColor1Base:
    case ContextRegs::CbColor2Base:
    case ContextRegs::CbColor3Base:
    case ContextRegs::CbColor4Base:
    case ContextRegs::CbColor5Base:
    case ContextRegs::CbColor6Base:
    case ContextRegs::CbColor7Base: {
        const auto col_buf_id = (reg_addr - ContextRegs::CbColor0Base) /
                                (ContextRegs::CbColor1Base - ContextRegs::CbColor0Base);
        ASSERT(col_buf_id < NUM_COLOR_BUFFERS);

        const auto nop_offset = header->type3.count;
        if (nop_offset == 0x0e || nop_offset == 0x0d || nop_offset == 0x0b) {
            ASSERT_MSG(payload[nop_offset] == 0xc0001000,
                       "NOP hint is missing in CB setup sequence");
            last_cb_extent[col_buf_id].raw = payload[nop_offset + 1];
        } else {
            last_cb_extent[col_buf_id].raw = 0;
        }
        break;
    }
    case ContextRegs::CbColor0Cmask:
    case ContextRegs::CbColor1Cmask:
    case ContextRegs::CbColor2Cmask:
    case ContextRegs::CbColor3Cmask:
    case ContextRegs::CbColor4Cmask:
    case ContextRegs::CbColor5Cmask:
    case ContextRegs::CbColor6Cmask:
    case ContextRegs::CbColor7Cmask: {
        const auto col_buf_id =
            (reg_addr - ContextRegs::CbColor0Cmask) /
            (ContextRegs::CbColor1Cmask - ContextRegs::CbColor0Cmask);
        ASSERT(col_buf_id < NUM_COLOR_BUFFERS);

        const auto nop_offset = header->type3.count;
        if (nop_offset == 0x04) {
            ASSERT_MSG(payload[nop_offset] == 0xc0001000,
                       "NOP hint is missing in CB setup sequence");
            last_cb_extent[col_buf_id].raw = payload[nop_offset + 1];
        }
        break;
    }
    case ContextRegs::DbZInfo: {
        if (header->type3.count == 8) {
            ASSERT_MSG(payload[20] == 0xc0001000,
                       "NOP hint is missing in DB setup sequence");
            last_db_extent.raw = payload[21];
        } else {
            last_db_extent.raw = 0;
        }
        break;
    }
    default:
        break;
    }
}

void Liverpool::ApplyIndexType(u32 raw) {
    if (regs.index_buffer_type.raw != raw) {
        regs.index_buffer_type.raw = raw;
        pipe_dirty.MarkField(regs, regs.index_buffer_type);
    } else {
        pipe_dirty.MarkDrawField(regs, regs.index_buffer_type);
    }
}

void Liverpool::ApplyNumInstances(u32 num_instances) {
    regs.num_instances.num_instances = num_instances;
    pipe_dirty.MarkDrawField(regs, regs.num_instances);
}

void Liverpool::ApplyIndexBase(u32 addr_lo, u32 addr_hi) {
    regs.index_base_address.base_addr_lo = addr_lo;
    regs.index_base_address.base_addr_hi = addr_hi;
    pipe_dirty.MarkDrawField(regs, regs.index_base_address);
}

void Liverpool::ApplyIndexBufferSize(u32 num_indices) {
    regs.num_indices = num_indices;
    pipe_dirty.MarkDrawField(regs, regs.num_indices);
}

void Liverpool::MakeNativeDraw(const u32* packets, const u32* marker, uintptr_t base_addr) {
    namespace ND = Core::NativeDraws;
    using Kind = ND::NativeDraw::Kind;
    // The call's packets come just before its marker, in the same buffer.
    if (!ND::InRing(reinterpret_cast<VAddr>(packets)) &&
        (packets >= marker || marker - packets > 0x3000)) {
        LOG_ERROR(Render, "Native draw: marker at {} names packets at {}, skipped",
                  fmt::ptr(marker), fmt::ptr(packets));
        return;
    }
    // The call's packets as written, the ones taken hidden as tagged NOPs, up to its draw.
    for (u32 walked = 0; walked < 0x3000;) {
        const u32 header = packets[0];
        if ((header >> 30) != 3) {
            LOG_ERROR(Render, "Native draw: not a type 3 packet at {}", fmt::ptr(packets));
            return;
        }
        const u32 length = ((header >> 16) & 0x3fff) + 2;
        const u32 opcode = (header >> 8) & 0xff;
        if (opcode == static_cast<u32>(PM4ItOpcode::Nop) && (header & ND::HiddenFlag) != 0) {
            const u32* const body = packets + 1;
            const u32 values = length - 2;
            switch ((header >> ND::HiddenKindShift) & 0xf) {
            case static_cast<u32>(Kind::Sh):
                ApplyShRegs(body[0] & 0xffff, body + 1, values);
                break;
            case static_cast<u32>(Kind::Context):
                ApplyContextRegs(body[0] & 0xffff, body + 1, values, nullptr);
                break;
            case static_cast<u32>(Kind::Uconfig):
                ApplyUconfigRegs(body[0] & 0xffff, body + 1, values);
                break;
            case static_cast<u32>(Kind::IndexType):
                ApplyIndexType(body[0]);
                break;
            case static_cast<u32>(Kind::NumInstances):
                ApplyNumInstances(body[0]);
                break;
            case static_cast<u32>(Kind::IndexBase):
                ApplyIndexBase(body[0], body[1]);
                break;
            case static_cast<u32>(Kind::IndexBufferSize):
                ApplyIndexBufferSize(body[0]);
                break;
            case ND::HiddenDmaSkip:
                break;
            case ND::HiddenDraw:
                ND::CountMade();
                ApplyDrawIndex2(*reinterpret_cast<const PM4CmdDrawIndex2*>(packets), base_addr);
                return;
            default:
                LOG_ERROR(Render, "Native draw: unknown hidden packet at {}", fmt::ptr(packets));
                return;
            }
        }
        packets += length;
        walked += length;
    }
    LOG_ERROR(Render, "Native draw: no draw found");
}

/// `draw` is the packet in the stream, or a native draw's copy of one.
void Liverpool::ApplyDrawIndex2(const PM4CmdDrawIndex2& draw, uintptr_t base_addr) {
    const auto* draw_index = &draw;
    const auto* header = reinterpret_cast<const PM4Header*>(&draw);
    regs.max_index_size = draw_index->max_size;
    regs.index_base_address.base_addr_lo = draw_index->index_base_lo;
    regs.index_base_address.base_addr_hi = draw_index->index_base_hi;
    regs.num_indices = draw_index->index_count;
    regs.draw_initiator = draw_index->draw_initiator;
    pipe_dirty.MarkDrawField(regs, regs.max_index_size);
    pipe_dirty.MarkDrawField(regs, regs.index_base_address);
    pipe_dirty.MarkDrawField(regs, regs.num_indices);
    pipe_dirty.MarkDrawField(regs, regs.draw_initiator);
    if (DebugState.DumpingCurrentReg()) {
        DebugState.PushRegsDump(base_addr, reinterpret_cast<uintptr_t>(header), regs);
    }
    if (Core::NativeDraws::Checking()) [[unlikely]] {
        Core::NativeDraws::OnDecodedDraw(
            reinterpret_cast<VAddr>(header), regs.index_base_address.Address(),
            regs.num_indices, regs.num_instances.NumInstances(),
            regs.vs_program.Address<VAddr>(), regs.ps_program.Address<VAddr>());
    }
    if (!rasterizer) {
        return;
    }
    const auto cmd_address = reinterpret_cast<const void*>(header);
    rasterizer->ScopeMarker("gfx:{}:DrawIndex2", fmt::make_format_args(cmd_address),
                            [&] { rasterizer->Draw(true); });
}

Liverpool::Task Liverpool::ProcessGraphics(std::span<const u32> dcb, std::span<const u32> ccb) {
    FIBER_ENTER(dcb_task_name);
    // The CPU may have written for a new submission since the last one (hot pages). Indirect
    // buffers are part of the submission that calls them.
    if (!std::exchange(entering_indirect_buffer, false)) {
        Render::BumpHotPageEpoch();
    }
    PrefetchCompute(dcb, mapped_queues[GfxQueueId].cs_state);

    cblock.Reset();

    // TODO: potentially, ASCs also can depend on CE and in this case the
    // CE task should be moved into more global scope
    Task ce_task{};

    if (!ccb.empty()) {
        // In case of CCB provided kick off CE asap to have the constant heap ready to use
        ce_task = ProcessCeUpdate(ccb);
        RESUME_GFX(ce_task);
    }

    const auto base_addr = reinterpret_cast<uintptr_t>(dcb.data());
    while (!dcb.empty()) {
        // Between packets: nothing is half handed over to the draw recording thread.
        ProcessCommands(true);

        const auto* header = reinterpret_cast<const PM4Header*>(dcb.data());
        // The packets ahead, read once this one's draw, which evicts much, is done: reading each
        // header was a cache miss. A prefetch past the end of the buffer can't fault.
        __builtin_prefetch(reinterpret_cast<const char*>(header) + 256);
        const u32 type = header->type;
        if ((type == 0 || type == 1) && Core::NativeDraws::Active()) [[unlikely]] {
            // Native draws rewrite packets in place: what was there, for the log.
            const auto* at = reinterpret_cast<const u32*>(header);
            const u64 offset = reinterpret_cast<uintptr_t>(at) - base_addr;
            std::string before;
            for (u64 i = std::min<u64>(offset / 4, 16); i > 0; --i) {
                before += fmt::format(" {:08x}", at[-static_cast<s64>(i)]);
            }
            LOG_CRITICAL(Render, "PM4 type {} at {} (+{:#x} in a buffer of {:#x}); the 16 dwords "
                                 "before:{}; this one {:08x}",
                         type, fmt::ptr(at), offset, dcb.size() * 4 + offset, before, at[0]);
        }

        switch (type) {
        default:
            UNREACHABLE_MSG("Wrong PM4 type {}", type);
            break;
        case 0:
            UNREACHABLE_MSG("Unimplemented PM4 type 0, base reg: {}, size: {}",
                            header->type0.base.Value(), header->type0.NumWords());
            break;
        case 2:
            // Type-2 packet are used for padding purposes
            dcb = NextPacket(dcb, 1);
            continue;
        case 3:
            const u32 count = header->type3.NumWords();
            const PM4ItOpcode opcode = header->type3.opcode;
            if (!UnorderedOpcode(opcode)) {
                ++guest_sync_epoch;
                if (!DrawOpcode(opcode)) {
                    ++drain_stats.between_draws[static_cast<u32>(opcode) & 0xFF];
                    if (CacheOpcode(opcode)) {
                        ++guest_flush_epoch;
                    }
                }
            }
            if (rasterizer && !PipelinedOpcode(opcode, header, guest_markers_enabled) &&
                rasterizer->DrainDrawPipe()) {
                ++drain_stats.graphics[static_cast<u32>(opcode) & 0xFF];
            }
            switch (opcode) {
            case PM4ItOpcode::Nop: {
                const auto* nop = reinterpret_cast<const PM4CmdNop*>(header);
                if (nop->header.count.Value() == 0) {
                    break;
                }
                // A native draw (core/native_draws.h): its register writes and draw, made through
                // the handlers the packets would have gone to.
                if (nop->data_block[0] == Core::NativeDraws::MarkerMagic &&
                    Core::NativeDraws::Active()) [[unlikely]] {
                    MakeNativeDraw(reinterpret_cast<const u32*>(
                                       u64{nop->data_block[1]} | (u64{nop->data_block[2]} << 32)),
                                   reinterpret_cast<const u32*>(header), base_addr);
                    break;
                }
                // Packets the native draw path left in its ring: run as an indirect buffer,
                // keeping the stream's CE/DE counters (a nested ProcessGraphics resets them).
                if (nop->data_block[0] == Core::NativeDraws::MarkerMagicRaw &&
                    Core::NativeDraws::Active() && nop->header.count.Value() >= 3) [[unlikely]] {
                    const auto* packets = reinterpret_cast<const u32*>(
                        u64{nop->data_block[1]} | (u64{nop->data_block[2]} << 32));
                    const ConstantEngine saved_cblock = cblock;
                    entering_indirect_buffer = true;
                    auto task = ProcessGraphics({packets, nop->data_block[3]}, {});
                    RESUME_GFX(task);
                    while (!task.handle.done()) {
                        YIELD_GFX();
                        RESUME_GFX(task);
                    }
                    cblock = saved_cblock;
                    break;
                }

                switch (nop->data_block[0]) {
                case PM4CmdNop::PayloadType::PatchedFlip: {
                    // There is no evidence that GPU CP drives flip events by parsing
                    // special NOP packets. For convenience lets assume that it does.
                    // Its handlers prepare the frame shown, after the draws before: in order on
                    // the draw recording thread rather than after waiting for it.
                    if (rasterizer && CommandsInOrder()) {
                        const u8 none = 0;
                        rasterizer->RunInOrder(
                            [](Render::Vk::Rasterizer&, const u8*, u32) {
                                Platform::IrqC::Instance()->Signal(
                                    Platform::InterruptId::GfxFlip);
                            },
                            &none, 1);
                    } else {
                        Platform::IrqC::Instance()->Signal(Platform::InterruptId::GfxFlip);
                    }
                    break;

                }
                case PM4CmdNop::PayloadType::DebugMarkerPush: {
                    if (guest_markers_enabled) {
                        const auto marker_sz = nop->header.count.Value() * 2;
                        const std::string_view label{
                            reinterpret_cast<const char*>(&nop->data_block[1]), marker_sz};
                        rasterizer->ScopeMarkerBegin(label, true);
                    }
                    break;
                }
                case PM4CmdNop::PayloadType::DebugColorMarkerPush: {
                    if (guest_markers_enabled) {
                        const auto marker_sz = nop->header.count.Value() * 2;
                        const std::string_view label{
                            reinterpret_cast<const char*>(&nop->data_block[1]), marker_sz};
                        const u32 color = *reinterpret_cast<const u32*>(
                            reinterpret_cast<const u8*>(&nop->data_block[1]) + marker_sz);
                        rasterizer->ScopedMarkerInsertColor(label, color, true);
                    }
                    break;
                }
                case PM4CmdNop::PayloadType::DebugMarkerPop: {
                    if (guest_markers_enabled) {
                        rasterizer->ScopeMarkerEnd(true);
                    }
                    break;
                }
                default:
                    break;
                }
                break;
            }
            case PM4ItOpcode::ContextControl: {
                break;
            }
            case PM4ItOpcode::ClearState: {
                regs.SetDefaults();
                pipe_dirty.MarkAll();
                break;
            }
            case PM4ItOpcode::SetConfigReg: {
                const auto* set_data = reinterpret_cast<const PM4CmdSetData*>(header);
                const auto reg_addr = Regs::ConfigRegWordOffset + set_data->reg_offset;
                const auto* payload = reinterpret_cast<const u32*>(header + 2);
                const bool changed = std::memcmp(&regs.reg_array[reg_addr], payload,
                                                 (count - 1) * sizeof(u32)) != 0;
                std::memcpy(&regs.reg_array[reg_addr], payload, (count - 1) * sizeof(u32));
                pipe_dirty.Mark(reg_addr, count - 1, changed);
                break;
            }
            case PM4ItOpcode::SetContextReg: {
                const auto* set_data = reinterpret_cast<const PM4CmdSetData*>(header);
                ApplyContextRegs(set_data->reg_offset, reinterpret_cast<const u32*>(header + 2),
                                 count - 1, header);
                break;
            }
            case PM4ItOpcode::SetShReg: {
                const auto* set_data = reinterpret_cast<const PM4CmdSetData*>(header);
                ApplyShRegs(set_data->reg_offset, reinterpret_cast<const u32*>(header + 2),
                            count - 1);
                break;
            }
            case PM4ItOpcode::SetUconfigReg: {
                const auto* set_data = reinterpret_cast<const PM4CmdSetData*>(header);
                ApplyUconfigRegs(set_data->reg_offset, reinterpret_cast<const u32*>(header + 2),
                                 count - 1);
                break;
            }
            case PM4ItOpcode::SetPredication: {
                LOG_WARNING(Render, "Unimplemented IT_SET_PREDICATION");
                break;
            }
            case PM4ItOpcode::IndexType: {
                ApplyIndexType(reinterpret_cast<const PM4CmdDrawIndexType*>(header)->raw);
                break;
            }
            case PM4ItOpcode::DrawIndex2: {
                ApplyDrawIndex2(*reinterpret_cast<const PM4CmdDrawIndex2*>(header), base_addr);
                break;
            }
            case PM4ItOpcode::DrawIndexOffset2: {
                const auto* draw_index_off =
                    reinterpret_cast<const PM4CmdDrawIndexOffset2*>(header);
                regs.max_index_size = draw_index_off->max_size;
                regs.num_indices = draw_index_off->index_count;
                regs.draw_initiator = draw_index_off->draw_initiator;
                pipe_dirty.MarkDrawField(regs, regs.max_index_size);
                pipe_dirty.MarkDrawField(regs, regs.num_indices);
                pipe_dirty.MarkDrawField(regs, regs.draw_initiator);
                if (DebugState.DumpingCurrentReg()) {
                    DebugState.PushRegsDump(base_addr, reinterpret_cast<uintptr_t>(header), regs);
                }
                if (!rasterizer) {
                    break;
                }
                const auto cmd_address = reinterpret_cast<const void*>(header);
                rasterizer->ScopeMarker(
                    "gfx:{}:DrawIndexOffset2", fmt::make_format_args(cmd_address),
                    [&] { rasterizer->Draw(true, draw_index_off->index_offset); });
                break;
            }
            case PM4ItOpcode::DrawIndexAuto: {
                const auto* draw_index = reinterpret_cast<const PM4CmdDrawIndexAuto*>(header);
                regs.num_indices = draw_index->index_count;
                regs.draw_initiator = draw_index->draw_initiator;
                pipe_dirty.MarkDrawField(regs, regs.num_indices);
                pipe_dirty.MarkDrawField(regs, regs.draw_initiator);
                if (DebugState.DumpingCurrentReg()) {
                    DebugState.PushRegsDump(base_addr, reinterpret_cast<uintptr_t>(header), regs);
                }
                if (!rasterizer) {
                    break;
                }
                const auto cmd_address = reinterpret_cast<const void*>(header);
                rasterizer->ScopeMarker("gfx:{}:DrawIndexAuto", fmt::make_format_args(cmd_address),
                                        [&] { rasterizer->Draw(false); });
                break;
            }
            case PM4ItOpcode::DrawIndirect: {
                const auto* draw_indirect = reinterpret_cast<const PM4CmdDrawIndirect*>(header);
                const auto offset = draw_indirect->data_offset;
                const auto stride = sizeof(DrawIndirectArgs);
                if (DebugState.DumpingCurrentReg()) {
                    DebugState.PushRegsDump(base_addr, reinterpret_cast<uintptr_t>(header), regs);
                }
                if (!rasterizer) {
                    break;
                }
                const auto cmd_address = reinterpret_cast<const void*>(header);
                rasterizer->ScopeMarker(
                    "gfx:{}:DrawIndirect", fmt::make_format_args(cmd_address), [&] {
                        rasterizer->DrawIndirect(false, indirect_args_addr, offset, stride, 1, 0,
                                                 draw_indirect->base_vtx_loc,
                                                 draw_indirect->start_inst_loc);
                    });
                break;
            }
            case PM4ItOpcode::DrawIndirectMulti: {
                const auto* draw_indirect =
                    reinterpret_cast<const PM4CmdDrawIndirectMulti*>(header);
                const auto offset = draw_indirect->data_offset;
                if (DebugState.DumpingCurrentReg()) {
                    DebugState.PushRegsDump(base_addr, reinterpret_cast<uintptr_t>(header), regs);
                }
                if (!rasterizer) {
                    break;
                }
                const auto cmd_address = reinterpret_cast<const void*>(header);
                rasterizer->ScopeMarker(
                    "gfx:{}:DrawIndirectMulti", fmt::make_format_args(cmd_address), [&] {
                        rasterizer->DrawIndirect(false, indirect_args_addr, offset,
                                                 draw_indirect->stride, draw_indirect->count, 0,
                                                 draw_indirect->base_vtx_loc,
                                                 draw_indirect->start_inst_loc);
                    });
                break;
            }
            case PM4ItOpcode::DrawIndexIndirect: {
                const auto* draw_index_indirect =
                    reinterpret_cast<const PM4CmdDrawIndexIndirect*>(header);
                const auto offset = draw_index_indirect->data_offset;
                const auto stride = sizeof(DrawIndexedIndirectArgs);
                if (DebugState.DumpingCurrentReg()) {
                    DebugState.PushRegsDump(base_addr, reinterpret_cast<uintptr_t>(header), regs);
                }
                if (!rasterizer) {
                    break;
                }
                const auto cmd_address = reinterpret_cast<const void*>(header);
                rasterizer->ScopeMarker(
                    "gfx:{}:DrawIndexIndirect", fmt::make_format_args(cmd_address), [&] {
                        rasterizer->DrawIndirect(true, indirect_args_addr, offset, stride, 1, 0,
                                                 draw_index_indirect->base_vtx_loc,
                                                 draw_index_indirect->start_inst_loc);
                    });
                break;
            }
            case PM4ItOpcode::DrawIndexIndirectMulti: {
                const auto* draw_index_indirect =
                    reinterpret_cast<const PM4CmdDrawIndexIndirectMulti*>(header);
                const auto offset = draw_index_indirect->data_offset;
                if (DebugState.DumpingCurrentReg()) {
                    DebugState.PushRegsDump(base_addr, reinterpret_cast<uintptr_t>(header), regs);
                }
                if (!rasterizer) {
                    break;
                }
                const auto cmd_address = reinterpret_cast<const void*>(header);
                rasterizer->ScopeMarker(
                    "gfx:{}:DrawIndexIndirectMulti", fmt::make_format_args(cmd_address), [&] {
                        rasterizer->DrawIndirect(
                            true, indirect_args_addr, offset, draw_index_indirect->stride,
                            draw_index_indirect->count, 0, draw_index_indirect->base_vtx_loc,
                            draw_index_indirect->start_inst_loc);
                    });
                break;
            }
            case PM4ItOpcode::DrawIndexIndirectCountMulti: {
                const auto* draw_index_indirect =
                    reinterpret_cast<const PM4CmdDrawIndexIndirectCountMulti*>(header);
                const auto offset = draw_index_indirect->data_offset;
                if (DebugState.DumpingCurrentReg()) {
                    DebugState.PushRegsDump(base_addr, reinterpret_cast<uintptr_t>(header), regs);
                }
                if (!rasterizer) {
                    break;
                }
                const auto cmd_address = reinterpret_cast<const void*>(header);
                rasterizer->ScopeMarker(
                    "gfx:{}:DrawIndexIndirectCountMulti", fmt::make_format_args(cmd_address), [&] {
                        rasterizer->DrawIndirect(
                            true, indirect_args_addr, offset, draw_index_indirect->stride,
                            draw_index_indirect->count,
                            draw_index_indirect->count_indirect_enable.Value()
                                ? draw_index_indirect->count_addr
                                : 0,
                            draw_index_indirect->base_vtx_loc, draw_index_indirect->start_inst_loc);
                    });
                break;
            }
            case PM4ItOpcode::DispatchDirect: {
                const auto* dispatch_direct = reinterpret_cast<const PM4CmdDispatchDirect*>(header);
                auto& cs_program = GetCsRegs();
                cs_program.dim_x = dispatch_direct->dim_x;
                cs_program.dim_y = dispatch_direct->dim_y;
                cs_program.dim_z = dispatch_direct->dim_z;
                cs_program.dispatch_initiator = dispatch_direct->dispatch_initiator;
                if (DebugState.DumpingCurrentReg()) {
                    DebugState.PushRegsDumpCompute(base_addr, reinterpret_cast<uintptr_t>(header),
                                                   cs_program);
                }
                if (!rasterizer || (cs_program.dispatch_initiator & 1) == 0) {
                    break;
                }
                const auto cmd_address = reinterpret_cast<const void*>(header);
                rasterizer->ScopeMarker("gfx:{}:DispatchDirect", fmt::make_format_args(cmd_address),
                                        [&] { rasterizer->DispatchDirect(); });
                break;
            }
            case PM4ItOpcode::DispatchIndirect: {
                const auto* dispatch_indirect =
                    reinterpret_cast<const PM4CmdDispatchIndirect*>(header);
                auto& cs_program = GetCsRegs();
                const auto offset = dispatch_indirect->data_offset;
                const auto size = sizeof(PM4CmdDispatchIndirect::GroupDimensions);
                if (DebugState.DumpingCurrentReg()) {
                    DebugState.PushRegsDumpCompute(base_addr, reinterpret_cast<uintptr_t>(header),
                                                   cs_program);
                }
                if (!rasterizer || (cs_program.dispatch_initiator & 1) == 0) {
                    break;
                }
                const auto cmd_address = reinterpret_cast<const void*>(header);
                rasterizer->ScopeMarker(
                    "gfx:{}:DispatchIndirect", fmt::make_format_args(cmd_address),
                    [&] { rasterizer->DispatchIndirect(indirect_args_addr, offset, size); });
                break;
            }
            case PM4ItOpcode::NumInstances: {
                ApplyNumInstances(
                    reinterpret_cast<const PM4CmdDrawNumInstances*>(header)->num_instances);
                break;
            }
            case PM4ItOpcode::IndexBase: {
                const auto* index_base = reinterpret_cast<const PM4CmdDrawIndexBase*>(header);
                ApplyIndexBase(index_base->addr_lo, index_base->addr_hi);
                break;
            }
            case PM4ItOpcode::IndexBufferSize: {
                ApplyIndexBufferSize(
                    reinterpret_cast<const PM4CmdDrawIndexBufferSize*>(header)->num_indices);
                break;
            }
            case PM4ItOpcode::SetBase: {
                const auto* set_base = reinterpret_cast<const PM4CmdSetBase*>(header);
                ASSERT(set_base->base_index == PM4CmdSetBase::BaseIndex::DrawIndexIndirPatchTable);
                indirect_args_addr = set_base->Address<u64>();
                break;
            }
            case PM4ItOpcode::EventWrite: {
                const auto* event = reinterpret_cast<const PM4CmdEventWrite*>(header);
                LOG_DEBUG(Render, "Encountered EventWrite: event_type = {}, event_index = {}",
                          magic_enum::enum_name(event->event_type.Value()),
                          magic_enum::enum_name(event->event_index.Value()));
                if (event->event_type.Value() == EventType::SoVgtStreamoutFlush) {
                    // TODO: handle proper synchronization, for now signal that update is done
                    // immediately
                    regs.cp_strmout_cntl.offset_update_done = 1;
                    pipe_dirty.MarkField(regs, regs.cp_strmout_cntl);
                } else if (event->event_index.Value() == EventIndex::ZpassDone) {
                    // Real occlusion queries (INFAMOUS_OCCLUSION=0: counts made up as before).
                    static const bool real_occlusion = [] {
                        const char* v = std::getenv("INFAMOUS_OCCLUSION");
                        return !(v && v[0] == '0');
                    }();
                    if (event->event_type.Value() == EventType::PixelPipeStatDump && rasterizer &&
                        real_occlusion) {
                        const VAddr address = event->Address<VAddr>();
                        rasterizer->RunInOrder(&RunOcclusionEvent, &address, sizeof(address),
                                               static_cast<u32>(num_counter_pairs));
                    } else if (event->event_type.Value() == EventType::PixelPipeStatDump) {
                        static constexpr u64 OcclusionCounterValidMask = 0x8000000000000000ULL;
                        static constexpr u64 OcclusionCounterStep = 0x2FFFFFFULL;
                        u64* results = event->Address<u64*>();
                        for (s32 i = 0; i < num_counter_pairs; ++i, results += 2) {
                            *results = pixel_counter | OcclusionCounterValidMask;
                        }
                        pixel_counter += OcclusionCounterStep;
                    }
                }
                break;
            }
            case PM4ItOpcode::EventWriteEos: {
                const auto* event_eos = reinterpret_cast<const PM4CmdEventWriteEos*>(header);
                if (rasterizer) {
                    if (rasterizer->RunInOrder(&RunEventWriteEos, header, sizeof(*event_eos))) {
                        const bool fence =
                            event_eos->command == PM4CmdEventWriteEos::Command::SignalFence;
                        NotePendingWrite(event_eos->Address<VAddr>(), event_eos->DataDWord(),
                                         fence,
                                         fence ? PendingKind::EosFence : PendingKind::EosGds);
                    }
                } else {
                    event_eos->SignalFence([](void* address, u64 data, u32 num_bytes) {
                        ASSERT(Core::Memory::Instance()->TryWriteBacking(address, &data,
                                                                         num_bytes));
                        Core::GameWaits::NotifyLabelWritten();
                    });
                }
                break;
            }
            case PM4ItOpcode::EventWriteEop: {
                const auto* event_eop = reinterpret_cast<const PM4CmdEventWriteEop*>(header);
                if (rasterizer) {
                    if (rasterizer->RunInOrder(&RunEventWriteEop, header, sizeof(*event_eop))) {
                        NotePendingFence(reinterpret_cast<VAddr>(event_eop->Address<u8>()),
                                         event_eop->data_sel.Value(), event_eop->DataQWord(),
                                         PendingKind::Eop);
                    }
                } else {
                    event_eop->SignalFence(
                        [](void* address, u64 data, u32 num_bytes) {
                            ASSERT(Core::Memory::Instance()->TryWriteBacking(address, &data,
                                                                             num_bytes));
                            Core::GameWaits::NotifyLabelWritten();
                        },
                        [] { Platform::IrqC::Instance()->Signal(Platform::InterruptId::GfxEop); });
                }
                break;
            }
            case PM4ItOpcode::DmaData: {
                Render::BumpStreamWriteEpoch();
                const auto* dma_data = reinterpret_cast<const PM4DmaData*>(header);
                if (dma_data->dst_addr_lo == 0x3022C || !rasterizer) {
                    break;
                }
                ASSERT(dma_data->command.das == 0);
                if (rasterizer->RunInOrder(&RunDmaData, header, sizeof(PM4DmaData))) {
                    NotePendingDma(*dma_data);
                }
                break;
            }
            case PM4ItOpcode::WriteData: {
                Render::BumpStreamWriteEpoch();
                const auto* write_data = reinterpret_cast<const PM4CmdWriteData*>(header);
                ASSERT(write_data->dst_sel.Value() == 2 || write_data->dst_sel.Value() == 5);
                if (write_data->wr_one_addr.Value()) {
                    UNREACHABLE();
                }
                if (rasterizer) {
                    if (rasterizer->RunInOrder(&RunWriteData, header, PacketBytes(header))) {
                        NotePendingWriteData(*write_data);
                    }
                } else {
                    std::memcpy(write_data->Address<void*>(), write_data->data,
                                (header->type3.count.Value() - 2) * sizeof(u32));
                }
                break;
            }
            case PM4ItOpcode::CopyData: {
                const auto* copy_data = reinterpret_cast<const PM4CmdCopyData*>(header);
                LOG_WARNING(Render,
                            "unhandled IT_COPY_DATA src_sel = {}, dst_sel = {}, "
                            "count_sel = {}, wr_confirm = {}, engine_sel = {}",
                            u32(copy_data->src_sel.Value()), u32(copy_data->dst_sel.Value()),
                            copy_data->count_sel.Value(), copy_data->wr_confirm.Value(),
                            u32(copy_data->engine_sel.Value()));
                break;
            }
            case PM4ItOpcode::MemSemaphore: {
                const auto* mem_semaphore = reinterpret_cast<const PM4CmdMemSemaphore*>(header);
                if (mem_semaphore->IsSignaling()) {
                    mem_semaphore->Signal();
                } else {
                    while (!mem_semaphore->Signaled()) {
                        YIELD_GFX();
                    }
                    mem_semaphore->Decrement();
                }
                break;
            }
            case PM4ItOpcode::AcquireMem: {
                // const auto* acquire_mem = reinterpret_cast<PM4CmdAcquireMem*>(header);
                break;
            }
            case PM4ItOpcode::Rewind: {
                if (!rasterizer) {
                    break;
                }
                const PM4CmdRewind* rewind = reinterpret_cast<const PM4CmdRewind*>(header);
                while (!rewind->Valid()) {
                    YIELD_GFX();
                }
                break;
            }
            case PM4ItOpcode::WaitRegMem: {
                const auto* wait_reg_mem = reinterpret_cast<const PM4CmdWaitRegMem*>(header);
                // ASSERT(wait_reg_mem->engine.Value() == PM4CmdWaitRegMem::Engine::Me);
                // Whatever the CPU wrote before meeting the wait is copied anew (hot pages).
                SCOPE_EXIT {
                    Render::BumpHotPageEpoch();
                };
                Render::BumpHotPageEpoch();
                if (TestWait(*wait_reg_mem)) {
                    break;
                }
                // Not drained: TestWait follows the fences and labels the draw recording thread
                // has yet to write, and that thread goes on by itself while this one yields.
                // Draining here (thousands a second) kept the two threads taking turns.
                const u64* wait_addr = wait_reg_mem->Address<u64*>();
                // Waiting on a VO label is waiting on presentation, anything else on the game.
                Common::Perf::ScopedStall wait{vo_port->IsVoLabel(wait_addr)
                                                   ? Common::Perf::Stall::FrameWait
                                                   : Common::Perf::Stall::GuestWait};
                // Optimization: VO label waits are special because the emulator
                // will write to the label when presentation is finished. So if
                // there are no other submits to yield to we can sleep the thread
                // instead and allow other tasks to run.
                if (vo_port->IsVoLabel(wait_addr) &&
                    num_submits == mapped_queues[GfxQueueId].submits.size()) {
                    g_gfx_vo_wait.store(true, std::memory_order_release);
                    vo_port->WaitVoLabel([&] { return wait_reg_mem->Test(regs.reg_array); });
                    g_gfx_vo_wait.store(false, std::memory_order_release);
                    break;
                }
                const auto pending =
                    wait_reg_mem->mem_space.Value() == PM4CmdWaitRegMem::MemSpace::Memory
                        ? std::ranges::find(pending_writes, wait_reg_mem->Address<VAddr>(),
                                            &PendingWrite::addr)
                        : pending_writes.end();
                const bool on_label = pending != pending_writes.end();
                const u32 pending_kind = on_label ? static_cast<u32>(pending->kind) : 0;
                const u32 pending_known = on_label && pending->known ? 1 : 0;
                const auto wait_start = std::chrono::steady_clock::now();
                // With 8 hardware threads or fewer this loop (12 waits, ~34 ms of a GTX 1650
                // laptop's bridge frames, 11-02) shared a core with the thread it waited for and
                // slowed it. Pauses between checks leave that core to it; at most ~2 us, as the
                // draw recording thread has nothing to make until this one sees the label.
                const bool few_threads = Common::FewCpuThreads();
                for (u32 round = 0; !TestWait(*wait_reg_mem); ++round) {
                    if (few_threads) {
                        const u32 pauses = 16u << std::min(round, 2u);
                        for (u32 i = 0; i < pauses; ++i) {
                            _mm_pause();
                        }
                    }
                    YIELD_GFX();
                }
                const u64 waited_ns = static_cast<u64>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now() - wait_start)
                        .count());
                if (on_label) {
                    ++drain_stats.label_waits;
                    drain_stats.label_wait_ns += waited_ns;
                    ++drain_stats.label_waits_by_kind[pending_kind][pending_known];
                    drain_stats.label_wait_ns_by_kind[pending_kind][pending_known] += waited_ns;
                } else {
                    ++drain_stats.memory_waits;
                    drain_stats.memory_wait_ns += waited_ns;
                }
                break;
            }
            case PM4ItOpcode::IndirectBuffer: {
                const auto* indirect_buffer = reinterpret_cast<const PM4CmdIndirectBuffer*>(header);
                entering_indirect_buffer = true;
                auto task = ProcessGraphics(
                    {indirect_buffer->Address<const u32>(), indirect_buffer->ib_size}, {});
                RESUME_GFX(task);

                while (!task.handle.done()) {
                    YIELD_GFX();
                    RESUME_GFX(task);
                }
                break;
            }
            case PM4ItOpcode::IncrementDeCounter: {
                ++cblock.de_count;
                break;
            }
            case PM4ItOpcode::WaitOnCeCounter: {
                while (cblock.ce_count <= cblock.de_count && !ce_task.handle.done()) {
                    RESUME_GFX(ce_task);
                }
                break;
            }
            case PM4ItOpcode::PfpSyncMe: {
                break;
            }
            case PM4ItOpcode::StrmoutBufferUpdate: {
                const auto* strmout = reinterpret_cast<const PM4CmdStrmoutBufferUpdate*>(header);
                LOG_WARNING(Render_Vulkan,
                            "Unimplemented IT_STRMOUT_BUFFER_UPDATE, update_memory = {}, "
                            "source_select = {}, buffer_select = {}",
                            strmout->update_memory.Value(),
                            magic_enum::enum_name(strmout->source_select.Value()),
                            strmout->buffer_select.Value());
                break;
            }
            case PM4ItOpcode::GetLodStats: {
                LOG_WARNING(Render_Vulkan, "Unimplemented IT_GET_LOD_STATS");
                break;
            }
            case PM4ItOpcode::CondExec: {
                const auto* cond_exec = reinterpret_cast<const PM4CmdCondExec*>(header);
                if (cond_exec->command.Value() != 0) {
                    LOG_WARNING(Render, "IT_COND_EXEC used a reserved command");
                }
                const auto skip = *cond_exec->Address() == false;
                if (skip) {
                    dcb = NextPacket(dcb,
                                     header->type3.NumWords() + 1 + cond_exec->exec_count.Value());
                    continue;
                }
                break;
            }
            default:
                UNREACHABLE_MSG("Unknown PM4 type 3 opcode {:#x} with count {}",
                                static_cast<u32>(opcode), count);
            }
            dcb = NextPacket(dcb, header->type3.NumWords() + 1);
            break;
        }
    }

    if (ce_task.handle) {
        while (!ce_task.handle.done()) {
            RESUME_GFX(ce_task);
        }
        ce_task.handle.destroy();
    }

    FIBER_EXIT;
}

template <bool is_indirect>
Liverpool::Task Liverpool::ProcessCompute(std::span<const u32> acb, u32 vqid) {
    FIBER_ENTER(acb_task_name[vqid]);
    auto& queue = asc_queues[{vqid}];


    struct IndirectPatch {
        const PM4Header* header;
        VAddr indirect_addr;
    };
    boost::container::small_vector<IndirectPatch, 4> indirect_patches;

    // The CPU may have written for a new submission since the last one (hot pages).
    if constexpr (!is_indirect) {
        Render::BumpHotPageEpoch();
    }
    auto base_addr = reinterpret_cast<VAddr>(acb.data());
    size_t acb_size = acb.size_bytes();
    if (queue.tmp_dwords == 0) {
        PrefetchCompute(acb, mapped_queues[vqid + 1].cs_state);
    }
    while (!acb.empty()) {
        ProcessCommands(true);

        auto* header = reinterpret_cast<const PM4Header*>(acb.data());
        u32 next_dw_off = header->type3.NumWords() + 1;

        // If we have a buffered packet, use it.
        if (queue.tmp_dwords > 0) [[unlikely]] {
            header = reinterpret_cast<const PM4Header*>(queue.tmp_packet.data());
            next_dw_off = header->type3.NumWords() + 1 - queue.tmp_dwords;
            std::memcpy(queue.tmp_packet.data() + queue.tmp_dwords, acb.data(),
                        next_dw_off * sizeof(u32));
            queue.tmp_dwords = 0;
        }

        // If the packet is split across ring boundary, buffer until next submission
        if (next_dw_off > acb.size()) [[unlikely]] {
            std::memcpy(queue.tmp_packet.data(), acb.data(), acb.size_bytes());
            queue.tmp_dwords = acb.size();
            if constexpr (!is_indirect) {
                *queue.read_addr += acb.size();
                *queue.read_addr %= queue.ring_size_dw;
            }
            break;
        }

        if (header->type == 2) {
            // Type-2 packet are used for padding purposes
            next_dw_off = 1;
            acb = NextPacket(acb, next_dw_off);
            if constexpr (!is_indirect) {
                *queue.read_addr += next_dw_off;
                *queue.read_addr %= queue.ring_size_dw;
            }
            continue;
        }

        if (header->type != 3) {
            // No other types of packets were spotted so far
            UNREACHABLE_MSG("Invalid PM4 type {}", header->type.Value());
        }

        const PM4ItOpcode opcode = header->type3.opcode;
        if (!UnorderedOpcode(opcode)) {
            ++guest_sync_epoch;
        }

        const auto* it_body = reinterpret_cast<const u32*>(header) + 1;
        // Compute queue packets other than these work on the caches or wait on memory the draw
        // recording thread may still write, so they wait for it first. Fences, labels and DMA
        // run in order on it instead, and WaitRegMem waits for it only while unmet.
        if (rasterizer && opcode != PM4ItOpcode::Nop && opcode != PM4ItOpcode::SetShReg &&
            opcode != PM4ItOpcode::SetQueueReg && opcode != PM4ItOpcode::AcquireMem &&
            opcode != PM4ItOpcode::DispatchDirect && opcode != PM4ItOpcode::IndirectBuffer &&
            opcode != PM4ItOpcode::DmaData && opcode != PM4ItOpcode::WriteData &&
            opcode != PM4ItOpcode::ReleaseMem && opcode != PM4ItOpcode::WaitRegMem &&
            rasterizer->DrainDrawPipe()) {
            ++drain_stats.compute[static_cast<u32>(opcode) & 0xFF];
        }
        switch (opcode) {
        case PM4ItOpcode::Nop: {
            const auto* nop = reinterpret_cast<const PM4CmdNop*>(header);
            break;
        }
        case PM4ItOpcode::IndirectBuffer: {
            const auto* indirect_buffer = reinterpret_cast<const PM4CmdIndirectBuffer*>(header);
            auto task = ProcessCompute<true>(
                {indirect_buffer->Address<const u32>(), indirect_buffer->ib_size}, vqid);
            RESUME_ASC(task, vqid);

            while (!task.handle.done()) {
                YIELD_ASC(vqid);
                RESUME_ASC(task, vqid);
            }
            break;
        }
        case PM4ItOpcode::DmaData: {
            Render::BumpStreamWriteEpoch();
            const auto* dma_data = reinterpret_cast<const PM4DmaData*>(header);
            if (dma_data->dst_addr_lo == 0x3022C || !rasterizer) {
                break;
            }
            ASSERT(dma_data->command.das == 0);
            if ((dma_data->src_sel == DmaDataSrc::Memory ||
                 dma_data->src_sel == DmaDataSrc::MemoryUsingL2) &&
                (dma_data->dst_sel == DmaDataDst::Memory ||
                 dma_data->dst_sel == DmaDataDst::MemoryUsingL2)) {
                // A copy of dispatch dimensions into this command buffer makes the dispatch an
                // indirect one.
                const u32 num_bytes = dma_data->NumBytes();
                const VAddr src_addr = dma_data->SrcAddress<VAddr>();
                const VAddr dst_addr = dma_data->DstAddress<VAddr>();
                const PM4Header* patched =
                    reinterpret_cast<const PM4Header*>(dst_addr - sizeof(PM4Header));
                if (dst_addr >= base_addr && dst_addr < base_addr + acb_size &&
                    num_bytes == sizeof(PM4CmdDispatchIndirect::GroupDimensions) &&
                    patched->type == 3 && patched->type3.opcode == PM4ItOpcode::DispatchDirect) {
                    indirect_patches.emplace_back(patched, src_addr);
                    break;
                }
            }
            if (rasterizer->RunInOrder(&RunDmaData, header, sizeof(PM4DmaData))) {
                NotePendingDma(*dma_data);
            }
            break;
        }
        case PM4ItOpcode::AcquireMem: {
            break;
        }
        case PM4ItOpcode::Rewind: {
            if (!rasterizer) {
                break;
            }
            const PM4CmdRewind* rewind = reinterpret_cast<const PM4CmdRewind*>(header);
            while (!rewind->Valid()) {
                YIELD_ASC(vqid);
            }
            break;
        }
        case PM4ItOpcode::SetShReg: {
            const auto* set_data = reinterpret_cast<const PM4CmdSetData*>(header);
            const auto set_size = (header->type3.NumWords() - 1) * sizeof(u32);

            if (set_data->reg_offset >= 0x200 &&
                set_data->reg_offset <= (0x200 + sizeof(ComputeProgram) / 4)) {
                ASSERT(set_size <= sizeof(ComputeProgram));
                auto* addr = reinterpret_cast<u32*>(&mapped_queues[vqid + 1].cs_state) +
                             (set_data->reg_offset - 0x200);
                std::memcpy(addr, header + 2, set_size);
            } else {
                std::memcpy(&regs.reg_array[Regs::ShRegWordOffset + set_data->reg_offset],
                            header + 2, set_size);
                pipe_dirty.Mark(Regs::ShRegWordOffset + set_data->reg_offset,
                                static_cast<u32>(set_size / sizeof(u32)));
            }
            break;
        }
        case PM4ItOpcode::SetQueueReg: {
            const auto* set_data = reinterpret_cast<const PM4CmdSetQueueReg*>(header);
            LOG_WARNING(Render, "Encountered compute SetQueueReg: vqid = {}, reg_offset = {:#x}",
                        set_data->vqid.Value(), set_data->reg_offset.Value());
            break;
        }
        case PM4ItOpcode::DispatchDirect: {
            const auto* dispatch_direct = reinterpret_cast<const PM4CmdDispatchDirect*>(header);
            if (auto it = std::ranges::find(indirect_patches, header, &IndirectPatch::header);
                it != indirect_patches.end()) {
                const auto size = sizeof(PM4CmdDispatchIndirect::GroupDimensions);
                rasterizer->DrainDrawPipe();
                rasterizer->DispatchIndirect(it->indirect_addr, 0, size);
                break;
            }
            auto& cs_program = GetCsRegs();
            cs_program.dim_x = dispatch_direct->dim_x;
            cs_program.dim_y = dispatch_direct->dim_y;
            cs_program.dim_z = dispatch_direct->dim_z;
            cs_program.dispatch_initiator = dispatch_direct->dispatch_initiator;
            if (DebugState.DumpingCurrentReg()) {
                DebugState.PushRegsDumpCompute(base_addr, reinterpret_cast<uintptr_t>(header),
                                               cs_program);
            }
            if (!rasterizer || (cs_program.dispatch_initiator & 1) == 0) {
                break;
            }
            const auto cmd_address = reinterpret_cast<const void*>(header);
            rasterizer->ScopeMarker("asc[{}]:{}:DispatchDirect",
                                    fmt::make_format_args(vqid, cmd_address),
                                    [&] { rasterizer->DispatchDirect(); });
            break;
        }
        case PM4ItOpcode::DispatchIndirect: {
            const auto* dispatch_indirect =
                reinterpret_cast<const PM4CmdDispatchIndirectMec*>(header);
            auto& cs_program = GetCsRegs();
            const auto ib_address = dispatch_indirect->Address<VAddr>();
            const auto size = sizeof(PM4CmdDispatchIndirect::GroupDimensions);
            if (DebugState.DumpingCurrentReg()) {
                DebugState.PushRegsDumpCompute(base_addr, reinterpret_cast<uintptr_t>(header),
                                               cs_program);
            }
            if (!rasterizer || (cs_program.dispatch_initiator & 1) == 0) {
                break;
            }
            const auto cmd_address = reinterpret_cast<const void*>(header);
            rasterizer->ScopeMarker("asc[{}]:{}:DispatchIndirect",
                                    fmt::make_format_args(vqid, cmd_address),
                                    [&] { rasterizer->DispatchIndirect(ib_address, 0, size); });
            break;
        }
        case PM4ItOpcode::WriteData: {
            Render::BumpStreamWriteEpoch();
            const auto* write_data = reinterpret_cast<const PM4CmdWriteData*>(header);
            ASSERT(write_data->dst_sel.Value() == 2 || write_data->dst_sel.Value() == 5);
            if (write_data->wr_one_addr.Value()) {
                UNREACHABLE();
            }
            if (rasterizer) {
                if (rasterizer->RunInOrder(&RunWriteData, header, PacketBytes(header))) {
                    NotePendingWriteData(*write_data);
                }
            } else {
                std::memcpy(write_data->Address<void*>(), write_data->data,
                            (header->type3.count.Value() - 2) * sizeof(u32));
            }
            break;
        }
        case PM4ItOpcode::MemSemaphore: {
            const auto* mem_semaphore = reinterpret_cast<const PM4CmdMemSemaphore*>(header);
            if (mem_semaphore->IsSignaling()) {
                mem_semaphore->Signal();
            } else {
                while (!mem_semaphore->Signaled()) {
                    YIELD_ASC(vqid);
                }
                mem_semaphore->Decrement();
            }
            break;
        }
        case PM4ItOpcode::WaitRegMem: {
            const auto* wait_reg_mem = reinterpret_cast<const PM4CmdWaitRegMem*>(header);
            ASSERT(wait_reg_mem->engine.Value() == PM4CmdWaitRegMem::Engine::Me);
            // Not drained: TestWait follows the fences the draw recording thread has yet to write.
            while (!TestWait(*wait_reg_mem)) {
                YIELD_ASC(vqid);
            }
            // Whatever the CPU wrote before meeting the wait is copied anew (hot pages).
            Render::BumpHotPageEpoch();
            break;
        }
        case PM4ItOpcode::ReleaseMem: {
            const auto* release_mem = reinterpret_cast<const PM4CmdReleaseMem*>(header);
            if (rasterizer) {
                if (rasterizer->RunInOrder(&RunReleaseMem, header, sizeof(*release_mem),
                                           static_cast<u32>(queue.pipe_id))) {
                    NotePendingFence(release_mem->Address<VAddr>(), release_mem->data_sel.Value(),
                                     release_mem->DataQWord(), PendingKind::ReleaseMem);
                }
            } else {
                release_mem->SignalFence(
                    [pipe_id = queue.pipe_id] {
                        Platform::IrqC::Instance()->Signal(
                            static_cast<Platform::InterruptId>(pipe_id));
                    },
                    [](VAddr, u16, u16) {});
            }
            break;
        }
        case PM4ItOpcode::EventWrite: {
            // const auto* event = reinterpret_cast<const PM4CmdEventWrite*>(header);
            break;
        }
        default:
            UNREACHABLE_MSG("Unknown PM4 type 3 opcode {:#x} with count {}",
                            static_cast<u32>(opcode), header->type3.NumWords());
        }

        acb = NextPacket(acb, next_dw_off);

        if constexpr (!is_indirect) {
            *queue.read_addr += next_dw_off;
            *queue.read_addr %= queue.ring_size_dw;
        }
    }

    FIBER_EXIT;
}

Liverpool::CmdBuffer Liverpool::CopyCmdBuffers(std::span<const u32> dcb, std::span<const u32> ccb) {
    auto& queue = mapped_queues[GfxQueueId];
    ASSERT_MSG(queue.dcb_buffer.capacity() >= queue.dcb_buffer_offset + dcb.size(),
               "dcb copy buffer out of reserved space");
    ASSERT_MSG(queue.ccb_buffer.capacity() >= queue.ccb_buffer_offset + ccb.size(),
               "ccb copy buffer out of reserved space");

    queue.dcb_buffer.resize(
        std::max(queue.dcb_buffer.size(), queue.dcb_buffer_offset + dcb.size()));
    queue.ccb_buffer.resize(
        std::max(queue.ccb_buffer.size(), queue.ccb_buffer_offset + ccb.size()));

    const u32 prev_dcb_buffer_offset = queue.dcb_buffer_offset;
    const u32 prev_ccb_buffer_offset = queue.ccb_buffer_offset;
    if (!dcb.empty()) {
        std::memcpy(queue.dcb_buffer.data() + queue.dcb_buffer_offset, dcb.data(),
                    dcb.size_bytes());
        queue.dcb_buffer_offset += dcb.size();
        dcb = std::span<const u32>{queue.dcb_buffer.begin() + prev_dcb_buffer_offset,
                                   queue.dcb_buffer.begin() + queue.dcb_buffer_offset};
    }

    if (!ccb.empty()) {
        std::memcpy(queue.ccb_buffer.data() + queue.ccb_buffer_offset, ccb.data(),
                    ccb.size_bytes());
        queue.ccb_buffer_offset += ccb.size();
        ccb = std::span<const u32>{queue.ccb_buffer.begin() + prev_ccb_buffer_offset,
                                   queue.ccb_buffer.begin() + queue.ccb_buffer_offset};
    }

    return std::make_pair(dcb, ccb);
}

void Liverpool::SubmitGfx(std::span<const u32> dcb, std::span<const u32> ccb) {
    auto& queue = mapped_queues[GfxQueueId];

    if (EmulatorSettings.IsCopyGpuBuffers()) {
        std::tie(dcb, ccb) = CopyCmdBuffers(dcb, ccb);
    }

    // Counted before it can be decoded, so a frame's end never runs ahead of its submissions.
    gfx_submits_queued.fetch_add(1, std::memory_order_release);
    auto task = ProcessGraphics(dcb, ccb);
    {
        std::scoped_lock lock{queue.m_access};
        queue.submits.emplace(task.handle);
    }

    std::scoped_lock lk{submit_mutex};
    ++num_submits;
    submit_cv.notify_one();
}

void Liverpool::SubmitAsc(u32 gnm_vqid, std::span<const u32> acb) {
    ASSERT_MSG(gnm_vqid > 0 && gnm_vqid < NumTotalQueues, "Invalid virtual ASC queue index");
    auto& queue = mapped_queues[gnm_vqid];

    const auto vqid = gnm_vqid - 1;
    const auto& task = ProcessCompute(acb, vqid);
    {
        std::scoped_lock lock{queue.m_access};
        queue.submits.emplace(task.handle);
    }

    std::scoped_lock lk{submit_mutex};
    num_mapped_queues = std::max(num_mapped_queues, gnm_vqid + 1);
    ++num_submits;
    submit_cv.notify_one();
}

} // namespace AmdGpu
