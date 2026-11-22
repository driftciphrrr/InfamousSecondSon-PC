// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <bit>

#include "common/alignment.h"
#include "common/assert.h"
#include "common/types.h"
#include "render/vulkan/vk_instance.h"
#include "render/vulkan/vk_scheduler.h"
#include "render/vulkan/vk_staging_buffer_pool.h"

namespace Render::Vk {

using Render::MemoryType;

namespace {

// Staging memory that the game streams through in bursts, e.g. while moving through an open
// world, is kept around for a while: allocating it again for each burst costs more than the
// memory it holds.
constexpr u64 RING_IDLE_FRAMES = 1800;
/// The first blocks of a ring stay much longer: a district's textures streamed in came to 170 MB
/// in one frame, minutes after the last burst, and allocating its blocks anew (and the first
/// write to each of their pages) took most of that frame's 60 ms.
constexpr u64 RING_KEEP_BLOCKS = 12;
constexpr u64 RING_KEEP_IDLE_FRAMES = 72000;
constexpr u64 LARGE_IDLE_FRAMES = 600;
/// The DeviceLocal ring (detiled copies of textures being uploaded) is video memory: it gives
/// blocks back much sooner. Rebuilding ~1500 textures after a texture_detail change grew VRAM
/// by ~1.2 GB that stayed (11-22); with 12 blocks kept 72000 frames, 192 MB stayed for 20 min
/// after any burst. The host memory rings keep the long times above (the 170 MB district burst
/// was uploads).
constexpr u64 VRAM_RING_KEEP_BLOCKS = 4;
constexpr u64 VRAM_RING_IDLE_FRAMES = 300;
constexpr u64 VRAM_RING_KEEP_IDLE_FRAMES = 3600;
constexpr u64 VRAM_LARGE_IDLE_FRAMES = 300;
constexpr u64 LARGE_MIN_GRANULARITY = 64_KB;
constexpr u64 BLOCK_SIZE = 16_MB;
/// Freeing memory makes the driver hold up submits meanwhile, so idle memory goes a little at a
/// time rather than all at once after a burst.
constexpr u32 MAX_FREES_PER_FRAME = 2;

u64 RoundAllocationSize(u64 size) {
    const u64 step = std::max(std::bit_floor(size) / 4, LARGE_MIN_GRANULARITY);
    return Common::AlignUp(size, step);
}

} // Anonymous namespace

std::array<std::atomic<u64>, 3> g_staging_bytes{};

StagingBufferPool::StagingBufferPool(const Instance& instance_, Scheduler& scheduler_)
    : instance{instance_}, scheduler{scheduler_} {}

StagingBufferPool::~StagingBufferPool() = default;

StagingBufferRef StagingBufferPool::Request(u64 size, MemoryType type, u64 alignment, bool deferred,
                                            bool unsynchronized) {
    std::scoped_lock lock{mutex};
    Ring& ring = rings[u32(type)];
    if (deferred || size > BLOCK_SIZE) {
        return RequestLarge(size, type, deferred, unsynchronized);
    }
    return RequestFromRing(ring, size, alignment, type, unsynchronized);
}

StagingBufferRef StagingBufferPool::RequestFromRing(Ring& ring, u64 size, u64 alignment,
                                                    MemoryType type, bool unsynchronized) {
    Block* best{};
    u64 best_offset{};
    for (size_t i = 0; i < ring.blocks.size(); ++i) {
        const size_t index = (ring.current + i) % ring.blocks.size();
        Block* block = &ring.blocks[index];
        if (const auto offset = block->buffer->Reserve(size, alignment, false)) {
            ring.current = index;
            best = block;
            best_offset = *offset;
            break;
        }
    }

    if (!best) {
        if (!ring.blocks.empty() && unsynchronized) {
            best = &ring.blocks[(ring.current + 1) % ring.blocks.size()];
            best_offset = 0;
        } else {
            best = &ring.blocks.emplace_back(Block{
                .buffer = std::make_unique<Render::StreamBuffer>(instance, scheduler, type,
                                                                    BLOCK_SIZE),
                .last_used_frame = frame,
            });
            ring.current = ring.blocks.size() - 1;
            best_offset = *best->buffer->Reserve(size, alignment, false);
        }
    }

    auto& buffer = *best->buffer;
    best->last_used_frame = frame;

    StagingBufferRef ref{
        .buffer = &buffer,
        .offset = best_offset,
        .size = size,
        .type = type,
    };
    if (!buffer.mapped_data.empty()) {
        ref.mapped = buffer.mapped_data.data() + best_offset;
    }
    return ref;
}

StagingBufferRef StagingBufferPool::RequestLarge(u64 size, MemoryType type, bool deferred,
                                                 bool unsynchronized) {
    auto& cache = large_caches[u32(type)];
    const u64 max_size = std::max(size + size / 4, RoundAllocationSize(size));

    // Copies back each take one of these, dozens of them in flight, so the GPU's progress is
    // asked of the driver at most once a request rather than once for each buffer in use.
    auto* const semaphore = scheduler.GetWorkSemaphore();
    bool refreshed = false;
    const auto is_free = [&](u64 tick) {
        if (semaphore->IsFree(tick)) {
            return true;
        }
        if (refreshed) {
            return false;
        }
        semaphore->Refresh();
        refreshed = true;
        return semaphore->IsFree(tick);
    };

    LargeBuffer* best{};
    for (LargeBuffer& entry : cache) {
        const u64 entry_size = entry.buffer->SizeBytes();
        if (entry.held || entry_size < size || entry_size > max_size ||
            (!unsynchronized && !is_free(entry.tick))) {
            continue;
        }
        if (!best || entry_size < best->buffer->SizeBytes()) {
            best = &entry;
        }
    }

    if (!best) {
        best = &cache.emplace_back(LargeBuffer{
            .buffer = std::make_unique<Render::Buffer>(instance, 0, RoundAllocationSize(size),
                                                          type, "StagingBufferPool:Dedicated"),
            .tick = 0,
            .last_used_frame = frame,
            .held = false,
        });
    }

    best->tick = scheduler.CurrentTick();
    best->last_used_frame = frame;
    best->held = deferred;

    Render::Buffer& buffer = *best->buffer;
    StagingBufferRef ref{
        .buffer = &buffer,
        .offset = 0,
        .size = size,
        .type = type,
    };
    if (!buffer.mapped_data.empty()) {
        ref.mapped = buffer.mapped_data.data();
    }
    return ref;
}

void StagingBufferPool::FreeDeferred(const StagingBufferRef& ref) {
    std::scoped_lock lock{mutex};
    auto& cache = large_caches[u32(ref.type)];
    const auto it = std::ranges::find_if(
        cache, [&](const LargeBuffer& entry) { return entry.buffer.get() == ref.buffer; });
    ASSERT_MSG(it != cache.end() && it->held, "FreeDeferred on an allocation that is not held");
    it->held = false;
    it->tick = scheduler.CurrentTick();
    it->last_used_frame = frame;
}

void StagingBufferPool::TickFrame() {
    std::scoped_lock lock{mutex};
    ++frame;
    for (u32 type = 0; type < NUM_TYPES; ++type) {
        const bool vram = MemoryType(type) == MemoryType::DeviceLocal;
        TrimRing(rings[type], vram);
        TrimLarge(large_caches[type], vram);
    }
    PublishStats();
}

void StagingBufferPool::TrimRing(Ring& ring, bool vram) {
    auto& blocks = ring.blocks;
    const u64 keep_blocks = vram ? VRAM_RING_KEEP_BLOCKS : RING_KEEP_BLOCKS;
    const u64 extra_idle = vram ? VRAM_RING_IDLE_FRAMES : RING_IDLE_FRAMES;
    const u64 keep_idle = vram ? VRAM_RING_KEEP_IDLE_FRAMES : RING_KEEP_IDLE_FRAMES;
    u32 freed = 0;
    for (size_t i = blocks.size(); i-- > 0;) {
        const Block& block = blocks[i];
        const u64 idle_frames = blocks.size() > keep_blocks ? extra_idle : keep_idle;
        if (freed >= MAX_FREES_PER_FRAME || frame - block.last_used_frame < idle_frames ||
            !scheduler.IsFree(block.buffer->LastTick())) {
            continue;
        }
        ++freed;
        blocks.erase(blocks.begin() + i);
        if (i < ring.current) {
            --ring.current;
        } else if (i == ring.current) {
            ring.current = 0;
        }
    }
    if (ring.current >= blocks.size()) {
        ring.current = 0;
    }
}

void StagingBufferPool::TrimLarge(std::vector<LargeBuffer>& cache, bool vram) {
    const u64 idle_frames = vram ? VRAM_LARGE_IDLE_FRAMES : LARGE_IDLE_FRAMES;
    u32 freed = 0;
    std::erase_if(cache, [&](const LargeBuffer& entry) {
        if (freed >= MAX_FREES_PER_FRAME || entry.held ||
            frame - entry.last_used_frame < idle_frames || !scheduler.IsFree(entry.tick)) {
            return false;
        }
        ++freed;
        return true;
    });
}

void StagingBufferPool::PublishStats() const {
    for (u32 type = 0; type < NUM_TYPES; ++type) {
        u64 bytes = u64{rings[type].blocks.size()} * BLOCK_SIZE;
        for (const LargeBuffer& entry : large_caches[type]) {
            bytes += entry.buffer->SizeBytes();
        }
        g_staging_bytes[type].store(bytes, std::memory_order_relaxed);
    }
}

} // namespace Render::Vk
