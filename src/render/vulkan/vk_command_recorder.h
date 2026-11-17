// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <cstring>
#include <memory>
#include <new>
#include <span>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>
#include <boost/container/small_vector.hpp>
#include <boost/container/static_vector.hpp>

#include "common/ab_test.h"
#include "common/types.h"
#include "render/vulkan/vk_common.h"

namespace Render::Vk {

class Scheduler;
class CommandSegment;

/// What a recorded command is applied to.
struct RecordContext {
    vk::CommandBuffer cmd;
    Scheduler* scheduler;

    /// The session's upload command buffer, begun when first used.
    vk::CommandBuffer Upload();
};

/// An index buffer binding and an indexed draw, as named commands: the recording thread finds
/// runs of them that only differ in their index range and makes those with one call.
/// Why a multi-draw run ended: another command, another index buffer (or an offset before the
/// first), other instances, the end of the commands published so far, or the most per call.
enum class RunStop : u32 { OtherCommand, OtherBuffer, OtherInstances, Published, MaxCount };

struct BindIndexCmd {
    vk::Buffer buffer;
    vk::DeviceSize offset;
    vk::IndexType type;
    void operator()(RecordContext& c) const {
        c.cmd.bindIndexBuffer(buffer, offset, type);
    }
};
struct DrawIndexedCmd {
    u32 indices;
    u32 instances;
    u32 first_index;
    s32 vertex_offset;
    u32 first_instance;
    void operator()(RecordContext& c) const {
        c.cmd.drawIndexed(indices, instances, first_index, vertex_offset, first_instance);
    }
};

/// Records the game's draws and dispatches into Vulkan command buffers on a thread of its own.
///
/// The GPU command thread limited the frame rate in inFAMOUS Second Son's busy city views, with
/// 8-11k draws a frame at ~2 us each, and ~15% of that time went to the driver recording the
/// commands. It now only writes what to record into a ring; this thread makes the Vulkan calls.
/// Commands run in the order written. Code that records into the command buffer directly first
/// waits for the ring to empty (Scheduler::CommandBuffer), so it stays in order too.
class CommandRecorder {
public:
    using RunFunc = void (*)(u8* payload, RecordContext& ctx);

    explicit CommandRecorder(Scheduler& scheduler);
    ~CommandRecorder();

    CommandRecorder(const CommandRecorder&) = delete;
    CommandRecorder& operator=(const CommandRecorder&) = delete;

    /// Reserves a command with `payload_size` bytes for its data, run by `run` on the recording
    /// thread. Published by Publish().
    u8* Begin(RunFunc run, u32 payload_size);
    void Publish() {
        write_pos = pending_pos;
        // INFAMOUS_AB=publish_big: 16 KB batches against 4 KB.
        const u64 batch = AB_TEST_ON("publish_big") && ab_publish_big ? 16384 : PublishBytes;
        if (write_pos - published_pos >= batch) {
            PublishNow();
        }
    }

    template <typename F>
    void Push(F&& func) {
        using T = std::decay_t<F>;
        static_assert(alignof(T) <= Align);
        u8* payload = Begin(&RunCallable<T>, static_cast<u32>(sizeof(T)));
        new (payload) T(std::forward<F>(func));
        Publish();
    }

    /// Records a draw worker's segment here, in order with the commands around it; the
    /// recording thread waits for the worker to finish it if need be.
    void Replay(CommandSegment* segment);

    /// Makes every command written so far visible to the recording thread, without waiting.
    void PublishAll() {
        if (published_pos != write_pos) {
            PublishNow();
        }
    }

    /// Waits until every command written so far was recorded. Only then may the command buffer
    /// be used directly, or the target changed.
    void Sync();

    /// Up to how many draws one multi-draw call makes (Instance::MaxMultiDrawCount); 0 = none.
    void SetMultiDrawMax(u32 max) {
        multi_draw_max = max < 2 ? 0 : max;
    }

    /// Sets the command buffer recorded into. Only after Sync().
    void SetTarget(vk::CommandBuffer cmd) {
        ctx.cmd = cmd;
    }

    /// Whether every command written was recorded.
    [[nodiscard]] bool Idle() const noexcept {
        return published_pos == write_pos && read_pos.load(std::memory_order_acquire) == write_pos;
    }

    struct Stats {
        u64 commands;
        u64 waits;
        u64 wait_ns;
        u64 busy_ns;
        u64 multi_draws;
        u64 multi_draw_calls;
        /// Why runs ended, by RunStop.
        std::array<u64, 5> run_stops;
        /// The commands that ended runs as RunStop::OtherCommand, the most frequent first: each
        /// command's code as an offset in the executable (for the debugger or llvm-symbolizer),
        /// with the runs it ended before their first draw and after one or more.
        struct Breaker {
            u64 rva;
            u64 before_draw;
            u64 after_draw;
        };
        std::array<Breaker, 8> breakers;
    };
    /// Counts since the last call.
    Stats TakeStats();

private:
    static constexpr u32 Align = 16;
    /// ~3.5 MB is written a frame in busy scenes; small enough to stay in the CPU's L3 cache.
    static constexpr u64 Capacity = 8ULL << 20;

    struct alignas(Align) Header {
        RunFunc run; ///< nullptr: skip to the start of the ring.
        u32 size;    ///< Of header and payload.
    };
    static_assert(sizeof(Header) == Align);

    template <typename T>
    static void RunCallable(u8* payload, RecordContext& ctx) {
        T* func = std::launder(reinterpret_cast<T*>(payload));
        (*func)(ctx);
        func->~T();
    }

    /// Commands are made visible to the recording thread this many bytes at a time (and by
    /// Sync()). Publishing each one cost the GPU command thread ~10% of its time in busy scenes
    /// (~35k commands a frame), mostly moving cache lines between the two cores.
    static constexpr u64 PublishBytes = 4096;
    /// Only under the A/B test of bigger batches, which is "on" in its first windows.
    const bool ab_publish_big = Common::AbTest::Tests("publish_big");

    void PublishNow();
    void WaitForSpace(u64 needed);
    void Run(std::stop_token token);
    /// At an index buffer binding: makes it and the indexed draws after it that use the same
    /// buffer and instances with one vkCmdDrawMultiIndexedEXT. Returns where it stopped, or
    /// `pos` if there was no run of two or more.
    u64 RecordDrawRun(u64 pos, u64 end);
    void CountBreaker(RunFunc run, bool after_draw);
    std::array<Stats::Breaker, 8> TakeBreakers();

    std::unique_ptr<u8[]> ring;
    RecordContext ctx;
    /// Only used by the GPU command thread: the end of the commands written, of the one being
    /// written, of those published, and the last read position it saw.
    u64 write_pos{};
    u64 pending_pos{};
    u64 published_pos{};
    u64 seen_read_pos{};
    std::atomic<u64> waits{0};
    std::atomic<u64> wait_ns{0};
    alignas(64) std::atomic<u64> published{0};
    alignas(64) std::atomic<u64> read_pos{0};
    alignas(64) std::atomic<bool> sleeping{false};
    /// Bumped to wake the recording thread when it sleeps.
    std::atomic<u32> wake{0};
    /// Only written by the recording thread.
    alignas(64) std::atomic<u64> commands{0};
    std::atomic<u64> busy_ns{0};
    std::atomic<u64> multi_draws{0};
    std::atomic<u64> multi_draw_calls{0};
    std::array<std::atomic<u64>, 5> run_stops{};
    /// The commands ending runs, by their run function: keys set by the recording thread only.
    static constexpr size_t NumBreakers = 32;
    std::array<std::atomic<RunFunc>, NumBreakers> breaker_keys{};
    std::array<std::atomic<u64>, NumBreakers> breaker_before{};
    std::array<std::atomic<u64>, NumBreakers> breaker_after{};
    u32 multi_draw_max{};
    alignas(64) std::jthread thread;
};

/// Commands a draw worker records for a run of draws, apart from the recorder's ring. The draw
/// recording thread puts a replay of the segment into the ring where the draws belong; the
/// recording thread runs it there, once the worker finished, so commands keep their order.
/// Storage comes in chunks that don't move, as descriptor writes point into their payload.
class CommandSegment {
public:
    using RunFunc = CommandRecorder::RunFunc;
    /// Destroys a command's payload without recording it (Discard); null if trivial.
    using DestroyFunc = void (*)(u8* payload);

    CommandSegment() = default;
    ~CommandSegment();
    CommandSegment(const CommandSegment&) = delete;
    CommandSegment& operator=(const CommandSegment&) = delete;

    /// The worker: reserves a command, as CommandRecorder::Begin.
    u8* Begin(RunFunc run, u32 payload_size, DestroyFunc destroy = nullptr);
    void Publish() {}

    template <typename F>
    void Push(F&& func) {
        using T = std::decay_t<F>;
        static_assert(alignof(T) <= Align);
        u8* payload = Begin(&RunCallable<T>, static_cast<u32>(sizeof(T)),
                            std::is_trivially_destructible_v<T> ? nullptr : &DestroyCallable<T>);
        new (payload) T(std::forward<F>(func));
    }

    /// The owner, instead of replaying a finished segment: its commands are dropped.
    void Discard();

    /// The owner, before handing the segment to a worker: it will be replayed, and must be
    /// before it is reset.
    void Arm() {
        replayed.store(false, std::memory_order_release);
    }

    /// The worker: every command of the run is written.
    void Finish() {
        finished.store(true, std::memory_order_release);
        finished.notify_all();
    }

    /// The recording thread: waits for the worker, records every command in order, and lets the
    /// segment be used again.
    void Replay(RecordContext& ctx);

    /// The owner: waits until the segment was replayed, then empties it for another run.
    void Reset();

    [[nodiscard]] bool Replayed() const noexcept {
        return replayed.load(std::memory_order_acquire);
    }

    [[nodiscard]] u64 NumCommands() const noexcept {
        return num_commands;
    }

private:
    static constexpr u32 Align = 16;
    static constexpr u64 ChunkSize = 256ULL << 10;

    struct alignas(Align) Header {
        RunFunc run;         ///< nullptr: the rest of the chunk is unused.
        DestroyFunc destroy; ///< For Discard.
        u32 size;            ///< Of header and payload.
    };
    static_assert(sizeof(Header) == 2 * Align);

    template <typename T>
    static void RunCallable(u8* payload, RecordContext& ctx) {
        T* func = std::launder(reinterpret_cast<T*>(payload));
        (*func)(ctx);
        func->~T();
    }

    template <typename T>
    static void DestroyCallable(u8* payload) {
        std::launder(reinterpret_cast<T*>(payload))->~T();
    }

    std::vector<std::unique_ptr<u8[]>> chunks;
    /// The chunk being written and the position in it.
    size_t chunk{};
    u64 pos{};
    u64 num_commands{};
    std::atomic<bool> finished{false};
    std::atomic<bool> replayed{true};
};

/// The segment the calling thread records into instead of the recorder, if any: set on draw
/// workers for the run they make.
inline thread_local CommandSegment* t_record_segment = nullptr;

/// A command buffer to record into: through the recording thread when there is one, otherwise
/// directly. Copies everything pointers in the arguments point to, as the caller's storage is
/// reused before the command is recorded.
class RecordCmd {
public:
    RecordCmd(CommandRecorder* recorder_, vk::CommandBuffer direct_, Scheduler* scheduler_)
        : recorder{recorder_}, direct{direct_}, scheduler{scheduler_} {}

    template <typename F>
    void Do(F&& func) const {
        if (CommandSegment* segment = t_record_segment) [[unlikely]] {
            segment->Push(std::forward<F>(func));
        } else if (recorder) {
            recorder->Push(std::forward<F>(func));
        } else {
            RecordContext ctx{direct, scheduler};
            func(ctx);
        }
    }

    void bindPipeline(vk::PipelineBindPoint point, vk::Pipeline pipeline) const {
        Do([=](RecordContext& c) { c.cmd.bindPipeline(point, pipeline); });
    }

    void pushConstants(vk::PipelineLayout layout, vk::ShaderStageFlags stages, u32 offset,
                       u32 size, const void* data) const {
        struct Data {
            vk::PipelineLayout layout;
            vk::ShaderStageFlags stages;
            u32 offset;
            u32 size;
            std::array<u8, 256> bytes;
        };
        if (size > 256) {
            Direct().pushConstants(layout, stages, offset, size, data);
            return;
        }
        Data d{layout, stages, offset, size, {}};
        std::memcpy(d.bytes.data(), data, size);
        Do([d](RecordContext& c) {
            c.cmd.pushConstants(d.layout, d.stages, d.offset, d.size, d.bytes.data());
        });
    }

    void pushDescriptorSetKHR(vk::PipelineBindPoint point, vk::PipelineLayout layout, u32 set,
                              std::span<const vk::WriteDescriptorSet> writes) const;

    /// Writes the descriptors into a set allocated for this command buffer and binds it as set 0.
    void updateAndBindDescriptorSet(vk::Device device, vk::PipelineBindPoint point,
                                    vk::PipelineLayout layout, vk::DescriptorSet dst_set,
                                    std::span<vk::WriteDescriptorSet> writes) const;

    void bindDescriptorSets(vk::PipelineBindPoint point, vk::PipelineLayout layout, u32 first,
                            vk::DescriptorSet set) const {
        Do([=](RecordContext& c) { c.cmd.bindDescriptorSets(point, layout, first, set, {}); });
    }

    void draw(u32 vertices, u32 instances, u32 first_vertex, u32 first_instance) const {
        Do([=](RecordContext& c) { c.cmd.draw(vertices, instances, first_vertex, first_instance); });
    }

    void drawIndexed(u32 indices, u32 instances, u32 first_index, s32 vertex_offset,
                     u32 first_instance) const {
        Do(DrawIndexedCmd{indices, instances, first_index, vertex_offset, first_instance});
    }

    void drawIndirect(vk::Buffer buffer, vk::DeviceSize offset, u32 count, u32 stride) const {
        Do([=](RecordContext& c) { c.cmd.drawIndirect(buffer, offset, count, stride); });
    }

    void drawIndexedIndirect(vk::Buffer buffer, vk::DeviceSize offset, u32 count,
                             u32 stride) const {
        Do([=](RecordContext& c) { c.cmd.drawIndexedIndirect(buffer, offset, count, stride); });
    }

    void drawIndirectCount(vk::Buffer buffer, vk::DeviceSize offset, vk::Buffer count_buffer,
                           vk::DeviceSize count_offset, u32 max_count, u32 stride) const {
        Do([=](RecordContext& c) {
            c.cmd.drawIndirectCount(buffer, offset, count_buffer, count_offset, max_count, stride);
        });
    }

    void drawIndexedIndirectCount(vk::Buffer buffer, vk::DeviceSize offset,
                                  vk::Buffer count_buffer, vk::DeviceSize count_offset,
                                  u32 max_count, u32 stride) const {
        Do([=](RecordContext& c) {
            c.cmd.drawIndexedIndirectCount(buffer, offset, count_buffer, count_offset, max_count,
                                           stride);
        });
    }

    void dispatch(u32 x, u32 y, u32 z) const {
        Do([=](RecordContext& c) { c.cmd.dispatch(x, y, z); });
    }

    void writeTimestamp2(vk::PipelineStageFlags2 stage, vk::QueryPool pool, u32 query) const {
        Do([=](RecordContext& c) { c.cmd.writeTimestamp2(stage, pool, query); });
    }

    void resetQueryPool(vk::QueryPool pool, u32 first, u32 count) const {
        Do([=](RecordContext& c) { c.cmd.resetQueryPool(pool, first, count); });
    }

    void beginQuery(vk::QueryPool pool, u32 query) const {
        Do([=](RecordContext& c) { c.cmd.beginQuery(pool, query, {}); });
    }

    void endQuery(vk::QueryPool pool, u32 query) const {
        Do([=](RecordContext& c) { c.cmd.endQuery(pool, query); });
    }

    void dispatchIndirect(vk::Buffer buffer, vk::DeviceSize offset) const {
        Do([=](RecordContext& c) { c.cmd.dispatchIndirect(buffer, offset); });
    }

    void endRendering() const {
        Do([](RecordContext& c) { c.cmd.endRendering(); });
    }

    /// A memory barrier and image barriers, the kinds Runtime::FlushBarriers makes.
    void pipelineBarrier2(const vk::DependencyInfo& info) const;

    void copyBuffer(vk::Buffer src, vk::Buffer dst,
                    std::span<const vk::BufferCopy> copies) const {
        NoteCopy();
        if (copies.size() <= 4) {
            boost::container::static_vector<vk::BufferCopy, 4> list(copies.begin(), copies.end());
            Do([=](RecordContext& c) { c.cmd.copyBuffer(src, dst, list); });
        } else {
            boost::container::small_vector<vk::BufferCopy, 4> list(copies.begin(), copies.end());
            Do([=, list = std::move(list)](RecordContext& c) { c.cmd.copyBuffer(src, dst, list); });
        }
    }

    /// Into the session's upload command buffer, which runs before the rest.
    void uploadCopyBuffer(vk::Buffer src, vk::Buffer dst,
                          std::span<const vk::BufferCopy> copies) const {
        boost::container::small_vector<vk::BufferCopy, 4> list(copies.begin(), copies.end());
        Do([=, list = std::move(list)](RecordContext& c) {
            c.Upload().copyBuffer(src, dst, list);
        });
    }

    void fillBuffer(vk::Buffer dst, vk::DeviceSize offset, vk::DeviceSize size, u32 value) const {
        NoteCopy();
        Do([=](RecordContext& c) { c.cmd.fillBuffer(dst, offset, size, value); });
    }

    void updateBuffer(vk::Buffer dst, vk::DeviceSize offset, u32 value) const {
        Do([=](RecordContext& c) { c.cmd.updateBuffer(dst, offset, sizeof(value), &value); });
    }

    void bindIndexBuffer(vk::Buffer buffer, vk::DeviceSize offset, vk::IndexType type) const {
        Do(BindIndexCmd{buffer, offset, type});
    }

    template <typename Buffers, typename Sizes>
    void bindVertexBuffers(u32 first, const Buffers& buffers, const Sizes& offsets) const {
        Do([=](RecordContext& c) {
            c.cmd.bindVertexBuffers(first, static_cast<u32>(buffers.size()), buffers.data(),
                                    offsets.data());
        });
    }

    template <typename Buffers, typename Sizes>
    void bindVertexBuffers2(u32 first, const Buffers& buffers, const Sizes& offsets,
                            const Sizes& sizes, const Sizes& strides) const {
        Do([=](RecordContext& c) {
            c.cmd.bindVertexBuffers2(first, static_cast<u32>(buffers.size()), buffers.data(),
                                     offsets.data(), sizes.data(), strides.data());
        });
    }

    template <typename Bindings, typename Attributes>
    void setVertexInputEXT(const Bindings& bindings, const Attributes& attributes) const {
        Do([=](RecordContext& c) { c.cmd.setVertexInputEXT(bindings, attributes); });
    }

    template <typename Viewports>
    void setViewportWithCount(const Viewports& viewports) const {
        Do([=](RecordContext& c) { c.cmd.setViewportWithCount(viewports); });
    }

    template <typename Scissors>
    void setScissorWithCount(const Scissors& scissors) const {
        Do([=](RecordContext& c) { c.cmd.setScissorWithCount(scissors); });
    }

    void setDepthTestEnable(bool enable) const {
        Do([=](RecordContext& c) { c.cmd.setDepthTestEnable(enable); });
    }
    void setDepthWriteEnable(bool enable) const {
        Do([=](RecordContext& c) { c.cmd.setDepthWriteEnable(enable); });
    }
    void setDepthCompareOp(vk::CompareOp op) const {
        Do([=](RecordContext& c) { c.cmd.setDepthCompareOp(op); });
    }
    void setDepthBoundsTestEnable(bool enable) const {
        Do([=](RecordContext& c) { c.cmd.setDepthBoundsTestEnable(enable); });
    }
    void setDepthBounds(float min, float max) const {
        Do([=](RecordContext& c) { c.cmd.setDepthBounds(min, max); });
    }
    void setDepthBiasEnable(bool enable) const {
        Do([=](RecordContext& c) { c.cmd.setDepthBiasEnable(enable); });
    }
    void setDepthBias(float constant, float clamp, float slope) const {
        Do([=](RecordContext& c) { c.cmd.setDepthBias(constant, clamp, slope); });
    }
    void setStencilTestEnable(bool enable) const {
        Do([=](RecordContext& c) { c.cmd.setStencilTestEnable(enable); });
    }
    void setStencilOp(vk::StencilFaceFlags faces, vk::StencilOp fail, vk::StencilOp pass,
                      vk::StencilOp depth_fail, vk::CompareOp compare) const {
        Do([=](RecordContext& c) { c.cmd.setStencilOp(faces, fail, pass, depth_fail, compare); });
    }
    void setStencilReference(vk::StencilFaceFlags faces, u32 value) const {
        Do([=](RecordContext& c) { c.cmd.setStencilReference(faces, value); });
    }
    void setStencilWriteMask(vk::StencilFaceFlags faces, u32 value) const {
        Do([=](RecordContext& c) { c.cmd.setStencilWriteMask(faces, value); });
    }
    void setStencilCompareMask(vk::StencilFaceFlags faces, u32 value) const {
        Do([=](RecordContext& c) { c.cmd.setStencilCompareMask(faces, value); });
    }
    void setPrimitiveRestartEnable(bool enable) const {
        Do([=](RecordContext& c) { c.cmd.setPrimitiveRestartEnable(enable); });
    }
    void setRasterizerDiscardEnable(bool enable) const {
        Do([=](RecordContext& c) { c.cmd.setRasterizerDiscardEnable(enable); });
    }
    void setCullMode(vk::CullModeFlags mode) const {
        Do([=](RecordContext& c) { c.cmd.setCullMode(mode); });
    }
    void setFrontFace(vk::FrontFace face) const {
        Do([=](RecordContext& c) { c.cmd.setFrontFace(face); });
    }
    void setBlendConstants(const float* constants) const {
        std::array<float, 4> values{constants[0], constants[1], constants[2], constants[3]};
        Do([=](RecordContext& c) { c.cmd.setBlendConstants(values.data()); });
    }
    template <typename Masks>
    void setColorWriteMaskEXT(u32 first, const Masks& masks) const {
        Do([=](RecordContext& c) { c.cmd.setColorWriteMaskEXT(first, masks); });
    }
    void setLineWidth(float width) const {
        Do([=](RecordContext& c) { c.cmd.setLineWidth(width); });
    }
    void setAttachmentFeedbackLoopEnableEXT(vk::ImageAspectFlags aspects) const {
        Do([=](RecordContext& c) { c.cmd.setAttachmentFeedbackLoopEnableEXT(aspects); });
    }

private:
    /// GPU work profiling: a copy or fill between two timed commands.
    void NoteCopy() const;

private:
    /// The command buffer itself, once everything before was recorded.
    vk::CommandBuffer Direct() const;

    /// Copies descriptor writes for the recording thread, which pushes them, or with a set to
    /// write into, updates and binds that.
    void RecordDescriptorWrites(vk::PipelineBindPoint point, vk::PipelineLayout layout, u32 set,
                                std::span<const vk::WriteDescriptorSet> writes, vk::Device device,
                                vk::DescriptorSet dst_set) const;

    CommandRecorder* recorder;
    vk::CommandBuffer direct;
    Scheduler* scheduler;
};

} // namespace Render::Vk
