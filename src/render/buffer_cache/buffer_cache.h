// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <map>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <tuple>
#include <vector>
#include <boost/container/small_vector.hpp>
#include <tsl/robin_map.h>

#include "common/interval_set.h"
#include "common/types.h"
#include "render/buffer_cache/buffer.h"
#include "render/buffer_cache/fault_manager.h"
#include "render/buffer_cache/range_set.h"
#include "render/vulkan/vk_semaphore.h"
#include "render/vulkan/vk_staging_buffer_pool.h"

namespace AmdGpu {
struct Liverpool;
}

namespace Core {
class MemoryManager;
}

namespace Render::Vk {
class GraphicsPipeline;
struct SubmitInfo;
class Runtime;
class StagingBufferPool;
} // namespace Render::Vk

namespace Render {

/// The game's particle arena (both halves), set once the arena hook has run (0: unknown).
inline std::atomic<VAddr> g_particle_arena_lo{0};
inline std::atomic<VAddr> g_particle_arena_hi{0};
/// The arena half the game refilled last (ParticleArenaDiscardHook), 0 before the first.
inline std::atomic<VAddr> g_particle_refill_half{0};
/// Whether the range lies in the half being refilled while its GPU data is still being dropped.
bool InParticleDeadHalf(VAddr start, u64 size);

class TextureCache;
class MemoryTracker;
class PageManager;

class BufferCache {
    static constexpr u64 ADDRESS_SPACE_BITS = 40;
    static constexpr u64 ARENA_PAGE_BITS = 32;
    static constexpr u64 ARENA_PAGE_SIZE = u64{1} << ARENA_PAGE_BITS;
    static constexpr u64 NUM_ARENA_PAGES = u64{1} << (ADDRESS_SPACE_BITS - ARENA_PAGE_BITS);
    static constexpr u64 MIN_BLOCK_SIZE = 16_KB;
    static constexpr u64 STREAM_THRESHOLD = 16_KB;
    /// Up to this much of memory the game keeps writing is copied for each use.
    static constexpr u64 REWRITE_STREAM_THRESHOLD = 512_KB;
    /// At most this much of it is copied a frame, the rest is uploaded.
    static constexpr u64 MaxRewriteCopyBytes = 32_MB;
    /// Read-only memory up to this size that would be uploaded in order (ending the render pass)
    /// is copied for the draw instead, up to this much a frame.
    static constexpr u64 IN_ORDER_STREAM_THRESHOLD = 64_KB;
    static constexpr u64 MaxInOrderStreamBytes = 8_MB;
    /// Small buffers of rewritten memory up to this size are copied for every use (not just the
    /// first use of their page in a frame), up to this much a frame.
    static constexpr u64 SMALL_REWRITE_ALWAYS_THRESHOLD = 4_KB;
    static constexpr u64 MaxSmallRewriteAlwaysBytes = 16_MB;

public:
    explicit BufferCache(const Render::Vk::Instance& instance, Render::Vk::Scheduler& scheduler,
                         Render::Vk::Runtime& runtime, AmdGpu::Liverpool* liverpool,
                         TextureCache& texture_cache, PageManager& tracker);
    ~BufferCache();

    /// Returns a pointer to GDS device local buffer.
    [[nodiscard]] const Buffer* GetGdsBuffer() const noexcept {
        return &gds_buffer;
    }

    /// Retrieves the device local DBA page table buffer.
    [[nodiscard]] Buffer* GetBdaPageTableBuffer() noexcept {
        return bda_pagetable_buffer.get();
    }

    /// Retrieves the fault buffer.
    [[nodiscard]] Buffer* GetFaultBuffer() noexcept {
        return fault_manager->GetFaultBuffer();
    }


    /// Retrieves the stream buffer.
    [[nodiscard]] StreamBuffer& GetStreamBuffer() noexcept {
        return stream_buffer;
    }

    /// Returns minimum granularity of a sparse memory bind.
    u32 GetSparsePageShift() const noexcept {
        return block_shift;
    }

    void TickFrame();

    /// Copies back GPU modified memory that game threads read back recently, before they read
    /// it again. Called when the game is signalled that GPU work is done.
    void PrefetchReadbacks();

    /// Invalidates any buffer in the logical page range.
    void InvalidateMemory(VAddr device_addr, u64 size, bool assume_locks = false);

    /// Flushes any GPU modified buffer in the logical page range back to CPU memory.
    void ReadMemory(VAddr device_addr, u64 size, bool is_write = false, bool assume_locks = false);

    /// Drops the GPU-modified state of memory whose GPU data nothing reads again, without
    /// copying it back, so the game's writes there are plain faults (particle arena). Called
    /// from a game thread; runs in order with the draws handed to the draw recording thread.
    void DiscardDeadGpuData(VAddr device_addr, u64 size);

    /// Notes memory written straight to its backing, past the page protection, so the GPU copy
    /// of it is uploaded again before it is used.
    void OnBackingWritten(VAddr device_addr, u64 size);

    /// Finds a buffer for the specified region. is_read_tracked tells that the caller reports
    /// its accesses to the runtime, which lets small reads use the cached copy in place.
    [[nodiscard]] std::pair<const Buffer*, u64> ObtainBuffer(VAddr device_addr, u32 size,
                                                             bool is_written,
                                                             bool is_texel_buffer = false,
                                                             bool is_read_tracked = false);

    /// Finds a buffer for a region read only within [window_start, window_end) of it, which is
    /// all that is made resident and brought up to date. The rest of the region is bound too
    /// but must not be read.
    [[nodiscard]] std::pair<const Buffer*, u64> ObtainBufferWindow(
        VAddr device_addr, u64 size, std::span<const std::pair<u64, u64>> windows);

    /// Attempts to obtain a buffer without modifying the cache contents.
    [[nodiscard]] std::pair<const Buffer*, u64> ObtainBufferForImage(VAddr device_addr, u32 size);

    /// A draw worker's share of the stream buffer, mapped for it by the draw recording thread.
    struct WorkerStream {
        u8* data{};
        u64 base_offset{};
        u64 size{};
        u64 used{};
        /// Pages found rewritten in this run: their small bindings are just copied.
        std::array<u64, 128> copy_pages{};
    };

    [[nodiscard]] std::array<u64, 3> TakeWrittenLongWay() {
        return std::exchange(written_long_way, {});
    }
    /// rdtsc ticks the written bindings that went the long way spent: residency, syncing (upload
    /// walk and GPU marking), the GPU-modified range tree.
    [[nodiscard]] std::array<u64, 3> TakeWrittenLongWayTicks() {
        return std::exchange(written_long_way_ticks, {});
    }

    /// Written bindings found ready by the memo and not, since the last call.
    [[nodiscard]] std::pair<u64, u64> TakeWrittenMemoStats() {
        return {std::exchange(written_memo_hits, 0), std::exchange(written_memo_misses, 0)};
    }

    /// Draw workers: ObtainBuffer for a tracked read, when it neither uploads, makes resident nor
    /// creates anything (copies go into the worker's stream share); nullopt if it would. Only
    /// while the draw recording thread waits for the workers. Thread safe among them.
    [[nodiscard]] std::optional<std::pair<const Buffer*, u64>> ObtainBufferForWorker(
        VAddr device_addr, u32 size, bool is_texel_buffer, WorkerStream& stream);
    /// Draw workers: ObtainBufferWindow, only when every window is resident and current already;
    /// nullopt otherwise. Thread safe among them, as ObtainBufferForWorker.
    [[nodiscard]] std::optional<std::pair<const Buffer*, u64>> ObtainBufferWindowForWorker(
        VAddr device_addr, u64 size, std::span<const std::pair<u64, u64>> windows,
        std::vector<std::pair<VAddr, u64>>* defer = nullptr);
    /// Draw workers: whether a texel buffer there is plain memory (no image or metadata that
    /// stage B would copy into it first), so a worker may bind it as any other buffer.
    [[nodiscard]] bool WorkerTexelPlain(VAddr device_addr, u64 size);
    /// Draw workers: the arena binding of memory that needs an upload (or to be made resident)
    /// first, which stage B makes before the part is replayed (SyncForWorker); nullopt if
    /// there's no arena there yet or the upload would have to be recorded in order.
    [[nodiscard]] std::optional<std::pair<const Buffer*, u64>> DeferBufferForWorker(
        VAddr device_addr, u64 size) const;
    /// Stage B, after the workers: whether bringing memory a worker deferred up to date would
    /// now have to be recorded in order (which would end the render pass the parts draw in).
    [[nodiscard]] bool WorkerSyncInOrder(VAddr device_addr, u64 size) const;
    /// Stage B, after the workers: makes memory a worker deferred resident and current, as
    /// ObtainBuffer does for a read (uploaded ahead).
    void SyncForWorker(VAddr device_addr, u64 size);

    /// Whether the blocks are resident, without making them so.
    [[nodiscard]] bool IsResident(u64 first_block, u64 last_block) const;

    [[nodiscard]] u64 BlockShift() const noexcept {
        return block_shift;
    }

    /// Return true when a region is modified from the CPU
    [[nodiscard]] bool IsRegionCpuModified(VAddr addr, size_t size);

    /// Return true when a region is modified from the GPU
    [[nodiscard]] bool IsRegionGpuModified(VAddr addr, size_t size);

    /// Synchronizes all buffers needed for DMA.
    void SynchronizeDmaBuffers();

    /// Commits pending sparse buffer memory binds. Must be called before every scheduler submit.
    void SubmitPendingArenaBinds(Render::Vk::SubmitInfo& info);

    /// Whether SubmitPendingArenaBinds has binds to make at the queue.
    [[nodiscard]] bool HasPendingArenaBinds() const noexcept {
        return !pending_binds.empty();
    }

private:
    using DownloadCopies = boost::container::small_vector<vk::BufferCopy, 8>;

    /// A copy of GPU modified memory back to the game, recorded and submitted by the GPU thread
    /// and waited for by the game thread that touched the memory.
    struct Readback {
        Render::Vk::StagingBufferRef staging;
        /// Source offsets are into the arena, destination offsets into the staging buffer.
        DownloadCopies copies;
        VAddr arena_base{};
        VAddr start{};
        VAddr end{};
        u64 tick{};

        /// Set by the GPU thread when it writes the memory again, so the copy is outdated.
        std::atomic<bool> stale{};
        std::atomic<bool> applied{};
        /// The copy won't be applied, and its ranges are GPU modified again.
        std::atomic<bool> recovered{};
        /// Made ahead of a game thread touching the memory.
        bool prefetched{};
        /// Whether it was counted for or against copying its window ahead. GPU thread.
        bool rated{};
        /// Written back by the thread writing back copies made ahead, rather than by a game
        /// thread waiting for it. Set before applied.
        bool applied_ahead{};
        std::mutex mutex;

        bool Done() const noexcept {
            return applied.load(std::memory_order_acquire) ||
                   recovered.load(std::memory_order_acquire);
        }
    };

    struct ArenaBinds {
        const Buffer* arena;
        boost::container::small_vector<vk::SparseMemoryBind, 32> binds;
    };

    ArenaBinds* BindsForArena(const Buffer* arena) {
        auto it = std::ranges::find(pending_binds, arena, &ArenaBinds::arena);
        if (it != pending_binds.end()) {
            return std::addressof(*it);
        }
        return &pending_binds.emplace_back(arena);
    }

    const Buffer* GetArena(u64 first_block, u64 last_block);

    /// Memory for the page table's entries [first, end), zeroed, where it has none yet.
    void BackBdaEntries(u64 first_entry, u64 end_entry);

    /// Page table entries 0 and 1: the lowest and highest GPU address of the arenas, which
    /// shaders check entries against (see EmitContext::DefineGetBdaPointer).
    void WriteBdaBounds();

public:
    /// Shaders found page table entries of [start, end) unusable (not resident, or an address
    /// outside the arenas): entries of memory already resident are written again.
    void RepairBdaEntries(VAddr start, VAddr end);

private:

    void EnsureResident(const Buffer* arena, u64 first_block, u64 last_block);

    /// Returns device memory and an offset into it to back size bytes of arena blocks.
    std::pair<vk::DeviceMemory, u64> AllocateResidency(u64 size);

    /// Returns the arena and the window around a range that is read back with it.
    std::tuple<const Buffer*, VAddr, VAddr> GetReadbackWindow(VAddr device_addr, u64 size);

    /// Records and submits a copy back of the GPU modified memory around a range. GPU thread.
    std::shared_ptr<Readback> StartReadback(VAddr device_addr, u64 size);

    /// Waits for a copy back and writes it to the game's memory. Returns false if it can't be
    /// used as the GPU wrote the memory again. Any thread. Ahead is for the thread writing back
    /// copies made ahead, which waits for the GPU itself and gets false for copies written back
    /// already.
    bool FinishReadback(Readback& readback, bool ahead = false);

    /// Makes the memory of a copy back that won't be used GPU modified again. GPU thread.
    void RecoverReadback(Readback& readback);

    /// Copies back of this memory still in the command buffer being recorded go to the GPU, as a
    /// wait on the semaphore never ends for a tick not submitted.
    void SubmitOpenReadbacks(VAddr start, VAddr end);

    /// Finishes or recovers the copies back overlapping a range. GPU thread.
    void SettleReadbacks(VAddr start, VAddr end);

    /// Frees the staging memory of copies back that are done. GPU thread.
    void PruneReadbacks();

    /// Returns true if memory the game keeps writing should be copied for a draw: once a frame for
    /// each address, and within a budget.
    bool TakeRewriteCopy(VAddr device_addr, u64 size);

    /// Returns true if a small buffer in memory the game keeps writing should be copied for a
    /// draw rather than uploaded: for the first use of its page in a frame.
    bool TakeSmallRewriteCopy(VAddr device_addr);
    /// Takes size bytes of the frame's budget for copies made instead of in-order uploads.
    bool TakeInOrderStreamBytes(u64 size);
    /// Takes size bytes of the frame's budget for small rewritten buffers copied for every use.
    bool TakeSmallRewriteAlwaysBytes(u64 size);

    /// Recovers the copies the GPU wrote over again and frees those that are done. GPU thread.
    void ApplyFinishedReadbacks();

    /// Writes back copies made ahead as soon as the GPU is done with them.
    void ReadbackThread(std::stop_token token);

    /// Counts a copy made ahead for or against copying its window ahead again. GPU thread.
    void RatePrefetch(Readback& readback, bool useful);

    /// Records a copy back of the GPU modified memory in a window, or returns null if there is
    /// none. GPU thread.
    std::shared_ptr<Readback> RecordReadback(const Buffer* arena, VAddr start, VAddr end);


    /// Takes the GPU modified ranges in a range out of the tracked ones, adding copies of them.
    u64 CollectDownloads(const Buffer* arena, VAddr device_addr, u64 size, DownloadCopies& copies);

    void DownloadMemory(const Buffer* arena, VAddr device_addr, u64 size);

    bool SynchronizeMemory(const Buffer* arena, VAddr device_addr, u32 size, bool is_written,
                           bool is_texel_buffer);

    bool SynchronizeMemoryFromImage(const Buffer* arena, VAddr device_addr, u32 size);

    const Render::Vk::Instance& instance;
    Render::Vk::Scheduler& scheduler;
    Render::Vk::Runtime& runtime;
    Render::Vk::StagingBufferPool& staging_pool;
    AmdGpu::Liverpool* liverpool;
    Core::MemoryManager* memory;
    TextureCache& texture_cache;
    std::unique_ptr<MemoryTracker> memory_tracker;

    StreamBuffer stream_buffer;
    Buffer gds_buffer;
    RangeSet gpu_modified_ranges;
    std::vector<std::shared_ptr<Readback>> readbacks;
    /// What all of them span, for a quick no; recomputed lazily after one goes.
    VAddr readbacks_lo{~VAddr{0}};
    VAddr readbacks_hi{};
    bool readbacks_span_stale{};
    void MarkReadbacksStale(VAddr device_addr, u64 size);
    /// All of the range is in gpu_modified_ranges; remembers the marked range it is in.
    bool IsFullyMarked(VAddr device_addr, u64 size, u64 generation);
    struct MarkedInterval {
        VAddr lo{};
        VAddr hi{};
        u64 generation{~0ULL};
    };
    std::array<MarkedInterval, 16> marked_intervals{};

    /// Windows game threads read back recently, which are copied back ahead.
    struct HotWindow {
        VAddr start;
        VAddr end;
        std::chrono::steady_clock::time_point last_fault;
        /// Chances to copy it ahead skipped after copies of it went stale, and still to skip.
        u8 backoff{};
        u8 skip{};
    };
    std::vector<HotWindow> hot_windows;
    struct ReadbackStats {
        u64 on_fault{};
        u64 joined{};
        u64 prefetched{};
        u64 written_ahead{};
        u64 skipped{};
        /// Time from game threads asking for copies back to the GPU thread taking them up.
        u64 pickup_ns{};
        u64 pickups{};
        /// Command buffers submitted and not done yet when game threads asked, summed.
        u64 in_flight{};
        /// Copies asked for of memory the command buffer being recorded hadn't touched.
        u64 untouched{};

        /// Reads of the exposure meter's output let through without waiting.
        u64 released{};
        u64 released_particle{};
    } readback_stats;

    /// Recent small writes of the exposure meter (INFAMOUS_EXPOSURE_STALE_READ=0 turns the
    /// stale reads of them off).
    struct TolerantWrite {
        VAddr start{};
        VAddr end{};
        std::chrono::steady_clock::time_point when{};
    };
    std::mutex tolerant_mutex;
    std::array<TolerantWrite, 16> tolerant_writes{};
    u32 tolerant_next{};
    void NoteTolerantWrite(VAddr device_addr, u64 size);
    bool ReleaseTolerantRead(const std::shared_ptr<Readback>& readback);

    /// Written by the exposure meter dispatch being recorded, for ReleaseTolerantAhead.
    std::vector<std::pair<VAddr, VAddr>> tolerant_pending;

public:
    /// Set by the rasterizer while it binds the exposure meter's compute shader, or one named
    /// in INFAMOUS_STALE_READ_SHADERS.
    bool tolerant_writer = false;

    /// Compute shaders whose output game threads may read one frame late, as the exposure
    /// meter's is: the exposure meter, and any listed in INFAMOUS_STALE_READ_SHADERS (hex
    /// hashes, comma separated; none by default, as a late read of the wrong output can break
    /// effects or game logic, as the particle arena's did).
    static bool IsStaleReadShader(u64 hash);

    /// The compute shader whose resources are being bound on this thread (0 for none), so the
    /// readback report can name what writes the memory game threads wait on most.
    static void SetWriterShader(u64 hash);

    /// After the exposure meter's dispatch: copies its output back and lets the game read the
    /// memory at once (the last value until the copy is done), so its read doesn't fault.
    void ReleaseTolerantAhead();

private:


    std::chrono::steady_clock::time_point last_readback_report{};

    /// The tick copies made ahead were last recorded in, and when they last caused a submit.
    u64 prefetch_flush_tick{};
    std::chrono::steady_clock::time_point last_prefetch_flush{};

    /// Buffers bound for writing, as ObtainBuffer last made them ready: the same binding again
    /// with none of its pages CPU modified, none stopped being GPU modified and no copy back
    /// recorded since (gpu_cleared_generation) finds them as it left them, and only marks its
    /// blocks used. Dispatches bind ~1400 a frame, mostly the same few, at
    /// ~0.7 us each the long way. INFAMOUS_AB=written_memo.
    struct WrittenMemo {
        VAddr addr{};
        u32 size{};
        bool texel{};
        const Buffer* arena{};
        u64 gpu_generation{~0ULL};
    };
    /// One entry per slot: 32 kept pushing each other out with the particle updates' many buffers.
    std::array<WrittenMemo, 512> written_memo{};
    u64 written_memo_hits{};
    u64 written_memo_misses{};
    /// Why the rest went the long way: not resident, CPU modified, not all marked.
    std::array<u64, 3> written_long_way{};
    std::array<u64, 3> written_long_way_ticks{};

    /// Buffers shaders bound for writing lately, and the game thread faults that read back
    /// memory inside them, for the readback summary: a binding marks all of its memory GPU
    /// modified, however little of it the shader writes.
    struct WrittenBinding {
        u64 size{};
        u64 binds{};
        u64 faults{};
        VAddr first_fault{~0ULL};
        VAddr last_fault{};
    };
    std::map<VAddr, WrittenBinding> written_bindings;
    /// Costs a map update per bound buffer, so only with INFAMOUS_TRACK_WRITTEN_BINDINGS=1.
    const bool track_written_bindings = [] {
        const char* env = std::getenv("INFAMOUS_TRACK_WRITTEN_BINDINGS");
        return env && env[0] == '1';
    }();
    std::mutex written_bindings_mutex;
    /// Draw workers: the copy budgets and use marks ObtainBufferForWorker changes.
    std::mutex worker_mutex;
    VAddr last_written_binding{};
    u64 last_written_binding_size{};
    u64 faults_outside_bindings{};
    /// Copy-back faults outside those bindings, by 64 KB block.
    std::map<VAddr, u32> outside_fault_blocks;
    /// The 64 KB blocks faulted on most in the last report, watched for the compute shaders
    /// binding them for writing (0 ends the list).
    std::array<std::atomic<VAddr>, 4> watched_fault_blocks{};
    /// Binds for writing of a watched block, by block and compute shader. Under
    /// written_bindings_mutex.
    std::map<std::pair<VAddr, u64>, u32> fault_block_writers;
    void NoteFaultBlockWriter(VAddr device_addr, u64 size);
    void NoteWrittenBinding(VAddr device_addr, u64 size);
    void NoteReadbackFault(VAddr device_addr);
    std::string WrittenBindingReport();

    std::unique_ptr<FaultManager> fault_manager;
    std::unique_ptr<Buffer> bda_pagetable_buffer;
    bool bda_table_sparse{};
    std::vector<bool> bda_table_bound; ///< Its parts (block_size each) with memory.
    bool fault_process_pending{};
    struct RewriteCopy {
        VAddr address{};
        u64 frame{};
    };
    /// Addresses of memory the game keeps writing that were copied for a draw, and in which frame.
    std::array<RewriteCopy, 1024> rewrite_copies{};

    struct SmallRewriteCopy {
        u64 page{~0ULL};
        u64 frame{};
    };
    /// Pages of small buffers copied for a draw as rewritten memory, and in which frame.
    std::array<SmallRewriteCopy, 4096> small_rewrite_copies{};

    struct StreamCopy {
        VAddr address{};
        u32 size{};
        u64 tick{};
        u64 epoch{};
        u64 wraps{};
        u64 offset{};
        u64 cp_epoch{};
    };
    /// Small buffers copied into the stream buffer, for later draws of the same command buffer
    /// that bind the same memory (CopyToStream).
    std::array<StreamCopy, 4096> stream_copies{};
    /// Copies size bytes at device_addr into the stream buffer for a draw, or returns the copy
    /// a draw of the same command buffer made of it since the CPU last wrote for the GPU.
    std::pair<const Buffer*, u64> CopyToStream(VAddr device_addr, u32 size);

    /// INFAMOUS_IN_PLACE_HAZARD=1: whether binding memory in place (the GPU reading the game's
    /// memory when it runs, not a copy made when the draw is recorded) would read what the copy
    /// held. One stream copy in 64 is hashed; once the host GPU has finished the command buffer
    /// that read it, the memory is hashed again. Logged every 600 frames.
    void SampleInPlaceHazard(VAddr device_addr, u32 size, u64 tick);
    void CheckInPlaceHazards();
    struct HazardSample {
        VAddr address{};
        u32 size{};
        u64 tick{};
        u64 hash{};
        u64 frame{};
    };
    std::array<HazardSample, 1024> hazard_samples{};
    u64 hazard_next{};
    u64 hazard_check{};
    u64 hazard_calls{};
    u64 hazard_same{};
    u64 hazard_changed{};
    u64 hazard_dropped{};   ///< overwritten in the ring before their command buffer finished
    u64 hazard_frames_sum{}; ///< frames between the copy and the check, over the checked
    u64 hazard_log_frame{};
    u64 rewrite_copy_frame{};
    u64 in_order_stream_frame{};
    u64 in_order_stream_bytes{};
    u64 small_rewrite_always_frame{};
    u64 small_rewrite_always_bytes{};
    u64 rewrite_copy_bytes{};
    /// The CPU modified generation all memory in use was last uploaded at for such shaders.
    u64 dma_synced_generation{};

    std::array<const Buffer*, NUM_ARENA_PAGES> address_space{};
    std::deque<Buffer> arenas;
    std::vector<ArenaBinds> pending_binds;
    Render::Vk::Semaphore memory_semaphore;

    struct Backing : public Interval {
        vk::DeviceMemory memory;
        u64 offset;
        constexpr bool CanMergeWith(const Backing& other) const noexcept {
            return memory == other.memory && offset + (end - start) == other.offset;
        }
        constexpr Backing SubRange(u64 a, u64 b) const noexcept {
            return {{a, b}, memory, offset + (a - start)};
        }
    };
    IntervalList<Backing> resident_ranges;
    /// A bit per residency granule made resident; residency is never taken back.
    std::vector<u64> resident_granules;
    vk::DeviceMemory residency_chunk{};
    u64 residency_chunk_used{};
    /// Device memory allocated for residency, in bytes.
    u64 residency_allocated{};
    /// Blocks bound as buffers since the start, and in the current report period, one bit each,
    /// for the VRAM report: memory is made resident 16 MB at a time and never released.
    std::vector<u64> used_blocks_ever;
    std::vector<u64> used_blocks_recent;
    u32 residency_reports{};
    std::chrono::steady_clock::time_point last_residency_report{};
    void MarkBlocksUsed(u64 first_block, u64 last_block);
    /// MarkBlocksUsed for draw workers, lock-free (atomic ORs).
    void MarkBlocksUsedForWorker(u64 first_block, u64 last_block);
    void ReportResidency();

    u32 arena_memory_type_index{};
    u32 block_size{};
    u32 block_shift{};
    u32 blocks_per_arena_page{};
    u32 blocks_per_arena_page_shift{};

    /// Copies made ahead, in the order they were recorded, to be written back once done.
    std::deque<std::shared_ptr<Readback>> finished_readbacks;
    std::mutex finished_readbacks_mutex;
    std::condition_variable_any finished_readbacks_cv;
    /// Declared last so it stops before anything it uses goes away.
    std::jthread readback_thread;
};

} // namespace Render
