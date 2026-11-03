// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Two-stage draw pipeline, adapted from bbport's (github.com/Mrsuss60/bloodborne_pc_windows_port,
// GPL-2.0-or-later).
//
// The GPU command thread (stage A) decodes the guest's command buffers and keeps the register
// file. A direct draw or dispatch becomes a packet in this ring: the register blocks written
// since the previous packet and what else the draw reads. The draw recording thread (stage B)
// applies each packet to its own copy of the registers and makes the draw: textures, buffers,
// render targets, barriers and recording, which took most of the GPU command thread's time.
// While packets are in flight stage B owns the caches and the scheduler; anything else stage A
// does on them first waits for stage B to run dry (Drain).

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <thread>

#include <intrin.h>

#include "common/assert.h"
#include "common/perf_profiler.h"
#include "common/sampling_profiler.h"
#include "common/thread.h"
#include "common/types.h"
#include "render/vulkan/vk_instance.h"

namespace Render::Vk {

class DrawPipe {
public:
    /// Runs a packet on stage B.
    using Handler = void (*)(void* context, const u8* packet, u32 size);

    /// Called on stage B when it has run every packet published so far, before it waits.
    using IdleHandler = void (*)(void* context);

    DrawPipe(Handler handler_, void* context_, IdleHandler idle_handler_ = nullptr)
        : handler{handler_}, idle_handler{idle_handler_}, context{context_} {
        ring = std::make_unique<u8[]>(Capacity);
        thread = std::jthread([this](std::stop_token stop) { Run(stop); });
    }

    ~DrawPipe() {
        Drain();
        thread.request_stop();
        wake.fetch_add(1, std::memory_order_seq_cst);
        wake.notify_one();
    }

    DrawPipe(const DrawPipe&) = delete;
    DrawPipe& operator=(const DrawPipe&) = delete;

    /// True on the draw recording thread (and on draw workers, which make its draws).
    [[nodiscard]] static bool OnStageB() noexcept {
        return on_stage_b;
    }

    /// Draw workers: they act for stage B.
    static void MarkStageB() noexcept {
        on_stage_b = true;
    }

    /// Stage B, in the handler: the position right after the packet being run.
    [[nodiscard]] u64 NextPosition() const noexcept {
        return next_position;
    }

    /// Stage B: the published packet at `position`, or null if there is none yet. `position`
    /// goes on to the packet after it.
    const u8* Peek(u64& position, u32& payload) const noexcept {
        const u64 available = published.load(std::memory_order_acquire);
        while (position < available) {
            const auto* header = reinterpret_cast<const Header*>(ring.get() + position % Capacity);
            if (header->size == 0) {
                position += Capacity - position % Capacity;
                continue;
            }
            payload = header->payload;
            position += header->size;
            return reinterpret_cast<const u8*>(header + 1);
        }
        return nullptr;
    }

    /// Stage B, in the handler: the packets up to `position` were run along with this one.
    void ResumeAt(u64 position) noexcept {
        resume_position = position;
    }

    /// Stage A: space for a packet of up to `size` bytes, valid until Commit().
    u8* Begin(u32 size) {
        size = Align(size + sizeof(Header));
        ASSERT(size <= Capacity / 4);
        u64 at = head;
        const u64 offset = at % Capacity;
        if (offset + size > Capacity) {
            // The rest of the ring is skipped, marked by a header of size zero.
            WaitForSpace(at, Capacity - offset);
            reinterpret_cast<Header*>(ring.get() + offset)->size = 0;
            at += Capacity - offset;
            head = at;
            published.store(at, std::memory_order_release);
        }
        WaitForSpace(at, size);
        pending_size = size;
        auto* header = reinterpret_cast<Header*>(ring.get() + at % Capacity);
        header->size = size;
        return reinterpret_cast<u8*>(header + 1);
    }

    /// Stage A: hands the packet from Begin() to stage B; it may have come out smaller than the
    /// room asked for, which is given back.
    void Commit(u32 payload_size) {
        auto* header = reinterpret_cast<Header*>(ring.get() + head % Capacity);
        pending_size = std::min(pending_size, Align(payload_size + sizeof(Header)));
        header->size = pending_size;
        header->payload = payload_size;
        head += pending_size;
        published.store(head, std::memory_order_seq_cst);
        ++packets;
        if (sleeping.load(std::memory_order_seq_cst)) {
            wake.fetch_add(1, std::memory_order_seq_cst);
            wake.notify_one();
        }
    }

    /// Waits until stage B has run every packet committed so far. Stage A calls it, and game
    /// threads freeing memory do, so it goes by the published position rather than stage A's.
    /// Returns whether stage B was still busy, so it had to be waited for.
    bool Drain() {
        const u64 target = published.load(std::memory_order_acquire);
        if (consumed.load(std::memory_order_acquire) >= target) {
            return false;
        }
        drains.fetch_add(1, std::memory_order_relaxed);
        const u64 lead = target - consumed.load(std::memory_order_relaxed);
        drain_lead_sum.fetch_add(lead, std::memory_order_relaxed);
        if (lead > drain_lead_max.load(std::memory_order_relaxed)) {
            drain_lead_max.store(lead, std::memory_order_relaxed);
        }
        Common::Perf::ScopedStall stall{Common::Perf::Stall::PipeDrain};
        WaitConsumed(target);
        return true;
    }

    /// Bytes of packets handed over so far.
    [[nodiscard]] u64 PublishedBytes() const noexcept {
        return published.load(std::memory_order_relaxed);
    }

    /// Statistics: how far stage B was behind when drains that had to wait began, in bytes.
    std::atomic<u64> drain_lead_sum = 0;
    std::atomic<u64> drain_lead_max = 0;

    [[nodiscard]] bool Idle() const noexcept {
        return consumed.load(std::memory_order_acquire) == head;
    }

    /// Stage A: the position after the last packet committed.
    [[nodiscard]] u64 Head() const noexcept {
        return head;
    }

    /// Whether stage B has run every packet up to `position`.
    [[nodiscard]] bool Reached(u64 position) const noexcept {
        return consumed.load(std::memory_order_acquire) >= position;
    }

    /// Statistics, stage A: packets handed over and drains that had to wait.
    u64 packets = 0;
    std::atomic<u64> drains = 0;

private:
    struct Header {
        u32 size;    ///< Bytes to the next packet, 0 to go on at the start of the ring.
        u32 payload; ///< Bytes written by stage A.
    };
    static constexpr u64 Capacity = 16ull << 20;

    static constexpr u32 Align(u32 size) {
        return (size + 63) & ~63u;
    }

    void WaitForSpace(u64 at, u64 size) {
        if (at + size - consumed.load(std::memory_order_acquire) > Capacity) {
            WaitConsumed(at + size - Capacity);
        }
    }

    /// Waits until stage B is at `target` or past it: spins briefly, then sleeps until stage B
    /// gets there. The yield loop this replaced kept the GPU command thread busy through the
    /// ~20 ms a frame it waited on a 4-core GTX 1650 laptop (11-02), on cores stage B shares
    /// by hyperthreading.
    void WaitConsumed(u64 target) {
        const u32 max_spins = Common::FewCpuThreads() ? 256 : 4096;
        for (u32 spins = 0; spins < max_spins; ++spins) {
            if (consumed.load(std::memory_order_acquire) >= target) {
                return;
            }
            _mm_pause();
        }
        while (true) {
            // wake_at is the lowest target of any waiter: stage B wakes them all on reaching it,
            // clears it and moves wake_seq on. Read before registering, wake_seq tells a waiter
            // whose target was cleared (or never written, as another's was lower) to look again.
            const u32 seq = wake_seq.load(std::memory_order_seq_cst);
            u64 lowest = wake_at.load(std::memory_order_seq_cst);
            while (target < lowest &&
                   !wake_at.compare_exchange_weak(lowest, target, std::memory_order_seq_cst)) {
            }
            if (consumed.load(std::memory_order_seq_cst) >= target) {
                return;
            }
            wake_seq.wait(seq, std::memory_order_seq_cst);
        }
    }

    /// Stage B, after moving `consumed` on to `at`: wakes the waiters if the first reached it.
    void WakeWaiters(u64 at) {
        if (wake_at.load(std::memory_order_seq_cst) <= at) {
            wake_at.store(NoWaiter, std::memory_order_seq_cst);
            wake_seq.fetch_add(1, std::memory_order_seq_cst);
            wake_seq.notify_all();
        }
    }

    void Run(std::stop_token stop) {
        Common::SetCurrentThreadName("InfamousSecondSon:DrawRecorder");
        // Every draw of the frame goes through here.
        Common::SetCurrentThreadPriority(Common::ThreadPriority::High);
        Common::PinCurrentThreadToPerformanceCores();
        Common::PreferOwnPhysicalCore(0);
        Common::Perf::SampleCurrentThread("draw");
        SetCheckpointThread(CheckpointThread::DrawRecorder);
        on_stage_b = true;
        u64 at = 0;
        while (true) {
            // Packets follow each other within microseconds while a frame is decoded: spin, and
            // only sleep after a longer pause, between frames.
            u64 available = published.load(std::memory_order_acquire);
            if (available == at) {
                if (idle_handler) {
                    idle_handler(context);
                }
                constexpr auto SpinTime = std::chrono::microseconds{200};
                const auto spin_until = std::chrono::steady_clock::now() + SpinTime;
                for (u32 spins = 1; available == at; ++spins) {
                    if (stop.stop_requested()) {
                        return;
                    }
                    _mm_pause();
                    if ((spins & 255) == 0 && std::chrono::steady_clock::now() >= spin_until) {
                        const u32 seen = wake.load(std::memory_order_seq_cst);
                        sleeping.store(true, std::memory_order_seq_cst);
                        if (published.load(std::memory_order_seq_cst) == at &&
                            !stop.stop_requested()) {
                            wake.wait(seen, std::memory_order_seq_cst);
                        }
                        sleeping.store(false, std::memory_order_relaxed);
                    }
                    available = published.load(std::memory_order_acquire);
                }
            }
            const auto* header = reinterpret_cast<const Header*>(ring.get() + at % Capacity);
            if (header->size == 0) {
                at += Capacity - at % Capacity;
                consumed.store(at, std::memory_order_seq_cst);
                WakeWaiters(at);
                continue;
            }
            next_position = at + header->size;
            resume_position = 0;
            handler(context, reinterpret_cast<const u8*>(header + 1), header->payload);
            at = resume_position != 0 ? resume_position : next_position;
            consumed.store(at, std::memory_order_seq_cst);
            WakeWaiters(at);
        }
    }

    static inline thread_local bool on_stage_b = false;
    Handler handler;
    IdleHandler idle_handler;
    void* context;
    std::unique_ptr<u8[]> ring;
    u64 head = 0; ///< Stage A's write position.
    u32 pending_size = 0;
    /// Stage B: after the packet being run, and where to go on from if the handler ran more.
    u64 next_position = 0;
    u64 resume_position = 0;
    alignas(64) std::atomic<u64> published{0};
    alignas(64) std::atomic<u64> consumed{0};
    static constexpr u64 NoWaiter = ~u64{0};
    /// The lowest position a Drain or WaitForSpace sleeps for, NoWaiter if none.
    std::atomic<u64> wake_at{NoWaiter};
    std::atomic<u32> wake_seq{0};
    alignas(64) std::atomic<u32> wake{0};
    std::atomic<bool> sleeping{false};
    std::jthread thread;
};

} // namespace Render::Vk
