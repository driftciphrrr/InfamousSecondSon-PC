// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <bit>
#include <cstdlib>
#include <utility>

#include "common/ab_test.h"
#include "common/adaptive_mutex.h"
#include "common/perf_profiler.h"
#include "common/types.h"
#include "core/emulator_settings.h"
#include "render/buffer_cache/region_definitions.h"
#include "render/page_manager.h"

namespace Render {

#ifdef PTHREAD_ADAPTIVE_MUTEX_INITIALIZER_NP
using LockType = Common::AdaptiveMutex;
#else
using LockType = std::mutex;
#endif

/// Changes each time pages are newly marked modified from the CPU, or memory that may hold such
/// pages comes into use, so uploading all of it again can be skipped when nothing changed since.
inline std::atomic<u64> cpu_modified_generation{};

/// Changes each time pages stop being GPU modified (copied back, dropped) or a copy back is
/// recorded: what BufferCache's written binding memo depends on besides the CPU side.
inline std::atomic<u64> gpu_cleared_generation{};

/// Pages newly marked modified from the CPU are kept as rewritten for this many frames, and up to
/// twice as many.
constexpr u64 REWRITE_PERIOD_FRAMES = 16;

/// The period pages newly marked modified from the CPU now are kept for.
inline u32 CurrentRewritePeriod() {
    return static_cast<u32>(Common::Perf::FrameNumber() / REWRITE_PERIOD_FRAMES);
}

/// Hot pages: pages the CPU rewrote in two rewrite periods in a row are left unprotected and
/// marked modified when uploaded, instead of protected again. In inFAMOUS Second Son's city views
/// ~1200 pages a frame were protected again after upload, ~2 us a call (the GPU thread's
/// costliest line, 13%), and the game faulted on nearly half of them again within a frame.
/// Left modified, they are copied again when next used, but at most once between two points
/// where the CPU may have written for the GPU (a new submission, or a WaitRegMem): hot_page_epoch,
/// bumped there by the GPU command thread (not for indirect buffers, which are part of the same
/// submission).
/// The first version counted a page hot once it was written in the last 16-32 frames, so every
/// page the game streamed in was, and bumped the epoch for each indirect buffer too: it copied
/// 28 GB per 10 s instead of 2.9 and lost fps. Now, besides the stricter test, at most
/// MaxHotPagesPerFrame pages a frame are left so; past that pages are uploaded and protected as
/// before, so it can't cost more than that much copying.
/// While hot, a page's rewrite marks are renewed when it is uploaded, except in every fourth
/// period, after which it is protected again and only becomes hot again if the CPU still writes
/// it in two periods in a row.
/// It trades GPU time for CPU time: on the rooftop benchmark it gave the GPU command thread ~6%
/// more frames (49.6 vs 46.6 fps), but the host GPU took 13.5 ms a frame instead of 9.6. A page
/// copied again is copied after draws in the same command buffer read it, so it can't go in the
/// upload command buffer: it is recorded in order, ending the render pass (~620 render passes a
/// frame instead of ~230, ~860 barriers instead of ~450). So it is only used while the host GPU
/// has room (Common::Perf::HostGpuBound), and pages left hot when that changes are protected at
/// their next upload as usual. INFAMOUS_HOT_PAGES=0 (settings.ini [Advanced] hot_pages = false)
/// turns it off. Read on first use, after the settings have set the environment.
inline bool HotPagesEnabled() {
    static const bool enabled = [] {
        const char* env = std::getenv("INFAMOUS_HOT_PAGES");
        return !env || env[0] != '0';
    }();
    return enabled && !Common::Perf::HostGpuBound() && AB_TEST_ON("hot_pages");
}
inline std::atomic<u64> hot_page_epoch{1};
/// Pages left unprotected so, and copies of them skipped as already made in the epoch.
inline std::atomic<u64> hot_pages_left_unprotected{};
inline std::atomic<u64> hot_pages_copy_skipped{};
/// Times the frame's budget ran out.
inline std::atomic<u64> hot_pages_over_budget{};

/// 8 MB of copies a frame.
constexpr u64 MaxHotPagesPerFrame = 2048;
inline std::atomic<u64> hot_budget_frame{};
inline std::atomic<u64> hot_budget_used{};

/// Pages that may still be left hot in this frame.
inline u64 HotPagesLeftInFrame() {
    const u64 frame = Common::Perf::FrameNumber();
    if (hot_budget_frame.load(std::memory_order_relaxed) != frame) {
        hot_budget_frame.store(frame, std::memory_order_relaxed);
        hot_budget_used.store(0, std::memory_order_relaxed);
    }
    const u64 used = hot_budget_used.load(std::memory_order_relaxed);
    return used < MaxHotPagesPerFrame ? MaxHotPagesPerFrame - used : 0;
}

inline void BumpHotPageEpoch() {
    hot_page_epoch.fetch_add(1, std::memory_order_relaxed);
}
/// Bumped by the command processor's own memory writes (WRITE_DATA, DMA_DATA), in order with the
/// draws: a small buffer copied for a draw is reused by later draws only within one such span
/// (BufferCache::CopyToStream).
inline std::atomic<u64> stream_write_epoch{0};
inline void BumpStreamWriteEpoch() {
    stream_write_epoch.fetch_add(1, std::memory_order_relaxed);
}

/**
 * Allows tracking CPU and GPU modification of pages in a contigious virtual address region.
 * Information is stored in bitsets for spacial locality and fast update of single pages.
 */
class RegionManager {
public:
    explicit RegionManager(PageManager* tracker_, VAddr cpu_addr_)
        : tracker{tracker_}, cpu_addr{cpu_addr_},
          readbacks_mode{EmulatorSettings.GetReadbacksMode()} {
        cpu.Fill(~0ULL);
        gpu.Fill(0ULL);
        cpu_words.store(~0ULL, std::memory_order_relaxed);
        gpu_words.store(0, std::memory_order_relaxed);
    }
    explicit RegionManager() = default;

    void SetCpuAddress(VAddr new_cpu_addr) {
        cpu_addr = new_cpu_addr;
    }

    static constexpr Bounds GetBounds(u64 offset, u64 size) {
        const u64 end_address = offset + size - 1;
        return Bounds{
            .start_word = offset / BYTES_PER_WORD,
            .start_page = (offset) / BYTES_PER_PAGE,
            .end_word = end_address / BYTES_PER_WORD,
            .end_page = (end_address) / BYTES_PER_PAGE,
        };
    }

    static constexpr std::pair<u64, u64> GetMasks(u64 start_page, u64 end_page) {
        const u64 start_mask = ~u64{0} << (start_page & (PAGES_PER_WORD - 1));
        const u64 end_mask = ~u64{0} >> (63 - (end_page & (PAGES_PER_WORD - 1)));
        return std::make_pair(start_mask, end_mask);
    }

    static constexpr void IterateWords(Bounds bounds, auto&& func) {
        const auto [start_word, start_page, end_word, end_page] = bounds;
        const auto [start_mask, end_mask] = GetMasks(start_page, end_page);
        if (start_word == end_word) [[likely]] {
            func(start_word, start_mask & end_mask);
        } else {
            func(start_word, start_mask);
            for (s64 i = start_word + 1; i < end_word; ++i) {
                func(i, ~0ULL);
            }
            func(end_word, end_mask);
        }
    }

    static constexpr void IteratePages(u64 word, auto&& func) {
        u64 offset{};
        while (word != 0) {
            const u64 empty_bits = std::countr_zero(word);
            offset += empty_bits;
            word >>= empty_bits;
            const u64 set_bits = std::countr_one(word);
            func(offset, set_bits);
            word = set_bits < PAGES_PER_WORD ? (word >> set_bits) : 0;
            offset += set_bits;
        }
    }

    template <StateOp cpu_op, StateOp gpu_op, bool locked = true>
    void ChangeRegionState(u64 offset, u64 size) {
        RegionBits write_prot;
        RegionBits read_prot;
        auto bounds = GetBounds(offset, size);
        Bounds watcher_bounds;
        if (NothingToClear<cpu_op, gpu_op>(bounds)) {
            return;
        }
        if constexpr (locked) {
            mutex.lock();
        }
        IterateWords(bounds, [&](u64 index, u64 mask) {
            UpdateStateAndProtection<cpu_op, gpu_op>(write_prot, read_prot, index, mask);
        });
        const auto write_op = GetPageOp<Type::CPU>(cpu_op);
        const auto read_op = GetPageOp<Type::GPU>(gpu_op);
        if (GetWatcherBounds(bounds, write_op, read_op, write_prot, read_prot, watcher_bounds)) {
            tracker->UpdatePageWatchersForRegion(cpu_addr, watcher_bounds, write_prot, read_prot,
                                                 write_op, read_op);
        }
        if constexpr (locked) {
            mutex.unlock();
        }
    }

    template <Type type, StateOp cpu_op, StateOp gpu_op, bool locked = true>
    void ForEachModifiedRange(u64 offset, s64 size, auto&& func) {
        auto& state = GetRegionBits<type>();
        RegionBits write_prot;
        RegionBits read_prot;
        u64 start_page{};
        u64 end_page{};
        auto bounds = GetBounds(offset, size);
        Bounds watcher_bounds;
        // Buffers bound for every draw are usually clean, and walking their bits for nothing
        // took a good part of the GPU thread's time. This is checked before taking the lock:
        // game threads hold it while their page faults change page protection, and the GPU
        // thread spent a tenth of its time taking it or waiting on them. Pages a game thread
        // marks right after this check are found by the next look, as they would be if it had
        // taken the lock first.
        if ((GetRegionWords<type>() & WordsMask(bounds)) == 0 &&
            NothingToClear<cpu_op, gpu_op>(bounds)) {
            return;
        }
        if constexpr (locked) {
            mutex.lock();
        }
        // Uploads of memory the GPU only reads may leave hot pages modified (see hot_pages).
        constexpr bool hot_upload =
            type == Type::CPU && cpu_op == StateOp::Clear && gpu_op != StateOp::Set;
        u32 period{};
        u64 hot_left{};
        u64 hot_budget{};
        // Counted here and added to the totals once, rather than for each word.
        u64 hot_skipped{};
        u64 hot_over_budget{};
        bool hot_enabled{};
        if constexpr (hot_upload) {
            hot_enabled = HotPagesEnabled();
            if (hot_enabled) {
                period = CurrentRewritePeriod();
                hot_budget = HotPagesLeftInFrame();
                const u64 epoch = hot_page_epoch.load(std::memory_order_relaxed);
                if (hot_copied_epoch != epoch) {
                    hot_copied_epoch = epoch;
                    hot_copied.Fill(0);
                }
            }
        }
        IterateWords(bounds, [&](u64 index, u64 mask) {
            const u64 base_page = index * PAGES_PER_WORD;
            u64 word = state[index] & mask;
            if constexpr (hot_upload) {
                // Rewritten in two periods in a row: the marks of the period last marked and
                // of the one before, if that was this period or the last.
                const u32 marked = rewrite_period.load(std::memory_order_relaxed);
                u64 hot{};
                if (hot_enabled && (marked == period || marked + 1 == period)) {
                    hot = rewritten_now[index] & rewritten_before[index] & word & ~gpu[index];
                }
                // Already copied in this epoch: what the CPU wrote since is for later commands.
                const u64 skipped = hot & hot_copied[index];
                u64 fresh = hot & ~skipped;
                if (fresh != 0) {
                    const u64 count = std::popcount(fresh);
                    if (count > hot_budget) {
                        // Over the frame's budget: uploaded and protected as before.
                        ++hot_over_budget;
                        fresh = 0;
                    } else {
                        hot_budget -= count;
                        hot_left += count;
                    }
                }
                hot = skipped | fresh;
                if (hot != 0) {
                    hot_copied[index] |= fresh;
                    hot_skipped += std::popcount(skipped);
                    // Left modified and unprotected; only the rest is cleared and protected.
                    UpdateStateAndProtection<cpu_op, gpu_op>(write_prot, read_prot, index,
                                                             mask & ~hot);
                    // Kept hot while used, but not in every fourth period, so pages the CPU no
                    // longer writes are protected again before long.
                    if (fresh != 0 && period % 4 != 0) {
                        MarkRewritten(index, fresh);
                    }
                    word &= ~skipped;
                } else {
                    UpdateStateAndProtection<cpu_op, gpu_op>(write_prot, read_prot, index, mask);
                }
            } else {
                UpdateStateAndProtection<cpu_op, gpu_op>(write_prot, read_prot, index, mask);
            }
            IteratePages(word, [&](u64 pages_offset, u64 pages_size) {
                if (end_page == base_page + pages_offset) {
                    end_page += pages_size;
                    return;
                }
                if (end_page) {
                    func(cpu_addr + start_page * BYTES_PER_PAGE,
                         (end_page - start_page) * BYTES_PER_PAGE);
                }
                start_page = base_page + pages_offset;
                end_page = start_page + pages_size;
            });
        });
        if (end_page) {
            func(cpu_addr + start_page * BYTES_PER_PAGE, (end_page - start_page) * BYTES_PER_PAGE);
        }
        if constexpr (hot_upload) {
            if (hot_skipped != 0) {
                hot_pages_copy_skipped.fetch_add(hot_skipped, std::memory_order_relaxed);
            }
            if (hot_over_budget != 0) {
                hot_pages_over_budget.fetch_add(hot_over_budget, std::memory_order_relaxed);
            }
            if (hot_left != 0) {
                hot_pages_left_unprotected.fetch_add(hot_left, std::memory_order_relaxed);
                hot_budget_used.fetch_add(hot_left, std::memory_order_relaxed);
                // The CPU may change them again without a fault telling anyone.
                cpu_modified_generation.fetch_add(1, std::memory_order_release);
            }
        }
        const auto write_op = GetPageOp<Type::CPU>(cpu_op);
        const auto read_op = GetPageOp<Type::GPU>(gpu_op);
        if (GetWatcherBounds(bounds, write_op, read_op, write_prot, read_prot, watcher_bounds)) {
            tracker->UpdatePageWatchersForRegion(cpu_addr, watcher_bounds, write_prot, read_prot,
                                                 write_op, read_op);
        }
        if constexpr (locked) {
            mutex.unlock();
        }
    }

    template <Type type>
    bool IsRegionModified(u64 offset, u64 size) noexcept {
        auto& state = GetRegionBits<type>();
        if ((GetRegionWords<type>() & WordsMask(GetBounds(offset, size))) == 0) {
            return false;
        }
        const auto [start_word, start_page, end_word, end_page] = GetBounds(offset, size);
        const auto [start_mask, end_mask] = GetMasks(start_page, end_page);
        if (start_word == end_word) [[likely]] {
            return state[start_word] & (start_mask & end_mask);
        } else {
            if (state[start_word] & start_mask) {
                return true;
            }
            for (s64 i = start_word + 1; i < end_word; ++i) {
                if (state[i]) {
                    return true;
                }
            }
            return state[end_word] & end_mask;
        }
    }

    /// Returns true if every page of a region the CPU modified is a hot page already copied in the
    /// current hot page epoch, so the GPU copy is as current as an upload would make it. GPU
    /// thread only, without the lock: only it changes hot_copied.
    bool IsRegionHotCopied(u64 offset, u64 size) const noexcept {
        if (hot_copied_epoch != hot_page_epoch.load(std::memory_order_relaxed)) {
            return false;
        }
        bool copied = true;
        IterateWords(GetBounds(offset, size), [&](u64 index, u64 mask) {
            copied &= (cpu[index] & mask & ~hot_copied[index]) == 0;
        });
        return copied;
    }

    /// Returns true if all of a region is modified from the CPU.
    bool IsRegionFullyCpuModified(u64 offset, u64 size) const noexcept {
        bool full = true;
        IterateWords(GetBounds(offset, size),
                     [&](u64 index, u64 mask) { full &= (cpu[index] & mask) == mask; });
        return full;
    }

    /// Returns true if pages of a region were newly marked modified from the CPU in the period or
    /// the one before. Read without the lock, so it may miss marks made meanwhile.
    bool IsRegionRewritten(u64 offset, u64 size, u32 period) const noexcept {
        const u32 marked = rewrite_period.load(std::memory_order_relaxed);
        if (marked != period && marked + 1 != period) {
            return false;
        }
        bool rewritten = false;
        IterateWords(GetBounds(offset, size), [&](u64 index, u64 mask) {
            const u64 bits =
                rewritten_now[index] | (marked == period ? rewritten_before[index] : 0);
            rewritten |= (bits & mask) != 0;
        });
        return rewritten;
    }

    void Lock(const Bounds& bounds) noexcept {
        mutex.lock();
    }

    void Unlock(const Bounds& bounds) noexcept {
        mutex.unlock();
    }

private:
    /// Bits for the words in the bounds, in the layout of cpu_words and gpu_words.
    static constexpr u64 WordsMask(const Bounds& bounds) {
        static_assert(NUM_REGION_WORDS == 64);
        return (~0ULL << bounds.start_word) & (~0ULL >> (63 - bounds.end_word));
    }

    /// Notes pages newly marked modified from the CPU. With the lock held.
    void MarkRewritten(u64 index, u64 pages) {
        const u32 period = CurrentRewritePeriod();
        const u32 marked = rewrite_period.load(std::memory_order_relaxed);
        if (marked != period) {
            if (marked + 1 == period) {
                rewritten_before = rewritten_now;
            } else {
                rewritten_before.Fill(0);
            }
            rewritten_now.Fill(0);
            rewrite_period.store(period, std::memory_order_relaxed);
        }
        rewritten_now[index] |= pages;
    }

    /// Only changed with the lock held, but read without it.
    static void SetWordBit(std::atomic<u64>& words, u64 index, bool dirty) {
        const u64 old_words = words.load(std::memory_order_relaxed);
        words.store(dirty ? old_words | (1ULL << index) : old_words & ~(1ULL << index),
                    std::memory_order_relaxed);
    }

    /// Returns true if the operations can only clear bits, and none are set in the bounds, so
    /// applying them changes nothing.
    template <StateOp cpu_op, StateOp gpu_op>
    bool NothingToClear(const Bounds& bounds) const {
        if constexpr (cpu_op == StateOp::Set || gpu_op == StateOp::Set) {
            return false;
        }
        u64 words{};
        if constexpr (cpu_op == StateOp::Clear) {
            words |= cpu_words.load(std::memory_order_relaxed);
        }
        if constexpr (gpu_op == StateOp::Clear) {
            words |= gpu_words.load(std::memory_order_relaxed);
        }
        return (words & WordsMask(bounds)) == 0;
    }

    template <StateOp cpu_op, StateOp gpu_op>
    void UpdateStateAndProtection(RegionBits& write_prot, RegionBits& read_prot, u64 index,
                                  u64 mask) {
        if constexpr (cpu_op != StateOp::None) {
            const u64 prev = cpu[index];
            if constexpr (cpu_op == StateOp::Clear) {
                cpu[index] &= ~mask;
            } else {
                cpu[index] |= mask;
            }
            SetWordBit(cpu_words, index, cpu[index] != 0);
            write_prot[index] = (cpu[index] ^ prev) & mask;
            if constexpr (cpu_op == StateOp::Set) {
                if (write_prot[index] != 0) {
                    cpu_modified_generation.fetch_add(1, std::memory_order_release);
                    MarkRewritten(index, write_prot[index]);
                }
            }
        }
        if constexpr (gpu_op != StateOp::None) {
            const u64 prev = gpu[index];
            if constexpr (gpu_op == StateOp::Clear) {
                gpu[index] &= ~mask;
            } else {
                gpu[index] |= mask;
            }
            SetWordBit(gpu_words, index, gpu[index] != 0);
            read_prot[index] = (gpu[index] ^ prev) & mask;
            if constexpr (gpu_op == StateOp::Clear) {
                if (read_prot[index] != 0) {
                    gpu_cleared_generation.fetch_add(1, std::memory_order_release);
                }
            }
        }
    }

    /// Finds the pages in the bounds whose watchers change. Only changes that come with a page
    /// operation count: with GPU readbacks off, newly GPU modified pages need none, and walking
    /// every page of a written buffer for them took locks on each for nothing.
    static bool GetWatcherBounds(const Bounds& bounds, PageOp write_op, PageOp read_op,
                                 RegionBits& write_prot, RegionBits& read_prot,
                                 Bounds& watcher_bounds) {
        const bool use_write = write_op != PageOp::None;
        const bool use_read = read_op != PageOp::None;
        if (!use_write && !use_read) {
            return false;
        }
        const auto prot = [&](u64 index) {
            u64 word{};
            if (use_write) {
                word |= write_prot[index];
            }
            if (use_read) {
                word |= read_prot[index];
            }
            return word;
        };
        u64 start_word = bounds.start_word;
        while (prot(start_word) == 0) {
            if (start_word == bounds.end_word) {
                return false;
            }
            ++start_word;
        }
        u64 end_word = bounds.end_word;
        while (prot(end_word) == 0) {
            --end_word;
        }
        const u64 start_prot = prot(start_word);
        const u64 end_prot = prot(end_word);
        watcher_bounds = Bounds{
            .start_word = start_word,
            .start_page = static_cast<u64>(std::countr_zero(start_prot)),
            .end_word = end_word,
            .end_page = PAGES_PER_WORD - std::countl_zero(end_prot) - 1,
        };
        return true;
    }

    template <Type type>
        requires(std::popcount(std::to_underlying(type)) == 1)
    constexpr PageOp GetPageOp(StateOp state_op) {
        if constexpr (type == Type::CPU) {
            if (state_op == StateOp::Set) {
                return PageOp::Untrack;
            } else if (state_op == StateOp::Clear) {
                return PageOp::Track;
            }
        } else if (type == Type::GPU && readbacks_mode == GpuReadbacksMode::Precise) {
            if (state_op == StateOp::Set) {
                return PageOp::Track;
            } else if (state_op == StateOp::Clear) {
                return PageOp::Untrack;
            }
        }
        return PageOp::None;
    }

    template <Type type>
        requires(std::popcount(std::to_underlying(type)) == 1)
    u64 GetRegionWords() const noexcept {
        if constexpr (type == Type::CPU) {
            return cpu_words.load(std::memory_order_relaxed);
        } else {
            return gpu_words.load(std::memory_order_relaxed);
        }
    }

    template <Type type>
        requires(std::popcount(std::to_underlying(type)) == 1)
    RegionBits& GetRegionBits() noexcept {
        if constexpr (type == Type::CPU) {
            return cpu;
        } else if constexpr (type == Type::GPU) {
            return gpu;
        }
    }

    PageManager* tracker;
    VAddr cpu_addr{};
    u32 readbacks_mode;
    RegionBits cpu;
    RegionBits gpu;
    /// Pages newly marked modified from the CPU in the rewrite period and the one before.
    RegionBits rewritten_now{};
    RegionBits rewritten_before{};
    std::atomic<u32> rewrite_period{};
    /// Hot pages copied in hot_copied_epoch, with the lock held.
    RegionBits hot_copied{};
    u64 hot_copied_epoch{};
    /// One bit per word of cpu and gpu, set while the word has any page marked.
    std::atomic<u64> cpu_words{};
    std::atomic<u64> gpu_words{};
    LockType mutex;
};

} // namespace Render
