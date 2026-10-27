// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <utility>
#include <boost/container/small_vector.hpp>
#include "common/adaptive_mutex.h"
#include "common/assert.h"
#include "common/debug.h"
#include "common/div_ceil.h"
#include "common/error.h"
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

        const auto release_pending = [&] {
            if (range_pages > 0) {
                Protect(range_begin << PM_PAGE_BITS, range_pages << PM_PAGE_BITS, perms);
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
                if (range_pages == 0) {
                    // Start a new potential range
                    range_begin = base_page + page;
                    potential_pages = 1;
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
        auto* memory = Core::Memory::Instance();
        auto& impl = memory->GetAddressSpace();
        ASSERT_MSG(perms != Core::MemoryPermission::Write,
                   "Attempted to protect region as write-only which is not a valid permission");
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
            if (!rasterizer->InvalidateMemory(addr, size, is_gpu_thread)) {
                return false;
            }
            if (!is_gpu_thread) {
                CountWriteFault(addr);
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
        const VAddr block = Common::AlignDown(addr, Block);
        rasterizer->InvalidateBuffersAhead(block, Block);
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
