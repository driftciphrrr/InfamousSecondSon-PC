// SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdlib>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <optional>
#include <thread>
#include <queue>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/interval_set.h"
#include "common/unique_function.h"
#include "render/amdgpu/regs_color.h"
#include "render/amdgpu/regs_primitive.h"
#include "render/vulkan/vk_command_recorder.h"
#include "render/vulkan/vk_resource_pool.h"
#include "render/vulkan/vk_semaphore.h"
#include "vulkan/vulkan.hpp"

namespace tracy {
class VkCtxScope;
}

namespace Render::Vk {

class Instance;

struct RenderAttachment {
    vk::ImageView image_view;
    vk::ImageLayout image_layout;
    std::array<u32, 4> clear_value;
    union {
        u32 is_clear;
        struct {
            bool has_depth;
            bool depth_clear;
            bool has_stencil;
            bool stencil_clear;
        };
    };
};
static_assert(std::has_unique_object_representations_v<RenderAttachment>);

struct RenderState {
    std::array<RenderAttachment, 8> color_attachments;
    RenderAttachment depth_stencil_attachment;
    u16 width;
    u16 height;
    u16 num_layers;
    u16 num_color_attachments;

    bool operator==(const RenderState& other) const noexcept {
        return std::memcmp(this, &other, sizeof(RenderState)) == 0;
    }
};
static_assert(std::has_unique_object_representations_v<RenderState>);

struct SubmitInfo {
    std::array<vk::Semaphore, 4> wait_semas;
    std::array<u64, 4> wait_ticks;
    std::array<vk::Semaphore, 4> signal_semas;
    std::array<u64, 4> signal_ticks;
    vk::Fence fence;
    u32 num_wait_semas;
    u32 num_signal_semas;

    void AddWait(vk::Semaphore semaphore, u64 tick = 1) {
        wait_semas[num_wait_semas] = semaphore;
        wait_ticks[num_wait_semas++] = tick;
    }

    void AddSignal(vk::Semaphore semaphore, u64 tick = 1) {
        signal_semas[num_signal_semas] = semaphore;
        signal_ticks[num_signal_semas++] = tick;
    }

    void AddSignal(vk::Fence fence) {
        this->fence = fence;
    }
};

using Viewports = boost::container::static_vector<vk::Viewport, AmdGpu::NUM_VIEWPORTS>;
using Scissors = boost::container::static_vector<vk::Rect2D, AmdGpu::NUM_VIEWPORTS>;
using ColorWriteMasks = std::array<vk::ColorComponentFlags, AmdGpu::NUM_COLOR_BUFFERS>;
struct StencilOps {
    vk::StencilOp fail_op{};
    vk::StencilOp pass_op{};
    vk::StencilOp depth_fail_op{};
    vk::CompareOp compare_op{};

    bool operator==(const StencilOps& other) const {
        return fail_op == other.fail_op && pass_op == other.pass_op &&
               depth_fail_op == other.depth_fail_op && compare_op == other.compare_op;
    }
};
struct DynamicState {
    struct {
        bool viewports : 1;
        bool scissors : 1;

        bool depth_test_enabled : 1;
        bool depth_write_enabled : 1;
        bool depth_compare_op : 1;

        bool depth_bounds_test_enabled : 1;
        bool depth_bounds : 1;

        bool depth_bias_enabled : 1;
        bool depth_bias : 1;

        bool stencil_test_enabled : 1;
        bool stencil_front_ops : 1;
        bool stencil_front_reference : 1;
        bool stencil_front_write_mask : 1;
        bool stencil_front_compare_mask : 1;
        bool stencil_back_ops : 1;
        bool stencil_back_reference : 1;
        bool stencil_back_write_mask : 1;
        bool stencil_back_compare_mask : 1;

        bool primitive_restart_enable : 1;
        bool rasterizer_discard_enable : 1;
        bool cull_mode : 1;
        bool front_face : 1;

        bool blend_constants : 1;
        bool color_write_masks : 1;
        bool line_width : 1;
        bool feedback_loop_enabled : 1;
        /// Set by the rasterizer, which keeps the vertex input it last set.
        bool vertex_input : 1;
        bool graphics_pipeline : 1;
        bool compute_pipeline : 1;
        bool graphics_push_constants : 1;
        bool compute_push_constants : 1;
        bool graphics_descriptors : 1;
    } dirty_state{};

    Viewports viewports{};
    Scissors scissors{};

    bool depth_test_enabled{};
    bool depth_write_enabled{};
    vk::CompareOp depth_compare_op{};

    bool depth_bounds_test_enabled{};
    float depth_bounds_min{};
    float depth_bounds_max{};

    bool depth_bias_enabled{};
    float depth_bias_constant{};
    float depth_bias_clamp{};
    float depth_bias_slope{};

    bool stencil_test_enabled{};
    StencilOps stencil_front_ops{};
    u32 stencil_front_reference{};
    u32 stencil_front_write_mask{};
    u32 stencil_front_compare_mask{};
    StencilOps stencil_back_ops{};
    u32 stencil_back_reference{};
    u32 stencil_back_write_mask{};
    u32 stencil_back_compare_mask{};

    bool primitive_restart_enable{};
    bool rasterizer_discard_enable{};
    vk::CullModeFlags cull_mode{};
    vk::FrontFace front_face{};

    std::array<float, 4> blend_constants{};
    ColorWriteMasks color_write_masks{};
    float line_width{};
    bool feedback_loop_enabled{};

    vk::Pipeline graphics_pipeline{};
    vk::Pipeline compute_pipeline{};
    /// Push constants last pushed for graphics and for compute stages. Pipelines of each kind all
    /// have the same range of them, and stages keep the ones last pushed for them.
    static constexpr size_t MaxPushConstantsSize = 128;
    std::array<u8, MaxPushConstantsSize> graphics_push_constants{};
    std::array<u8, MaxPushConstantsSize> compute_push_constants{};
    /// The descriptor set last pushed for graphics, as its layout and what each write held.
    vk::PipelineLayout graphics_descriptor_layout{};
    std::vector<u64> graphics_descriptors;
    std::vector<u64> descriptor_scratch;

    /// Returns false if exactly these descriptors were pushed for graphics with this layout last,
    /// so the push can be skipped, and otherwise remembers them as pushed. Draws in a row mostly
    /// bind the same buffers and textures, and pushing them again took the driver 7% of the GPU
    /// thread. Every other graphics push into the command buffer is followed by Invalidate().
    bool NeedsGraphicsDescriptorPush(vk::PipelineLayout layout,
                                     std::span<const vk::WriteDescriptorSet> writes) {
        auto& data = descriptor_scratch;
        data.clear();
        const auto handle = [](auto object) {
            return reinterpret_cast<u64>(static_cast<typename decltype(object)::CType>(object));
        };
        for (const auto& write : writes) {
            data.push_back(u64{write.dstBinding} | u64{write.dstArrayElement} << 32);
            data.push_back(u64{write.descriptorCount} |
                           u64{static_cast<u32>(write.descriptorType)} << 32);
            for (u32 i = 0; i < write.descriptorCount; ++i) {
                if (write.pImageInfo) {
                    const auto& info = write.pImageInfo[i];
                    data.push_back(handle(info.sampler));
                    data.push_back(handle(info.imageView));
                    data.push_back(static_cast<u64>(info.imageLayout));
                } else if (write.pBufferInfo) {
                    const auto& info = write.pBufferInfo[i];
                    data.push_back(handle(info.buffer));
                    data.push_back(info.offset);
                    data.push_back(info.range);
                } else if (write.pTexelBufferView) {
                    data.push_back(handle(write.pTexelBufferView[i]));
                }
            }
        }
        if (!dirty_state.graphics_descriptors && layout == graphics_descriptor_layout &&
            data == graphics_descriptors) {
            return false;
        }
        dirty_state.graphics_descriptors = false;
        graphics_descriptor_layout = layout;
        std::swap(graphics_descriptors, data);
        return true;
    }

    /// A descriptor set bound for graphics replaces set 0, pushed descriptors included: the
    /// next push can't be skipped as the same.
    void ForgetGraphicsDescriptors() {
        dirty_state.graphics_descriptors = true;
    }

    /// Commits the dynamic state to the provided command buffer.
    void Commit(const Instance& instance, const RecordCmd& cmdbuf);

    /// Invalidates all dynamic state to be flushed into the next command buffer.
    void Invalidate() {
        std::memset(&dirty_state, 0xFF, sizeof(dirty_state));
    }

    void SetViewports(const Viewports& viewports_) {
        if (!std::ranges::equal(viewports, viewports_)) {
            viewports = viewports_;
            dirty_state.viewports = true;
        }
    }

    void SetScissors(const Scissors& scissors_) {
        if (!std::ranges::equal(scissors, scissors_)) {
            scissors = scissors_;
            dirty_state.scissors = true;
        }
    }

    void SetDepthTestEnabled(const bool enabled) {
        if (depth_test_enabled != enabled) {
            depth_test_enabled = enabled;
            dirty_state.depth_test_enabled = true;
        }
    }

    void SetDepthWriteEnabled(const bool enabled) {
        if (depth_write_enabled != enabled) {
            depth_write_enabled = enabled;
            dirty_state.depth_write_enabled = true;
        }
    }

    void SetDepthCompareOp(const vk::CompareOp compare_op) {
        if (depth_compare_op != compare_op) {
            depth_compare_op = compare_op;
            dirty_state.depth_compare_op = true;
        }
    }

    void SetDepthBoundsTestEnabled(const bool enabled) {
        if (depth_bounds_test_enabled != enabled) {
            depth_bounds_test_enabled = enabled;
            dirty_state.depth_bounds_test_enabled = true;
        }
    }

    void SetDepthBounds(const float min, const float max) {
        if (depth_bounds_min != min || depth_bounds_max != max) {
            depth_bounds_min = min;
            depth_bounds_max = max;
            dirty_state.depth_bounds = true;
        }
    }

    void SetDepthBiasEnabled(const bool enabled) {
        if (depth_bias_enabled != enabled) {
            depth_bias_enabled = enabled;
            dirty_state.depth_bias_enabled = true;
        }
    }

    void SetDepthBias(const float constant, const float clamp, const float slope) {
        if (depth_bias_constant != constant || depth_bias_clamp != clamp ||
            depth_bias_slope != slope) {
            depth_bias_constant = constant;
            depth_bias_clamp = clamp;
            depth_bias_slope = slope;
            dirty_state.depth_bias = true;
        }
    }

    void SetStencilTestEnabled(const bool enabled) {
        if (stencil_test_enabled != enabled) {
            stencil_test_enabled = enabled;
            dirty_state.stencil_test_enabled = true;
        }
    }

    void SetStencilOps(const StencilOps& front_ops, const StencilOps& back_ops) {
        if (stencil_front_ops != front_ops) {
            stencil_front_ops = front_ops;
            dirty_state.stencil_front_ops = true;
        }
        if (stencil_back_ops != back_ops) {
            stencil_back_ops = back_ops;
            dirty_state.stencil_back_ops = true;
        }
    }

    void SetStencilReferences(const u32 front_reference, const u32 back_reference) {
        if (stencil_front_reference != front_reference) {
            stencil_front_reference = front_reference;
            dirty_state.stencil_front_reference = true;
        }
        if (stencil_back_reference != back_reference) {
            stencil_back_reference = back_reference;
            dirty_state.stencil_back_reference = true;
        }
    }

    void SetStencilWriteMasks(const u32 front_write_mask, const u32 back_write_mask) {
        if (stencil_front_write_mask != front_write_mask) {
            stencil_front_write_mask = front_write_mask;
            dirty_state.stencil_front_write_mask = true;
        }
        if (stencil_back_write_mask != back_write_mask) {
            stencil_back_write_mask = back_write_mask;
            dirty_state.stencil_back_write_mask = true;
        }
    }

    void SetStencilCompareMasks(const u32 front_compare_mask, const u32 back_compare_mask) {
        if (stencil_front_compare_mask != front_compare_mask) {
            stencil_front_compare_mask = front_compare_mask;
            dirty_state.stencil_front_compare_mask = true;
        }
        if (stencil_back_compare_mask != back_compare_mask) {
            stencil_back_compare_mask = back_compare_mask;
            dirty_state.stencil_back_compare_mask = true;
        }
    }

    void SetPrimitiveRestartEnabled(const bool enabled) {
        if (primitive_restart_enable != enabled) {
            primitive_restart_enable = enabled;
            dirty_state.primitive_restart_enable = true;
        }
    }

    void SetCullMode(const vk::CullModeFlags cull_mode_) {
        if (cull_mode != cull_mode_) {
            cull_mode = cull_mode_;
            dirty_state.cull_mode = true;
        }
    }

    void SetFrontFace(const vk::FrontFace front_face_) {
        if (front_face != front_face_) {
            front_face = front_face_;
            dirty_state.front_face = true;
        }
    }

    void SetBlendConstants(const std::array<float, 4> blend_constants_) {
        if (blend_constants != blend_constants_) {
            blend_constants = blend_constants_;
            dirty_state.blend_constants = true;
        }
    }

    void SetRasterizerDiscardEnabled(const bool enabled) {
        if (rasterizer_discard_enable != enabled) {
            rasterizer_discard_enable = enabled;
            dirty_state.rasterizer_discard_enable = true;
        }
    }

    void SetColorWriteMasks(const ColorWriteMasks& color_write_masks_) {
        if (!std::ranges::equal(color_write_masks, color_write_masks_)) {
            color_write_masks = color_write_masks_;
            dirty_state.color_write_masks = true;
        }
    }

    void SetLineWidth(const float width) {
        if (line_width != width) {
            line_width = width;
            dirty_state.line_width = true;
        }
    }

    void SetAttachmentFeedbackLoopEnabled(const bool enabled) {
        if (feedback_loop_enabled != enabled) {
            feedback_loop_enabled = enabled;
            dirty_state.feedback_loop_enabled = true;
        }
    }

    /// Binds a graphics pipeline unless it is bound already. Draws mostly use the pipeline the
    /// draw before did, and binding it again for each took a good part of their driver time.
    template <typename Cmd>
    void BindGraphicsPipeline(const Cmd& cmdbuf, vk::Pipeline pipeline) {
        if (dirty_state.graphics_pipeline || graphics_pipeline != pipeline) {
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, pipeline);
            graphics_pipeline = pipeline;
            dirty_state.graphics_pipeline = false;
        }
    }

    /// The same for compute pipelines, which every compute pipeline bound in the command buffer
    /// has to be bound with, as dispatches in a row often use the same.
    template <typename Cmd>
    void BindComputePipeline(const Cmd& cmdbuf, vk::Pipeline pipeline) {
        if (dirty_state.compute_pipeline || compute_pipeline != pipeline) {
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline);
            compute_pipeline = pipeline;
            dirty_state.compute_pipeline = false;
        }
    }

    /// Pushes constants for all graphics or all compute stages, unless the same were pushed for
    /// them last. They mostly are, draw after draw.
    template <typename Cmd>
    void PushConstants(const Cmd& cmdbuf, vk::PipelineLayout layout, bool compute,
                       vk::ShaderStageFlags stages, const void* data, u32 size) {
        auto& last = compute ? compute_push_constants : graphics_push_constants;
        const bool dirty =
            compute ? dirty_state.compute_push_constants : dirty_state.graphics_push_constants;
        if (size > last.size() || dirty || std::memcmp(last.data(), data, size) != 0) {
            cmdbuf.pushConstants(layout, stages, 0u, size, data);
            if (size > last.size()) {
                return;
            }
            std::memcpy(last.data(), data, size);
            if (compute) {
                dirty_state.compute_push_constants = false;
            } else {
                dirty_state.graphics_push_constants = false;
            }
        }
    }
};

using SubmitNeedsQueueFunc = Common::UniqueFunction<bool>;
using SessionFunc = Common::UniqueFunction<void>;
using SubmitFunc = Common::UniqueFunction<void, SubmitInfo&>;

class Scheduler {
public:
    /// A scheduler for presenting submits to the present queue, so a present that blocks in the
    /// driver doesn't hold up the game's work on the graphics queue.
    explicit Scheduler(const Instance& instance, bool for_present = false);
    ~Scheduler();

    /// Sends the current execution context to the GPU
    /// and increments the scheduler timeline semaphore.
    void Flush(SubmitInfo& info);

    /// Sends the current execution context to the GPU
    /// and increments the scheduler timeline semaphore.
    void Flush();

    /// Sends the current execution context to the GPU and waits for it to complete.
    void Finish();

    /// Waits for the given tick to trigger on the GPU.
    void Wait(u64 tick);

    /// Attempts to execute operations whose tick the GPU has caught up with.
    void PopPendingOperations();

    /// Starts a new rendering scope with provided state.
    void BeginRendering(const RenderState& new_state);

    /// Ends current rendering scope.
    void EndRendering();

    /// An occlusion query (the game's ZPASS_DONE pair, Rasterizer::OcclusionEvent) counts the
    /// samples of the draws until OcclusionEnd: one Vulkan query per render pass it spans, so
    /// no pass is ended for it. OcclusionEnd gives the pool and the queries to add up, and
    /// whether some pass went uncounted (then take it as seen).
    struct OcclusionQueries {
        vk::QueryPool pool;
        std::vector<u32> queries;
        bool incomplete;
    };
    void OcclusionBegin();
    OcclusionQueries OcclusionEnd();

    /// A number for the render pass open now, new for each one begun, 0 if none is open.
    [[nodiscard]] u64 OpenRenderPass() const noexcept {
        return is_rendering ? render_pass_serial : 0;
    }

    /// Starts a new session.
    void BeginSession(bool on_recording_thread = false);

    /// Returns the command buffer for uploads, which runs before the current one, between
    /// barriers that order it after all work before and before all work after.
    vk::CommandBuffer UploadCommandBuffer();

    /// Sets a function to be called on every session finalization.
    void SetSessionCallback(SessionFunc&& on_session) {
        this->on_session = std::move(on_session);
    }

    /// Sets a function to be called on every scheduler submission.
    void SetSubmitCallback(SubmitFunc&& on_submit) {
        this->on_submit = std::move(on_submit);
    }

    /// Sets a function telling that the submit callback has to use the queue itself this time, so
    /// the submit can't be left to the recording thread.
    void SetSubmitNeedsQueueCallback(SubmitNeedsQueueFunc&& needs_queue) {
        submit_needs_queue = std::move(needs_queue);
    }

    /// Returns the current render state.
    const RenderState& GetRenderState() const {
        return render_state;
    }

    /// Counts a draw or dispatch recorded since the last submission.
    void CountWork() noexcept {
        ++work_since_submit;
    }

    /// Counts several at once (a draw worker's part).
    void CountWork(u32 count) noexcept {
        work_since_submit += count;
    }

    /// Submits what was recorded so far if there is a lot of it and the next draw renders to
    /// other targets, so it starts a render pass anyway. The GPU then works on it while the rest
    /// of the game's commands are recorded, instead of idling until all of them are, and work
    /// the game waits for, such as readbacks, is done that much sooner.
    void SubmitIfWorkPiledUp(const RenderState& next_state) {
        // INFAMOUS_PILED_UP_WORK=N: the draws and dispatches that count as a lot (2048). Was 1024:
        // with the host GPU the limit in 82% of frames (11-04 log), each of ~10 command buffers a
        // frame fitted as 220+ us of GPU time of its own, and the GPU never idles between them.
        static const u32 PiledUpWork = [] {
            const char* env = std::getenv("INFAMOUS_PILED_UP_WORK");
            const int value = env ? std::atoi(env) : 0;
            return value > 0 ? static_cast<u32>(value) : 2048u;
        }();
        if (work_since_submit >= PiledUpWork && !(is_rendering && render_state == next_state)) {
            Flush();
        }
    }

    /// Returns the current pipeline dynamic state tracking.
    DynamicState& GetDynamicState() {
        if (DynamicState* own = t_dynamic_state) [[unlikely]] {
            return *own;
        }
        return dynamic_state;
    }

    /// A draw worker's own dynamic state: what its segment of the command buffer set.
    static inline thread_local DynamicState* t_dynamic_state = nullptr;

    /// Returns the current command buffer, to record into right away. With the recording thread,
    /// waits for it to record everything handed to it first.
    vk::CommandBuffer CommandBuffer() const {
        SyncRecorder();
        NoteGap(&GapCounts::direct);
        // The caller may hold on to it and record more in between commands handed over through
        // Cmd(), so those are recorded right here too until the next draw or dispatch begins.
        // Two threads then recorded into the command buffer at once, and the driver crashed.
        direct_recording = true;
        return sessions.back().primary;
    }

    /// The current command buffer to record into, through the recording thread when it is on.
    RecordCmd Cmd() {
        // Not sessions.back() with the recording thread on: it may be changing them (DeferSubmit).
        if (recorder && !direct_recording) {
            return RecordCmd{recorder.get(), vk::CommandBuffer{}, this};
        }
        return RecordCmd{nullptr, sessions.back().primary, this};
    }

    /// Told when a draw or dispatch begins: no one holds the command buffer from
    /// CommandBuffer() any more, so commands go through the recording thread again.
    void ResumeRecordingThread() noexcept {
        direct_recording = false;
    }

    /// Records the game's commands on a thread of its own from now on (CommandRecorder).
    void EnableRecordingThread();

    /// Whether draw workers can record: commands go through the recording thread, and no
    /// checkpoint notes are kept (they number every command in one stream).
    [[nodiscard]] bool CanRecordSegments() const noexcept {
        return recorder != nullptr && !checkpoints;
    }

    /// Records a draw worker's segment where the commands handed over so far end.
    void ReplaySegment(CommandSegment* segment) {
        recorder->Replay(segment);
    }

    /// Waits for the recording thread to record everything handed to it.
    void SyncRecorder() const {
        if (recorder) {
            recorder->Sync();
        }
    }

    /// The upload command buffer, begun if needed, on the thread recording into this session.
    vk::CommandBuffer UploadCommandBufferHere();

    /// Marks how far the GPU got in the current command buffer, told after a device lost. Only
    /// with GPU checkpoints on (INFAMOUS_GPU_DIAG=1). kind is a CheckpointKind.
    void Checkpoint(u8 kind, u64 detail = 0, u64 extra = 0) {
        if (checkpoints) [[unlikely]] {
            RecordCheckpoint(kind, detail, extra);
        }
    }

    /// With GPU work profiling on (INFAMOUS_GPU_PROFILE=1), times each draw and dispatch on the
    /// GPU, and logs the shaders that took the most every few seconds. Told right before and
    /// right after the command is recorded; kind is a CheckpointKind.
    void ProfileWorkBegin() {
        if (work_profile) [[unlikely]] {
            BeginWorkTiming();
        }
    }
    /// GPU work profiling: what was recorded between two timed draws or dispatches, to tell what
    /// the time "in between" them goes to.
    struct GapCounts {
        u32 barriers{};
        u32 image_barriers{};
        u32 layout_changes{};
        /// Barriers waiting for all earlier commands (eAllCommands or eBottomOfPipe before).
        u32 full_waits{};
        u32 pass_begins{};
        u32 pass_ends{};
        u32 copies{};
        /// Commands recorded straight into the command buffer (CommandBuffer()): clears, image
        /// copies and uploads, blits, barriers made there.
        u32 direct{};
    };
    void NoteGap(u32 GapCounts::*field, u32 amount = 1) const {
        if (work_profile) [[unlikely]] {
            gap.*field += amount;
        }
    }

    void ProfileWorkEnd(u8 kind, u64 hash) {
        if (work_profile) [[unlikely]] {
            EndWorkTiming(kind, hash);
        }
    }

    /// Identifies the command buffer being recorded.
    [[nodiscard]] u64 SessionId() const noexcept {
        return session_id;
    }

    /// Returns the current command buffer tick.
    /// GPU time of one piece of the frame (kind 0 DLSS evaluate, 1 composite + post pass): a pair in the given
    /// (current, directly recorded) command buffer, summed by kind and logged every 10 s.
    /// Begin returns NoSpan when no pair is free; End then does nothing.
    static constexpr u32 NoSpan = ~0u;
    u32 BeginGpuSpan(vk::CommandBuffer cmdbuf);
    void EndGpuSpan(vk::CommandBuffer cmdbuf, u32 pair, u32 kind);

    [[nodiscard]] u64 CurrentTick() const noexcept {
        return work_semaphore.CurrentTick();
    }

    /// Returns true when a tick has been triggered by the GPU.
    [[nodiscard]] bool IsFree(u64 tick) noexcept {
        if (work_semaphore.IsFree(tick)) {
            return true;
        }
        work_semaphore.Refresh();
        return work_semaphore.IsFree(tick);
    }

    /// Returns the scheduler timeline semaphore.
    [[nodiscard]] Semaphore* GetWorkSemaphore() noexcept {
        return &work_semaphore;
    }

    /// Defers an operation until the gpu has reached the current cpu tick.
    /// Will be run when submitting or calling PopPendingOperations.
    void DeferOperation(Common::UniqueFunction<void>&& func) {
        std::unique_lock lk(pending_ops_mutex);
        pending_ops.emplace(std::move(func), CurrentTick());
        num_pending_ops.store(pending_ops.size(), std::memory_order_release);
    }

    /// Measures the time the GPU spends on the command buffers submitted from now on, for the
    /// perf summary.
    void MeasureGpuTime();

    /// Draws, dispatches, barriers, render passes, switches between draws and dispatches and
    /// barriers right before them.
    using CostCounts = std::array<u64, 6>;

    /// Defers an operation until the gpu has reached the current cpu tick.
    /// Runs as soon as possible in another thread.
    void DeferPriorityOperation(Common::UniqueFunction<void>&& func) {
        {
            std::unique_lock lk(priority_pending_ops_mutex);
            priority_pending_ops.emplace(std::move(func), CurrentTick());
        }
        priority_pending_ops_cv.notify_one();
    }

    /// Guards the graphics queue.
    static std::mutex submit_mutex;
    /// Guards the present queue; the same as submit_mutex when the device has only one queue.
    static std::mutex& PresentQueueMutex(const Instance& instance);

private:
    void RecordCheckpoint(u8 kind, u64 detail, u64 extra);

    void EndSession();

    void SubmitExecution(SubmitInfo& info);

    /// Whether this submit can be handed to the recording thread: nothing waited on or signalled
    /// but the timeline, and no profiling that reads the sessions from this thread.
    [[nodiscard]] bool CanDeferSubmit(const SubmitInfo& info) const;

    /// On the recording thread, in order with the commands: ends the command buffer, submits it
    /// and begins the next. The thread that submits doesn't wait for the driver or the ring.
    void RotateSession(u64 signal_value);

    /// Ends the current session's command buffers, once everything was recorded into them.
    void FinishSession();

    /// Submits the ended sessions, signalling signal_value. With the queue's lock held.
    void SubmitSessions(SubmitInfo& info, u64 signal_value);

    void PriorityPendingOpsThread(std::stop_token stoken);

    /// Counts the time the GPU spent on submitted command buffers that are done, from timestamps
    /// written at their start and end, for the perf summary.
    void CollectGpuTimes();

    /// Adds the GPU time of a command buffer to the fit of its cost to the work in it, and logs
    /// the fit every few seconds.
    void FitGpuCost(double gpu_us, const CostCounts& counts);

    void BeginWorkTiming();
    void EndWorkTiming(u8 kind, u64 hash);
    /// Reads the times of draws and dispatches in command buffers that are done, and logs the
    /// costliest every few seconds.
    void CollectWorkTimes();

private:
    const Instance& instance;
    vk::Queue queue;
    std::mutex& queue_mutex;
    bool submits_to_present_queue;
    bool checkpoints;
    bool owns_free_timeline{};
    Semaphore work_semaphore;
    CommandPool command_pool;
    DynamicState dynamic_state;
    SessionFunc on_session{};
    SubmitFunc on_submit{};
    mutable SubmitNeedsQueueFunc submit_needs_queue{};
    /// INFAMOUS_ASYNC_SUBMIT=0: submits stay on the thread that makes them.
    const bool async_submit = [] {
        const char* env = std::getenv("INFAMOUS_ASYNC_SUBMIT");
        return !(env && env[0] == '0');
    }();
    struct Session {
        vk::CommandBuffer upload{};
        vk::CommandBuffer primary{};
        /// The pair of timestamp queries written around the primary command buffer, if any.
        u32 timestamp_pair = NoTimestamps;
        /// The work counted when it began, and the thread that counted it.
        CostCounts counts{};
        std::thread::id thread{};
        /// The block of work timing queries it writes, the queries used and what each pair timed.
        u32 work_chunk = NoTimestamps;
        u32 work_queries = 0;
        bool work_open = false;
        std::vector<std::pair<u8, u64>> work_labels;
        std::vector<GapCounts> work_gaps;
        GapCounts pending_gap{};
        /// The frame it began in (sampled work profiling).
        u64 work_frame = 0;
    };
    std::vector<Session> sessions;
    u64 session_id{};
    static constexpr u32 NoTimestamps = ~0u;
    static constexpr u32 NumTimestampPairs = 256;
    /// Timestamp queries, two for each command buffer measured, used in turn.
    vk::UniqueQueryPool timestamp_pool;
    /// GPU spans (BeginGpuSpan): their own pairs, read once the command buffer is done.
    static constexpr u32 NumSpanPairs = 64;
    static constexpr u32 NumSpanKinds = 2;
    vk::UniqueQueryPool span_pool;
    u32 next_span_pair{};
    struct PendingSpan {
        u64 tick;
        u32 pair;
        u32 kind;
    };
    std::deque<PendingSpan> pending_spans;
    std::array<double, NumSpanKinds> span_us{};
    std::array<u64, NumSpanKinds> span_count{};
    u64 span_report_frame{};
    std::chrono::steady_clock::time_point last_span_report{};
    std::mutex span_mutex;
    void CollectGpuSpans();
    double timestamp_period_ns{};
    u64 timestamp_mask{};
    u32 next_timestamp_pair{};
    struct SubmittedTimestamps {
        u64 tick;
        u32 pair;
        /// What the command buffer held, or nothing known if counted on several threads.
        std::optional<CostCounts> counts;
    };
    /// Submitted pairs whose results aren't read yet, in the order they were submitted.
    std::deque<SubmittedTimestamps> submitted_timestamps;
    /// The latest end of GPU work counted, so overlapping command buffers aren't counted twice.
    u64 counted_gpu_end{};
    /// Sums for a least squares fit of the GPU time of command buffers to the work counted in
    /// them and a cost of their own.
    static constexpr size_t NumCostTerms = std::tuple_size_v<CostCounts> + 1;
    std::array<std::array<double, NumCostTerms>, NumCostTerms> cost_xx{};
    std::array<double, NumCostTerms> cost_xy{};
    double cost_yy{};
    u64 cost_samples{};
    std::chrono::steady_clock::time_point last_cost_report{};
    std::chrono::steady_clock::time_point last_vram_report{};
    /// Work timing: a timestamp before and after every draw and dispatch, in blocks of queries
    /// one command buffer each.
    bool work_profile{};
    mutable GapCounts gap{};
    /// INFAMOUS_GPU_PROFILE=2: only one frame in SampleEveryFrames is timed, so it can stay on
    /// while playing; the report divides by the frames timed.
    bool work_sampled{};
    static constexpr u64 SampleEveryFrames = 500;
    u64 last_sampled_frame{~u64{0}};
    u64 sampled_frames{};
    static constexpr u32 NumWorkChunks = 64;
    static constexpr u32 WorkChunkQueries = 4096;
    vk::UniqueQueryPool work_pool;
    std::vector<u32> free_work_chunks;
    struct SubmittedWork {
        u64 tick;
        u32 chunk;
        u32 queries;
        std::vector<std::pair<u8, u64>> labels;
        u64 frame;
        std::vector<GapCounts> gaps;
    };
    std::deque<SubmittedWork> submitted_work;
    struct WorkCost {
        u64 count{};
        double gpu_us{};
        /// Time since the command before it ended: copies, clears and barriers in between.
        double before_us{};
        GapCounts gaps{};
    };
    std::unordered_map<u64, WorkCost> work_costs;
    u64 unmeasured_work{};
    u64 work_report_frame{};
    std::chrono::steady_clock::time_point last_work_report{};
    std::condition_variable_any event_cv;
    struct PendingOp {
        Common::UniqueFunction<void> callback;
        u64 gpu_tick;
    };
    std::queue<PendingOp> pending_ops;
    std::recursive_mutex pending_ops_mutex;
    /// The size of pending_ops, checked for every draw without taking the lock.
    std::atomic<size_t> num_pending_ops{};
    std::queue<PendingOp> priority_pending_ops;
    std::mutex priority_pending_ops_mutex;
    std::condition_variable_any priority_pending_ops_cv;
    std::jthread priority_pending_ops_thread;
    RenderState render_state;
    bool is_rendering = false;
    u64 render_pass_serial = 0;
    void StartOcclusionSegment();
    vk::QueryPool occlusion_pool{};
    bool occlusion_active = false;
    bool occlusion_open = false;     ///< A query is begun in the open render pass.
    bool occlusion_incomplete = false;
    u32 occlusion_next = 0;      ///< Queries handed out (monotonic; index = % OcclusionPoolSize).
    u32 occlusion_reset_end = 0; ///< Queries reset ahead, outside render passes.
    std::vector<u32> occlusion_segments;
    u32 work_since_submit = 0;
    tracy::VkCtxScope* profiler_scope{};
    std::unique_ptr<CommandRecorder> recorder;
    mutable bool direct_recording{};
    std::chrono::steady_clock::time_point last_recorder_report{};
    u64 recorder_report_frame{};
};

} // namespace Render::Vk
