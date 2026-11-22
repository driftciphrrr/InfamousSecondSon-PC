// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <functional>

#include "common/types.h"

/// Lightweight accounting of where time goes when frames run long. Hot paths record how long they
/// held up their thread, and every flip checks the frame time: frames that take much longer than
/// usual are logged with what was recorded during them, and a summary is logged every few seconds.
namespace Common::Perf {

enum class Stall : u32 {
    ShaderTranslate, ///< Translating guest shaders to SPIR-V on the GPU thread.
    PipelineCreate,  ///< Driver pipeline compilation outside the compiler threads.
    PipelineWait,    ///< Waiting for a compiler thread to finish a pipeline.
    GpuWait,         ///< Waiting for the host GPU to finish submitted work.
    TextureUpload,   ///< Uploading and detiling guest textures.
    TextureEvict,    ///< Textures dropped from the texture cache to save memory.
    BufferUpload,    ///< Copying guest memory into GPU buffers.
    BufferDownload,  ///< Reading GPU written buffers back to guest memory.
    ReadbackWait,    ///< Game threads waiting for the GPU to copy back memory they read.
    Residency,       ///< Making buffer memory resident.
    SparseBind,      ///< Binding memory to sparse buffers in the driver.
    PageFault,       ///< Handling faults on GPU tracked guest memory.
    PageProtect,     ///< Changing the protection of GPU tracked guest memory, game threads.
    PageProtectGpu,  ///< The same on the GPU thread, which limits the frame rate.
    DmaSync,         ///< Uploading all memory the CPU wrote, for shaders reading memory freely.
    GpuThread,       ///< GPU command processor busy processing guest commands.
    GuestWait,       ///< GPU command processor waiting on the game for a graphics command.
    Present,         ///< Presenting a frame to the swapchain.
    FrameWait,       ///< Waiting for a presentation frame to be free to draw the next one into.
    PipeDrain,       ///< GPU command thread waiting for the draw recording thread to run dry.
    FaultBuffers,    ///< Inside page faults: buffer tracking (copies back counted as readback wait too).
    FaultImages,     ///< Inside page faults: the texture cache, with the wait for its lock.
    FaultAhead,      ///< Inside game write faults: opening the block or the pages ahead.
    Count,
};

/// Events counted per frame.
enum class Counter : u32 {
    Draws,
    Dispatches,
    ShaderLookups,           ///< Lookups of a known program's permutation.
    ShaderLookupsRemembered, ///< Those found from a recent lookup with the same inputs.
    SmallBuffers,            ///< Small read-only storage buffers bound.
    SmallBuffersInPlace,     ///< Those bound from the GPU copy of the memory, without a copy.
    SmallBuffersSynced,      ///< Of those, ones the CPU had modified, uploaded and protected.
    SmallBuffersRewritten,   ///< Ones of rewritten memory copied instead, left unprotected.
    SmallBuffersRewrittenAgain, ///< Of those, ones not the first use of their page in a frame.
    StreamCopies,            ///< Small buffers copied into the stream buffer for a draw.
    StreamCopiesReused,      ///< Of those, the same memory bound from its copy made earlier.

    SmallBuffersStreamed,    ///< Ones copied instead as an upload would have ended the pass.
    InOrderUploadsStreamed,  ///< Larger read buffers (<= 64 KB) copied for the same reason.
    EmptyDrawsSkipped,       ///< Draws of no vertices, skipped.
    ShadowCastersCulled,     ///< Small opaque casters left out of far shadow cascades.
    ShadowAtlasDraws,        ///< Draws into the sun's shadow atlas, with shadow_detail on.
    ShadowCascadeClears,     ///< Of those, the clears starting a cascade.
    ShadowFarCascadeDraws,   ///< Of those, casters in the cascades shadow_detail thins out.
    ShadowCascadeDrawsKept,  ///< Far cascade draws left out, its tile kept from the last pass.
    ReflectionDrawsCulled,   ///< Small objects left out of the reflection view.
    ReflectionViewDraws,     ///< Draws into the reflection view, with reflection_detail on.
    OcclusionMapDrawsCulled, ///< Small objects left out of the rain occlusion map.
    RepeatDraws,             ///< Draws made like the one before but for their index range.
    RepeatBufferRebinds,     ///< Of those, ones whose buffers were bound anew.
    RepeatFullRebinds,       ///< Of those, ones whose buffers and textures were bound anew.
    RepeatPipelineSwitches,  ///< Of those, ones with another pipeline in the same render pass.
    RepeatStagesKept,        ///< Shader stages of repeats whose bindings were kept as they were.
    RepeatStagesSameDescriptors, ///< Of those, ones with other registers but equal descriptors.
    RepeatStageLookups,      ///< Repeats whose pipeline was found by looking up changed stages.
    RepeatDescriptorsKept,   ///< Repeats that pushed no descriptors, all stages as before.
    RepeatBuffersKept,       ///< Buffers of rebound stages kept as the draw before bound them.
    RepeatTextureSetsKept,   ///< Texture sets of rebound stages kept likewise.
    ShaderLookupMissesAllDwords, ///< Lookups missed by programs comparing all their user data.
    TextureLookups,          ///< Images looked up for bindings through FindImageCached.
    TextureLookupsHit,       ///< Those found from the remembered lookup.
    TextureLookupsKept,      ///< Of those, ones kept although images elsewhere changed.
    Submits,                 ///< Command buffers submitted to the host GPU.
    Barriers,                ///< Pipeline barriers between guest commands.
    RenderPasses,            ///< Render passes begun.
    /// Render passes ended by: a change of render targets, a barrier of buffers only, image
    /// barriers involving a feedback (or general) layout, depth layouts, colour layouts; and of
    /// the image barrier ones, those with a barrier keeping its layout (an access change only).
    PassEndsTargets,
    PassEndsBufferBarrier,
    PassEndsFeedback,
    PassEndsDepth,
    PassEndsColor,
    PassEndsSameLayout,
    BufferUploads,           ///< Copies of memory the CPU wrote into GPU buffers.
    BufferUploadsAhead,      ///< Those recorded ahead of the command buffer they were made in.
    RewrittenBuffersCopied,  ///< Buffers the game keeps writing, copied for a draw.
    DmaSyncs,                ///< Uploads of all memory the CPU wrote, for shaders reading freely.
    WriteFaults,             ///< Game thread writes to memory the GPU has a copy of.
    WriteFaultsRepeated,     ///< Those on pages that faulted in the same or the previous frame.
    WriteFaultsFollowing,    ///< Those on the page after one that faulted in either frame.
    ReadFaults,              ///< Game thread reads of memory the GPU wrote.
    GpuBusyNs,               ///< Nanoseconds the GPU worked on the guest's command buffers.
    WorkSwitches,            ///< Draws after dispatches and dispatches after draws.
    SwitchBarriers,          ///< Barriers right before such a switch.
    SharedMemoryDispatches,  ///< Dispatches whose shared memory is kept in a buffer.
    SharedMemoryBytes,       ///< Bytes of such buffers cleared for them.
    DescriptorSets,          ///< Descriptor sets draws bound.
    DescriptorSetsSkipped,   ///< Those the same as the set bound before, not pushed again.
    /// Buffers draws read, over the small buffer size, that the CPU modified: uploaded unless
    /// copied as rewritten memory. The ones that weren't copied, by why.
    RewriteCandidates,
    RewriteTooBig,
    RewriteTooBigBytes,
    RewriteNotFull,
    RewriteNotRecent,
    RewriteGpuModified,
    RewriteOverBudget,
    /// Memory the CPU wrote uploaded for a use, and of it, for buffers the GPU writes and for
    /// texel buffers, in bytes.
    SyncUploadBytes,
    SyncUploadBytesWritten,
    SyncUploadBytesTexel,
    /// Page protection changes made by the GPU command thread: write protecting memory again
    /// after uploading it, protecting GPU written memory for readbacks, and unprotecting.
    GpuProtectWrite,
    GpuProtectWriteBytes,
    GpuProtectRead,
    GpuProtectReadBytes,
    GpuProtectNone,
    GpuProtectNoneBytes,
    HostPassRuns,            ///< Draws or dispatches using a selected host replacement.
    Count,
};

/// Adds time spent in a category, plus an optional amount of data it handled.
void Record(Stall stall, u64 nanoseconds, u64 bytes = 0);

namespace detail {
/// Each thread counts into its own block, so a count is a plain add rather than a locked one:
/// the GPU thread counts several things for every draw, and locked adds wait for its stores.
struct alignas(64) ThreadCounters {
    std::array<std::atomic<u64>, static_cast<size_t>(Counter::Count)> values{};
};
ThreadCounters& RegisterThreadCounters();
inline thread_local ThreadCounters* thread_counters = nullptr;
} // namespace detail

/// Counts events of a kind.
inline void Count(Counter counter, u64 amount = 1) {
    detail::ThreadCounters* counters = detail::thread_counters;
    if (!counters) [[unlikely]] {
        counters = &detail::RegisterThreadCounters();
    }
    // Only this thread writes its block; the flipping thread only reads it.
    auto& value = counters->values[static_cast<size_t>(counter)];
    value.store(value.load(std::memory_order_relaxed) + amount, std::memory_order_relaxed);
}

/// This thread's count of a kind (zeroed now and then): for telling cheaply whether this thread
/// counted any between two points, as it changes when it did.
inline u64 ThreadCount(Counter counter) {
    const detail::ThreadCounters* counters = detail::thread_counters;
    return counters ? counters->values[static_cast<size_t>(counter)].load(std::memory_order_relaxed)
                    : 0;
}

/// Events of a kind counted since the start, for telling apart what was counted between two
/// points of a thread that is the only one counting them.
u64 Total(Counter counter);

/// Called once per presented guest frame.
void OnFlip();

/// Runs slow reporting (system calls, driver queries) on a thread of its own at low priority,
/// in order, so the flip and recording threads never wait for it.
void RunInBackground(std::function<void()> work);

/// Number of the guest frame being made, counted from the first flip.
u64 FrameNumber();

/// Draws in the last finished frame.
u64 LastFrameDraws();

/// Whether the host GPU works most of the frame time lately (over 85% of it, until under 60%),
/// so work moved onto it to save CPU time would cost frame rate instead.
bool HostGpuBound();

class ScopedStall {
public:
    explicit ScopedStall(Stall stall_, u64 bytes_ = 0) noexcept
        : stall{stall_}, bytes{bytes_}, start{std::chrono::steady_clock::now()} {}

    ~ScopedStall() {
        const auto elapsed = std::chrono::steady_clock::now() - start;
        Record(stall, std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count(), bytes);
    }

    void AddBytes(u64 amount) noexcept {
        bytes += amount;
    }

    /// Records the time so far once it adds up to at least min_elapsed, so a scope that lasts
    /// several frames is accounted to the frames it spans.
    void Checkpoint(std::chrono::nanoseconds min_elapsed) noexcept {
        const auto now = std::chrono::steady_clock::now();
        if (now - start < min_elapsed) {
            return;
        }
        Record(stall, std::chrono::duration_cast<std::chrono::nanoseconds>(now - start).count(),
               bytes);
        bytes = 0;
        start = now;
    }

    ScopedStall(const ScopedStall&) = delete;
    ScopedStall& operator=(const ScopedStall&) = delete;

private:
    Stall stall;
    u64 bytes;
    std::chrono::steady_clock::time_point start;
};

} // namespace Common::Perf
