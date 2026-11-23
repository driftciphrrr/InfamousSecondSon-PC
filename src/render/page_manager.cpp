// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <immintrin.h>
#include <utility>
#include <boost/container/small_vector.hpp>
#include "common/ab_test.h"
#include "common/adaptive_mutex.h"
#include "common/assert.h"
#include "common/debug.h"
#include "common/div_ceil.h"
#include "common/error.h"
#include "common/logging/log.h"
#include "common/memory_patcher.h"
#include "common/multi_level_page_table.h"
#include "common/perf_profiler.h"
#include "common/signal_context.h"
#include "common/thread.h"
#include "core/emulator_settings.h"
#include "core/memory.h"
#include "core/signals.h"
#include "render/page_manager.h"
#include "render/vulkan/vk_rasterizer.h"

#include <windows.h>

#include "common/spin_lock.h"

namespace Render {

struct PageManager::Impl {
    struct PageState {
        u8 num_write_watchers;
        u8 num_read_watchers;

        Core::MemoryPermission WritePerm() const noexcept {
            return num_write_watchers == 0 ? Core::MemoryPermission::Write
                                           : Core::MemoryPermission::None;
        }

        Core::MemoryPermission ReadPerm() const noexcept {
            return num_read_watchers == 0 ? Core::MemoryPermission::Read
                                          : Core::MemoryPermission::None;
        }

        Core::MemoryPermission Perms() const noexcept {
            return ReadPerm() | WritePerm();
        }

        template <bool is_read>
        u8 GetPage() const {
            if constexpr (is_read) {
                return num_read_watchers;
            } else {
                return num_write_watchers;
            }
        }

        constexpr Core::MemoryPermission Update(PageOp write_op, bool update_write = true,
                                                PageOp read_op = PageOp::None,
                                                bool update_read = false) {
            if (update_read) {
                if (read_op == PageOp::Track) {
                    ASSERT_MSG(num_read_watchers == 0, "Too many watchers");
                } else if (read_op == PageOp::Untrack) {
                    ASSERT_MSG(num_read_watchers > 0, "Not enough watchers");
                }
                num_read_watchers += std::to_underlying(read_op);
            }
            if (update_write) {
                if (write_op == PageOp::Track) {
                    ASSERT_MSG(num_write_watchers < 255, "Too many watchers");
                } else if (write_op == PageOp::Untrack) {
                    ASSERT_MSG(num_write_watchers > 0, "Not enough watchers");
                }
                num_write_watchers += std::to_underlying(write_op);
            }
            return Perms();
        }
    };

    static constexpr size_t ADDRESS_BITS = 40;
    static constexpr size_t NUM_ADDRESS_PAGES = 1ULL << (40 - PM_PAGE_BITS);
    static constexpr size_t NUM_ADDRESS_LOCKS = NUM_ADDRESS_PAGES / NUM_REGION_PAGES;
    /// Pages are locked in groups of this many. Protecting memory again on the GPU thread took a
    /// lock for each page of it, and taking and releasing them cost about as much as the rest of
    /// going over the pages.
    static constexpr size_t LOCK_GROUP_BITS = 6;
    inline static Render::Vk::Rasterizer* rasterizer;

    Impl() = default;
    virtual ~Impl() = default;

    virtual void OnMap(VAddr address, size_t size) {
        // No-op
        EnsurePages(address, address + size);
    }

    virtual void OnUnmap(VAddr address, size_t size) {
        // No-op
    }

    virtual void Protect(VAddr address, size_t size, Core::MemoryPermission perms) = 0;

    void EnsurePages(VAddr begin, VAddr end) {
        end = std::min(end, VAddr{1} << ADDRESS_BITS) - 1;
        const size_t start_page = begin >> PM_PAGE_BITS;
        const size_t end_page = end >> PM_PAGE_BITS;
        cached_pages.reserve(start_page, end_page);
        locks.reserve(start_page >> LOCK_GROUP_BITS, end_page >> LOCK_GROUP_BITS);
    }

    /// Groups of pages a thread changing watchers locked, in the order it locked them.
    using LockedGroups = boost::container::small_vector<u64, 16>;

    /// Locks the group of a page, unless it is the group locked last. Pages are visited in
    /// order, so each group is locked once, and in the same order by every thread.
    void LockGroup(u64 page, LockedGroups& locked) {
        const u64 group = page >> LOCK_GROUP_BITS;
        if (locked.empty() || locked.back() != group) {
            locks[group].lock();
            locked.push_back(group);
        }
    }

    void UnlockGroups(const LockedGroups& locked) {
        for (const u64 group : locked) {
            locks[group].unlock();
        }
    }

    /// A protection change is made over at most this many pages left as they were between pages
    /// that change, to make fewer calls. VirtualProtect costs ~0.3 us a call and ~4.5 us a MB even
    /// for pages already protected so, and merging across any gap had the GPU thread protecting
    /// 55-80 MB a frame again in inFAMOUS Second Son's city views to change ~8 MB of it.
    static constexpr u64 MaxMergeGapPages = 16;

    void UpdatePageWatchers(VAddr addr, u64 size, PageOp write_op) {
        const u64 page_start = addr >> PM_PAGE_BITS;
        const u64 page_end = Common::DivCeil(addr + size, PM_PAGE_SIZE);

        Core::MemoryPermission perms{};
        u64 range_begin = page_start;
        u64 range_pages = 0;
        u64 potential_pages = 0;

        const auto release_pending = [&] {
            if (range_pages > 0) {
                Protect(range_begin << PM_PAGE_BITS, range_pages << PM_PAGE_BITS, perms);
                range_pages = 0;
                potential_pages = 0;
            }
        };

        // Iterate requested pages
        const u64 aligned_addr = page_start << PM_PAGE_BITS;
        const u64 aligned_end = page_end << PM_PAGE_BITS;
        if (!rasterizer->IsMapped(aligned_addr, aligned_end - aligned_addr)) {
            LOG_WARNING(Render,
                        "Tracking memory region {:#x} - {:#x} which is not fully GPU mapped.",
                        aligned_addr, aligned_end);
            EnsurePages(aligned_addr, aligned_end);
        }

        LockedGroups locked;
        for (u64 page = page_start; page != page_end; ++page) {
            PageState* state = cached_pages.find(page);
            if (!state) {
                continue;
            }

            LockGroup(page, locked);

            const auto old_perms = state->Perms();
            if (page == page_start) {
                perms = old_perms;
            }

            // Apply the change to the page state
            const auto new_perms = state->Update(write_op);
            if (new_perms != perms) [[unlikely]] {
                // If the protection changed add pending (un)protect action
                release_pending();
                perms = new_perms;
            } else if (range_pages != 0) {
                ++potential_pages;
                if (potential_pages - range_pages > MaxMergeGapPages) {
                    release_pending();
                }
            }

            // If the page must be (un)protected
            if (new_perms != old_perms) {
                if (range_pages == 0) {
                    // Start a new potential range
                    range_begin = page;
                    potential_pages = 1;
                }
                // Extend current range up to potential range
                range_pages = potential_pages;
            }
        }

        // Add pending (un)protect action
        release_pending();

        UnlockGroups(locked);
    }

    /// Read protection of memory the GPU is about to write, made by a thread of its own: the draw
    /// recording thread spent ~0.5 ms a frame in those calls. The watchers change at once and the
    /// page's protection follows from them, whatever they are by then.
    /// Only for pages that are write protected already, so a game write in between still faults
    /// and isn't lost. A game read in between sees memory as it was before the GPU work, which it
    /// can't tell apart until a fence says the work is done: FlushDeferred before that.
    /// INFAMOUS_PROTECT_HELPER=0 turns it off.
    struct DeferredRange {
        u64 page;
        u64 pages;
    };
    std::mutex deferred_mutex;
    std::vector<DeferredRange> deferred;
    std::vector<DeferredRange> deferred_batch;
    alignas(64) std::atomic<u64> deferred_pushed{0};
    alignas(64) std::atomic<u64> deferred_done{0};
    std::atomic<bool> deferred_sleeping{false};
    std::jthread deferred_thread;
    bool deferred_enabled = false;

    void StartDeferredProtects() {
        const char* env = std::getenv("INFAMOUS_PROTECT_HELPER");
        if (env && env[0] == '0') {
            return;
        }
        deferred_enabled = true;
        deferred_thread = std::jthread{[this](std::stop_token token) { DeferredLoop(token); }};
    }

    void StopDeferredProtects() {
        if (deferred_thread.joinable()) {
            deferred_thread.request_stop();
            deferred_pushed.fetch_add(1, std::memory_order_seq_cst);
            deferred_pushed.notify_one();
            deferred_thread.join();
        }
    }

    void PushDeferred(u64 page, u64 pages) {
        {
            std::scoped_lock lock{deferred_mutex};
            deferred.push_back({page, pages});
        }
        deferred_pushed.fetch_add(1, std::memory_order_seq_cst);
        if (deferred_sleeping.load(std::memory_order_seq_cst)) {
            deferred_pushed.notify_one();
        }
    }

    void FlushDeferred() {
        const u64 target = deferred_pushed.load(std::memory_order_seq_cst);
        for (u32 spins = 0; deferred_done.load(std::memory_order_acquire) < target; ++spins) {
            if (spins < 4096) {
                _mm_pause();
            } else {
                std::this_thread::yield();
            }
        }
    }

    void DeferredLoop(std::stop_token token) {
        Common::SetCurrentThreadName("InfamousSecondSon:PageProtect");
        Common::SetCurrentThreadPriority(Common::ThreadPriority::High);
        u64 done = 0;
        while (!token.stop_requested()) {
            u64 pushed = deferred_pushed.load(std::memory_order_seq_cst);
            for (u32 spins = 0; pushed == done && !token.stop_requested(); ++spins) {
                if (spins < 2048) {
                    _mm_pause();
                } else {
                    deferred_sleeping.store(true, std::memory_order_seq_cst);
                    deferred_pushed.wait(done, std::memory_order_seq_cst);
                    deferred_sleeping.store(false, std::memory_order_seq_cst);
                }
                pushed = deferred_pushed.load(std::memory_order_seq_cst);
            }
            if (token.stop_requested()) {
                break;
            }
            {
                std::scoped_lock lock{deferred_mutex};
                std::swap(deferred, deferred_batch);
            }
            // In address order and joined up where they touch, to make fewer calls.
            std::ranges::sort(deferred_batch, {}, &DeferredRange::page);
            for (size_t i = 0; i < deferred_batch.size();) {
                const u64 begin = deferred_batch[i].page;
                u64 end = begin + deferred_batch[i].pages;
                for (++i; i < deferred_batch.size() && deferred_batch[i].page <= end; ++i) {
                    end = std::max(end, deferred_batch[i].page + deferred_batch[i].pages);
                }
                ApplyPagePermissions(begin, end);
            }
            deferred_batch.clear();
            done = pushed;
            deferred_done.store(done, std::memory_order_release);
        }
        // Nothing waits for more once stopped.
        deferred_done.store(~u64{0}, std::memory_order_release);
    }

    /// Protects pages as their watchers say now.
    void ApplyPagePermissions(u64 page_begin, u64 page_end) {
        Core::MemoryPermission perms{};
        u64 run_begin = 0;
        u64 run_pages = 0;
        const auto release = [&] {
            if (run_pages != 0) {
                Protect(run_begin << PM_PAGE_BITS, run_pages << PM_PAGE_BITS, perms);
                run_pages = 0;
            }
        };
        LockedGroups locked;
        for (u64 page = page_begin; page != page_end; ++page) {
            PageState* state = cached_pages.find(page);
            if (!state) {
                release();
                continue;
            }
            LockGroup(page, locked);
            const auto page_perms = state->Perms();
            if (run_pages != 0 && page_perms != perms) {
                release();
            }
            if (run_pages == 0) {
                run_begin = page;
                perms = page_perms;
            }
            ++run_pages;
        }
        release();
        UnlockGroups(locked);
    }

    void UpdatePageWatchersForRegion(VAddr base_addr, const Bounds& bounds,
                                     const RegionBits& write_mask, const RegionBits& read_mask,
                                     PageOp write_op, PageOp read_op) {
        const u64 base_page = base_addr >> PM_PAGE_BITS;
        const u64 page_start = bounds.start_word * PAGES_PER_WORD + bounds.start_page;
        const u64 page_end = bounds.end_word * PAGES_PER_WORD + bounds.end_page + 1;

        Core::MemoryPermission perms{};
        u64 range_begin = base_page + page_start;
        u64 range_pages = 0;
        u64 potential_pages = 0;
        bool range_deferred = false;
        const bool may_defer = deferred_enabled && read_op == PageOp::Track;

        const auto release_pending = [&] {
            if (range_pages > 0) {
                if (range_deferred) {
                    PushDeferred(range_begin, range_pages);
                } else {
                    Protect(range_begin << PM_PAGE_BITS, range_pages << PM_PAGE_BITS, perms);
                }
                range_pages = 0;
                potential_pages = 0;
            }
        };

        LockedGroups locked;
        for (u64 page = page_start; page != page_end; ++page) {
            PageState* state = cached_pages.find(base_page + page);
            if (!state) {
                continue;
            }

            LockGroup(base_page + page, locked);

            const auto old_perms = state->Perms();
            if (page == page_start) {
                perms = old_perms;
            }

            // Apply the change to the page state
            const bool update_write = write_op != PageOp::None && write_mask.GetPage(page);
            const bool update_read = read_op != PageOp::None && read_mask.GetPage(page);
            const auto new_perms = state->Update(write_op, update_write, read_op, update_read);

            if (new_perms != perms) [[unlikely]] {
                // If the protection changed add pending (un)protect action
                release_pending();
                perms = new_perms;
            } else if (range_pages != 0) {
                // If the protection did not change, extend the potential range
                ++potential_pages;
                if (potential_pages - range_pages > MaxMergeGapPages) {
                    release_pending();
                }
            }

            // If the page must be (un)protected
            if (new_perms != old_perms) {
                const bool page_deferred = may_defer && update_read &&
                                           False(old_perms & Core::MemoryPermission::Write);
                if (range_pages != 0 && page_deferred != range_deferred) {
                    release_pending();
                }
                if (range_pages == 0) {
                    // Start a new potential range
                    range_begin = base_page + page;
                    potential_pages = 1;
                    range_deferred = page_deferred;
                }
                // Extend current rango up to potential range
                range_pages = potential_pages;
            }
        }

        // Add pending (un)protect action
        release_pending();

        UnlockGroups(locked);
    }

    struct PageTraits {
        using Entry = PageState;
        static constexpr size_t ADDRESS_SPACE_BITS = ADDRESS_BITS;
        static constexpr size_t L1_BITS = 16;
        static constexpr size_t PAGE_BITS = PM_PAGE_BITS;
        static constexpr bool NULL_CHECK = false;
    };
    Common::MultiLevelPageTable<PageTraits> cached_pages;
    struct MutexTraits {
#ifdef PTHREAD_ADAPTIVE_MUTEX_INITIALIZER_NP
        using Entry = Common::AdaptiveMutex;
#else
        using Entry = std::mutex;
#endif
        static constexpr size_t ADDRESS_SPACE_BITS = ADDRESS_BITS;
        static constexpr size_t L1_BITS = 16;
        static constexpr size_t PAGE_BITS = PM_PAGE_BITS + LOCK_GROUP_BITS;
        static constexpr bool NULL_CHECK = false;
    };
    /// One for each group of pages, see LOCK_GROUP_BITS.
    Common::MultiLevelPageTable<MutexTraits> locks;
};


struct SignalImpl : public PageManager::Impl {
    SignalImpl(Render::Vk::Rasterizer* rasterizer_) : Impl() {
        rasterizer = rasterizer_;

        // Should be called first.
        constexpr auto priority = std::numeric_limits<u32>::min();
        Core::Signals::Instance()->RegisterAccessViolationHandler(GuestFaultSignalHandler,
                                                                  priority);
        StartDeferredProtects();
    }

    ~SignalImpl() override {
        // Its thread calls Protect, which is this class's.
        StopDeferredProtects();
    }

    void Protect(VAddr address, size_t size, Core::MemoryPermission perms) override {
        RENDERER_TRACE;
        const bool gpu_thread = rasterizer->IsGpuSideThread();
        Common::Perf::ScopedStall stall{gpu_thread ? Common::Perf::Stall::PageProtectGpu
                                                   : Common::Perf::Stall::PageProtect};
        if (gpu_thread) {
            using Common::Perf::Counter;
            const bool can_read = True(perms & Core::MemoryPermission::Read);
            const bool can_write = True(perms & Core::MemoryPermission::Write);
            const auto [count, bytes] =
                can_write  ? std::pair{Counter::GpuProtectNone, Counter::GpuProtectNoneBytes}
                : can_read ? std::pair{Counter::GpuProtectWrite, Counter::GpuProtectWriteBytes}
                           : std::pair{Counter::GpuProtectRead, Counter::GpuProtectReadBytes};
            Common::Perf::Count(count);
            Common::Perf::Count(bytes, size);
        }
        if (HotRegionLeftOpen(address, size, perms)) [[unlikely]] {
            return;
        }
        if (gpu_thread && ProtectTallyOn()) [[unlikely]] {
            const auto start = std::chrono::steady_clock::now();
            ProtectNow(address, size, perms);
            TallyProtect(perms, size, std::chrono::steady_clock::now() - start);
            return;
        }
        ProtectNow(address, size, perms);
    }

    /// Ceiling probe, unsafe (INFAMOUS_AB=hot_region_open): in every other 10 s window the hot
    /// fault region (docs/native/roadmap.md) is not write-protected, as if the GPU used it in
    /// place. Game writes there don't fault, and the GPU may read stale copies of it. Measures
    /// what the game's faults there cost the frame. True when it made the protection itself.
    bool HotRegionLeftOpen(VAddr address, size_t size, Core::MemoryPermission perms) {
        static const bool tested = Common::AbTest::Tests("hot_region_open");
        constexpr VAddr HotLo = 0x2edb10000;
        constexpr VAddr HotHi = 0x2edbe0000;
        if (!tested || Common::AbTest::PhaseB() || address >= HotHi || address + size <= HotLo ||
            True(perms & Core::MemoryPermission::Write) ||
            False(perms & Core::MemoryPermission::Read)) {
            // Read protection for readbacks stays: that's GPU-written memory being copied back.
            return false;
        }
        const VAddr lo = std::max<VAddr>(address, HotLo);
        const VAddr hi = std::min<VAddr>(address + size, HotHi);
        if (address < lo) {
            ProtectNow(address, lo - address, perms);
        }
        ProtectNow(lo, hi - lo, Core::MemoryPermission::ReadWrite);
        if (hi < address + size) {
            ProtectNow(hi, address + size - hi, perms);
        }
        return true;
    }

    /// INFAMOUS_PROTECT_TALLY=1: the GPU-side thread's protection changes by what it was doing
    /// (ProtectSource) and kind, logged every 600 frames.
    static bool ProtectTallyOn() {
        static const bool on = [] {
            const char* env = std::getenv("INFAMOUS_PROTECT_TALLY");
            return env && env[0] == '1';
        }();
        return on;
    }

    static void TallyProtect(Core::MemoryPermission perms, size_t size,
                             std::chrono::steady_clock::duration took) {
        struct Cell {
            u64 calls = 0;
            u64 bytes = 0;
            u64 ns = 0;
        };
        static constexpr u32 Kinds = 3; // write protect, read protect, unprotect
        static std::array<std::array<Cell, Kinds>, static_cast<size_t>(ProtectSource::Count)> cells{};
        static u64 last_frame = 0;
        const bool can_read = True(perms & Core::MemoryPermission::Read);
        const bool can_write = True(perms & Core::MemoryPermission::Write);
        const u32 kind = can_write ? 2 : can_read ? 0 : 1;
        auto& cell = cells[static_cast<size_t>(t_protect_source)][kind];
        // Where the "other" ones come from: their call stacks as module offsets, the commonest
        // logged with the tally (llvm-symbolizer --obj=InfamousSecondSon.exe 0x<offset>).
        static std::map<std::array<u64, 6>, u64> stacks;
        if (t_protect_source == ProtectSource::Other && kind == 0) {
            void* frames[10]{};
            const u16 got = RtlCaptureStackBackTrace(2, 10, frames, nullptr);
            static const u64 base = reinterpret_cast<u64>(GetModuleHandleW(nullptr));
            std::array<u64, 6> key{};
            for (u16 i = 0, n = 0; i < got && n < key.size(); ++i) {
                key[n++] = reinterpret_cast<u64>(frames[i]) - base;
            }
            ++stacks[key];
        }
        ++cell.calls;
        cell.bytes += size;
        cell.ns += std::chrono::duration_cast<std::chrono::nanoseconds>(took).count();
        const u64 frame = Common::Perf::FrameNumber();
        if (last_frame == 0) {
            last_frame = frame;
            return;
        }
        if (frame < last_frame + 600) {
            return;
        }
        const double frames = static_cast<double>(frame - last_frame);
        last_frame = frame;
        static constexpr const char* Sources[] = {"other",          "draw read",
                                                  "draw written",   "draw window",
                                                  "dispatch read",  "dispatch written",
                                                  "dispatch window"};
        static constexpr const char* KindNames[] = {"write prot", "read prot", "unprot"};
        std::string text;
        for (size_t s = 0; s < cells.size(); ++s) {
            for (u32 k = 0; k < Kinds; ++k) {
                auto& c = cells[s][k];
                if (c.calls == 0) {
                    continue;
                }
                text += fmt::format("{}{} {}: {:.1f} calls {:.2f} MB {:.3f} ms", text.empty() ? "" : "; ",
                                    Sources[s], KindNames[k], c.calls / frames,
                                    c.bytes / frames / 1048576.0, c.ns / frames / 1e6);
                c = {};
            }
        }
        LOG_INFO(Render, "Protect tally per frame: {}", text);
        std::vector<std::pair<std::array<u64, 6>, u64>> top(stacks.begin(), stacks.end());
        stacks.clear();
        std::ranges::sort(top, [](const auto& a, const auto& b) { return a.second > b.second; });
        for (size_t i = 0; i < std::min<size_t>(top.size(), 6); ++i) {
            const auto& s = top[i].first;
            LOG_INFO(Render, "Protect tally stack {:.1f}/frame: {:#x} {:#x} {:#x} {:#x} {:#x} {:#x}",
                     top[i].second / frames, s[0], s[1], s[2], s[3], s[4], s[5]);
        }
    }

    static void ProtectNow(VAddr address, size_t size, Core::MemoryPermission perms) {
        auto* memory = Core::Memory::Instance();
        auto& impl = memory->GetAddressSpace();
        if (perms == Core::MemoryPermission::Write) [[unlikely]] {
            // Watched for reads but not writes: a race between a copy back and the GPU marking
            // the page again. Fully protected, the next access faults and copies it back.
            static std::atomic<u32> warned{0};
            if (warned.fetch_add(1, std::memory_order_relaxed) < 16) {
                LOG_WARNING(Render, "Write-only protection asked for {:#x} ({:#x} bytes), "
                                    "protected fully instead",
                            address, size);
            }
            perms = Core::MemoryPermission::None;
        }
        impl.Protect(address, size, perms);
    }

    static bool GuestFaultSignalHandler(void* context, void* fault_address) {
        Common::Perf::ScopedStall stall{Common::Perf::Stall::PageFault};
        const auto addr = reinterpret_cast<VAddr>(fault_address);
        const auto size = std::min<u64>(8, PageManager::GetNextPageAddr(addr) - addr);
        // Both threads that record GPU work handle their faults inline. The GPU command thread
        // first waits for the draw recording thread, which may hold the caches.
        const auto is_gpu_thread = rasterizer->IsGpuSideThread();
        if (is_gpu_thread) {
            rasterizer->DrainDrawPipe();
        }
        if (Common::IsWriteError(context)) {
            const VAddr arena_lo = Render::g_particle_arena_lo.load(std::memory_order_relaxed);
            const VAddr arena_hi = Render::g_particle_arena_hi.load(std::memory_order_relaxed);
            const bool in_arena = !is_gpu_thread && addr >= arena_lo && addr < arena_hi;
            const bool dead = in_arena && Render::InParticleDeadHalf(addr, size);
            const auto started = std::chrono::steady_clock::now();
            if (!rasterizer->InvalidateMemory(addr, size, is_gpu_thread)) {
                return false;
            }
            if (in_arena) {
                CountArenaWriteFault(context, addr, arena_lo, dead,
                                     std::chrono::steady_clock::now() - started);
            }
            if (!is_gpu_thread) {
                CountWriteFault(addr);
                Common::Perf::ScopedStall ahead{Common::Perf::Stall::FaultAhead};
                if (!InvalidateBlock(addr)) {
                    InvalidateAhead(addr);
                }
            }
            return true;
        } else {
            if (!rasterizer->ReadMemory(addr, size, is_gpu_thread)) {
                return false;
            }
            if (!is_gpu_thread) {
                Common::Perf::Count(Common::Perf::Counter::ReadFaults);
            }
            return true;
        }
        return false;
    }

    /// Counts a write fault for the perf summary, telling apart faults on pages that faulted
    /// shortly before, which the GPU took a copy of in between, and faults on the page after one
    /// that did, as threads filling a buffer together make. Pages are kept in a small table of
    /// the last frames' faults, which only has to be right most of the time.
    static void CountWriteFault(VAddr addr) {
        static constexpr size_t NumEntries = 8192;
        static std::array<std::atomic<u64>, NumEntries> recent{};
        const u64 frame = Common::Perf::FrameNumber() & 0xFFFF;
        const auto faulted_lately = [frame](u64 page) {
            const u64 entry = recent[page % NumEntries].load(std::memory_order_relaxed);
            return (entry >> 16) == page && ((frame - (entry & 0xFFFF)) & 0xFFFF) <= 1;
        };
        const u64 page = addr >> PageManager::PM_PAGE_BITS;
        Common::Perf::Count(Common::Perf::Counter::WriteFaults);
        if (faulted_lately(page)) {
            Common::Perf::Count(Common::Perf::Counter::WriteFaultsRepeated);
        } else if (faulted_lately(page - 1)) {
            Common::Perf::Count(Common::Perf::Counter::WriteFaultsFollowing);
        }
        recent[page % NumEntries].store(page << 16 | frame, std::memory_order_relaxed);
        CountFaultBlock(addr);
    }

    /// The game's write faults in the particle arena, by where in a half they land, which half,
    /// and the game code making them, the costliest named every 600 frames. On a GPU-limited
    /// machine (11-17) one 64 KB block at the same place in both halves took about half the main
    /// thread's waits for copies back: this says whether those writes are the refill of the dead
    /// half (whose GPU data needn't be waited for) or writes to GPU output the game still uses.
    static void CountArenaWriteFault(void* context, VAddr addr, VAddr arena_lo, bool dead,
                                     std::chrono::steady_clock::duration took) {
        static constexpr u64 ReportFrames = 600;
        static constexpr u64 Half = 0x1E00000ULL;
        struct Key {
            u64 block;   // 64 KB block offset within its half
            u64 code;    // eboot offset of the faulting code, or of the nearest caller in it
            u8 half;     // 0 the half being refilled, 1 the other, 2 unknown
            u8 dead;     // the refilled half was still marked dead at the fault
            u8 direct;   // the faulting instruction itself is in the eboot
            auto operator<=>(const Key&) const = default;
        };
        struct Entry {
            u64 faults = 0;
            u64 ns = 0;
        };
        static std::mutex mutex;
        static std::map<Key, Entry> entries;
        static u64 last_report = 0;

        const uintptr_t eboot = MemoryPatcher::g_eboot_address;
        const u64 eboot_size = MemoryPatcher::g_eboot_image_size;
        const auto in_eboot = [&](u64 value) {
            return eboot != 0 && value >= eboot && value < eboot + eboot_size;
        };
        Key key{};
        const u64 offset = addr - arena_lo;
        key.block = (offset % Half) & ~u64{0xFFFF};
        const VAddr refill = Render::g_particle_refill_half.load(std::memory_order_relaxed);
        key.half = refill == 0 ? 2 : (addr >= refill && addr < refill + Half ? 0 : 1);
        key.dead = dead;
        const u64 rip = reinterpret_cast<u64>(Common::GetRip(context));
        if (in_eboot(rip)) {
            key.code = rip - eboot;
            key.direct = 1;
        } else {
            // A library copy (memcpy): the first return address on the stack into the eboot.
            const auto* stack = reinterpret_cast<const u64*>(
                static_cast<EXCEPTION_POINTERS*>(context)->ContextRecord->Rsp);
            for (int i = 0; stack && i < 32; ++i) {
                if (in_eboot(stack[i])) {
                    key.code = stack[i] - eboot;
                    break;
                }
            }
        }

        const u64 frame = Common::Perf::FrameNumber();
        std::scoped_lock lock{mutex};
        auto& entry = entries[key];
        ++entry.faults;
        entry.ns += std::chrono::duration_cast<std::chrono::nanoseconds>(took).count();
        if (last_report == 0) {
            last_report = frame;
            return;
        }
        if (frame < last_report + ReportFrames) {
            return;
        }
        const double frames = static_cast<double>(frame - last_report);
        last_report = frame;
        std::vector<std::pair<Key, Entry>> top(entries.begin(), entries.end());
        entries.clear();
        u64 total_ns = 0;
        u64 total_faults = 0;
        for (const auto& [k, e] : top) {
            total_ns += e.ns;
            total_faults += e.faults;
        }
        const size_t shown = std::min<size_t>(top.size(), 8);
        std::partial_sort(top.begin(), top.begin() + shown, top.end(),
                          [](const auto& a, const auto& b) { return a.second.ns > b.second.ns; });
        static constexpr const char* HalfNames[] = {"refilled", "other", "unknown"};
        std::string text;
        for (size_t i = 0; i < shown; ++i) {
            const auto& [k, e] = top[i];
            text += fmt::format("{}+{:#x} {} half{}, eboot+{:#x}{}: {:.2f} a frame, {:.2f} ms "
                                "a frame",
                                i ? "; " : "", k.block, HalfNames[k.half],
                                k.dead ? " (dead)" : "", k.code, k.direct ? "" : " (caller)",
                                static_cast<double>(e.faults) / frames,
                                static_cast<double>(e.ns) / frames / 1e6);
        }
        LOG_INFO(Render,
                 "Particle arena write faults: {:.1f} a frame, {:.2f} ms a frame; by place in "
                 "a half, half, code: {}",
                 static_cast<double>(total_faults) / frames,
                 static_cast<double>(total_ns) / frames / 1e6, text);
    }

    /// Game write faults by 64 KB block, the busiest named every 600 frames: says which memory
    /// outside the heap and particle arena (opened a block at a time, InvalidateBlock) faults
    /// often enough to be worth opening the same way.
    static void CountFaultBlock(VAddr addr) {
        static constexpr size_t NumEntries = 4096;
        static constexpr u64 ReportFrames = 600;
        static std::array<std::atomic<u64>, NumEntries> blocks{};
        static std::atomic<u64> last_report{0};
        static std::mutex report_mutex;
        const u64 block = addr >> 16;
        auto& entry = blocks[(block ^ (block >> 12)) % NumEntries];
        u64 seen = entry.load(std::memory_order_relaxed);
        // Upper 40 bits the block, lower 24 its faults; another block taking the entry restarts it.
        if ((seen >> 24) == block) {
            entry.fetch_add(1, std::memory_order_relaxed);
        } else {
            entry.store(block << 24 | 1, std::memory_order_relaxed);
        }
        const u64 frame = Common::Perf::FrameNumber();
        u64 last = last_report.load(std::memory_order_relaxed);
        if (frame < last + ReportFrames || !last_report.compare_exchange_strong(last, frame)) {
            return;
        }
        std::unique_lock lock{report_mutex, std::try_to_lock};
        if (!lock || last == 0) {
            return;
        }
        std::vector<std::pair<u64, u64>> top;
        u64 total = 0;
        for (auto& e : blocks) {
            const u64 value = e.exchange(0, std::memory_order_relaxed);
            const u64 count = value & 0xFFFFFF;
            total += count;
            if (count != 0) {
                top.emplace_back(count, value >> 24);
            }
        }
        const size_t shown = std::min<size_t>(top.size(), 10);
        std::partial_sort(top.begin(), top.begin() + shown, top.end(), std::greater{});
        std::string text;
        for (size_t i = 0; i < shown; ++i) {
            text += fmt::format("{}{:#x} {:.1f}", i ? ", " : "", top[i].second << 16,
                                static_cast<double>(top[i].first) / (frame - last));
        }
        LOG_INFO(Render, "Write faults a frame by 64 KB block ({:.1f} in all, {} blocks): {}",
                 static_cast<double>(total) / (frame - last), top.size(), text);
    }

    /// A thread filling a buffer faults on every page of it, a million times every ten seconds
    /// in inFAMOUS Second Son, with its threads spending seconds in the handler. Once a thread
    /// faults on a few pages in a row, the pages ahead of it are marked CPU modified along with
    /// the one it faulted on, more of them the longer it keeps going, so it faults once a block.
    /// Pages it stops short of are only uploaded again, which costs less than the faults saved.
    /// inFAMOUS Second Son writes ~1,200 pages of its per-frame heap and its particle arena a
    /// frame, in blocks of 64 KB: a write fault there opens its whole block (when the GPU holds
    /// none of it), so the next writes to the block don't fault. Extra dirty pages only cost
    /// uploads of unchanged bytes. INFAMOUS_HEAP_WRITE_BLOCK=0 turns it off.
    static bool InvalidateBlock(VAddr addr) {
        static constexpr u64 Block = 64_KB;
        static constexpr VAddr HeapLo = 0x248000000ULL;
        static constexpr VAddr HeapHi = 0x269e00000ULL;
        static const bool enabled = [] {
            const char* env = std::getenv("INFAMOUS_HEAP_WRITE_BLOCK");
            return !(env && env[0] == '0');
        }();
        const VAddr arena_lo = Render::g_particle_arena_lo.load(std::memory_order_relaxed);
        const VAddr arena_hi = Render::g_particle_arena_hi.load(std::memory_order_relaxed);
        const bool in_heap = addr >= HeapLo && addr < HeapHi;
        const bool in_arena = addr >= arena_lo && addr < arena_hi;
        if (!enabled || (!in_heap && !in_arena)) {
            return false;
        }
        // A heap block written again within two frames is a part the game fills every frame: its
        // neighbours open with it, for fewer faults and fewer page protects a frame.
        // Opt-in, INFAMOUS_HEAP_BLOCK_GROW=1: faults halved (163 to 85 a frame) but in-order upload stops went from 0 to 6 a frame, parts' uploads from 409 to 660 and more frames took over 25 ms (11-06 log), and the draw thread is the limit.
        static constexpr u64 GrownBlock = 256_KB;
        static const bool grow = [] {
            const char* env = std::getenv("INFAMOUS_HEAP_BLOCK_GROW");
            return env && env[0] == '1';
        }();
        static std::array<std::atomic<u32>, 4096> faulted_in{};
        const u32 frame = static_cast<u32>(Common::Perf::FrameNumber());
        auto& seen = faulted_in[(addr / Block) % faulted_in.size()];
        const u32 last = seen.exchange(frame, std::memory_order_relaxed);
        const u64 open = grow && AB_TEST_ON("heap_block_grow") && in_heap && last != 0 &&
                                 frame - last <= 2
                             ? GrownBlock
                             : Block;
        const VAddr block = Common::AlignDown(addr, open);
        rasterizer->InvalidateBuffersAhead(block, open);
        if (open != Block) {
            // Left closed if the GPU holds any of it: its own block still opens.
            const VAddr own = Common::AlignDown(addr, Block);
            rasterizer->InvalidateBuffersAhead(own, Block);
        }
        return true;
    }

    static void InvalidateAhead(VAddr addr) {
        static constexpr u32 MinRun = 2;
        static constexpr u64 MaxPagesAhead = 16;
        thread_local u64 last_page = 0;
        thread_local u32 run = 0;
        const u64 page = addr >> PageManager::PM_PAGE_BITS;
        run = page == last_page + 1 ? run + 1 : 0;
        last_page = page;
        if (run < MinRun) {
            return;
        }
        const u64 pages_ahead =
            std::min<u64>(u64{4} << std::min<u32>(run - MinRun, 2), MaxPagesAhead);
        rasterizer->InvalidateBuffersAhead((page + 1) << PageManager::PM_PAGE_BITS,
                                           pages_ahead << PageManager::PM_PAGE_BITS);
        // The next fault of the thread going on is on the page after them.
        last_page = page + pages_ahead;
    }
};

PageManager::PageManager(Render::Vk::Rasterizer* rasterizer_) {
    impl = std::make_unique<SignalImpl>(rasterizer_);
}

PageManager::~PageManager() = default;

void PageManager::OnGpuMap(VAddr address, size_t size) {
    impl->OnMap(address, size);
}

void PageManager::OnGpuUnmap(VAddr address, size_t size) {
    impl->OnUnmap(address, size);
}

void PageManager::FlushDeferredProtects() const {
    impl->FlushDeferred();
}

void PageManager::UpdatePageWatchers(VAddr addr, u64 size, PageOp write_op) const {
    impl->UpdatePageWatchers(addr, size, write_op);
}

void PageManager::UpdatePageWatchersForRegion(VAddr base_addr, const Bounds& bounds,
                                              const RegionBits& write_mask,
                                              const RegionBits& read_mask, PageOp write_op,
                                              PageOp read_op) const {
    impl->UpdatePageWatchersForRegion(base_addr, bounds, write_mask, read_mask, write_op, read_op);
}

} // namespace Render
