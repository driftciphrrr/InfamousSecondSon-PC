// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>

// Sets up the Vulkan headers the way the rest of the renderer expects, before VMA includes them.
#include "render/vulkan/vk_common.h"

#include <vk_mem_alloc.h>

#include "common/logging/log.h"
#include "common/thread.h"
#include "render/vram_blocks.h"

namespace Render {

/// Frees images and buffers on a thread of its own. Freeing a large block of GPU memory took the
/// driver up to 280 ms, on the GPU command thread, which held up the game's frame and every
/// game thread waiting for a copy back.
///
/// Memory is freed only once the GPU is done with it: two presents after it was let go (draws
/// already handed to the draw recording thread then are recorded by then), and then once the GPU
/// reached the command buffer being recorded at that point. Freed at once before, it could go
/// while command buffers still in flight or not yet recorded used it: the 11-10/11 device losses
/// at world load faulted at GPU addresses no object had any more (0x2009ba500, 0x200bb8990, ...).
class DeferredFree {
public:
    static DeferredFree& Instance() {
        static DeferredFree instance;
        return instance;
    }

    void Image(VmaAllocator allocator, VkImage image, VmaAllocation allocation) {
        Push({allocator, image, VK_NULL_HANDLE, allocation});
    }

    /// Items waiting to be freed and their memory, for the VRAM log line.
    [[nodiscard]] std::pair<u64, u64> Pending() const {
        return {pending_items.load(std::memory_order_relaxed),
                pending_bytes.load(std::memory_order_relaxed)};
    }

    void Buffer(VmaAllocator allocator, VkBuffer buffer, VmaAllocation allocation) {
        Push({allocator, VK_NULL_HANDLE, buffer, allocation});
    }

    /// The graphics scheduler's timeline: the tick being recorded and whether the GPU reached one.
    void SetGpuTimeline(std::function<u64()> current_tick, std::function<bool(u64)> is_free) {
        std::scoped_lock lock{mutex};
        gpu_current_tick = std::move(current_tick);
        gpu_is_free = std::move(is_free);
    }

    void ClearGpuTimeline() {
        std::scoped_lock lock{mutex};
        gpu_current_tick = {};
        gpu_is_free = {};
    }

    /// Called for each present.
    void NextFrame() {
        frame.fetch_add(1, std::memory_order_release);
    }

    /// Frees everything queued so far, without waiting for the GPU (it is idle then). Called
    /// before the allocator is destroyed.
    void Flush() {
        std::unique_lock lock{mutex};
        flushing = true;
        work_cv.notify_all();
        idle_cv.wait(lock, [this] { return queue.empty() && !busy; });
        flushing = false;
    }

private:
    static constexpr u64 FramesBeforeTick = 2;
    static constexpr auto MaxFrameWait = std::chrono::seconds{2};

    struct Item {
        VmaAllocator allocator;
        VkImage image;
        VkBuffer buffer;
        VmaAllocation allocation;
        u64 frame{};
        std::chrono::steady_clock::time_point when{};
        u64 tick{};
        u64 bytes{};
        VkDeviceMemory memory{}; ///< The block it's in (VramBlocks).
    };

    DeferredFree() {
        worker = std::jthread{[this](std::stop_token token) { Run(token); }};
    }

    ~DeferredFree() {
        Flush();
    }

    void Push(Item item) {
        if (item.allocation) {
            VmaAllocationInfo info{};
            vmaGetAllocationInfo(item.allocator, item.allocation, &info);
            item.bytes = info.size;
            item.memory = info.deviceMemory;
        }
        pending_items.fetch_add(1, std::memory_order_relaxed);
        pending_bytes.fetch_add(item.bytes, std::memory_order_relaxed);
        item.frame = frame.load(std::memory_order_acquire);
        item.when = std::chrono::steady_clock::now();
        {
            std::scoped_lock lock{mutex};
            queue.push_back(item);
        }
        work_cv.notify_one();
    }

    /// Whether the front item may be freed now. Called with the mutex held.
    bool FrontReady() {
        if (flushing || !gpu_current_tick) {
            return true;
        }
        Item& item = queue.front();
        if (item.tick == 0) {
            const u64 now_frame = frame.load(std::memory_order_acquire);
            const auto now = std::chrono::steady_clock::now();
            const auto frames_passed = [&](const Item& i) {
                return now_frame >= i.frame + FramesBeforeTick || now - i.when >= MaxFrameWait;
            };
            if (!frames_passed(item)) {
                return false;
            }
            // Every item whose frames have passed waits for this same tick. Given one only on
            // reaching the front, each waited for a command buffer of its own, one after another:
            // ~3000 textures freed by a texture_detail change took ~30 s and held ~800 MB (11-22).
            const u64 tick = gpu_current_tick();
            for (Item& queued : queue) {
                if (queued.tick != 0) {
                    continue;
                }
                if (!frames_passed(queued)) {
                    break;
                }
                queued.tick = tick;
            }
        }
        return gpu_is_free(item.tick);
    }

    void Run(std::stop_token token) {
        Common::SetCurrentThreadName("InfamousSecondSon:DeferredFree");
        std::unique_lock lock{mutex};
        while (!token.stop_requested()) {
            work_cv.wait(lock, token, [this] { return !queue.empty(); });
            while (!queue.empty()) {
                if (!FrontReady()) {
                    // Looked at again shortly: GPU progress and presents aren't signalled here.
                    work_cv.wait_for(lock, token, std::chrono::milliseconds{4},
                                     [this] { return flushing; });
                    if (token.stop_requested()) {
                        return;
                    }
                    continue;
                }
                const Item item = queue.front();
                queue.pop_front();
                busy = true;
                lock.unlock();
                VmaAllocationInfo info{};
                vmaGetAllocationInfo(item.allocator, item.allocation, &info);
                // Before the free: a block left empty goes (VMA's free callback) during it, and
                // a later block may get the same handle.
                VramBlocks::Use(item.memory, -static_cast<s64>(item.bytes));
                const auto start = std::chrono::steady_clock::now();
                if (item.image) {
                    vmaDestroyImage(item.allocator, item.image, item.allocation);
                } else {
                    vmaDestroyBuffer(item.allocator, item.buffer, item.allocation);
                }
                pending_items.fetch_sub(1, std::memory_order_relaxed);
                pending_bytes.fetch_sub(item.bytes, std::memory_order_relaxed);
                // Slow frees may still hold up submits, if the driver locks for them.
                const auto took = std::chrono::steady_clock::now() - start;
                if (took >= std::chrono::milliseconds{20}) {
                    LOG_WARNING(Render_Vulkan, "Slow GPU memory free: {} of {} MB took {} ms",
                                item.image ? "image" : "buffer", info.size >> 20,
                                std::chrono::duration_cast<std::chrono::milliseconds>(took).count());
                }
                lock.lock();
                busy = false;
            }
            idle_cv.notify_all();
        }
    }

    std::mutex mutex;
    std::condition_variable_any work_cv;
    std::condition_variable_any idle_cv;
    std::deque<Item> queue;
    std::function<u64()> gpu_current_tick;
    std::function<bool(u64)> gpu_is_free;
    std::atomic<u64> frame{};
    std::atomic<u64> pending_items{};
    std::atomic<u64> pending_bytes{};
    bool busy = false;
    bool flushing = false;
    std::jthread worker;
};

} // namespace Render
