// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/interval_set.h"
#include "common/types.h"
#include "render/buffer_cache/buffer.h"
#include "render/vulkan/vk_staging_buffer_pool.h"
#include "render/texture_cache/image.h"
#include "render/texture_cache/types.h"

namespace Render {
class BlitHelper;
} // namespace Render

namespace Render::Vk {

class Instance;
class Scheduler;

class Runtime {
public:
    explicit Runtime(const Instance& instance, Scheduler& scheduler);
    ~Runtime() = default;

    const Instance& GetInstance() const {
        return instance;
    }

    StagingBufferPool& GetStagingPool() {
        return staging_pool;
    }

    void TickFrame();

    void CopyBuffer(const Render::Buffer* src, const Render::Buffer* dst,
                    std::span<const vk::BufferCopy> copies);

    /// Copies data the CPU wrote into staging memory to a buffer. Unless something recorded in
    /// the command buffer touched the ranges copied to, the copy is recorded ahead of all of it,
    /// so it neither ends the render pass nor needs a barrier before the next draw.
    void UploadBuffer(const Render::Buffer* src, const Render::Buffer* dst,
                      std::span<const vk::BufferCopy> copies);

    /// Whether an upload to that range would have to be recorded in order (ending the render
    /// pass) rather than ahead, as the command buffer touched it already.
    bool WouldUploadInOrder(const Render::Buffer* dst, u64 offset, u64 size) const;

    /// Notes a read barriers aren't kept for, which uploads mustn't be recorded ahead of.
    void NoteBufferRead(const Render::Buffer* handle, u64 offset, u64 size);

    /// Notes that the command buffer reads memory in ways not reported, such as through device
    /// addresses, so no upload is recorded ahead of what it recorded so far.
    void NoteUntrackedAccess();

    void FillBuffer(const Render::Buffer* dst, u64 offset, u64 size, u32 value);

    void InlineData(Render::Buffer* dst, u64 offset, u32 value);

    bool Transit(Render::Image* image, vk::ImageLayout dst_layout,
                 vk::PipelineStageFlags2 dst_stage, vk::AccessFlags2 dst_access,
                 std::optional<Render::SubresourceRange> subres_range = {});

    void UploadImage(Render::Image* dst, const Render::Buffer* src,
                     std::span<const vk::BufferImageCopy> upload_copies);
    void DownloadImage(Render::Image* src, const Render::Buffer* dst,
                       std::span<const vk::BufferImageCopy> download_copies);

    void CopyImage(Render::Image* src, Render::Image* dst);
    void CopyImageWithBuffer(Render::Image* src, Render::Image* dst,
                             const Render::Buffer* buffer, u64 offset);
    void CopyMip(Render::Image* src, Render::Image* dst, u32 mip, u32 slice);

    void CopyColorAndDepth(Render::Image* src, Render::Image* dst);

    void CopyDepthStencil(Render::Image* src, Render::Image* dst,
                          const Render::SubresourceRange& sub_range);

    void ResolveImage(Render::Image* src, Render::Image* dst,
                      const Render::SubresourceRange& src_range,
                      const Render::SubresourceRange& dst_range);
    void ClearImage(Render::Image* dst, const Render::SubresourceRange& range,
                    const vk::ClearValue& clear_value);

    void SetBackingSamples(Render::Image* image, u32 num_samples, bool copy_backing = true);

    /// `guest_dispatch` marks accesses of the game's own dispatches; any other access since the
    /// last barrier (copies, uploads, draws, the emulator's own shaders) keeps every barrier.
    void AccessBuffer(const Render::Buffer* handle, u64 offset, u64 size,
                      vk::PipelineStageFlags2 src_stage, vk::AccessFlags2 src_access,
                      bool guest_dispatch = false);

    bool IsBufferAccessed(const Render::Buffer* handle, u64 offset, u64 size,
                          bool check_read_access = false);

    /// The epoch buffer accesses are kept in now; the next barrier moves it on.
    [[nodiscard]] u64 BarrierEpoch() const noexcept {
        return barrier_epoch;
    }

    /// What AccessBuffer does besides marking the trackers for graphics reads, for reads marked
    /// in their trackers directly (draw workers' runs, Rasterizer::ReportShare).
    void NoteGraphicsReads() noexcept {
        memory_barrier.srcStageMask |= vk::PipelineStageFlagBits2::eAllGraphics;
        other_access_since_barrier = true;
    }

    /// Whether every buffer access since the last barrier came from the game's dispatches.
    bool OnlyGuestDispatchesSinceBarrier() const {
        return !other_access_since_barrier;
    }

    /// Returns true if anything recorded in the command buffer so far touched a buffer range, or
    /// read memory in ways not reported.
    bool IsTouchedInSession(const Render::Buffer* handle, u64 offset, u64 size) const;

    void FlushBarriers();

private:
    const Instance& instance;
    Scheduler& scheduler;
    std::unique_ptr<Render::BlitHelper> blit_helper;
    StagingBufferPool staging_pool;
    /// Buffer accesses are kept with the epoch they were made in, and the barrier that makes
    /// them visible starts the next one.
    u64 barrier_epoch{1};
    bool other_access_since_barrier{true};
    /// The command buffer in which memory was read in ways not reported, if any.
    u64 untracked_session{};
    Render::Image::Barriers image_barriers;
    vk::MemoryBarrier2 memory_barrier{};
    /// Buffer accesses noted lately. Draws mostly bind what the draw before them did, and noting
    /// the same range again in the same epoch and command buffer changes nothing in the
    /// trackers, which took a sixteenth of the GPU thread in busy scenes.
    struct NotedAccess {
        const Render::Buffer* handle{};
        u64 offset{};
        u64 size{};
        u64 epoch{};
        u64 session{};
        bool read{};
        bool write{};
    };
    std::array<NotedAccess, 64> noted_accesses{};
};

} // namespace Render::Vk
