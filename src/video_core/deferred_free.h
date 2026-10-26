// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

// Sets up the Vulkan headers the way the rest of the renderer expects, before VMA includes them.
#include "video_core/renderer_vulkan/vk_common.h"

#include <vk_mem_alloc.h>

#include "common/logging/log.h"
#include "common/thread.h"

namespace VideoCore {

/// Frees images and buffers on a thread of its own. Freeing a large block of GPU memory took the
/// driver up to 280 ms, on the GPU command thread, which held up the game's frame and every
/// game thread waiting for a copy back. Whoever destroys one is already done with it, so it only
/// has to be gone before the allocator.
class DeferredFree {
public:
    static DeferredFree& Instance() {
        static DeferredFree instance;
        return instance;
    }

    void Image(VmaAllocator allocator, VkImage image, VmaAllocation allocation) {
        Push({allocator, image, VK_NULL_HANDLE, allocation});
    }

    void Buffer(VmaAllocator allocator, VkBuffer buffer, VmaAllocation allocation) {
        Push({allocator, VK_NULL_HANDLE, buffer, allocation});
    }

    /// Frees everything queued so far. Called before the allocator is destroyed.
    void Flush() {
        std::unique_lock lock{mutex};
        idle_cv.wait(lock, [this] { return queue.empty() && !busy; });
    }

private:
    struct Item {
        VmaAllocator allocator;
        VkImage image;
        VkBuffer buffer;
        VmaAllocation allocation;
    };

    DeferredFree() {
        worker = std::jthread{[this](std::stop_token token) { Run(token); }};
    }

    ~DeferredFree() {
        Flush();
    }

    void Push(const Item& item) {
        {
            std::scoped_lock lock{mutex};
            queue.push_back(item);
        }
        work_cv.notify_one();
    }

    void Run(std::stop_token token) {
        Common::SetCurrentThreadName("InfamousSecondSon:DeferredFree");
        std::unique_lock lock{mutex};
        while (!token.stop_requested()) {
            work_cv.wait(lock, token, [this] { return !queue.empty(); });
            while (!queue.empty()) {
                const Item item = queue.front();
                queue.pop_front();
                busy = true;
                lock.unlock();
                VmaAllocationInfo info{};
                vmaGetAllocationInfo(item.allocator, item.allocation, &info);
                const auto start = std::chrono::steady_clock::now();
                if (item.image) {
                    vmaDestroyImage(item.allocator, item.image, item.allocation);
                } else {
                    vmaDestroyBuffer(item.allocator, item.buffer, item.allocation);
                }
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
    bool busy = false;
    std::jthread worker;
};

} // namespace VideoCore
