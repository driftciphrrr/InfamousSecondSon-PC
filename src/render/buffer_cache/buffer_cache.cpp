// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <intrin.h>
#include <magic_enum/magic_enum.hpp>

#include "common/ab_test.h"
#include "common/alignment.h"
#include "common/perf_profiler.h"
#include "common/polyfill_thread.h"
#include "common/thread.h"
#include "core/debug_state.h"
#include "core/memory.h"
#include "render/amdgpu/liverpool.h"
#include "render/buffer_cache/buffer.h"
#include "render/buffer_cache/buffer_cache.h"
#include "render/copy_pool.h"
#include "render/buffer_cache/memory_tracker.h"
#include "render/buffer_cache/region_definitions.h"
#include "render/vulkan/vk_graphics_pipeline.h"
#include "render/vulkan/vk_instance.h"
#include "render/vulkan/vk_runtime.h"
#include "render/vulkan/vk_scheduler.h"
#include "render/texture_cache/texture_cache.h"

#include <vk_mem_alloc.h>

#include "common/memory_patcher.h"

namespace Render {

static BufferCache* g_discard_cache = nullptr;
static u64 g_arena_discards = 0;
static u64 g_arena_discard_bytes = 0;

/// The particle arena half being refilled (ParticleArenaDiscardHook) until the GPU thread has
/// dropped its GPU data, 0 for none: the game's main thread doesn't wait for that (it did, a
/// fifth of its time, 2026-11-02 log). Meanwhile touching it needs no copy back (its GPU data is
/// dead) and copies back made earlier mustn't be written over what the game writes there.
static constexpr u64 ArenaHalf = 0x1E00000ULL;
static std::atomic<VAddr> g_dead_half{0};
/// Copies back being written to memory (FinishReadback): the hook waits for these before the
/// game writes, each having seen the half or finished before it was set.
static std::atomic<u32> g_writing_back{0};

static bool AsyncArenaDiscard() {
    static const bool enabled = [] {
        const char* env = std::getenv("INFAMOUS_ASYNC_ARENA_DISCARD");
        return !(env && env[0] == '0');
    }();
    return enabled;
}

/// What a game thread's wait for a copy back is made of, summed over the report period: the GPU
/// command thread taking it up (pickup_ns), then the GPU getting to the copy, and the bytes.
static std::atomic<u64> g_fault_gpu_wait_ns{0};
static std::atomic<u64> g_fault_waits{0};
static std::atomic<u64> g_fault_bytes{0};
static std::atomic<u64> g_fault_total_ns{0};

static bool InDeadHalf(VAddr start, u64 size) {
    const VAddr half = g_dead_half.load();
    return half != 0 && start >= half && start + size <= half + ArenaHalf;
}

bool InParticleDeadHalf(VAddr start, u64 size) {
    return InDeadHalf(start, size);
}

static constexpr size_t GDS_BUFFER_SIZE = 64_KB;
static constexpr size_t STREAM_BUFFER_SIZE = 128_MB;
// Memory is made resident in aligned granules of this size. Sparse binds get slower the more is
// already bound on some drivers, so it pays to bind a little ahead in few larger operations
// rather than a block at a time as the game streams data in.
/// Memory is made resident this much at a time, and never released. 16 MB at a time made an 8 GB
/// card nearly full in inFAMOUS Second Son (5.6 GB in use), so the texture cache kept evicting
/// textures and loading them again.
static constexpr u64 RESIDENCY_GRANULE_SIZE = 2_MB;
/// Granules are carved from chunks of this size: 256 MB ones left up to ~250 MB of video memory
/// claimed and unused at the end of the last chunk (768 MB claimed for 518 MB resident, 11-22).
static constexpr u64 RESIDENCY_CHUNK_SIZE = 64_MB;
// Memory game threads read back is copied back ahead of them for this long after they last
// faulted on it, for at most this many windows of it.
static constexpr auto HotWindowLife = std::chrono::seconds{5};
static constexpr size_t MaxHotWindows = 64;
// A window whose copies ahead go stale is skipped for up to this many chances to copy it (one a
// fence, several a frame). 7 still copied always-stale windows about once a frame: 26k of 40k
// copies ahead went stale in 10 s (11-08, 10-17 GB over the bus on the graphics queue).
// INFAMOUS_PREFETCH_BACKOFF sets it (7 = before).
static u8 MaxPrefetchBackoffValue() {
    static const u8 value = [] {
        const char* env = std::getenv("INFAMOUS_PREFETCH_BACKOFF");
        return static_cast<u8>(env ? std::clamp(std::atoi(env), 0, 127) : 31);
    }();
    return value;
}

// Small buffers of CPU-modified memory the command buffer already read are copied for the draw
// rather than uploaded in order. INFAMOUS_SMALL_STREAM=0 turns it off.
static bool SmallInOrderStreamEnabled() {
    static const bool enabled = [] {
        const char* env = std::getenv("INFAMOUS_SMALL_STREAM");
        return !(env && env[0] == '0');
    }();
    return enabled && AB_TEST_ON("small_stream");
}

// Small buffers of memory the game rewrites (per-object constants, written every frame) are
// copied for every use rather than only the first use of their page in a frame: the later uses
// uploaded the page and protected it again, and the game faulted on it again the next frame,
// ~1100 uploads and ~180 page protections a frame in city views. Once the game stops rewriting
// a page its marks run out and it is uploaded and protected as before.
// INFAMOUS_SMALL_REWRITE_ALWAYS=0 turns it off.
// INFAMOUS_WORKER_UPLOAD_COPY=0: draw workers stop at memory waiting for an upload, as before.
static bool WorkerUploadCopyEnabled() {
    static const bool enabled = [] {
        const char* env = std::getenv("INFAMOUS_WORKER_UPLOAD_COPY");
        return !(env && env[0] == '0');
    }();
    return enabled;
}

/// Workers bind texel buffers no image or metadata lies in (INFAMOUS_WORKER_TEXEL=0: off).
static bool WorkerTexelEnabled() {
    static const bool enabled = [] {
        const char* env = std::getenv("INFAMOUS_WORKER_TEXEL");
        return !(env && env[0] == '0');
    }();
    return enabled;
}

static bool SmallRewriteAlwaysEnabled() {
    static const bool enabled = [] {
        const char* env = std::getenv("INFAMOUS_SMALL_REWRITE_ALWAYS");
        return !(env && env[0] == '0');
    }();
    return enabled && AB_TEST_ON("small_rewrite_always");
}

static constexpr auto ARENA_USAGE =
    vk::BufferUsageFlagBits::eTransferSrc | vk::BufferUsageFlagBits::eTransferDst |
    vk::BufferUsageFlagBits::eUniformBuffer | vk::BufferUsageFlagBits::eStorageBuffer |
    vk::BufferUsageFlagBits::eIndexBuffer | vk::BufferUsageFlagBits::eVertexBuffer |
    vk::BufferUsageFlagBits::eIndirectBuffer | vk::BufferUsageFlagBits::eShaderDeviceAddress;

std::optional<u32> FindMemoryType(const vk::PhysicalDeviceMemoryProperties& properties,
                                  vk::MemoryPropertyFlags wanted, u32 memory_type_bits) {
    for (u32 i = 0; i < properties.memoryTypeCount; ++i) {
        if (((memory_type_bits >> i) & 1) == 0) {
            continue;
        }
        const auto flags = properties.memoryTypes[i].propertyFlags;
        if ((flags & wanted) == wanted) {
            return i;
        }
    }
    return std::nullopt;
}

BufferCache::BufferCache(const Render::Vk::Instance& instance_, Render::Vk::Scheduler& scheduler_,
                         Render::Vk::Runtime& runtime_, AmdGpu::Liverpool* liverpool_,
                         TextureCache& texture_cache_, PageManager& tracker)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_},
      staging_pool{runtime_.GetStagingPool()}, liverpool{liverpool_},
      memory{Core::Memory::Instance()}, texture_cache{texture_cache_},
      memory_tracker{std::make_unique<MemoryTracker>(tracker)},
      stream_buffer{instance, scheduler, MemoryType::Stream, STREAM_BUFFER_SIZE},
      gds_buffer{instance, 0, GDS_BUFFER_SIZE, MemoryType::Stream, "GDS Buffer"},
      memory_semaphore{instance} {
    g_discard_cache = this;
    instance.LogVramAt("stream buffer made");
    const vk::BufferCreateInfo probe_ci = {
        .flags =
            vk::BufferCreateFlagBits::eSparseBinding | vk::BufferCreateFlagBits::eSparseResidency,
        .size = ARENA_PAGE_SIZE,
        .usage = ARENA_USAGE,
        .sharingMode = vk::SharingMode::eExclusive,
    };
    const vk::DeviceBufferMemoryRequirements req_info = {
        .pCreateInfo = &probe_ci,
    };
    const auto device = instance.GetDevice();
    const auto reqs = device.getBufferMemoryRequirements(req_info).memoryRequirements;
    block_size = Common::AlignUp(std::max<u64>(reqs.alignment, MIN_BLOCK_SIZE), reqs.alignment);
    ASSERT_MSG(std::popcount(block_size) == 1, "Sparse block size {} is not a power of 2",
               block_size);
    block_shift = std::bit_width(block_size) - 1;
    blocks_per_arena_page = ARENA_PAGE_SIZE / block_size;
    blocks_per_arena_page_shift = ARENA_PAGE_BITS - block_shift;
    arena_memory_type_index =
        FindMemoryType(instance.GetMemoryProperties(), vk::MemoryPropertyFlagBits::eDeviceLocal,
                       reqs.memoryTypeBits)
            .value();


    const u64 bda_pagetable_size =
        (blocks_per_arena_page * NUM_ARENA_PAGES) * sizeof(vk::DeviceAddress);
    fault_manager = std::make_unique<FaultManager>(instance, scheduler, *this, block_shift,
                                                   blocks_per_arena_page * NUM_ARENA_PAGES);
    // 128 MB for the whole address space, of which the game uses a few parts: only those get
    // memory, where reads of the rest are defined to give 0 (an entry not resident).
    vk::PhysicalDeviceProperties properties = instance.GetPhysicalDevice().getProperties();
    const char* sparse_env = std::getenv("INFAMOUS_SPARSE_BDA"); // 0: all of it, to compare.
    bda_table_sparse = properties.sparseProperties.residencyNonResidentStrict &&
                       !(sparse_env && sparse_env[0] == '0');
    bda_pagetable_buffer = std::make_unique<Buffer>(
        instance, 0, bda_pagetable_size,
        bda_table_sparse ? MemoryType::Sparse : MemoryType::DeviceLocal, "BDA Page Table Buffer");
    if (bda_table_sparse) {
        bda_table_bound.resize(Common::AlignUp(bda_pagetable_size, block_size) >> block_shift);
        BackBdaEntries(0, 2);
    } else {
        runtime.FillBuffer(bda_pagetable_buffer.get(), 0u, bda_pagetable_size, 0u);
    }

    readback_thread = std::jthread{[this](std::stop_token token) { ReadbackThread(token); }};
    // A lost device's fault addresses named by the arena they fall in (or just past), with the
    // guest address and whether that memory was made resident, to tell what the GPU read.
    Render::Vk::SetFaultAddressDescriber([this](u64 address) {
        std::string text;
        for (const auto& arena : arenas) {
            const u64 base = arena.BufferDeviceAddress();
            const u64 size = arena.SizeBytes();
            if (address < base || address >= base + size + 64_MB) {
                continue;
            }
            const VAddr guest = arena.cpu_addr + (address - base);
            const u64 block = guest >> block_shift;
            bool resident = false;
            resident_ranges.ForEachInRange(block, block + 1,
                                           [&](const Backing&) { resident = true; });
            const u64 page = guest >> ARENA_PAGE_BITS;
            const bool current = page < NUM_ARENA_PAGES && address_space[page] == &arena;
            text += fmt::format(
                "{}arena {:#x}+{:#x} (guest {:#x}){}, {}, {} arena; ", text.empty() ? "" : "or ",
                arena.cpu_addr, size, guest, address >= base + size ? " PAST ITS END" : "",
                resident ? "resident" : "NOT RESIDENT", current ? "current" : "OLD (migrated)");
        }
        // Not an arena: the buffers draws read through other than the guest's memory (10-26
        // GTX 1650 device lost at a cutscene, faults "in no buffer arena").
        const auto describe = [&](const Buffer& buffer, std::string_view name) {
            const u64 base = buffer.BufferDeviceAddress();
            const u64 size = buffer.SizeBytes();
            if (base != 0 && address >= base && address < base + size + 64_MB) {
                text += fmt::format("{}{} +{:#x} of {:#x}{}; ", text.empty() ? "" : "or ", name,
                                    address - base, size,
                                    address >= base + size ? " PAST ITS END" : "");
            }
        };
        if (text.empty()) {
            describe(stream_buffer, "stream buffer");
            describe(gds_buffer, "GDS buffer");
            if (bda_pagetable_buffer) {
                describe(*bda_pagetable_buffer, "BDA page table");
            }
        }
        if (text.empty()) {
            text = DescribeFreedBufferAddress(address);
        }
        if (text.empty()) {
            text = "in no buffer arena (arenas:";
            for (const auto& arena : arenas) {
                text += fmt::format(" guest {:#x}+{:#x} at {:#x};", arena.cpu_addr,
                                    arena.SizeBytes(), arena.BufferDeviceAddress());
            }
            if (bda_pagetable_buffer) {
                text += fmt::format(" page table at {:#x}+{:#x};",
                                    bda_pagetable_buffer->BufferDeviceAddress(),
                                    bda_pagetable_buffer->SizeBytes());
            }
            text += ")";
        }
        return text;
    });
}

BufferCache::~BufferCache() = default;

void BufferCache::TickFrame() {
    if (std::exchange(fault_process_pending, false)) {
        fault_manager->ProcessFaultBuffer();
    }
    ApplyFinishedReadbacks();
}

void BufferCache::InvalidateMemory(VAddr device_addr, u64 size, bool assume_locks) {
    memory_tracker->InvalidateRegion(device_addr, size, [this, device_addr, size, assume_locks] {
        ReadMemory(device_addr, size, true, assume_locks);
    });
}

std::tuple<const Buffer*, VAddr, VAddr> BufferCache::GetReadbackWindow(VAddr device_addr,
                                                                       u64 size) {
    const u32 first_block = device_addr >> block_shift;
    const u32 last_block = (device_addr + size - 1) >> block_shift;
    const auto* arena = GetArena(first_block, last_block);

    // GPU-modified ranges come as many small scattered islands,
    // so the download is widened to a window around the request
    constexpr u64 WindowSize = 512_KB;
    const VAddr arena_end = arena->cpu_addr + arena->size_bytes;
    const VAddr window_start =
        std::max<VAddr>(Common::AlignDown(device_addr, WindowSize), arena->cpu_addr);
    const VAddr window_end =
        std::min<VAddr>(std::max<VAddr>(window_start + WindowSize, device_addr + size), arena_end);
    return {arena, window_start, window_end};
}

void BufferCache::ReadMemory(VAddr device_addr, u64 size, bool is_write, bool assume_locks) {
    const auto download = [this, device_addr, size] {
        const auto [arena, window_start, window_end] = GetReadbackWindow(device_addr, size);
        SettleReadbacks(window_start, window_end);
        DownloadMemory(arena, window_start, window_end - window_start);
    };
    if (!assume_locks && InDeadHalf(device_addr, size)) {
        // The particle arena half being refilled: its GPU data is dead, nothing to copy back.
        // As a copy back would end: unmarked under the region locks (the GPU thread's discard
        // may unmark it at the same time), then written by the CPU.
        memory_tracker->UnmarkRegionAsGpuModifiedIf(
            device_addr, size, [] { return true; }, is_write);
        return;
    }
    if (assume_locks) {
        // The GPU thread touched the memory itself, so it has to wait for the GPU.
        download();
    } else {
        // The game thread that touched the memory waits for the GPU, not the GPU thread: that
        // only records the copy back and submits it, then carries on with the game's commands.
        // Waiting for the GPU there on every read of GPU written memory took over a third of
        // its time with precise readbacks, which some games need for their effects.
        // Made in order with the draws handed to the draw recording thread before, which is
        // where the memory was written (Liverpool::SendOrderedCommand).
        std::shared_ptr<Readback> readback;
        const auto asked = std::chrono::steady_clock::now();
        liverpool->SendOrderedCommand([&] {
            readback_stats.pickup_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(
                                            std::chrono::steady_clock::now() - asked)
                                            .count();
            ++readback_stats.pickups;
            readback = StartReadback(device_addr, size);
            if (readback && !is_write && ReleaseTolerantRead(readback)) {
                readback = nullptr;
            }
        });
        const auto picked = std::chrono::steady_clock::now();
        if (readback) {
            u64 bytes = 0;
            for (const auto& copy : readback->copies) {
                bytes += copy.size;
            }
            g_fault_bytes.fetch_add(bytes, std::memory_order_relaxed);
        }
        const bool finished = !readback || FinishReadback(*readback);
        if (readback) {
            const auto done = std::chrono::steady_clock::now();
            g_fault_gpu_wait_ns.fetch_add(
                std::chrono::duration_cast<std::chrono::nanoseconds>(done - picked).count(),
                std::memory_order_relaxed);
            g_fault_total_ns.fetch_add(
                std::chrono::duration_cast<std::chrono::nanoseconds>(done - asked).count(),
                std::memory_order_relaxed);
            g_fault_waits.fetch_add(1, std::memory_order_relaxed);
        }
        if (!finished) {
            // The GPU wrote the memory again after the copy was recorded.
            liverpool->SendOrderedCommand(download);
        }
    }
    if (is_write) {
        // Not marked where the GPU wrote it again since the copy: that page would be watched
        // for reads and left the CPU writing. Copied back once more; if the GPU keeps writing
        // it, it stays protected and the write faults again.
        for (int tries = 0; !memory_tracker->TryMarkRegionAsCpuModified(device_addr, size) &&
                            tries < 2;
             ++tries) {
            if (assume_locks) {
                download();
            } else {
                liverpool->SendOrderedCommand(download);
            }
        }
    }
}

void BufferCache::NoteTolerantWrite(VAddr device_addr, u64 size) {
    if (size > 64_KB) {
        return;
    }
    std::scoped_lock lock{tolerant_mutex};
    tolerant_writes[tolerant_next++ % tolerant_writes.size()] = {
        device_addr, device_addr + size, std::chrono::steady_clock::now()};
    tolerant_pending.emplace_back(device_addr, device_addr + size);
}

void BufferCache::ReleaseTolerantAhead() {
    static const bool enabled = [] {
        const char* env = std::getenv("INFAMOUS_EXPOSURE_READ_AHEAD");
        return !(env && env[0] == '0');
    }();
    std::vector<std::pair<VAddr, VAddr>> pending;
    {
        std::scoped_lock lock{tolerant_mutex};
        pending.swap(tolerant_pending);
    }
    if (!enabled) {
        return;
    }
    for (const auto& [start, end] : pending) {
        const VAddr page_start = Common::AlignDown(start, 4_KB);
        const VAddr page_end = Common::AlignUp(end, 4_KB);
        const bool in_flight = std::ranges::any_of(readbacks, [&](const auto& readback) {
            return !readback->Done() && readback->start < page_end && page_start < readback->end;
        });
        if (in_flight) {
            continue;
        }
        const auto* arena = GetArena(page_start >> block_shift, (page_end - 1) >> block_shift);
        const auto readback =
            RecordReadback(arena, std::max<VAddr>(page_start, arena->cpu_addr),
                           std::min<VAddr>(page_end, arena->cpu_addr + arena->size_bytes));
        if (!readback) {
            continue;
        }
        readback->prefetched = true;
        if (!ReleaseTolerantRead(readback)) {
            // Other GPU output shares the pages: written back once done, as copies ahead are.
            {
                std::scoped_lock lock{finished_readbacks_mutex};
                finished_readbacks.push_back(readback);
            }
            finished_readbacks_cv.notify_one();
        }
    }
}

bool BufferCache::ReleaseTolerantRead(const std::shared_ptr<Readback>& readback) {
    static const bool enabled = [] {
        const char* env = std::getenv("INFAMOUS_EXPOSURE_STALE_READ");
        return !(env && env[0] == '0');
    }();
    if (!enabled || readback->Done() || readback->stale || readback->copies.empty()) {
        return false;
    }
    // Particle arena reads (INFAMOUS_PARTICLE_STALE_READ=1 on; off by default: effects came out partly missing in the user's play, 11-09): the game's main thread waited ~2 ms
    // for each, ~21% of its time (11-09), with the draw threads idle. Read late by design
    // (ApplyParticleLateRead), it gets the last copy back, the fresh one written in when done.
    static const bool particle_stale = [] {
        const char* env = std::getenv("INFAMOUS_PARTICLE_STALE_READ");
        return env && env[0] == '1';
    }();
    const VAddr arena_lo = g_particle_arena_lo.load(std::memory_order_relaxed);
    const VAddr arena_hi = g_particle_arena_hi.load(std::memory_order_relaxed);
    const bool in_arena = particle_stale && arena_lo != 0 && readback->start >= arena_lo &&
                          readback->end <= arena_hi;
    // The game reads the exposure meter's output right after the work that writes it, a GPU
    // round trip of a few ms on its main thread every frame. On a PS4 such a read early sees
    // what was in memory before; here it gets the last value copied back, and the fresh one is
    // written in when its copy is done. Only if every byte to copy back is that output.
    if (!in_arena) {
        const auto now = std::chrono::steady_clock::now();
        std::scoped_lock lock{tolerant_mutex};
        for (const auto& copy : readback->copies) {
            const VAddr start = readback->arena_base + copy.srcOffset;
            const VAddr end = start + copy.size;
            const bool inside = std::ranges::any_of(tolerant_writes, [&](const auto& write) {
                return write.end != 0 && now - write.when < std::chrono::milliseconds{250} &&
                       write.start <= start && end <= write.end;
            });
            if (!inside) {
                return false;
            }
        }
    }
    memory_tracker->UnmarkRegionAsGpuModified(readback->start, readback->end - readback->start,
                                              false);
    {
        std::scoped_lock lock{finished_readbacks_mutex};
        finished_readbacks.push_back(readback);
    }
    finished_readbacks_cv.notify_one();
    ++readback_stats.released;
    readback_stats.released_particle += in_arena ? 1 : 0;
    return true;
}

void BufferCache::OnBackingWritten(VAddr device_addr, u64 size) {
    memory_tracker->MarkRegionAsCpuModifiedUnlessGpuModified(device_addr, size);
}

/// The compute shader binding resources on this thread (the GPU thread), 0 otherwise.
static thread_local u64 t_writer_shader = 0;

void BufferCache::SetWriterShader(u64 hash) {
    t_writer_shader = hash;
}

bool BufferCache::IsStaleReadShader(u64 hash) {
    static const std::vector<u64> listed = [] {
        std::vector<u64> hashes;
        const char* env = std::getenv("INFAMOUS_STALE_READ_SHADERS");
        std::string_view rest = env ? env : "";
        while (!rest.empty()) {
            const size_t comma = rest.find(',');
            const std::string item{rest.substr(0, comma)};
            if (const u64 value = std::strtoull(item.c_str(), nullptr, 16); value != 0) {
                hashes.push_back(value);
            }
            if (comma == std::string_view::npos) {
                break;
            }
            rest.remove_prefix(comma + 1);
        }
        for (const u64 value : hashes) {
            LOG_WARNING(Render, "Output of compute shader {:#x} may be read back a frame late "
                                "(INFAMOUS_STALE_READ_SHADERS)",
                        value);
        }
        return hashes;
    }();
    return hash == 0xa8b68717 || std::ranges::find(listed, hash) != listed.end();
}

void BufferCache::NoteFaultBlockWriter(VAddr device_addr, u64 size) {
    const u64 shader = t_writer_shader;
    if (shader == 0 || watched_fault_blocks[0].load(std::memory_order_relaxed) == 0) {
        return;
    }
    const VAddr end = device_addr + size;
    for (const auto& watched : watched_fault_blocks) {
        const VAddr block = watched.load(std::memory_order_relaxed);
        if (block == 0) {
            break;
        }
        if (block < end && device_addr < block + 64_KB) {
            std::scoped_lock lock{written_bindings_mutex};
            ++fault_block_writers[{block, shader}];
        }
    }
}

void BufferCache::NoteWrittenBinding(VAddr device_addr, u64 size) {
    // Most dispatches bind what the one before them did. Small bindings are left out: they are
    // many, each at memory of its own, and mark little more than what is written.
    if (size < 64_KB ||
        (device_addr == last_written_binding && size == last_written_binding_size)) {
        return;
    }
    last_written_binding = device_addr;
    last_written_binding_size = size;
    std::scoped_lock lock{written_bindings_mutex};
    auto& binding = written_bindings[device_addr];
    binding.size = std::max(binding.size, size);
    ++binding.binds;
}

void BufferCache::NoteReadbackFault(VAddr device_addr) {
    std::scoped_lock lock{written_bindings_mutex};
    // The smallest binding holding the address says best what the game touched.
    WrittenBinding* best = nullptr;
    for (auto& [base, binding] : written_bindings) {
        if (base > device_addr) {
            break;
        }
        if (device_addr < base + binding.size && (!best || binding.size < best->size)) {
            best = &binding;
        }
    }
    if (!best) {
        ++faults_outside_bindings;
        ++outside_fault_blocks[device_addr & ~VAddr{0xFFFF}];
        return;
    }
    ++best->faults;
    best->first_fault = std::min(best->first_fault, device_addr);
    best->last_fault = std::max(best->last_fault, device_addr);
}

std::string BufferCache::WrittenBindingReport() {
    std::scoped_lock lock{written_bindings_mutex};
    std::vector<std::pair<VAddr, WrittenBinding>> hit;
    for (const auto& [base, binding] : written_bindings) {
        if (binding.faults != 0) {
            hit.emplace_back(base, binding);
        }
    }
    std::ranges::sort(hit, [](const auto& a, const auto& b) { return a.second.faults > b.second.faults; });
    std::string report = fmt::format("{} outside any of 64 KB or more", faults_outside_bindings);
    if (!outside_fault_blocks.empty()) {
        std::vector<std::pair<u32, VAddr>> blocks;
        for (const auto& [block, faults] : outside_fault_blocks) {
            blocks.emplace_back(faults, block);
        }
        std::ranges::sort(blocks, std::greater{});
        report += " (by 64 KB block:";
        for (size_t i = 0; i < std::min<size_t>(blocks.size(), 8); ++i) {
            report += fmt::format(" {:#x} {}", blocks[i].second, blocks[i].first);
        }
        report += ")";
    }
    // What wrote the blocks watched since the last report: a compute shader named here whose
    // output the game can take a frame late can go in INFAMOUS_STALE_READ_SHADERS.
    if (watched_fault_blocks[0].load(std::memory_order_relaxed) != 0) {
        std::vector<std::pair<u32, std::pair<VAddr, u64>>> writers;
        for (const auto& [key, binds] : fault_block_writers) {
            writers.emplace_back(binds, key);
        }
        std::ranges::sort(writers, std::greater{});
        if (writers.empty()) {
            report += "; no compute shader bound the most faulted blocks for writing (draws "
                      "or DMA wrote them)";
        } else {
            report += "; compute shaders binding the most faulted blocks for writing:";
            for (size_t i = 0; i < std::min<size_t>(writers.size(), 8); ++i) {
                const auto& [binds, key] = writers[i];
                report += fmt::format(" {:#x} by cs {:#x} x{}", key.first, key.second, binds);
            }
        }
        fault_block_writers.clear();
    }
    {
        // Watched until the next report: blocks game threads faulted on 10 times a second.
        std::vector<std::pair<u32, VAddr>> blocks;
        for (const auto& [block, faults] : outside_fault_blocks) {
            if (faults >= 100) {
                blocks.emplace_back(faults, block);
            }
        }
        std::ranges::sort(blocks, std::greater{});
        for (size_t i = 0; i < watched_fault_blocks.size(); ++i) {
            watched_fault_blocks[i].store(i < blocks.size() ? blocks[i].second : 0,
                                          std::memory_order_relaxed);
        }
        outside_fault_blocks.clear();
    }
    for (size_t i = 0; i < std::min<size_t>(hit.size(), 8); ++i) {
        const auto& [base, binding] = hit[i];
        report += fmt::format("; {} in {:#x} ({} KB, bound for writing {} times) at offsets "
                              "{:#x}-{:#x}",
                              binding.faults, base, binding.size >> 10, binding.binds,
                              binding.first_fault - base, binding.last_fault - base);
    }
    written_bindings.clear();
    faults_outside_bindings = 0;
    last_written_binding = 0;
    last_written_binding_size = 0;
    return report;
}

std::shared_ptr<BufferCache::Readback> BufferCache::StartReadback(VAddr device_addr, u64 size) {
    PruneReadbacks();
    NoteReadbackFault(device_addr);
    const auto [arena, window_start, window_end] = GetReadbackWindow(device_addr, size);

    // How far behind the GPU is when game threads read back, and whether the copy could go
    // ahead of the command buffer being recorded, for the summary.
    auto* const work_semaphore = scheduler.GetWorkSemaphore();
    work_semaphore->Refresh();
    const u64 last_submitted = scheduler.CurrentTick() - 1;
    readback_stats.in_flight +=
        last_submitted - std::min(work_semaphore->KnownGpuTick(), last_submitted);
    if (!runtime.IsTouchedInSession(arena, window_start - arena->cpu_addr,
                                    window_end - window_start)) {
        ++readback_stats.untouched;
    }

    // Game threads mostly read back the same memory again and again, a few times a frame.
    const auto now = std::chrono::steady_clock::now();
    const auto hot = std::ranges::find_if(hot_windows, [&](const HotWindow& window) {
        return window.start == window_start && window.end == window_end;
    });
    if (hot != hot_windows.end()) {
        hot->last_fault = now;
    } else if (hot_windows.size() < MaxHotWindows) {
        hot_windows.push_back({window_start, window_end, now});
    }

    // A copy made ahead by the draw recording thread can still be in the command buffer being
    // recorded. Waiting for it below (joined, or settled first) waits on the semaphore directly,
    // which never signals a tick not submitted: the GPU thread and the faulting game thread hung
    // with the draw threads idle (11-02, 4-core mode). This runs after the draw pipe drained.
    SubmitOpenReadbacks(window_start, window_end);

    for (const auto& readback : readbacks) {
        if (readback->Done() || readback->end <= window_start || window_end <= readback->start) {
            continue;
        }
        // Another game thread is already waiting for this memory, or it was copied back ahead
        // of this one touching it: wait for the same copy.
        if (!readback->stale && readback->start <= window_start && window_end <= readback->end) {
            ++readback_stats.joined;
            RatePrefetch(*readback, true);
            return readback;
        }
    }
    SettleReadbacks(window_start, window_end);
    // A copy ahead would have spared this fault, so the next chance to make one isn't skipped,
    // even if the last one went stale.
    for (auto& window : hot_windows) {
        if (window.start == window_start && window.end == window_end) {
            window.skip = 0;
        }
    }

    auto readback = RecordReadback(arena, window_start, window_end);
    if (!readback) {
        return nullptr;
    }
    ++readback_stats.on_fault;
    scheduler.Flush();
    return readback;
}

std::shared_ptr<BufferCache::Readback> BufferCache::RecordReadback(const Buffer* arena, VAddr start,
                                                                   VAddr end) {
    auto readback = std::make_shared<Readback>();
    readback->arena_base = arena->cpu_addr;
    readback->start = start;
    readback->end = end;
    const u64 total_size_bytes = CollectDownloads(arena, start, end - start, readback->copies);
    if (total_size_bytes == 0) {
        return nullptr;
    }
    Common::Perf::ScopedStall stall{Common::Perf::Stall::BufferDownload, total_size_bytes};
    readback->staging =
        staging_pool.Request(total_size_bytes, Render::MemoryType::HostCached, 0, true);
    for (auto& copy : readback->copies) {
        copy.dstOffset += readback->staging.offset;
    }
    readback->tick = scheduler.CurrentTick();
    runtime.CopyBuffer(arena, readback->staging.buffer, readback->copies);
    readbacks.push_back(readback);
    readbacks_lo = std::min(readbacks_lo, readback->start);
    readbacks_hi = std::max(readbacks_hi, readback->end);
    // Bindings for writing over it must mark it stale (WrittenMemo).
    gpu_cleared_generation.fetch_add(1, std::memory_order_release);
    return readback;
}

static std::chrono::microseconds PrefetchFlushGap() {
    static const std::chrono::microseconds gap{[] {
        const char* env = std::getenv("INFAMOUS_PREFETCH_FLUSH_US");
        return env ? std::atoi(env) : 1000;
    }()};
    return gap;
}

void BufferCache::PrefetchReadbacks() {
    ApplyFinishedReadbacks();
    if (const auto now = std::chrono::steady_clock::now();
        now - last_residency_report >= std::chrono::seconds{10}) {
        last_residency_report = now;
        ReportResidency();
    }
    // INFAMOUS_PREFETCH_READBACKS=0 (settings.ini [Advanced] prefetch_readbacks = false) copies
    // memory back only when a game thread faults on it, to tell whether a problem comes from
    // copies made ahead.
    static const bool prefetch_enabled = [] {
        const char* env = std::getenv("INFAMOUS_PREFETCH_READBACKS");
        return !(env && env[0] == '0');
    }();
    if (hot_windows.empty() || !prefetch_enabled) {
        return;
    }
    // The game is about to read results of the work it was just told is done. Copying the
    // memory it read back recently now, behind that work, means it is mostly written back by
    // the time the game touches it, so its threads neither fault on it nor wait for the GPU.
    const auto now = std::chrono::steady_clock::now();
    std::erase_if(hot_windows,
                  [&](const HotWindow& window) { return now - window.last_fault > HotWindowLife; });
    // Gathered once, as this runs on every fence and checked each window against every copy.
    boost::container::small_vector<std::pair<VAddr, VAddr>, 32> in_flight_ranges;
    for (const auto& readback : readbacks) {
        if (!readback->Done()) {
            in_flight_ranges.emplace_back(readback->start, readback->end);
        }
    }
    boost::container::small_vector<std::shared_ptr<Readback>, 8> prefetched;
    for (auto& window : hot_windows) {
        if (!memory_tracker->IsRegionGpuModified(window.start, window.end - window.start)) {
            continue;
        }
        const bool in_flight = std::ranges::any_of(in_flight_ranges, [&](const auto& range) {
            return range.first < window.end && window.start < range.second;
        });
        if (in_flight) {
            continue;
        }
        if (window.skip > 0) {
            --window.skip;
            ++readback_stats.skipped;
            continue;
        }
        const auto [arena, start, end] = GetReadbackWindow(window.start, window.end - window.start);
        if (const auto readback = RecordReadback(arena, start, end)) {
            readback->prefetched = true;
            ++readback_stats.prefetched;
            in_flight_ranges.emplace_back(readback->start, readback->end);
            prefetched.push_back(readback);
        }
    }
    if (!prefetched.empty()) {
        // Written back by a thread of their own once the GPU is done with them, instead of by
        // the GPU thread on a later fence: that was hundreds of megabytes a second to copy.
        {
            std::scoped_lock lock{finished_readbacks_mutex};
            finished_readbacks.insert(finished_readbacks.end(), prefetched.begin(),
                                      prefetched.end());
        }
        finished_readbacks_cv.notify_one();
        prefetch_flush_tick = scheduler.CurrentTick();
    }
    // Submitted at most every PrefetchFlushGap (each submit starts recording state over): a game
    // thread touching the memory sooner flushes for itself (see the fault path above).
    if (prefetch_flush_tick == scheduler.CurrentTick() &&
        (now - last_prefetch_flush >= PrefetchFlushGap() || !AB_TEST_ON("prefetch_flush_gap"))) {
        last_prefetch_flush = now;
        scheduler.Flush();
    }

    if (now - last_readback_report >= std::chrono::seconds{10}) {
        last_readback_report = now;
        const double pickups = static_cast<double>(std::max<u64>(readback_stats.pickups, 1));
        LOG_INFO(Render,
                 "Readbacks: {} on game thread faults, {} of those waited for a copy already "
                 "made, {} made ahead, {} written back before the game touched them, {} skipped "
                 "as they kept going stale, {} windows tracked; game threads waited {:.2f} ms on "
                 "average for this thread to take theirs up, {:.1f} command buffers were in "
                 "flight then, and {:.0f}% were of memory the one being recorded hadn't touched; "
                 "{} exposure and arena reads let through stale ({} arena)",
                 readback_stats.on_fault + readback_stats.joined, readback_stats.joined,
                 readback_stats.prefetched, readback_stats.written_ahead, readback_stats.skipped,
                 hot_windows.size(), static_cast<double>(readback_stats.pickup_ns) / pickups / 1e6,
                 static_cast<double>(readback_stats.in_flight) / pickups,
                 static_cast<double>(readback_stats.untouched) * 100.0 / pickups,
                 readback_stats.released, readback_stats.released_particle);
        {
            const double waits =
                static_cast<double>(std::max<u64>(g_fault_waits.exchange(0), 1));
            LOG_INFO(Render,
                     "Readbacks: game thread waits for their own copies: {:.0f}, {:.2f} ms each "
                     "in all, of it {:.2f} ms after the GPU thread took them up (the GPU getting "
                     "to the copy), {:.0f} KB each",
                     waits, static_cast<double>(g_fault_total_ns.exchange(0)) / waits / 1e6,
                     static_cast<double>(g_fault_gpu_wait_ns.exchange(0)) / waits / 1e6,
                     static_cast<double>(g_fault_bytes.exchange(0)) / waits / 1024.0);
        }
        LOG_INFO(Render, "Readbacks: game thread faults by buffer bound for writing: {}",
                 WrittenBindingReport());
        readback_stats = {};
    }
}

void BufferCache::ApplyFinishedReadbacks() {
    // Copies made ahead are written back by a thread of their own as soon as the GPU is done
    // with them, and copies made for a game thread by the game thread waiting for them. Only
    // the copies the GPU wrote over again are left to recover here.
    for (const auto& readback : readbacks) {
        if (!readback->Done() && readback->stale) {
            RecoverReadback(*readback);
            RatePrefetch(*readback, false);
        }
    }
    PruneReadbacks();
}

void BufferCache::ReadbackThread(std::stop_token token) {
    Common::SetCurrentThreadName("InfamousSecondSon:ReadbackWriter");
    const vk::Device device = instance.GetDevice();
    const vk::Semaphore semaphore = scheduler.GetWorkSemaphore()->Handle();
    while (!token.stop_requested()) {
        std::shared_ptr<Readback> readback;
        {
            std::unique_lock lock{finished_readbacks_mutex};
            Common::CondvarWait(finished_readbacks_cv, lock, token,
                                [this] { return !finished_readbacks.empty(); });
            if (finished_readbacks.empty()) {
                continue;
            }
            readback = std::move(finished_readbacks.front());
            finished_readbacks.pop_front();
        }
        // Waits in steps, so that stopping isn't held up by a copy that will never finish.
        const vk::Semaphore copy_semaphore = semaphore;
        const u64 copy_tick = readback->tick;
        const vk::SemaphoreWaitInfo wait_info = {
            .semaphoreCount = 1,
            .pSemaphores = &copy_semaphore,
            .pValues = &copy_tick,
        };
        vk::Result result = vk::Result::eTimeout;
        while (result == vk::Result::eTimeout && !token.stop_requested() && !readback->Done()) {
            result = device.waitSemaphores(wait_info, 10'000'000);
        }
        // A game thread touching the memory meanwhile may have written it back already, and a
        // copy the GPU wrote over again is recovered by the GPU thread once it sees it is stale.
        if (result == vk::Result::eSuccess) {
            FinishReadback(*readback, true);
        }
    }
}

void BufferCache::DiscardDeadGpuData(VAddr device_addr, u64 size) {
    const auto discard = [this, device_addr, size] {
        const VAddr end = device_addr + size;
        // Copies back still in flight over the range won't be written back: their ranges are
        // put back first and then dropped with the rest.
        for (const auto& readback : readbacks) {
            if (!readback->Done() && readback->start < end && device_addr < readback->end) {
                readback->stale = true;
                RecoverReadback(*readback);
            }
        }
        u64 bytes = 0;
        memory_tracker->ForEachDownloadRange<false>(device_addr, size, [&](u64, u64 range) {
            bytes += range;
        });
        // All of it: pages the game wrote meanwhile were unmarked in the tracker already.
        gpu_modified_ranges.Subtract(device_addr, size);
        gpu_cleared_generation.fetch_add(1, std::memory_order_release);
        memory_tracker->UnmarkRegionAsGpuModifiedIf(device_addr, size, [] { return true; });
        g_arena_discard_bytes += bytes;
        if (++g_arena_discards % 1800 == 0) {
            LOG_INFO(Render, "Particle arena: {:.2f} MB of dead GPU data dropped a frame",
                     static_cast<double>(g_arena_discard_bytes) / 1800.0 / 1048576.0);
            g_arena_discard_bytes = 0;
        }
        // Done: copies back may be written there again (a newer half set meanwhile stays).
        VAddr expected = device_addr;
        g_dead_half.compare_exchange_strong(expected, 0);
    };
    if (!AsyncArenaDiscard()) {
        liverpool->SendOrderedCommand(discard);
        return;
    }
    // The GPU thread runs it before the next packet it reads (it serves commands between
    // packets), so before any of the frame refilling the half; the game goes on meanwhile.
    g_dead_half.store(device_addr);
    while (g_writing_back.load() != 0) {
        std::this_thread::yield();
    }
    liverpool->SendCommand(discard);
}

// inFAMOUS Second Son's particle arena is two 30 MB halves at [eboot+0x7d3eb10], alternating by
// frame (parity at [eboot+0x7d3eb38]). At the start of a frame the game refills the half of two
// frames ago, whose GPU data is dead by then (read at the last frame's start, its chain waited
// for at the last frame's end). Called from the game's main loop (memory_patcher) before it
// writes the half: each of those writes was a copy back from the GPU and a wait for it.
void PS4_SYSV_ABI ParticleArenaDiscardHook() {
    BufferCache* cache = g_discard_cache;
    const uintptr_t eboot = MemoryPatcher::g_eboot_address;
    if (!cache || eboot == 0) {
        return;
    }
    const VAddr base = *reinterpret_cast<const u64*>(eboot + 0x7d3eb10ULL);
    const u64 parity = *reinterpret_cast<const u64*>(eboot + 0x7d3eb38ULL);
    constexpr u64 Half = 0x1E00000ULL;
    if (base < 0x100000000ULL || base >= 0x1000000000ULL || parity > 1) {
        return;
    }
    if (const auto* refused = MemoryPatcher::g_particle_counts_refused) {
        static u32 seen = 0;
        if (const u32 now = *refused; now != seen) {
            LOG_WARNING(Render, "Particle updates with an impossible count left out: {}", now - seen);
            seen = now;
        }
    }
    if (g_particle_arena_lo.exchange(base, std::memory_order_relaxed) != base) {
        LOG_INFO(Render, "Particle arena at {:#x}, halves of {:#x}", base, Half);
    }
    g_particle_arena_hi.store(base + 2 * Half, std::memory_order_relaxed);
    g_particle_refill_half.store(base + parity * Half, std::memory_order_relaxed);
    cache->DiscardDeadGpuData(base + parity * Half, Half);
}

bool BufferCache::FinishReadback(Readback& readback, bool ahead) {
    if (!ahead) {
        Common::Perf::ScopedStall stall{Common::Perf::Stall::ReadbackWait};
        scheduler.GetWorkSemaphore()->Wait(readback.tick);
    }
    std::scoped_lock lock{readback.mutex};
    if (readback.applied) {
        return !ahead;
    }
    if (readback.recovered || readback.stale) {
        return false;
    }
    readback.staging.Invalidate();
    {
        // Not over the particle arena half the game is refilling (g_dead_half).
        g_writing_back.fetch_add(1);
        const VAddr dead = g_dead_half.load();
        for (const auto& copy : readback.copies) {
            const VAddr dst = readback.arena_base + copy.srcOffset;
            const u8* src = readback.staging.mapped + (copy.dstOffset - readback.staging.offset);
            const auto write = [&](VAddr begin, VAddr end) {
                if (begin < end) {
                    memory->TryWriteBacking(std::bit_cast<u8*>(begin), src + (begin - dst),
                                            end - begin);
                }
            };
            if (dead == 0) {
                write(dst, dst + copy.size);
            } else {
                write(dst, std::min<VAddr>(dst + copy.size, dead));
                write(std::max<VAddr>(dst, dead + ArenaHalf), dst + copy.size);
            }
        }
        g_writing_back.fetch_sub(1);
    }
    // The GPU thread marks a readback stale before it marks the memory GPU modified again,
    // which takes the region locks held while checking here, so a newer write keeps its mark.
    const bool unmarked = memory_tracker->UnmarkRegionAsGpuModifiedIf(
        readback.start, readback.end - readback.start, [&] { return !readback.stale.load(); });
    if (!unmarked) {
        return false;
    }
    readback.applied_ahead = ahead;
    readback.applied.store(true, std::memory_order_release);
    return true;
}

void BufferCache::RecoverReadback(Readback& readback) {
    std::scoped_lock lock{readback.mutex};
    if (readback.applied || readback.recovered) {
        return;
    }
    // Its ranges were taken out of the GPU modified ones when the copy was recorded. The copy
    // won't be used, so they are downloaded again with whatever the GPU wrote since.
    for (const auto& copy : readback.copies) {
        gpu_modified_ranges.Add(readback.arena_base + copy.srcOffset, copy.size);
    }
    readback.recovered.store(true, std::memory_order_release);
}

void BufferCache::SubmitOpenReadbacks(VAddr start, VAddr end) {
    const u64 open_tick = scheduler.CurrentTick();
    if (std::ranges::any_of(readbacks, [&](const auto& readback) {
            return !readback->Done() && readback->tick >= open_tick && readback->end > start &&
                   end > readback->start;
        })) {
        scheduler.Flush();
    }
}

void BufferCache::SettleReadbacks(VAddr start, VAddr end) {
    SubmitOpenReadbacks(start, end);
    // Copies back of overlapping memory are finished first, so one doesn't unmark memory the
    // other hasn't written back yet.
    for (const auto& readback : readbacks) {
        if (readback->Done() || readback->end <= start || end <= readback->start) {
            continue;
        }
        // An outdated copy won't be written back, so there is no need to wait for it. Copies
        // made ahead mostly go stale like this, and waiting for them took a tenth of the GPU
        // thread's time.
        if (readback->stale || !FinishReadback(*readback)) {
            RecoverReadback(*readback);
            RatePrefetch(*readback, false);
        } else {
            RatePrefetch(*readback, true);
        }
    }
}

void BufferCache::RatePrefetch(Readback& readback, bool useful) {
    if (!readback.prefetched || std::exchange(readback.rated, true)) {
        return;
    }
    const auto hot = std::ranges::find_if(hot_windows, [&](const HotWindow& window) {
        return window.start == readback.start && window.end == readback.end;
    });
    if (hot == hot_windows.end()) {
        return;
    }
    // Most copies made ahead went stale, the GPU writing the memory again before the game read
    // it, and copied 7-11 GB every 10 s for nothing. Windows that keep going stale are copied at
    // fewer of the chances, twice as few each time, until a copy is used again.
    if (useful) {
        hot->backoff = 0;
    } else {
        hot->backoff = std::min<u8>(static_cast<u8>(hot->backoff * 2 + 1), MaxPrefetchBackoffValue());
        hot->skip = hot->backoff;
    }
}

void BufferCache::PruneReadbacks() {

    std::erase_if(readbacks, [this](const std::shared_ptr<Readback>& readback) {
        if (!readback->Done()) {
            return false;
        }

        // Copies that went stale were counted against their window when recovered.
        if (readback->applied.load(std::memory_order_acquire)) {
            readback_stats.written_ahead += readback->applied_ahead ? 1 : 0;
            RatePrefetch(*readback, true);
        }
        staging_pool.FreeDeferred(readback->staging);
        readbacks_span_stale = true;
        return true;
    });
}

u64 BufferCache::CollectDownloads(const Buffer* arena, VAddr device_addr, u64 size,
                                  DownloadCopies& copies) {
    u64 total_size_bytes = 0;
    const VAddr arena_base = arena->cpu_addr;
    memory_tracker->ForEachDownloadRange<false>(device_addr, size, [&](u64 address, u64 size) {
        const auto add_download = [&](VAddr start, VAddr end) {
            const u64 new_offset = start - arena_base;
            const u64 new_size = end - start;
            copies.push_back(vk::BufferCopy{
                .srcOffset = new_offset,
                .dstOffset = total_size_bytes,
                .size = new_size,
            });
            // Align up to avoid cache conflicts
            constexpr u64 align = 64ULL;
            constexpr u64 mask = ~(align - 1ULL);
            total_size_bytes += (new_size + align - 1) & mask;
        };
        gpu_modified_ranges.ForEachInRange(address, size, add_download);
        gpu_modified_ranges.Subtract(address, size);
        gpu_cleared_generation.fetch_add(1, std::memory_order_release);
    });
    return total_size_bytes;
}

void BufferCache::DownloadMemory(const Buffer* arena, VAddr device_addr, u64 size) {
    DownloadCopies copies;
    const u64 total_size_bytes = CollectDownloads(arena, device_addr, size, copies);
    if (total_size_bytes == 0) {
        return;
    }
    // Reading back stalls until the GPU catches up with everything submitted so far.
    Common::Perf::ScopedStall stall{Common::Perf::Stall::BufferDownload, total_size_bytes};
    const auto download = staging_pool.Request(total_size_bytes, Render::MemoryType::HostCached);
    for (auto& copy : copies) {
        copy.dstOffset += download.offset;
    }
    runtime.CopyBuffer(arena, download.buffer, copies);
    scheduler.Finish();

    download.buffer->Invalidate(download.offset, download.size);
    const VAddr arena_base = arena->cpu_addr;
    for (const auto& copy : copies) {
        auto* dst_addr = std::bit_cast<u8*>(arena_base + copy.srcOffset);
        memory->TryWriteBacking(dst_addr, download.mapped + (copy.dstOffset - download.offset),
                                copy.size);
    }
    memory_tracker->UnmarkRegionAsGpuModified(device_addr, size, false);
}

void BufferCache::MarkReadbacksStale(VAddr device_addr, u64 size) {
    // Hundreds of readbacks can be in flight, and ~1800 written bindings a frame walked them all
    // for an overlap they rarely had.
    if (std::exchange(readbacks_span_stale, false)) {
        readbacks_lo = ~VAddr{0};
        readbacks_hi = 0;
        for (const auto& readback : readbacks) {
            readbacks_lo = std::min(readbacks_lo, readback->start);
            readbacks_hi = std::max(readbacks_hi, readback->end);
        }
    }
    if (device_addr >= readbacks_hi || device_addr + size <= readbacks_lo) {
        return;
    }
    for (const auto& readback : readbacks) {
        if (readback->start < device_addr + size && device_addr < readback->end) {
            readback->stale.store(true);
        }
    }
}

bool BufferCache::IsFullyMarked(VAddr device_addr, u64 size, u64 generation) {
    // Marked ranges only shrink with the generation, and the game's bindings keep landing in the
    // same few: a tree search for each was much of what a written binding cost.
    auto& known = marked_intervals[(device_addr >> 22) % marked_intervals.size()];
    if (known.generation == generation && known.lo <= device_addr &&
        device_addr + size <= known.hi) {
        return true;
    }
    const auto interval = gpu_modified_ranges.FindContaining(device_addr, size);
    if (!interval) {
        return false;
    }
    known = {interval->first, interval->second, generation};
    return true;
}

std::pair<const Buffer*, u64> BufferCache::ObtainBuffer(VAddr device_addr, u32 size,
                                                        bool is_written, bool is_texel_buffer,
                                                        bool is_read_tracked) {
    if (is_written && size != 0) {
        NoteFaultBlockWriter(device_addr, size);
    }
    // For read-only buffers use device local stream buffer to reduce renderpass breaks.
    if (!is_written && size <= STREAM_THRESHOLD && !IsRegionGpuModified(device_addr, size)) {

        // Memory the GPU has an up to date copy of is bound from that copy rather than copied
        // again on every use. Only when the read is reported to the runtime, so an upload over
        // it later waits for it, and no write to it is pending, as waiting for that would end
        // the render pass. Texel buffers are left alone, as an image they alias may have been
        // copied over their GPU copy.
        if (is_read_tracked && !is_texel_buffer && size != 0) {
            Common::Perf::Count(Common::Perf::Counter::SmallBuffers);
            const u64 first_block = device_addr >> block_shift;
            const u64 last_block = (device_addr + size - 1) >> block_shift;
            const auto* arena = GetArena(first_block, last_block);
            const u64 offset = arena->Offset(device_addr);
            if (!runtime.IsBufferAccessed(arena, offset, size)) {
                // Brought up to date in place if it isn't. That used to happen as a side effect:
                // inFAMOUS Second Son's vertex shaders bound its whole 2.6 GB memory pool, and
                // bringing that up to date for each draw covered these too. Since only the part
                // they read is (BufferWindow), copying these for every draw instead took a third
                // of the GPU thread's time.
                if (!memory_tracker->IsRegionUploaded(device_addr, size) &&
                    !(HotPagesEnabled() && memory_tracker->IsRegionHotCopied(device_addr, size))) {
                    // (Hot pages copied since the last sync point are as current as an upload
                    // would make them, and bound in place without taking the region's lock.)
                    // Memory the game writes again every frame, like its constants, is copied
                    // for the first use of its page in a frame and left unprotected: uploading
                    // it protected it again, ~1200 calls a frame at ~2 us each in city views
                    // (the GPU thread's costliest line), and the game faulted on it again the
                    // next frame. Later uses in the frame upload it as before, so a page many
                    // draws read costs one copy more at most, unless they are small enough to
                    // be copied each time too (see SmallRewriteAlwaysEnabled).
                    bool copy = false;
                    if (memory_tracker->IsRegionRewritten(device_addr, size)) {

                        copy = TakeSmallRewriteCopy(device_addr);
                        if (!copy && size <= SMALL_REWRITE_ALWAYS_THRESHOLD &&
                            SmallRewriteAlwaysEnabled() && TakeSmallRewriteAlwaysBytes(size)) {
                            copy = true;
                            Common::Perf::Count(Common::Perf::Counter::SmallBuffersRewrittenAgain);
                        }
                    }
                    if (copy) {
                        Common::Perf::Count(Common::Perf::Counter::SmallBuffersRewritten);
                        return CopyToStream(device_addr, size);
                    }
                    // Memory a draw of this command buffer read already can only be uploaded in
                    // order, which ends the render pass: in high city views ~400 times a frame,
                    // the GPU's costliest overhead there. Copied for the draw instead, and left
                    // CPU-modified for the next command buffer to upload ahead.
                    if (SmallInOrderStreamEnabled() &&
                        runtime.WouldUploadInOrder(arena, offset, size) &&
                        TakeInOrderStreamBytes(size)) {
                        Common::Perf::Count(Common::Perf::Counter::SmallBuffersStreamed);
                        return CopyToStream(device_addr, size);
                    }
                    Common::Perf::Count(Common::Perf::Counter::SmallBuffersSynced);
                    EnsureResident(arena, first_block, last_block);
                    SynchronizeMemory(arena, device_addr, size, false, false);
                }
                Common::Perf::Count(Common::Perf::Counter::SmallBuffersInPlace);
                MarkBlocksUsed(first_block, last_block);
                return {arena, offset};
            }
        }
        return CopyToStream(device_addr, size);
    }
    // Memory the game writes all of again frame after frame, like the buffers it fills for its
    // draws, is copied for the draw as small buffers are, and left unprotected. Uploading it and
    // protecting it again made the game fault on each of its pages again the next frame, and
    // nearly half of its faults were on pages that had faulted in that or the frame before. The
    // upload would have copied all of it too.
    // Texel buffers too, unless an image or metadata lies there, whose GPU copy may be newer:
    // 9 MB of them a frame in inFAMOUS Second Son's busy streets were uploaded and protected
    // again, so the game faulted on them the next frame and the GPU thread spent a tenth of its
    // time on that.
    // Read memory with nothing to upload (GPU-written, as the particle updates read): the long way
    // below only finds that out. INFAMOUS_AB=read_uploaded_fast.
    if (!is_written && !is_texel_buffer && size != 0 && AB_TEST_ON("read_uploaded_fast")) {
        const u64 first = device_addr >> block_shift;
        const u64 last = (device_addr + size - 1) >> block_shift;
        const Buffer* const known = address_space[first >> blocks_per_arena_page_shift];
        if (known && known == address_space[last >> blocks_per_arena_page_shift] &&
            IsResident(first, last) && memory_tracker->IsRegionUploaded(device_addr, size)) {
            MarkBlocksUsed(first, last);
            return {known, known->Offset(device_addr)};
        }
    }
    const auto plain_memory = [&] {
        return !is_texel_buffer || (!texture_cache.IsMeta(device_addr) &&
                                    !texture_cache.FindImageFromRange(device_addr, size));
    };
    if (!is_written && is_read_tracked && size <= REWRITE_STREAM_THRESHOLD &&
        memory_tracker->IsRegionRewritten(device_addr, size) &&
        !IsRegionGpuModified(device_addr, size) && plain_memory() &&
        TakeRewriteCopy(device_addr, size)) {
        Common::Perf::Count(Common::Perf::Counter::RewrittenBuffersCopied);
        return CopyToStream(device_addr, size);
    }
    if (!is_written && !is_texel_buffer && is_read_tracked && size != 0 &&
        memory_tracker->IsRegionCpuModified(device_addr, size)) {
        // Why memory about to be uploaded, and protected again after, wasn't copied instead.
        using Common::Perf::Counter;
        Common::Perf::Count(Counter::RewriteCandidates);
        if (size > REWRITE_STREAM_THRESHOLD) {
            Common::Perf::Count(Counter::RewriteTooBig);
            Common::Perf::Count(Counter::RewriteTooBigBytes, size);
        } else if (!memory_tracker->IsRegionFullyCpuModified(device_addr, size)) {
            Common::Perf::Count(Counter::RewriteNotFull);
        } else if (!memory_tracker->IsRegionRewritten(device_addr, size)) {
            Common::Perf::Count(Counter::RewriteNotRecent);
        } else if (IsRegionGpuModified(device_addr, size)) {
            Common::Perf::Count(Counter::RewriteGpuModified);
        } else if (rewrite_copy_bytes + size > MaxRewriteCopyBytes) {
            Common::Perf::Count(Counter::RewriteOverBudget);
        }
    }
    const u64 first_block = device_addr >> block_shift;
    const u64 last_block = (device_addr + size - 1) >> block_shift;
    // A buffer bound for writing again with nothing changed since (WrittenMemo).
    WrittenMemo* memo = nullptr;
    u64 memo_gpu_generation{};
    if (is_written && size != 0 && !tolerant_writer && AB_TEST_ON("written_memo")) {
        memo_gpu_generation = gpu_cleared_generation.load(std::memory_order_acquire);
        memo = &written_memo[((device_addr >> 8) ^ (device_addr >> 20) ^ size) %
                             written_memo.size()];
        // Not the CPU-modified generation: game write faults anywhere bump it ~100 times a
        // frame. Whether a page of this binding is CPU modified is a look at summary words.
        if (memo->addr == device_addr && memo->size == size && memo->texel == is_texel_buffer &&
            !memory_tracker->IsRegionCpuModified(device_addr, size)) {
            // The generation moves with every copy back anywhere, several a frame: 988 to 3177
            // bindings a frame went the long way in the 11-06 log. With it moved, this binding
            // still needs nothing if all of it is still marked: only a copy back over it must
            // learn of the write, as the long way tells it.
            bool ready = memo->gpu_generation == memo_gpu_generation;
            if (!ready && AB_TEST_ON("written_memo_ranges") &&
                IsFullyMarked(device_addr, size, memo_gpu_generation)) {
                MarkReadbacksStale(device_addr, size);
                memo->gpu_generation = memo_gpu_generation;
                ready = true;
            }
            if (ready) {
                ++written_memo_hits;
                MarkBlocksUsed(first_block, last_block);
                if (track_written_bindings) {
                    NoteWrittenBinding(device_addr, size);
                }
                return {memo->arena, memo->arena->Offset(device_addr)};
            }
        }
        ++written_memo_misses;
        // Not the same binding, as with the particle updates' moving ranges: 1150-1420 a frame went
        // the long way in the 11-06 log, ~1 ms of the dispatches' 1.6 ms binding. The long way does
        // nothing for one that's resident, not CPU modified and already all marked, so that's all
        // that is asked of it: no upload walk and no marking. Written texel buffers too: only reads of
        // them copy images in. INFAMOUS_AB=written_ranges_fast.
        if (AB_TEST_ON("written_ranges_fast")) {
            const u64 first_page = first_block >> blocks_per_arena_page_shift;
            const u64 last_page = last_block >> blocks_per_arena_page_shift;
            const Buffer* const known = address_space[first_page];
            const bool here = known && known == address_space[last_page] &&
                              IsResident(first_block, last_block);
            const bool cpu = here && memory_tracker->IsRegionCpuModified(device_addr, size);
            const bool marked = here && !cpu && IsFullyMarked(device_addr, size, memo_gpu_generation);
            ++written_long_way[!here ? 0 : cpu ? 1 : 2];
            if (marked) {
                --written_long_way[2];
                MarkReadbacksStale(device_addr, size);
                --written_memo_misses;
                ++written_memo_hits;
                MarkBlocksUsed(first_block, last_block);
                if (track_written_bindings) {
                    NoteWrittenBinding(device_addr, size);
                }
                *memo = {.addr = device_addr,
                         .size = size,
                         .texel = is_texel_buffer,
                         .arena = known,
                         .gpu_generation = memo_gpu_generation};
                return {known, known->Offset(device_addr)};
            }
        }
    }
    const auto* arena = GetArena(first_block, last_block);
    // Read-only memory the CPU modified that this command buffer already used would be uploaded
    // in order, ending the render pass; it is copied for the draw instead, within the frame's
    // copy budget, and uploaded ahead by a later command buffer.
    if (!is_written && !is_texel_buffer && size != 0 && size <= IN_ORDER_STREAM_THRESHOLD &&
        SmallInOrderStreamEnabled() &&
        !(HotPagesEnabled() && memory_tracker->IsRegionHotCopied(device_addr, size)) &&
        memory_tracker->IsRegionCpuModified(device_addr, size) &&
        !IsRegionGpuModified(device_addr, size) &&
        runtime.WouldUploadInOrder(arena, arena->Offset(device_addr), size) &&
        TakeInOrderStreamBytes(size)) {
        Common::Perf::Count(Common::Perf::Counter::InOrderUploadsStreamed);
        return CopyToStream(device_addr, size);
    }
    const u64 long_tick0 = memo ? __rdtsc() : 0;
    EnsureResident(arena, first_block, last_block);
    const u64 long_tick1 = memo ? __rdtsc() : 0;
    if (is_written) {
        // Before the memory is marked GPU modified, so a game thread about to apply an older copy
        // of it back sees this under the region lock that marking takes.
        MarkReadbacksStale(device_addr, size);
    }
    // Also copies in an image the texel buffer aliases, so that isn't repeated here. Memory read
    // here whose CPU-modified pages are all hot pages copied since the last sync point is as
    // current as an upload would make it, and isn't walked again under the region's lock.
    if (is_written || is_texel_buffer || !HotPagesEnabled() ||
        !memory_tracker->IsRegionHotCopied(device_addr, size)) {
        SynchronizeMemory(arena, device_addr, size, is_written, is_texel_buffer);
    }
    const u64 long_tick2 = memo ? __rdtsc() : 0;
    // Buffers written by every draw or dispatch are usually still marked from the last one, and
    // marking them again changes nothing but costs a tree update.
    if (is_written && !gpu_modified_ranges.Contains(device_addr, size)) {
        gpu_modified_ranges.Add(device_addr, size);
    }
    if (memo) {
        const u64 long_tick3 = __rdtsc();
        written_long_way_ticks[0] += long_tick1 - long_tick0;
        written_long_way_ticks[1] += long_tick2 - long_tick1;
        written_long_way_ticks[2] += long_tick3 - long_tick2;
    }
    if (is_written) {
        if (tolerant_writer) [[unlikely]] {
            NoteTolerantWrite(device_addr, size);
        }

        if (track_written_bindings) {
            NoteWrittenBinding(device_addr, size);
        }
        // The generations were taken before any of the above: a change while it ran leaves the
        // memo stale, and the next binding takes the long way again.
        if (memo) {
            *memo = {.addr = device_addr,
                     .size = size,
                     .texel = is_texel_buffer,
                     .arena = arena,
                     .gpu_generation = memo_gpu_generation};
        }
    }
    return {arena, arena->Offset(device_addr)};
}

std::pair<const Buffer*, u64> BufferCache::ObtainBufferWindow(
    VAddr device_addr, u64 size, std::span<const std::pair<u64, u64>> windows) {
    const u64 first_block = device_addr >> block_shift;
    const u64 last_block = (device_addr + size - 1) >> block_shift;
    const auto* arena = GetArena(first_block, last_block);
    for (const auto& [window_start, window_end] : windows) {
        if (window_end <= window_start) {
            continue;
        }
        const VAddr start = device_addr + window_start;
        const VAddr end = device_addr + window_end;
        EnsureResident(arena, start >> block_shift, (end - 1) >> block_shift);
        SynchronizeMemory(arena, start, static_cast<u32>(end - start), false, false);
    }
    return {arena, arena->Offset(device_addr)};
}

std::optional<std::pair<const Buffer*, u64>> BufferCache::ObtainBufferWindowForWorker(
    VAddr device_addr, u64 size, std::span<const std::pair<u64, u64>> windows,
    std::vector<std::pair<VAddr, u64>>* defer) {
    const u64 first_block = device_addr >> block_shift;
    const u64 last_block = (device_addr + size - 1) >> block_shift;
    // Only looked up, as ObtainBufferForWorker does.
    const Buffer* arena = address_space[first_block >> blocks_per_arena_page_shift];
    if (!arena || address_space[last_block >> blocks_per_arena_page_shift] != arena) {
        return std::nullopt;
    }
    for (const auto& [window_start, window_end] : windows) {
        if (window_end <= window_start) {
            continue;
        }
        const VAddr start = device_addr + window_start;
        const u64 bytes = window_end - window_start;
        if (!IsResident(start >> block_shift, (start + bytes - 1) >> block_shift) ||
            (!memory_tracker->IsRegionUploaded(start, bytes) &&
             !(HotPagesEnabled() && memory_tracker->IsRegionHotCopied(start, bytes)))) {
            // Left to stage B to make current before the part is replayed (SyncForWorker),
            // unless that upload would have to be in order.
            if (!defer || runtime.WouldUploadInOrder(arena, arena->Offset(start), bytes)) {
                return std::nullopt;
            }
            defer->emplace_back(start, bytes);
        }
    }
    for (const auto& [window_start, window_end] : windows) {
        if (window_end > window_start) {
            const VAddr start = device_addr + window_start;
            MarkBlocksUsedForWorker(start >> block_shift, (start + window_end - window_start - 1) >> block_shift);
        }
    }
    return std::pair{arena, arena->Offset(device_addr)};
}

bool BufferCache::WorkerTexelPlain(VAddr device_addr, u64 size) {
    // Stage B would copy an image or metadata that lies there into the buffer first; with
    // neither, a texel buffer is plain memory. Only looked up: images are made and dropped by
    // stage B, which is in its own part meanwhile.
    return WorkerTexelEnabled() && !texture_cache.IsMeta(device_addr) &&
           !texture_cache.HasImageStartingAt(device_addr, size);
}

std::optional<std::pair<const Buffer*, u64>> BufferCache::DeferBufferForWorker(
    VAddr device_addr, u64 size) const {
    if (size == 0) {
        return std::nullopt;
    }
    const u64 first_block = device_addr >> block_shift;
    const u64 last_block = (device_addr + size - 1) >> block_shift;
    const Buffer* arena = address_space[first_block >> blocks_per_arena_page_shift];
    if (!arena || address_space[last_block >> blocks_per_arena_page_shift] != arena) {
        return std::nullopt;
    }
    const u64 offset = arena->Offset(device_addr);
    if (runtime.WouldUploadInOrder(arena, offset, size)) {
        return std::nullopt;
    }
    return std::pair{arena, offset};
}

bool BufferCache::WorkerSyncInOrder(VAddr device_addr, u64 size) const {
    const u64 first_block = device_addr >> block_shift;
    const Buffer* arena = address_space[first_block >> blocks_per_arena_page_shift];
    return !arena || runtime.WouldUploadInOrder(arena, arena->Offset(device_addr), size);
}

void BufferCache::SyncForWorker(VAddr device_addr, u64 size) {
    const u64 first_block = device_addr >> block_shift;
    const u64 last_block = (device_addr + size - 1) >> block_shift;
    const auto* arena = GetArena(first_block, last_block);
    EnsureResident(arena, first_block, last_block);
    SynchronizeMemory(arena, device_addr, static_cast<u32>(size), false, false);
    MarkBlocksUsed(first_block, last_block);
}

std::optional<std::pair<const Buffer*, u64>> BufferCache::ObtainBufferForWorker(
    VAddr device_addr, u32 size, bool is_texel_buffer, WorkerStream& stream) {
    // The same choices ObtainBuffer makes for a tracked read, but only the ones that copy into
    // the stream buffer or bind memory that is current and resident in place.
    const auto stream_copy = [&]() -> std::optional<std::pair<const Buffer*, u64>> {
        const u64 at = Common::AlignUp(stream.used, instance.UniformMinAlignment());
        if (at + size > stream.size) {
            return std::nullopt;
        }
        if (size != 0) {
            memory->CopySparseMemory(device_addr, stream.data + at, size);
        }
        stream.used = at + size;
        return std::pair{static_cast<const Buffer*>(&stream_buffer), stream.base_offset + at};
    };
    // The game's constants: ~10300 bindings a frame, 92% on a page already found rewritten in the
    // frame (11-06 log). Each went through five tracker walks and a lock all parts share to reach
    // the same copy. A page found so stays so for this run: nothing in a run marks memory GPU
    // written (a written binding stops the part), and a copy is current whatever else changed.
    // INFAMOUS_AB=rewrite_page_memo.
    const u64 memo_page = device_addr >> 12;
    const bool memo_fits = !is_texel_buffer && size != 0 &&
                           size <= SMALL_REWRITE_ALWAYS_THRESHOLD &&
                           ((device_addr + size - 1) >> 12) == memo_page;
    u64& memo_slot = stream.copy_pages[memo_page % stream.copy_pages.size()];
    if (memo_fits && memo_slot == memo_page && AB_TEST_ON("rewrite_page_memo")) {
        Common::Perf::Count(Common::Perf::Counter::SmallBuffers);
        Common::Perf::Count(Common::Perf::Counter::SmallBuffersRewritten);
        return stream_copy();
    }
    const u64 first_block = device_addr >> block_shift;
    const u64 last_block = (device_addr + std::max<u32>(size, 1) - 1) >> block_shift;
    // Arenas are only looked up: making one is for the draw recording thread.
    const auto arena_of = [&]() -> const Buffer* {
        const u64 first_page = first_block >> blocks_per_arena_page_shift;
        const u64 last_page = last_block >> blocks_per_arena_page_shift;
        const Buffer* arena = address_space[first_page];
        return arena && address_space[last_page] == arena ? arena : nullptr;
    };
    if (size <= STREAM_THRESHOLD && !IsRegionGpuModified(device_addr, size)) {
        if (!is_texel_buffer && size != 0) {
            Common::Perf::Count(Common::Perf::Counter::SmallBuffers);
            const Buffer* arena = arena_of();
            if (!arena) {
                return std::nullopt;
            }
            const u64 offset = arena->Offset(device_addr);
            if (!runtime.IsBufferAccessed(arena, offset, size)) {
                if (!memory_tracker->IsRegionUploaded(device_addr, size) &&
                    !(HotPagesEnabled() && memory_tracker->IsRegionHotCopied(device_addr, size))) {
                    bool copy = false;
                    if (memory_tracker->IsRegionRewritten(device_addr, size)) {
                        // Small ones are copied whichever way the frame's tally goes, so no parts
                        // queue for its lock (0.7% of the draw thread even with the page memo);
                        // the part's stream share limits them.
                        if (size <= SMALL_REWRITE_ALWAYS_THRESHOLD && SmallRewriteAlwaysEnabled()) {
                            copy = true;
                        } else {
                            std::scoped_lock lock{worker_mutex};
                            copy = TakeSmallRewriteCopy(device_addr);
                        }
                    }
                    if (copy) {
                        if (memo_fits && SmallRewriteAlwaysEnabled()) {
                            memo_slot = memo_page;
                        }
                        Common::Perf::Count(Common::Perf::Counter::SmallBuffersRewritten);
                        return stream_copy();
                    }
                    if (SmallInOrderStreamEnabled() &&
                        runtime.WouldUploadInOrder(arena, offset, size)) {
                        std::unique_lock lock{worker_mutex};
                        if (TakeInOrderStreamBytes(size)) {
                            lock.unlock();
                            Common::Perf::Count(Common::Perf::Counter::SmallBuffersStreamed);
                            return stream_copy();
                        }
                    }
                    // Would be uploaded.
                    return std::nullopt;
                }
                Common::Perf::Count(Common::Perf::Counter::SmallBuffersInPlace);
                MarkBlocksUsedForWorker(first_block, last_block);
                return std::pair{arena, offset};
            }
        }
        return stream_copy();
    }
    if (is_texel_buffer && !WorkerTexelPlain(device_addr, size)) {
        // An image it aliases may have to be copied in first.
        return std::nullopt;
    }
    if (size <= REWRITE_STREAM_THRESHOLD && memory_tracker->IsRegionRewritten(device_addr, size) &&
        !IsRegionGpuModified(device_addr, size)) {
        std::unique_lock lock{worker_mutex};
        if (TakeRewriteCopy(device_addr, size)) {
            lock.unlock();
            Common::Perf::Count(Common::Perf::Counter::RewrittenBuffersCopied);
            return stream_copy();
        }
    }
    const Buffer* arena = arena_of();
    if (!arena || size == 0) {
        return std::nullopt;
    }
    const u64 offset = arena->Offset(device_addr);
    if (size <= IN_ORDER_STREAM_THRESHOLD && SmallInOrderStreamEnabled() &&
        !(HotPagesEnabled() && memory_tracker->IsRegionHotCopied(device_addr, size)) &&
        memory_tracker->IsRegionCpuModified(device_addr, size) &&
        !IsRegionGpuModified(device_addr, size) &&
        runtime.WouldUploadInOrder(arena, offset, size)) {
        std::unique_lock lock{worker_mutex};
        if (TakeInOrderStreamBytes(size)) {
            lock.unlock();
            Common::Perf::Count(Common::Perf::Counter::InOrderUploadsStreamed);
            return stream_copy();
        }
    }
    // Memory the CPU modified since its upload, which stage B would upload ahead: copied for the
    // draw instead, so the worker goes on (it stopped there ~40 times a frame on the street
    // bench), and left CPU-modified for B to upload when it next binds it. Not where the GPU
    // wrote: its copy is the current one there.
    if (size <= IN_ORDER_STREAM_THRESHOLD && WorkerUploadCopyEnabled() &&
        !memory_tracker->IsRegionUploaded(device_addr, size) &&
        !(HotPagesEnabled() && memory_tracker->IsRegionHotCopied(device_addr, size)) &&
        !IsRegionGpuModified(device_addr, size)) {
        std::unique_lock lock{worker_mutex};
        if (TakeInOrderStreamBytes(size)) {
            lock.unlock();
            Common::Perf::Count(Common::Perf::Counter::InOrderUploadsStreamed);
            return stream_copy();
        }
    }
    if (!IsResident(first_block, last_block)) {
        return std::nullopt;
    }
    // In place only if there is nothing to upload: no page the CPU modified since its upload
    // (GPU modified pages are current on the GPU), or only hot pages copied already.
    if (!memory_tracker->IsRegionUploaded(device_addr, size) &&
        !(HotPagesEnabled() && memory_tracker->IsRegionHotCopied(device_addr, size))) {
        return std::nullopt;
    }
    MarkBlocksUsedForWorker(first_block, last_block);
    return std::pair{arena, offset};
}

bool BufferCache::IsResident(u64 first_block, u64 last_block) const {
    const u64 granule_blocks = std::max<u64>(RESIDENCY_GRANULE_SIZE >> block_shift, 1);
    const u64 first_granule = Common::AlignDown(first_block, granule_blocks) / granule_blocks;
    const u64 last_granule = (Common::AlignUp(last_block + 1, granule_blocks) - 1) / granule_blocks;
    if ((last_granule >> 6) >= resident_granules.size()) {
        return false;
    }
    for (u64 granule = first_granule; granule <= last_granule; ++granule) {
        if (!(resident_granules[granule >> 6] & (1ULL << (granule & 63)))) {
            return false;
        }
    }
    return true;
}

bool BufferCache::TakeSmallRewriteAlwaysBytes(u64 size) {
    const u64 frame = Common::Perf::FrameNumber();
    if (frame != small_rewrite_always_frame) {
        small_rewrite_always_frame = frame;
        small_rewrite_always_bytes = 0;
    }
    if (small_rewrite_always_bytes + size > MaxSmallRewriteAlwaysBytes) {
        return false;
    }
    small_rewrite_always_bytes += size;
    return true;
}

bool BufferCache::TakeInOrderStreamBytes(u64 size) {
    const u64 frame = Common::Perf::FrameNumber();
    if (frame != in_order_stream_frame) {
        in_order_stream_frame = frame;
        in_order_stream_bytes = 0;
    }
    if (in_order_stream_bytes + size > MaxInOrderStreamBytes) {
        return false;
    }
    in_order_stream_bytes += size;
    return true;
}

bool BufferCache::TakeSmallRewriteCopy(VAddr device_addr) {
    const u64 frame = Common::Perf::FrameNumber();
    const u64 page = device_addr >> 12;
    auto& entry = small_rewrite_copies[page % small_rewrite_copies.size()];
    if (entry.page == page && entry.frame == frame) {
        return false;
    }
    entry = {page, frame};
    return true;
}

// Draws of a command buffer often bind the same small memory (a pass's constants, a mesh's
// skinning matrices), and each one copied it again: on a 4-core laptop ~6700 copies a frame,
// and the copies, their maps and flushes were a tenth of the draw thread (11-03 profile). A later
// draw binds the earlier copy when nothing can have changed the memory for it since: the same
// command buffer (the copy's region of the stream buffer lives until that one is done), the same
// hot page epoch (no new submission or wait where the CPU may have written for the GPU, as for
// hot pages) and no wrap of the stream buffer. GPU-modified memory never comes here.
// 44% reused on the bench with no measurable gain there (11-03), but city views made 28k copies a
// frame, 26k of them of memory already copied that frame, with the draw thread the limit (11-09):
// on. Also not across a command processor write (WRITE_DATA / DMA_DATA, stream_write_epoch).
// INFAMOUS_STREAM_DEDUPE=0 turns it off.
static bool StreamDedupeEnabled() {
    static const bool enabled = [] {
        const char* env = std::getenv("INFAMOUS_STREAM_DEDUPE");
        return !(env && env[0] == '0');
    }();
    return enabled && AB_TEST_ON("stream_dedupe");
}

std::pair<const Buffer*, u64> BufferCache::CopyToStream(VAddr device_addr, u32 size) {
    Common::Perf::Count(Common::Perf::Counter::StreamCopies);
    const u64 tick = scheduler.CurrentTick();
    const u64 epoch = hot_page_epoch.load(std::memory_order_relaxed);
    const u64 cp_epoch = stream_write_epoch.load(std::memory_order_relaxed);
    auto& entry = stream_copies[((device_addr >> 4) ^ (u64{size} << 7)) % stream_copies.size()];
    const bool dedupe = StreamDedupeEnabled();
    if (dedupe && entry.address == device_addr && entry.size == size && entry.tick == tick &&
        entry.epoch == epoch && entry.cp_epoch == cp_epoch &&
        entry.wraps == stream_buffer.Wraps()) {
        Common::Perf::Count(Common::Perf::Counter::StreamCopiesReused);
        return {&stream_buffer, entry.offset};
    }
    const auto [data, offset] = stream_buffer.Map(size, instance.UniformMinAlignment());
    memory->CopySparseMemory(device_addr, data, size);
    stream_buffer.Commit();
    if (dedupe) {
        entry = {device_addr, size, tick, epoch, stream_buffer.Wraps(), offset, cp_epoch};
    }
    static const bool hazard = [] {
        const char* env = std::getenv("INFAMOUS_IN_PLACE_HAZARD");
        return env && env[0] == '1';
    }();
    if (hazard) [[unlikely]] {
        SampleInPlaceHazard(device_addr, size, tick);
    }
    return {&stream_buffer, offset};
}

namespace {
u64 HashBytes(const u8* data, u32 size) {
    u64 h = 0xcbf29ce484222325ULL;
    for (u32 i = 0; i < size; ++i) {
        h = (h ^ data[i]) * 0x100000001b3ULL;
    }
    return h;
}
} // Anonymous namespace

void BufferCache::SampleInPlaceHazard(VAddr device_addr, u32 size, u64 tick) {
    // ~13k stream copies a frame: checked every 16th, one in 64 sampled, so the ring holds
    // ~5 frames of samples while the host GPU runs 1-2 frames behind.
    if ((++hazard_calls & 15) == 0) {
        CheckInPlaceHazards();
    }
    if ((hazard_calls & 63) != 1 || size > 4096) {
        return;
    }
    std::array<u8, 4096> bytes;
    memory->CopySparseMemory(device_addr, bytes.data(), size);
    if (hazard_next - hazard_check >= hazard_samples.size()) {
        ++hazard_check; // the oldest, its command buffer not finished yet
        ++hazard_dropped;
    }
    auto& sample = hazard_samples[hazard_next++ % hazard_samples.size()];
    sample = {device_addr, size, tick, HashBytes(bytes.data(), size),
              Common::Perf::FrameNumber()};
}

void BufferCache::CheckInPlaceHazards() {
    const u64 frame = Common::Perf::FrameNumber();
    std::array<u8, 4096> bytes;
    // Samples are in tick order: from the oldest, as far as the host GPU has finished.
    for (; hazard_check != hazard_next; ++hazard_check) {
        auto& sample = hazard_samples[hazard_check % hazard_samples.size()];
        if (!scheduler.IsFree(sample.tick)) {
            break;
        }
        // GPU-written since: read protected, and not what an in-place read would race with.
        if (!IsRegionGpuModified(sample.address, sample.size)) {
            memory->CopySparseMemory(sample.address, bytes.data(), sample.size);
            const bool same = HashBytes(bytes.data(), sample.size) == sample.hash;
            hazard_same += same ? 1 : 0;
            hazard_changed += same ? 0 : 1;
            hazard_frames_sum += frame - sample.frame;
        }
    }
    if (frame >= hazard_log_frame + 600) {
        const u64 checked = hazard_same + hazard_changed;
        LOG_INFO(Render_Vulkan,
                 "In place hazard: of {} sampled stream copies checked once the GPU had finished "
                 "with them, {} still held what was copied and {} had changed ({:.1f}%), {:.2f} "
                 "frames after the copy on average; {} not checked in time",
                 checked, hazard_same, hazard_changed,
                 checked ? 100.0 * static_cast<double>(hazard_changed) / checked : 0.0,
                 checked ? static_cast<double>(hazard_frames_sum) / checked : 0.0,
                 hazard_dropped);
        hazard_same = hazard_changed = hazard_dropped = hazard_frames_sum = 0;
        hazard_log_frame = frame;
    }
}

bool BufferCache::TakeRewriteCopy(VAddr device_addr, u64 size) {
    const u64 frame = Common::Perf::FrameNumber();
    if (frame != rewrite_copy_frame) {
        rewrite_copy_frame = frame;
        rewrite_copy_bytes = 0;
    }
    if (rewrite_copy_bytes + size > MaxRewriteCopyBytes) {
        return false;
    }
    // Memory many draws bind, like constants of a whole pass, is uploaded once a frame instead,
    // as copying it for each draw would cost more than its faults.
    auto& copy = rewrite_copies[(device_addr >> 8) % rewrite_copies.size()];
    if (copy.address == device_addr && copy.frame == frame) {
        return false;
    }
    copy = {device_addr, frame};
    rewrite_copy_bytes += size;
    return true;
}

std::pair<const Buffer*, u64> BufferCache::ObtainBufferForImage(VAddr device_addr, u32 size) {
    if (IsRegionGpuModified(device_addr, size)) {
        return ObtainBuffer(device_addr, size, false);
    }
    const auto staging = staging_pool.Request(size, Render::MemoryType::HostUncached,
                                              instance.StorageMinAlignment());
    CopyPool::Instance().Copy(memory, device_addr, staging.mapped, staging.size);
    staging.Flush();
    return {staging.buffer, staging.offset};
}

bool BufferCache::IsRegionCpuModified(VAddr addr, size_t size) {
    return memory_tracker->IsRegionCpuModified(addr, size);
}

bool BufferCache::IsRegionGpuModified(VAddr addr, size_t size) {
    return memory_tracker->IsRegionGpuModified(addr, size);
}

void BufferCache::SynchronizeDmaBuffers() {
    fault_process_pending = true;
    // Draws whose shaders read memory freely often come one after another with nothing written
    // by the CPU in between, and going over all memory in use for each was for nothing then.
    const u64 generation = cpu_modified_generation.load(std::memory_order_acquire);
    if (generation == dma_synced_generation) {
        return;
    }
    Common::Perf::ScopedStall stall{Common::Perf::Stall::DmaSync};
    Common::Perf::Count(Common::Perf::Counter::DmaSyncs);
    for (const auto& range : resident_ranges) {
        const u64 page = range.start >> (ARENA_PAGE_BITS - block_shift);
        const VAddr device_addr = range.start << block_shift;
        const u64 size = (range.end - range.start) << block_shift;
        SynchronizeMemory(address_space[page], device_addr, size, false, false);
    }
    dma_synced_generation = generation;
}

const Buffer* BufferCache::GetArena(u64 first_block, u64 last_block) {
    const u64 first_page = first_block >> blocks_per_arena_page_shift;
    const u64 last_page = last_block >> blocks_per_arena_page_shift;
    ASSERT_MSG(last_page - first_page <= 1,
               "Buffer request cannot span more than two VA arena pages");

    const auto* first_arena = address_space[first_page];
    const auto* last_arena = address_space[last_page];
    if (first_arena == last_arena) {
        if (!first_arena) {
            const u64 base_block = Common::AlignDownPow2<u64>(first_block, blocks_per_arena_page);
            const u64 num_pages = last_page - first_page + 1;
            const auto* new_arena =
                &arenas.emplace_back(instance, base_block << block_shift,
                                     num_pages << ARENA_PAGE_BITS, MemoryType::Sparse);
            address_space[first_page] = new_arena;
            address_space[last_page] = new_arena;
            WriteBdaBounds();
        }
        return address_space[first_page];
    }

    LOG_WARNING(Render, "Migrating arena");

    const u64 first_addr = first_arena ? first_arena->cpu_addr : (first_page << ARENA_PAGE_BITS);
    const u64 first_size = first_arena ? first_arena->size_bytes : ARENA_PAGE_SIZE;
    const u64 last_size = last_arena ? last_arena->size_bytes : ARENA_PAGE_SIZE;

    const u64 base_block = first_addr >> block_shift;
    const u64 total_size = first_size + last_size;
    const u64 end_block = (first_addr + total_size) >> block_shift;
    auto* new_arena = &arenas.emplace_back(instance, first_addr, total_size, MemoryType::Sparse);
    auto* bind = BindsForArena(new_arena);
    resident_ranges.ForEachInRange(base_block, end_block, [&](const Backing& backing) {
        const u64 start = std::max(base_block, backing.start);
        const u64 end = std::min(end_block, backing.end);
        bind->binds.push_back(vk::SparseMemoryBind{
            .resourceOffset = (start - base_block) << block_shift,
            .size = (end - start) << block_shift,
            .memory = backing.memory,
            .memoryOffset = (backing.offset + start - backing.start) << block_shift,
        });
    });

    u64 base_page = first_addr >> ARENA_PAGE_BITS;
    for (u32 page = 0; page < (first_size >> ARENA_PAGE_BITS); ++page) {
        address_space[base_page + page] = new_arena;
    }
    base_page = last_page;
    for (u32 page = 0; page < (last_size >> ARENA_PAGE_BITS); ++page) {
        address_space[base_page + page] = new_arena;
    }
    WriteBdaBounds();
    return new_arena;
}

void BufferCache::BackBdaEntries(u64 first_entry, u64 end_entry) {
    if (!bda_table_sparse || first_entry >= end_entry) {
        return;
    }
    const u64 last = ((end_entry * sizeof(vk::DeviceAddress)) - 1) >> block_shift;
    for (u64 part = (first_entry * sizeof(vk::DeviceAddress)) >> block_shift; part <= last; ++part) {
        if (bda_table_bound[part]) {
            continue;
        }
        bda_table_bound[part] = true;
        const auto [device_memory, memory_offset] = AllocateResidency(block_size);
        // Bound by the submission the fill and the copies after it are in.
        BindsForArena(bda_pagetable_buffer.get())
            ->binds.push_back(vk::SparseMemoryBind{
                .resourceOffset = part << block_shift,
                .size = block_size,
                .memory = device_memory,
                .memoryOffset = memory_offset,
            });
        runtime.FillBuffer(bda_pagetable_buffer.get(), part << block_shift, block_size, 0u);
    }
}

void BufferCache::WriteBdaBounds() {
    // Arenas are never freed (a migrated one stays, as page table entries still point into it).
    u64 lo = ~0ULL;
    u64 hi = 0;
    for (const auto& arena : arenas) {
        lo = std::min<u64>(lo, arena.BufferDeviceAddress());
        hi = std::max<u64>(hi, arena.BufferDeviceAddress() + arena.SizeBytes());
    }
    const auto staging = staging_pool.Request(2 * sizeof(u64), MemoryType::HostUncached);
    const std::array<u64, 2> bounds{lo, hi};
    std::memcpy(staging.mapped, bounds.data(), sizeof(bounds));
    staging.Flush();
    const vk::BufferCopy copy{
        .srcOffset = staging.offset,
        .dstOffset = 0,
        .size = sizeof(bounds),
    };
    runtime.CopyBuffer(staging.buffer, bda_pagetable_buffer.get(), {&copy, 1});
    LOG_INFO(Render, "Arena GPU addresses {:#x}-{:#x}: page table lookups outside are refused",
             lo, hi);
}

void BufferCache::RepairBdaEntries(VAddr start, VAddr end) {
    const u64 first_block = start >> block_shift;
    const u64 end_block = (end + (u64{1} << block_shift) - 1) >> block_shift;
    std::vector<std::pair<u64, u64>> ranges;
    resident_ranges.ForEachInRange(first_block, end_block, [&](const Backing& backing) {
        ranges.emplace_back(std::max(first_block, backing.start), std::min(end_block, backing.end));
    });
    for (const auto& [a, b] : ranges) {
        BackBdaEntries(a, b);
    }
    if (ranges.empty()) {
        return;
    }
    u64 num_entries = 0;
    for (const auto& [a, b] : ranges) {
        num_entries += b - a;
    }
    const auto staging =
        staging_pool.Request(num_entries * sizeof(vk::DeviceAddress), MemoryType::HostUncached);
    auto* entries = reinterpret_cast<vk::DeviceAddress*>(staging.mapped);
    boost::container::small_vector<vk::BufferCopy, 8> copies;
    u64 offset = staging.offset;
    for (const auto& [a, b] : ranges) {
        for (u64 block = a; block < b; ++block) {
            // The arena of the address now: a migrated one holds every range resident before.
            const Buffer* arena = address_space[block >> blocks_per_arena_page_shift];
            ASSERT(arena);
            *(entries++) = arena->BufferDeviceAddress() + ((block << block_shift) - arena->cpu_addr);
        }
        const u64 size = (b - a) * sizeof(vk::DeviceAddress);
        copies.emplace_back(offset, a * sizeof(vk::DeviceAddress), size);
        offset += size;
    }
    staging.Flush();
    runtime.CopyBuffer(staging.buffer, bda_pagetable_buffer.get(), copies);
    LOG_WARNING(Render, "Page table entries of resident memory {:#x}-{:#x} were unusable to a "
                "shader: written again", start, end);
}

void BufferCache::MarkBlocksUsed(u64 first_block, u64 last_block) {
    if (used_blocks_ever.empty()) {
        const u64 num_blocks = u64{NUM_ARENA_PAGES} << blocks_per_arena_page_shift;
        used_blocks_ever.resize((num_blocks + 63) / 64);
        used_blocks_recent.resize(used_blocks_ever.size());
    }
    // A word at a time: bindings span up to GBs of blocks, and a bit at a time was ~6% of the
    // GPU thread.
    const u64 num_words = used_blocks_ever.size();
    const u64 first_word = first_block >> 6;
    const u64 last_word = std::min<u64>(last_block >> 6, num_words - 1);
    for (u64 word = first_word; word <= last_word && word < num_words; ++word) {
        u64 mask = ~0ULL;
        if (word == first_word) {
            mask &= ~0ULL << (first_block & 63);
        }
        if (word == (last_block >> 6)) {
            mask &= ~0ULL >> (63 - (last_block & 63));
        }
        used_blocks_ever[word] |= mask;
        used_blocks_recent[word] |= mask;
    }
}

void BufferCache::MarkBlocksUsedForWorker(u64 first_block, u64 last_block) {
    // Draw workers mark at once, without worker_mutex: taken for each binding, it held the
    // parts up on each other. Only bits not set yet are written (atomically).
    if (used_blocks_ever.empty()) {
        std::scoped_lock lock{worker_mutex};
        MarkBlocksUsed(first_block, last_block);
        return;
    }
    const u64 num_words = used_blocks_ever.size();
    const u64 first_word = first_block >> 6;
    const u64 last_word = std::min<u64>(last_block >> 6, num_words - 1);
    for (u64 word = first_word; word <= last_word && word < num_words; ++word) {
        u64 mask = ~0ULL;
        if (word == first_word) {
            mask &= ~0ULL << (first_block & 63);
        }
        if (word == (last_block >> 6)) {
            mask &= ~0ULL >> (63 - (last_block & 63));
        }
        for (auto* words : {&used_blocks_ever, &used_blocks_recent}) {
            std::atomic_ref<u64> bits{(*words)[word]};
            if ((bits.load(std::memory_order_relaxed) & mask) != mask) {
                bits.fetch_or(mask, std::memory_order_relaxed);
            }
        }
    }
}

void BufferCache::ReportResidency() {
    u64 resident_blocks{};
    u64 used_ever{};
    u64 used_recent{};
    for (const auto& range : resident_ranges) {
        resident_blocks += range.end - range.start;
        for (u64 block = range.start; block < range.end; ++block) {
            const u64 word = block >> 6;
            if (word >= used_blocks_ever.size()) {
                break;
            }
            const u64 bit = 1ULL << (block & 63);
            used_ever += (used_blocks_ever[word] & bit) != 0;
            used_recent += (used_blocks_recent[word] & bit) != 0;
        }
    }
    const auto [image_bytes, image_count] = texture_cache.ImageMemory();
    LOG_INFO(Render,
             "VRAM use: buffers {} MB resident ({} MB allocated), of which {} MB were ever bound "
             "and {} MB in the last 30 s; textures {} MB in {} images",
             (resident_blocks << block_shift) >> 20, residency_allocated >> 20,
             (used_ever << block_shift) >> 20, (used_recent << block_shift) >> 20,
             image_bytes >> 20, image_count);
    if (HotPagesEnabled()) {
        LOG_INFO(Render,
                 "Hot pages: {} page copies left CPU-rewritten pages unprotected instead of "
                 "protecting them again, {} copies of them skipped as already made since the last "
                 "sync point, frame budget ran out {} times",
                 hot_pages_left_unprotected.exchange(0, std::memory_order_relaxed),
                 hot_pages_copy_skipped.exchange(0, std::memory_order_relaxed),
                 hot_pages_over_budget.exchange(0, std::memory_order_relaxed));
    }
    if (++residency_reports % 3 == 0) {
        std::ranges::fill(used_blocks_recent, 0);
    }
}

void BufferCache::EnsureResident(const Buffer* arena, u64 first_block, u64 last_block) {
    MarkBlocksUsed(first_block, last_block);
    // Granules never cross an arena page, so the widened range stays within the arena.
    const u64 granule_blocks = std::max<u64>(RESIDENCY_GRANULE_SIZE >> block_shift, 1);
    const u64 bind_first = Common::AlignDown(first_block, granule_blocks);
    const u64 bind_end = Common::AlignUp(last_block + 1, granule_blocks);

    // Memory once resident stays so, which a bit per granule tells without searching the
    // resident ranges: this runs for nearly every buffer every draw binds.
    const u64 first_granule = bind_first / granule_blocks;
    const u64 last_granule = (bind_end - 1) / granule_blocks;
    const auto all_resident = [&] {
        if ((last_granule >> 6) >= resident_granules.size()) {
            return false;
        }
        for (u64 granule = first_granule; granule <= last_granule; ++granule) {
            if (!(resident_granules[granule >> 6] & (1ULL << (granule & 63)))) {
                return false;
            }
        }
        return true;
    };
    if (all_resident()) {
        return;
    }
    const auto mark_resident = [&] {
        if ((last_granule >> 6) >= resident_granules.size()) {
            resident_granules.resize((last_granule >> 6) + 1);
        }
        for (u64 granule = first_granule; granule <= last_granule; ++granule) {
            resident_granules[granule >> 6] |= 1ULL << (granule & 63);
        }
    };

    u32 resident_blocks{};
    IntervalList bind_ranges;
    resident_ranges.ForEachGap(bind_first, bind_end, [&](u64 start, u64 end) {
        resident_blocks += end - start;
        bind_ranges.Add({start, end});
    });

    // Resident in full once the ranges below are added.
    mark_resident();
    if (bind_ranges.Empty()) {
        return;
    }
    Common::Perf::ScopedStall stall{Common::Perf::Stall::Residency,
                                    u64{resident_blocks} << block_shift};
    // Memory that comes into use may hold what the CPU wrote, which isn't on the GPU yet.
    cpu_modified_generation.fetch_add(1, std::memory_order_release);

    boost::container::small_vector<vk::BufferCopy, 8> copies;
    const auto staging =
        staging_pool.Request(resident_blocks * sizeof(vk::DeviceAddress), MemoryType::HostUncached);

    for (const auto& range : bind_ranges) {
        BackBdaEntries(range.start, range.end);
    }
    ArenaBinds* binds = BindsForArena(arena);
    auto* bda_addrs = reinterpret_cast<vk::DeviceAddress*>(staging.mapped);
    u64 offset = staging.offset;
    for (const auto& range : bind_ranges) {
        const u64 range_size = (range.end - range.start) << block_shift;
        const auto [device_memory, memory_offset] = AllocateResidency(range_size);

        Backing backing;
        backing.start = range.start;
        backing.end = range.end;
        backing.memory = device_memory;
        backing.offset = memory_offset >> block_shift;
        resident_ranges.Add(backing);

        LOG_DEBUG(Render, "Making range start={}, end={} resident", backing.start, backing.end);

        const auto& bind = binds->binds.emplace_back(vk::SparseMemoryBind{
            .resourceOffset = (range.start << block_shift) - arena->cpu_addr,
            .size = range_size,
            .memory = device_memory,
            .memoryOffset = memory_offset,
        });

        for (u32 block = 0; block < bind.size; block += block_size) {
            *(bda_addrs++) = arena->BufferDeviceAddress() + bind.resourceOffset + block;
        }
        const u64 copy_size = (backing.end - backing.start) * sizeof(vk::DeviceAddress);
        copies.emplace_back(offset, backing.start * sizeof(vk::DeviceAddress), copy_size);
        offset += copy_size;
    }

    staging.Flush();
    runtime.CopyBuffer(staging.buffer, bda_pagetable_buffer.get(), copies);
}

std::pair<vk::DeviceMemory, u64> BufferCache::AllocateResidency(u64 size) {
    const auto allocate = [this](u64 allocation_size) {
        residency_allocated += allocation_size;
        const vk::MemoryAllocateInfo alloc_info = {
            .allocationSize = allocation_size,
            .memoryTypeIndex = arena_memory_type_index,
        };
        return Render::Vk::Check(instance.GetDevice().allocateMemory(alloc_info));
    };
    // Ranges keep coming as the game streams data in. Carving them out of large chunks keeps the
    // driver from allocating memory each time, which is slow and limited to a few thousand
    // allocations on some drivers. Large ranges get their own.
    if (size > RESIDENCY_CHUNK_SIZE / 4) {
        return {allocate(size), 0};
    }
    if (!residency_chunk || residency_chunk_used + size > RESIDENCY_CHUNK_SIZE) {
        residency_chunk = allocate(RESIDENCY_CHUNK_SIZE);
        residency_chunk_used = 0;
    }
    const u64 offset = residency_chunk_used;
    residency_chunk_used += size;
    return {residency_chunk, offset};
}

bool BufferCache::SynchronizeMemory(const Buffer* arena, VAddr device_addr, u32 size,
                                    bool is_written, bool is_texel_buffer) {
    boost::container::small_vector<std::pair<VAddr, u64>, 4> ranges;
    u64 total_size_bytes{};
    memory_tracker->ForEachUploadRange(device_addr, size, is_written, [&](u64 addr, u64 size) {
        ranges.emplace_back(addr, size);
        total_size_bytes += size;
    });
    if (!ranges.empty()) {
        Common::Perf::ScopedStall stall{Common::Perf::Stall::BufferUpload, total_size_bytes};
        Common::Perf::Count(Common::Perf::Counter::SyncUploadBytes, total_size_bytes);
        if (is_written) {
            Common::Perf::Count(Common::Perf::Counter::SyncUploadBytesWritten, total_size_bytes);
        }
        if (is_texel_buffer) {
            Common::Perf::Count(Common::Perf::Counter::SyncUploadBytesTexel, total_size_bytes);
        }
        // Uploaded in pieces through the staging pool's reused blocks. Asking for all of it at
        // once made a staging buffer as big as the upload, 3 GB while the world loads, and the
        // driver took 280 ms to free that a few seconds into play, holding up its submits.
        constexpr u64 MaxPiece = 8_MB;
        boost::container::small_vector<vk::BufferCopy, 4> copies;
        Render::Vk::StagingBufferRef staging{};
        u64 piece_used = 0;
        u64 left = total_size_bytes;
        const auto upload_piece = [&] {
            if (copies.empty()) {
                return;
            }
            staging.Flush();
            runtime.UploadBuffer(staging.buffer, arena, copies);
            copies.clear();
            piece_used = 0;
        };
        for (auto [addr, range_size] : ranges) {
            while (range_size != 0) {
                if (piece_used == 0) {
                    staging = staging_pool.Request(std::min(left, MaxPiece),
                                                   MemoryType::HostUncached);
                }
                const u64 part = std::min(range_size, staging.size - piece_used);
                CopyPool::Instance().Copy(memory, addr, staging.mapped + piece_used, part);
                copies.push_back(vk::BufferCopy{
                    .srcOffset = staging.offset + piece_used,
                    .dstOffset = addr - arena->cpu_addr,
                    .size = part,
                });
                piece_used += part;
                addr += part;
                range_size -= part;
                left -= part;
                if (piece_used == staging.size) {
                    upload_piece();
                }
            }
        }
        upload_piece();
    }
    if (is_texel_buffer && !is_written) {
        return SynchronizeMemoryFromImage(arena, device_addr, size);
    }
    return false;
}

bool BufferCache::SynchronizeMemoryFromImage(const Buffer* arena, VAddr device_addr, u32 size) {
    if (auto type = texture_cache.IsMeta(device_addr)) {
        if (*type == TextureCache::MetaType::HTile) {
            static constexpr u32 ZmaskUncompressed = 0xf;
            runtime.FillBuffer(arena, arena->Offset(device_addr), size, ZmaskUncompressed);
            return true;
        } else {
            LOG_WARNING(Render_Vulkan, "Unhandled metadata type {}", magic_enum::enum_name(*type));
        }
    }
    const ImageId image_id = texture_cache.FindImageFromRange(device_addr, size);
    if (!image_id) {
        return false;
    }
    Image& image = texture_cache.GetImage(image_id);
    ASSERT_MSG(device_addr == image.info.guest_address,
               "Texel buffer aliases image subresources {:x} : {:x}", device_addr,
               image.info.guest_address);
    const u64 arena_offset = arena->Offset(device_addr);
    boost::container::small_vector<vk::BufferImageCopy, 8> buffer_copies;
    for (u32 mip = 0; mip < image.info.resources.levels; mip++) {
        const auto& mip_info = image.info.mips_layout[mip];
        const u32 width = std::max(image.info.size.width >> mip, 1u);
        const u32 height = std::max(image.info.size.height >> mip, 1u);
        const u32 depth = std::max(image.info.size.depth >> mip, 1u);
        if (arena_offset + mip_info.offset + mip_info.size > arena->size_bytes) {
            break;
        }
        buffer_copies.push_back(vk::BufferImageCopy{
            .bufferOffset = mip_info.offset,
            .bufferRowLength = mip_info.pitch,
            .bufferImageHeight = mip_info.height,
            .imageSubresource{
                .aspectMask = image.aspect_mask & ~vk::ImageAspectFlagBits::eStencil,
                .mipLevel = mip,
                .baseArrayLayer = 0,
                .layerCount = image.info.resources.layers,
            },
            .imageOffset = {0, 0, 0},
            .imageExtent = {width, height, depth},
        });
    }
    if (buffer_copies.empty()) {
        return false;
    }
    auto& tile_manager = texture_cache.GetTileManager();
    tile_manager.TileImage(image, buffer_copies, arena, arena_offset);
    return true;
}

void BufferCache::SubmitPendingArenaBinds(Render::Vk::SubmitInfo& info) {
    if (pending_binds.empty()) {
        return;
    }

    std::vector<vk::SparseBufferMemoryBindInfo> buffer_binds;
    buffer_binds.reserve(pending_binds.size());

    for (const auto& binds : pending_binds) {
        buffer_binds.emplace_back(vk::SparseBufferMemoryBindInfo{
            .buffer = binds.arena->Handle(),
            .bindCount = static_cast<u32>(binds.binds.size()),
            .pBinds = binds.binds.data(),
        });
    }

    const u64 signal_tick = memory_semaphore.NextTick();
    const auto signal_sema = memory_semaphore.Handle();

    const vk::TimelineSemaphoreSubmitInfo timeline_si = {
        .signalSemaphoreValueCount = 1u,
        .pSignalSemaphoreValues = &signal_tick,
    };

    const vk::BindSparseInfo sparse_info = {
        .pNext = &timeline_si,
        .bufferBindCount = static_cast<u32>(buffer_binds.size()),
        .pBufferBinds = buffer_binds.data(),
        .signalSemaphoreCount = 1u,
        .pSignalSemaphores = &signal_sema,
    };

    info.AddWait(signal_sema, signal_tick);
    const auto start = std::chrono::steady_clock::now();
    auto submit_result = instance.GetGraphicsQueue().bindSparse(sparse_info);
    if (submit_result == vk::Result::eErrorDeviceLost) {
        Render::Vk::ReportDeviceLost();
    }
    ASSERT_MSG(submit_result != vk::Result::eErrorDeviceLost, "Device lost during submit");
    const auto elapsed = std::chrono::steady_clock::now() - start;
    Common::Perf::Record(Common::Perf::Stall::SparseBind,
                         std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count());
    if (elapsed >= std::chrono::milliseconds{2}) {
        u64 bound_blocks{};
        for (const auto& range : resident_ranges) {
            bound_blocks += range.end - range.start;
        }
        LOG_INFO(Render, "Sparse bind took {:.1f} ms, {} MB resident in total",
                 std::chrono::duration<double, std::milli>(elapsed).count(),
                 (bound_blocks << block_shift) >> 20);
    }

    pending_binds.clear();
}

} // namespace Render
