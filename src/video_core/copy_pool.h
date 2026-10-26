// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <condition_variable>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <vector>

#include "common/polyfill_thread.h"
#include "common/thread.h"
#include "common/types.h"
#include "core/memory.h"

namespace VideoCore {

/// Copies large ranges of guest memory into staging memory on several threads. One thread fills
/// write-combined staging memory at only 2-3 GB/s, so the 50-100 MB the game streams in while
/// moving through the world took 25-35 ms of a frame on the GPU command thread.
/// INFAMOUS_PARALLEL_COPY=0 copies on the calling thread alone, as before.
class CopyPool {
public:
    static CopyPool& Instance() {
        static CopyPool pool;
        return pool;
    }

    /// Copies `size` bytes of guest memory at `addr` to `dest`, waiting until all of it is done.
    void Copy(Core::MemoryManager* memory, VAddr addr, u8* dest, u64 size) {
        constexpr u64 MinParallel = 2ull << 20;
        constexpr u64 MinPart = 1ull << 20;
        constexpr u64 Align = 16ull << 10;
        if (size < MinParallel || workers.empty()) {
            memory->CopySparseMemory(addr, dest, size);
            return;
        }
        const u64 num_parts = std::min<u64>(workers.size() + 1, size / MinPart);
        const u64 part_size = (size / num_parts + Align - 1) & ~(Align - 1);
        {
            std::scoped_lock lock{mutex};
            for (u64 part = 1; part < num_parts; ++part) {
                const u64 offset = part * part_size;
                if (offset >= size) {
                    break;
                }
                jobs.push_back({memory, addr + offset, dest + offset,
                                std::min(part_size, size - offset)});
                ++pending;
            }
        }
        work_cv.notify_all();
        // The first part is copied here while the helpers copy the rest.
        memory->CopySparseMemory(addr, dest, std::min(part_size, size));
        // Parts no helper has taken yet are copied here too, rather than waited for.
        while (true) {
            Job job;
            {
                std::unique_lock lock{mutex};
                if (jobs.empty()) {
                    done_cv.wait(lock, [this] { return pending == 0; });
                    return;
                }
                job = jobs.back();
                jobs.pop_back();
            }
            job.memory->CopySparseMemory(job.addr, job.dest, job.size);
            Finish();
        }
    }

private:
    struct Job {
        Core::MemoryManager* memory;
        VAddr addr;
        u8* dest;
        u64 size;
    };

    CopyPool() {
        const char* value = std::getenv("INFAMOUS_PARALLEL_COPY");
        if (value && value[0] == '0') {
            return;
        }
        // One helper with 8 CPU threads or fewer, whose cores the game and GPU threads need.
        const u32 num_workers = std::thread::hardware_concurrency() <= 8 ? 1 : 3;
        for (u32 i = 0; i < num_workers; ++i) {
            workers.emplace_back([this, i](std::stop_token token) { Work(token, i); });
        }
    }

    ~CopyPool() {
        for (auto& worker : workers) {
            worker.request_stop();
        }
        work_cv.notify_all();
    }

    void Work(std::stop_token token, u32 index) {
        Common::SetCurrentThreadName(fmt::format("CopyPool{}", index).c_str());
        while (!token.stop_requested()) {
            Job job;
            {
                std::unique_lock lock{mutex};
                work_cv.wait(lock, token, [this] { return !jobs.empty(); });
                if (jobs.empty()) {
                    continue;
                }
                job = jobs.back();
                jobs.pop_back();
            }
            job.memory->CopySparseMemory(job.addr, job.dest, job.size);
            Finish();
        }
    }

    void Finish() {
        std::scoped_lock lock{mutex};
        if (--pending == 0) {
            done_cv.notify_all();
        }
    }

    std::mutex mutex;
    std::condition_variable_any work_cv;
    std::condition_variable done_cv;
    std::vector<Job> jobs;
    u64 pending{};
    std::vector<std::jthread> workers;
};

} // namespace VideoCore
