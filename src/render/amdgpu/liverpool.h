// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <condition_variable>
#include <coroutine>
#include <deque>
#include <exception>
#include <mutex>
#include <semaphore>
#include <span>
#include <thread>
#include <vector>
#include <queue>

#include "common/assert.h"
#include "common/slot_vector.h"
#include "common/types.h"
#include "common/unique_function.h"
#include "render/amdgpu/cb_db_extent.h"
#include "render/amdgpu/regs.h"

namespace Core::NativeDraws {
struct NativeDraw;
}

namespace Render::Vk {
class Rasterizer;
}

namespace Libraries::VideoOut {
struct VideoOutPort;
}

namespace AmdGpu {

struct PM4CmdWaitRegMem;
struct PM4CmdWriteData;
struct PM4DmaData;
union PM4Header;
struct PM4CmdDrawIndex2;
enum class DataSelect : u32;

struct Liverpool {
    static constexpr u32 GfxQueueId = 0u;
    static constexpr u32 NumGfxRings = 1u;     // actually 2, but HP is reserved by system software
    static constexpr u32 NumComputePipes = 7u; // actually 8, but #7 is reserved by system software
    static constexpr u32 NumQueuesPerPipe = 8u;
    static constexpr u32 NumComputeRings = NumComputePipes * NumQueuesPerPipe;
    static constexpr u32 NumTotalQueues = NumGfxRings + NumComputeRings;
    static_assert(NumTotalQueues < 64u); // need to fit into u64 bitmap for ffs

    enum ContextRegs : u32 {
        DbZInfo = 0xA010,
        CbColor0Base = 0xA318,
        CbColor1Base = 0xA327,
        CbColor2Base = 0xA336,
        CbColor3Base = 0xA345,
        CbColor4Base = 0xA354,
        CbColor5Base = 0xA363,
        CbColor6Base = 0xA372,
        CbColor7Base = 0xA381,
        CbColor0Cmask = 0xA31F,
        CbColor1Cmask = 0xA32E,
        CbColor2Cmask = 0xA33D,
        CbColor3Cmask = 0xA34C,
        CbColor4Cmask = 0xA35B,
        CbColor5Cmask = 0xA36A,
        CbColor6Cmask = 0xA379,
        CbColor7Cmask = 0xA388,
    };

    Regs regs{};
    std::array<CbDbExtent, NUM_COLOR_BUFFERS> last_cb_extent{};
    CbDbExtent last_db_extent{};
    /// Register blocks written since the last draw or dispatch handed to the draw recording
    /// thread, which go along with the next one.
    RegDirty pipe_dirty;

    /// The state a draw or dispatch is made from. The draw recording thread works from its own
    /// copy, as this thread may already be decoding later packets.
    struct DrawState {
        const Regs* regs;
        const ComputeProgram* cs_regs;
        const std::array<CbDbExtent, NUM_COLOR_BUFFERS>* cb_extent;
        const CbDbExtent* db_extent;
    };
    /// Set on the draw recording thread to its copy.
    static inline thread_local const DrawState* draw_state = nullptr;

    const Regs& ActiveRegs() const noexcept {
        return draw_state ? *draw_state->regs : regs;
    }
    const ComputeProgram& ActiveCsRegs() noexcept {
        return draw_state ? *draw_state->cs_regs : GetCsRegs();
    }
    const CbDbExtent& ActiveCbExtent(u32 index) const noexcept {
        return draw_state ? (*draw_state->cb_extent)[index] : last_cb_extent[index];
    }
    const CbDbExtent& ActiveDbExtent() const noexcept {
        return draw_state ? *draw_state->db_extent : last_db_extent;
    }

public:
    explicit Liverpool();
    ~Liverpool();

    void SubmitGfx(std::span<const u32> dcb, std::span<const u32> ccb);
    void SubmitAsc(u32 gnm_vqid, std::span<const u32> acb);

    void SubmitDone() noexcept {
        if (FramesInFlight() > 0) {
            std::scoped_lock lk{frame_ends_mutex};
            frame_ends.push_back(gfx_submits_queued.load(std::memory_order_acquire));
        }
        std::scoped_lock lk{submit_mutex};
        mapped_queues[GfxQueueId].ccb_buffer_offset = 0;
        mapped_queues[GfxQueueId].dcb_buffer_offset = 0;
        submit_done = true;
        submit_cv.notify_one();
    }

    void WaitGpuIdle() noexcept {
        std::unique_lock lk{submit_mutex};
        submit_cv.wait(lk, [this] { return num_submits == 0; });
    }

    bool IsGpuIdle() const {
        return num_submits == 0;
    }

    /// INFAMOUS_FRAMES_IN_FLIGHT=<n> (settings.ini frames_in_flight): after sceGnmSubmitDone the
    /// guest's next submission waits only until the frame n before is retired (decoded, and its
    /// draws, fences and labels made in order on the draw recording thread), not for the GPU to
    /// be idle. The GPU command thread decodes frame N+1 while the game builds N+2 instead of
    /// each waiting for the other. 0: the old wait for idle. Off with copied command buffers,
    /// which start over at each SubmitDone.
    static u32 FramesInFlight() noexcept;
    [[nodiscard]] u64 FramesRetired() const noexcept {
        return frames_retired.load(std::memory_order_acquire);
    }
    /// Waits until `count` frames are retired. Lets the guest go on when the graphics queue
    /// makes no progress (it may wait on something the guest writes after this point).
    void WaitFramesRetired(u64 count);

    void SetVoPort(Libraries::VideoOut::VideoOutPort* port) {
        vo_port = port;
    }

    void BindRasterizer(Render::Vk::Rasterizer* rasterizer_) {
        rasterizer = rasterizer_;
    }

    /// Runs commands other threads sent, for the GPU command thread while it waits on work of
    /// another thread that may itself wait on such a command (a copy back of memory it read).
    void ServeCommands() {
        ProcessCommands(false);
    }

    /// Like SendCommand<true>, for a command that may run in order with the draws handed to the
    /// draw recording thread, as a copy back of memory a game thread touched can: it then runs
    /// there at its place, and the GPU command thread goes on reading the game's commands instead
    /// of waiting for the draw recording thread to run dry first, with INFAMOUS_ORDERED_READBACK=1
    /// (off by default: the device was lost with it; then it runs the way SendCommand does).
    void SendOrderedCommand(auto&& func) {
        std::binary_semaphore sem{0};
        {
            std::scoped_lock lk{submit_mutex};
            ordered_command_queue.emplace([&sem, &func] {
                func();
                sem.release();
            });
            ++num_commands;
            submit_cv.notify_one();
        }
        sem.acquire();
    }

    template <bool wait_done = false>
    void SendCommand(auto&& func) {
        if constexpr (wait_done) {
            std::binary_semaphore sem{0};
            {
                std::scoped_lock lk{submit_mutex};
                command_queue.emplace([&sem, &func] {
                    func();
                    sem.release();
                });
                ++num_commands;
                submit_cv.notify_one();
            }
            sem.acquire();
        } else {
            std::scoped_lock lk{submit_mutex};
            command_queue.emplace(std::move(func));
            ++num_commands;
            submit_cv.notify_one();
        }
    }

    void ReserveCopyBufferSpace() {
        GpuQueue& gfx_queue = mapped_queues[GfxQueueId];
        std::scoped_lock lk(gfx_queue.m_access);
        constexpr size_t GfxReservedSize = 2_MB >> 2;
        gfx_queue.ccb_buffer.reserve(GfxReservedSize);
        gfx_queue.dcb_buffer.reserve(GfxReservedSize);
    }

    inline ComputeProgram& GetCsRegs() {
        return mapped_queues[curr_qid].cs_state;
    }

    struct AscQueueInfo {
        static constexpr size_t Pm4BufferSize = 1024;
        VAddr map_addr;
        u32* read_addr;
        u32 ring_size_dw;
        u32 pipe_id;
        std::array<u32, Pm4BufferSize> tmp_packet;
        u32 tmp_dwords;
    };
    Common::SlotVector<AscQueueInfo> asc_queues{64};

    std::thread::id GetGpuCommandProcessorThread() {
        return gpu_id;
    }

    /// Counts packets, on any queue, that can order GPU work or make memory visible: all but
    /// register writes, dispatches, indirect buffers and padding. Dispatches of one queue with
    /// no such packet between them ran unordered on the console, so the game can't rely on one
    /// seeing the other's writes. GPU command thread only.
    u64 GuestSyncEpoch() const {
        return guest_sync_epoch;
    }

    /// As GuestSyncEpoch for the graphics queue, without its draws: what a draw wrote to a target
    /// isn't visible to a draw sampling it with no such packet between them on the console, as
    /// its colour caches aren't coherent with its texture reads. GPU command thread only.
    u64 GuestFlushEpoch() const {
        return guest_flush_epoch;
    }
    s32 CurrentQueue() const {
        return curr_qid;
    }


private:
    struct Task {
        struct promise_type {
            auto get_return_object() {
                Task task{};
                task.handle = std::coroutine_handle<promise_type>::from_promise(*this);
                return task;
            }
            static constexpr std::suspend_always initial_suspend() noexcept {
                // We want the task to be suspended at start
                return {};
            }
            static constexpr std::suspend_always final_suspend() noexcept {
                return {};
            }
            void unhandled_exception() {
                try {
                    std::rethrow_exception(std::current_exception());
                } catch (const std::exception& e) {
                    UNREACHABLE_MSG("Unhandled exception: {}", e.what());
                }
            }
            void return_void() {}
            struct empty {};
            std::suspend_always yield_value(empty&&) {
                return {};
            }
        };

        using Handle = std::coroutine_handle<promise_type>;
        Handle handle;
    };

    using CmdBuffer = std::pair<std::span<const u32>, std::span<const u32>>;
    CmdBuffer CopyCmdBuffers(std::span<const u32> dcb, std::span<const u32> ccb);
    Task ProcessGraphics(std::span<const u32> dcb, std::span<const u32> ccb);
    /// The graphics packet handlers ProcessGraphics and native draws (core/native_draws.h)
    /// share: register writes, index setup and the indexed draw.
    void ApplyShRegs(u32 reg_offset, const u32* values, u32 n);
    void ApplyUconfigRegs(u32 reg_offset, const u32* values, u32 n);
    void ApplyContextRegs(u32 reg_offset, const u32* payload, u32 n, const PM4Header* header);
    void ApplyIndexType(u32 raw);
    void ApplyNumInstances(u32 num_instances);
    void ApplyIndexBase(u32 addr_lo, u32 addr_hi);
    void ApplyIndexBufferSize(u32 num_indices);
    void ApplyDrawIndex2(const PM4CmdDrawIndex2& draw, uintptr_t base_addr);
    /// A native draw from the packets it hid in place, starting at `packets` (core/native_draws.h).
    void MakeNativeDraw(const u32* packets, const u32* marker, uintptr_t base_addr);
    /// Tells the rasterizer, before it gets there, which compute shaders the dispatches of a
    /// command buffer will run, starting from the compute state `state`, so their translation
    /// and pipelines are started ahead (Rasterizer::PrefetchCompute).
    void PrefetchCompute(std::span<const u32> cb, const ComputeProgram& state);
    /// Time PrefetchCompute took, logged every 10 s.
    u64 prefetch_scan_ns{};
    u64 prefetch_scans{};
    std::chrono::steady_clock::time_point prefetch_log_time{};
    Task ProcessCeUpdate(std::span<const u32> ccb);
    template <bool is_indirect = false>
    Task ProcessCompute(std::span<const u32> acb, u32 vqid);

    /// `top_level`: called between the game's command buffers, not from within one being read,
    /// so commands sent with SendOrderedCommand can be handed to the draw recording thread.
    void ProcessCommands(bool top_level);
    void Process(std::stop_token stoken);

    /// Notes a dword of a fence or label handed to the draw recording thread, which writes it
    /// later. GPU command thread only.
    /// `known` is false for values only the draw recording thread learns (GDS, DMA, clocks).
    /// What wrote a pending label, to tell which ones the GPU command thread waits on.
    enum class PendingKind : u8 { Eop, ReleaseMem, EosFence, EosGds, WriteData, Dma, Count };
    void NotePendingWrite(VAddr addr, u32 value, bool known = true,
                          PendingKind kind = PendingKind::WriteData);
    /// Notes the dwords an end-of-pipe fence or memory release writes.
    void NotePendingFence(VAddr addr, DataSelect data_sel, u64 data, PendingKind kind);
    void NotePendingWriteData(const PM4CmdWriteData& write_data);
    void NotePendingDma(const PM4DmaData& dma_data);
    /// Whether a wait on memory or a register is met, going by fences and labels handed to the
    /// draw recording thread first: in stream order they are already written.
    bool TestWait(const PM4CmdWaitRegMem& wait);

    struct PendingWrite {
        VAddr addr;
        u32 value;
        bool known;
        PendingKind kind;
        u64 position; ///< In the draw pipeline, reached once written.
    };
    std::vector<PendingWrite> pending_writes;

    struct GpuQueue {
        std::mutex m_access{};
        std::atomic<u32> dcb_buffer_offset;
        std::atomic<u32> ccb_buffer_offset;
        std::vector<u32> dcb_buffer;
        std::vector<u32> ccb_buffer;
        std::queue<Task::Handle> submits{};
        ComputeProgram cs_state{};
    };
    std::array<GpuQueue, NumTotalQueues> mapped_queues{};
    u32 num_mapped_queues{1u}; // GFX is always available

    VAddr indirect_args_addr{};
    u32 num_counter_pairs{};
    u64 pixel_counter{};

    struct ConstantEngine {
        void Reset() {
            ce_count = 0;
            de_count = 0;
            ce_compare_count = 0;
        }

        [[nodiscard]] u32 Diff() const {
            ASSERT_MSG(ce_count >= de_count, "DE counter is ahead of CE");
            return ce_count - de_count;
        }

        u32 ce_compare_count{};
        u32 ce_count{};
        u32 de_count{};
        static std::array<u8, 48_KB> constants_heap;
    } cblock{};

    Render::Vk::Rasterizer* rasterizer{};
    Libraries::VideoOut::VideoOutPort* vo_port{};
    const bool guest_markers_enabled;

    std::jthread process_thread{};
    std::atomic<u32> num_submits{};
    std::atomic<u32> num_commands{};
    std::atomic<bool> submit_done{};
    /// Frames in flight: graphics submissions queued and decoded, gfx_submits_queued at each
    /// sceGnmSubmitDone not yet decoded (frame_ends_mutex), frames decoded and retired.
    std::atomic<u64> gfx_submits_queued{0};
    std::atomic<u64> gfx_submits_done{0};
    std::mutex frame_ends_mutex;
    std::deque<u64> frame_ends;
    u64 frames_decoded{};
    std::atomic<u64> frames_retired{0};
    std::mutex retired_mutex;
    std::condition_variable retired_cv;
    void RetireDecodedFrames();
    void MarkFrameRetired(u64 frame);
    std::mutex submit_mutex;
    std::condition_variable_any submit_cv;
    std::queue<Common::UniqueFunction<void>> command_queue{};
    std::queue<Common::UniqueFunction<void>> ordered_command_queue{};
    std::thread::id gpu_id;
    s32 curr_qid{-1};
    u64 guest_sync_epoch{};
    u64 guest_flush_epoch{};

    /// Set right before an indirect buffer's ProcessGraphics starts, which then doesn't count as
    /// a new submission for hot pages.
    bool entering_indirect_buffer{};
};

} // namespace AmdGpu
