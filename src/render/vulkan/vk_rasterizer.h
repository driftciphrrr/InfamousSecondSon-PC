// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <chrono>
#include <intrin.h>

#include <array>
#include <cstdlib>
#include <mutex>
#include <optional>

#include <tsl/robin_set.h>

#include "common/recursive_lock.h"
#include "common/shared_first_mutex.h"
#include "render/amdgpu/liverpool.h"
#include "render/buffer_cache/buffer_cache.h"
#include "render/page_manager.h"
#include "render/vulkan/vk_draw_pipe.h"
#include "render/vulkan/vk_pipeline_cache.h"
#include "render/vulkan/vk_scheduler.h"
#include "render/texture_cache/texture_cache.h"
#include "render/game_menu.h"

namespace AmdGpu {
struct Liverpool;
}

namespace Core {
class MemoryManager;
}

namespace Render::Vk {

class GraphicsPipeline;
class Runtime;

/// Far shadow / reflection detail picked in PC settings while playing (triangles under which
/// small objects are left out, 0 = all drawn); ~0 = as settings.ini had it at start.
inline std::atomic<u32> g_shadow_cull{~0u};
inline std::atomic<u32> g_reflection_cull{~0u};

class Rasterizer {
public:
    explicit Rasterizer(const Instance& instance, Scheduler& scheduler, Runtime& runtime,
                        AmdGpu::Liverpool* liverpool);
    ~Rasterizer();

    [[nodiscard]] Scheduler& GetScheduler() noexcept {
        return scheduler;
    }

    [[nodiscard]] Runtime& GetRuntime() noexcept {
        return runtime;
    }

    [[nodiscard]] Render::BufferCache& GetBufferCache() noexcept {
        return buffer_cache;
    }

    [[nodiscard]] Render::TextureCache& GetTextureCache() noexcept {
        return texture_cache;
    }

    struct HostDrawArea {
        vk::Viewport viewport;
        vk::Rect2D scissor;
    };
    std::optional<HostDrawArea> GetHostFillArea() const;

    /// A direct draw; handed to the draw recording thread when the draw pipeline is in use.
    void Draw(bool is_indexed, u32 index_offset = 0);
    void DrawIndirect(bool is_indexed, VAddr arg_address, u32 offset, u32 size, u32 max_count,
                      VAddr count_address, u16 vertex_sgpr_offset, u16 instance_sgpr_offset);

    /// A direct dispatch; handed over like a draw.
    void DispatchDirect();
    /// A dispatch further on in a command buffer will use this compute state: its shader and
    /// pipeline are started ahead, see PipelineCache::PrefetchCompute.
    void PrefetchCompute(const AmdGpu::ComputeProgram& cs);
    /// Whether command buffers are worth scanning for PrefetchCompute.
    [[nodiscard]] bool WantsComputePrefetch() const {
        return !draw_pipe && pipeline_cache.WantsComputePrefetch();
    }

    /// Waits for the draw recording thread to make every draw handed to it, before the GPU
    /// command thread does anything else on the caches or the scheduler.
    /// Returns whether the draw recording thread was still busy and had to be waited for.
    bool DrainDrawPipe() {
        if (draw_pipe && !DrawPipe::OnStageB()) {
            const bool waited = draw_pipe->Drain();
            // What comes next may read memory those draws and dispatches wrote.
            page_manager.FlushDeferredProtects();
            return waited;
        }
        return false;
    }

    /// GPU command thread, every 10 s: packet bytes a frame, and how far the draw recording
    /// thread was behind when waited for. Empty without the draw pipeline.
    std::string DrawPipeTraffic() {
        if (!draw_pipe) {
            return {};
        }
        const u64 bytes = draw_pipe->PublishedBytes();
        const u64 frame = Common::Perf::FrameNumber();
        const u64 drains = draw_pipe->drains.load(std::memory_order_relaxed);
        const u64 lead_sum = draw_pipe->drain_lead_sum.exchange(0, std::memory_order_relaxed);
        const u64 lead_max = draw_pipe->drain_lead_max.exchange(0, std::memory_order_relaxed);
        const double frames = static_cast<double>(std::max<u64>(frame - traffic_frame, 1));
        const u64 waited = std::max<u64>(drains - traffic_drains, 1);
        const auto kb = [&](u64 part) { return static_cast<double>(part) / 1024.0 / frames; };
        std::string text = fmt::format(
            "{:.0f} KB of packets a frame ({:.0f} draws and dispatches: {:.0f} KB registers, "
            "{:.0f} KB shader user data looked up ahead, {:.0f} KB headers and state; {:.0f} KB "
            "tasks); {:.1f} waits a frame, {:.0f} KB behind on average, {:.0f} KB at most",
            kb(bytes - traffic_bytes), static_cast<double>(traffic_packets) / frames,
            kb(traffic_parts[0]), kb(traffic_parts[1]), kb(traffic_parts[2]), kb(traffic_parts[3]),
            static_cast<double>(drains - traffic_drains) / frames,
            static_cast<double>(lead_sum) / 1024.0 / static_cast<double>(waited),
            static_cast<double>(lead_max) / 1024.0);
        traffic_parts = {};
        traffic_packets = 0;
        traffic_bytes = bytes;
        traffic_frame = frame;
        traffic_drains = drains;
        return text;
    }

    /// Work of the guest's command stream that is neither a draw nor a dispatch: fences, labels,
    /// DMA. Gets a copy of the bytes handed to RunInOrder and the extra value.
    using OrderedTask = void (*)(Rasterizer& rasterizer, const u8* data, u32 extra);

    /// Runs a task in order with the draws and dispatches before it: handed to the draw
    /// recording thread when the draw pipeline is in use, so the GPU command thread need not
    /// wait for it to run dry. `data` is copied. Returns whether it was handed over.
    bool RunInOrder(OrderedTask task, const void* data, u32 size, u32 extra = 0);
    /// A ZPASS_DONE pixel count dump (occlusion query begin or end) at `address`, `pairs`
    /// render backends: a real Vulkan occlusion query around the draws in between.
    void OcclusionEvent(VAddr address, u32 pairs);

    /// The draw pipeline position after the last packet handed over, 0 without the pipeline.
    [[nodiscard]] u64 DrawPipeHead() const noexcept {
        return draw_pipe ? draw_pipe->Head() : 0;
    }

    /// Whether the draw recording thread has run every packet up to `position`.
    [[nodiscard]] bool DrawPipeReached(u64 position) const noexcept {
        return !draw_pipe || draw_pipe->Reached(position);
    }

    /// Whether the calling thread records GPU work: the GPU command thread or the draw
    /// recording thread.
    bool IsGpuSideThread();
    void DispatchIndirect(VAddr address, u32 offset, u32 size);

    void ScopeMarker(fmt::string_view fmt, fmt::format_args args, auto&& func) {
        if (host_markers_enabled) {
            ScopeMarkerBegin(fmt::vformat(fmt, args));
            func();
            ScopeMarkerEnd();
        } else {
            func();
        }
    }

    void ScopeMarkerBegin(const std::string_view& str, bool from_guest = false);
    void ScopeMarkerEnd(bool from_guest = false);
    void ScopedMarkerInsert(const std::string_view& str, bool from_guest = false);
    void ScopedMarkerInsertColor(const std::string_view& str, const u32 color,
                                 bool from_guest = false);

    void FillBuffer(VAddr address, u32 num_bytes, u32 value, bool is_gds);
    void CopyBuffer(VAddr dst, VAddr src, u32 num_bytes, bool dst_gds, bool src_gds);
    u32 ReadDataFromGds(u32 gsd_offset);
    bool InvalidateMemory(VAddr addr, u64 size, bool assume_locks = false);
    /// Marks buffer memory a game thread is about to write as CPU modified ahead of it.
    void InvalidateBuffersAhead(VAddr addr, u64 size);
    bool ReadMemory(VAddr addr, u64 size, bool assume_locks = false);
    /// Notes memory written past its page protection, like fence values.
    void OnBackingWritten(VAddr addr, u64 size);
    bool IsMapped(VAddr addr, u64 size);
    void MapMemory(VAddr addr, u64 size);
    void RegisterMemory(VAddr addr, u64 size);
    void UnmapMemory(VAddr addr, u64 size);

    u64 Flush();
    void Finish();
    void OnSubmit();
    void OnFence();

    PipelineCache& GetPipelineCache() {
        return pipeline_cache;
    }

    template <typename Func>
    void ForEachMappedRangeInRange(VAddr addr, u64 size, Func&& func) {
        const auto range = decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);
        Common::RecursiveSharedLock lock{mapped_ranges_mutex};
        for (const auto& mapped_range : (mapped_ranges & range)) {
            func(mapped_range);
        }
    }

    std::thread::id GetGpuCommandProcessorThread();

private:
    enum class PipeKind : u32 { Draw, Dispatch, Task, DrawIndirect };
    /// The arguments of an indirect draw handed over.
    struct IndirectDraw {
        VAddr arg_address;
        VAddr count_address;
        u32 offset;
        u32 stride;
        u32 max_count;
        u16 vertex_sgpr_offset;
        u16 instance_sgpr_offset;
    };
    /// Stage A: writes a draw or dispatch with the registers written since the last into the
    /// draw pipeline. With the front lookup, `front` is set and `looked_up` is the pipeline found
    /// for it here (null for a draw FilterDraw stops), whose stages' user data, flattened user
    /// data and program base go along.
    void HandOver(PipeKind kind, bool is_indexed, u32 index_offset,
                  const IndirectDraw* indirect = nullptr, bool front = false,
                  const Pipeline* looked_up = nullptr);
    /// Stage B: applies a packet to its copy of the registers and makes the draw or dispatch.
    static void RunPipePacket(void* context, const u8* packet, u32 size);
    /// Stage B, run dry: lets go of cache_mutex, kept from one packet to the next.
    static void PipeIdle(void* context);
    /// Stage A, with the front lookup: makes sure the buffer bounds stage B may ask for of the
    /// draw's vertex shader are known (PipelineCache::GetBufferBounds), as it can't find them.
    void FindBufferBoundsAhead(const GraphicsPipeline* pipeline);
    void DrawNow(bool is_indexed, u32 index_offset);
    void DrawIndirectNow(bool is_indexed, const IndirectDraw& indirect);
    void DispatchDirectNow();

    void PrepareRenderState(const GraphicsPipeline* pipeline);
    RenderState BeginRendering(const GraphicsPipeline* pipeline);
    void Resolve();
    void DepthStencilCopy(bool is_depth, bool is_stencil);
    void EliminateFastClear();
    /// The game's temporal anti-aliasing resolve, made by DLSS (vk_dlss.h). False: not made, the
    /// game's own draw runs.
    bool DlssResolve();
    /// The draw made by a host pass instead (host_passes/pass_replace.h). False: the game's runs.
    bool RunHostPass(const GraphicsPipeline* pipeline, const AmdGpu::Regs& regs,
                     const AmdGpu::CbDbExtent* cb_extents, AmdGpu::CbDbExtent db_extent,
                     bool is_indexed, u32 index_offset, VAddr indirect_args = 0);
    /// The draw's base vertex (VGT_INDX_OFFSET, or the fetch shader's), as a draw records it.
    static u32 DrawVertexOffset(const AmdGpu::Regs& regs, const GraphicsPipeline* pipeline);
    struct {
        u64 calls{};
        u64 evaluated{};
        u64 missing{};
        u64 pre_aa{};    ///< Evaluates of the picture before the game's SMAA.
        u64 halton{};    ///< Evaluates of frames drawn at one of our jitter positions.
        u64 relocated{}; ///< Resolve draws met at an address FilterDraw didn't know.
        std::array<u64, 4> phases{}; ///< By jitter phase: unknown / 1 / 2 / T2x off.
    } dlss_stats;

    void UpdateDynamicState(const GraphicsPipeline* pipeline, bool is_indexed) const;
    void GetViewportScissorState(Viewports& viewports, Scissors& scissors) const;
    void UpdateViewportScissorState() const;
    void UpdateDepthStencilState() const;
    void UpdatePrimitiveState(bool is_indexed) const;
    void UpdateRasterizationState() const;
    void UpdateColorBlendingState(const GraphicsPipeline* pipeline) const;

    bool FilterDraw();
    /// Frame trace lines of a draw recorded, see render/frame_trace.h.
    void TraceDraw(const GraphicsPipeline* pipeline, std::string_view kind, u32 count);
    /// Frame trace line of a draw or dispatch not made.
    void TraceSkip(std::string_view kind, std::string_view why, u64 hash = 0);

    void BindBuffers(const Shader::Info& stage, Shader::Backend::Bindings& binding,
                     Shader::PushData& push_data);
    /// Binds one buffer of a stage into descriptor write `write_index`.
    void BindBuffer(const Shader::Info& stage, const Shader::BufferResource& desc, u32 write_index,
                    u32 unified_binding, u32 buffer_binding, Shader::PushData& push_data);
    void BindTextures(const Shader::Info& stage, Shader::Backend::Bindings& binding);
    /// What the descriptor writes and push constants hold, one entry per descriptor, for
    /// checking a partial rebind against a full one (see RebindRepeatAll).
    struct DescriptorEntry {
        u32 type{};
        u32 binding{};
        u64 handle{};
        u64 offset{};
        u64 range{};
        u64 extra{};
    };
    void SnapshotDescriptors(std::vector<DescriptorEntry>& out);
    bool SameDescriptors(const std::vector<DescriptorEntry>& a,
                         const std::vector<DescriptorEntry>& b);
    bool BindResources(const Pipeline* pipeline);

    void BindVertexBuffers(const GraphicsPipeline* pipeline);
    void BindIndexBuffer(u32 index_offset = 0);

    void ResetBindings(bool is_compute);

    bool IsComputeMetaClear(const Pipeline* pipeline);
    bool IsComputeImageCopy(const Pipeline* pipeline);
    bool IsComputeImageClear(const Pipeline* pipeline);

private:
    friend class Render::BufferCache;

    const Instance& instance;
    Scheduler& scheduler;
    Runtime& runtime;
    Render::PageManager page_manager;
    Render::BufferCache buffer_cache;
    Render::TextureCache texture_cache;
    AmdGpu::Liverpool* liverpool;
    Core::MemoryManager* memory;
    boost::icl::interval_set<VAddr> mapped_ranges;
    Common::SharedFirstMutex mapped_ranges_mutex;
    PipelineCache pipeline_cache;
    const bool host_markers_enabled;
    const bool guest_markers_enabled;

    struct ImageBinding {
        Render::ImageId image_id;
        Render::TextureCache::ImageDesc desc;
    };
    std::array<ImageBinding, Shader::NUM_IMAGES> image_bindings;
    std::array<ImageBinding, AmdGpu::NUM_COLOR_BUFFERS> cb_descs;
    std::pair<Render::ImageId, Render::TextureCache::ImageDesc> db_desc;

    /// Room for several draws' worth: repeats binding only some stages add theirs after the
    /// infos the kept stages' descriptor writes point at (RebindRepeatAll).
    boost::container::static_vector<vk::DescriptorImageInfo, Shader::NUM_IMAGES * 8> image_infos;
    boost::container::static_vector<vk::DescriptorBufferInfo, Shader::NUM_BUFFERS * 8>
        buffer_infos;

    struct BoundBuffer {
        const Render::Buffer* buffer;
        u64 offset;
        u32 size;
        bool is_written;
    };
    /// Shader buffers, vertex buffers and the index buffer.
    boost::container::static_vector<BoundBuffer, Shader::NUM_BUFFERS + MaxVertexBufferCount + 1>
        bound_buffers;
    boost::container::static_vector<Render::ImageId, Shader::NUM_IMAGES> bound_images;

    u32 set_write_index{};
    Pipeline::DescriptorWrites set_writes;
    Shader::PushData push_data;


    /// The vertex input last set in the command buffer, valid unless the dynamic state of the
    /// scheduler says it is dirty.
    VertexInputs<vk::VertexInputAttributeDescription2EXT> last_vertex_attributes;
    VertexInputs<vk::VertexInputBindingDescription2EXT> last_vertex_bindings;

    /// The render state of the last draw. Nearly every draw continues the render pass of the one
    /// before, and BeginRendering redid the target lookups, image updates and layout checks for
    /// each; the next draw takes this instead while its pass is still open and what it was made
    /// from is unchanged (Render::FastPaths, Home key). Not kept for states with clears.
    struct RenderStateMemo {
        u64 pass{};
        u64 image_generation{};
        u64 meta_clear_generation{};
        u32 num_color{};
        std::array<Render::ImageId, AmdGpu::NUM_COLOR_BUFFERS> color_ids{};
        std::array<Render::ImageViewInfo, AmdGpu::NUM_COLOR_BUFFERS> color_views{};
        std::array<u8, AmdGpu::NUM_COLOR_BUFFERS> color_samples{};
        Render::ImageId depth_id{};
        Render::ImageViewInfo depth_view{};
        u32 depth_control{};
        u32 depth_render_control{};
        RenderState state{};
    } render_memo;
    /// Whether the render state made last can be remembered, set by BeginRendering, and whether
    /// it came from the memo.
    bool render_memo_candidate{};
    bool render_memo_hit{};
    u64 render_memo_hits{};
    u64 render_memo_misses{};
    u64 render_memo_log_frame{};
    /// Every so often a reused state is also made the full way and compared; on a difference
    /// the memo is turned off for the session, so a case it misses cannot keep drawing wrong.
    u32 render_memo_check{};
    bool render_memo_off{};
    /// The textures a shader stage bound last. Most draws sample exactly what the draw before
    /// did; while the T#s are the same and the images unchanged (same layout, clean, no image
    /// added or removed since), their views are bound again without looking them up
    /// (Render::FastPaths). Not kept for stages writing images.
    struct TextureSetMemo {
        bool valid{};
        u64 pgm_hash{};
        u64 image_generation{};
        boost::container::small_vector<u32, 9 * 16> key;
        boost::container::small_vector<Render::ImageId, 16> ids;
        boost::container::small_vector<vk::DescriptorImageInfo, 16> infos;
        boost::container::small_vector<u32, 16> array_sizes;
        /// The memory of its images and the start of each T#: it still holds when images were
        /// added or removed elsewhere only (TextureCache::ImagesUnchangedSince).
        boost::container::small_vector<std::pair<VAddr, u64>, 16> ranges;
    };
    /// Recent texture sets of each stage, found by a hash of the shader and its T#s in two slots
    /// (two-way): four kept round robin hit only ~50% in city views, which draw hundreds of
    /// materials a frame in turn.
    static constexpr size_t TextureMemosPerStage = 1024;
    struct StageTextureMemos {
        std::array<TextureSetMemo, TextureMemosPerStage> entries;
        /// Per pair of slots, which one to replace next.
        std::array<u8, TextureMemosPerStage / 2> next_victim{};
    };
    std::array<StageTextureMemos, 8> texture_memos;
    u64 texture_memo_hits{};
    u64 texture_memo_misses{};
    u32 texture_memo_check{};
    bool texture_memo_off{};

    /// The draw whose resources are being bound, for buffer windows.
    struct DrawInfo {
        bool valid{};
        bool indexed{};
        u32 index_offset{};
        u32 vertex_offset{};
        u32 instance_offset{};
        /// The index range, scanned once per draw rather than once per huge binding.
        bool index_range_scanned{};
        std::optional<std::pair<u32, u32>> index_range;
    } current_draw;
    /// Read-only bindings from this size on are made resident and kept up to date only within
    /// the part the draw reads, when that can be worked out (Shader::BufferBounds). Off with
    /// INFAMOUS_BUFFER_WINDOWS=0.
    static constexpr u64 HugeBindingBytes = 64ULL << 20;
    const bool buffer_windows_enabled = [] {
        const char* env = std::getenv("INFAMOUS_BUFFER_WINDOWS");
        return !env || env[0] != '0';
    }();
    struct BufferWindowStats {
        u64 windowed{};
        u64 window_bytes{};
        u64 ranges{};
        u64 no_bounds{};
        u64 no_draw{};
        /// Why the part read couldn't be told: the index buffer was written by the GPU (or too
        /// big), a value the address is made of was in memory the GPU wrote, outside its buffer,
        /// or the arithmetic couldn't be bounded.
        u64 index_unreadable{};
        /// 16-bit index buffers that couldn't be read, bounded by the index type instead.
        u64 index_type_bounded{};
        u64 value_gpu_written{};
        u64 value_outside{};
        u64 eval_other{};
    } buffer_window_stats;
    using BufferWindows = boost::container::small_vector<std::pair<u64, u64>, 8>;
    /// The byte ranges of a huge read-only binding the draw reads, or false if not known.
    bool BufferWindow(const Shader::Info& stage, u32 buffer_index, u64 size, DrawInfo& draw,
                      BufferWindowStats& window_stats,
                      BufferWindows& windows);
    /// The smallest and largest index of the draw's index buffer, or nothing if it can't be read.
    std::optional<std::pair<u32, u32>> DrawIndexRange(const DrawInfo& draw);

    bool RenderMemoMatches(const GraphicsPipeline* pipeline);
    void RememberRenderState(const GraphicsPipeline* pipeline, const RenderState& state);

    bool attachment_feedback_loop{};
    bool needs_barrier{};
    /// Whether the draw being made reads memory in ways no accesses are kept for.
    bool untracked_access{};
    /// Whether the last work recorded was a dispatch, to count switches between draws and
    /// dispatches.
    bool last_work_compute{};

    /// Whether the dispatch being bound ran unordered with the one before on the console: same
    /// queue, nothing between them that waits, flushes or writes memory. Its buffers then need
    /// no barrier against that one's (and earlier such ones'), while nothing else touched them
    /// since the last barrier. In inFAMOUS Second Son ~350 particle dispatches a frame each
    /// write their own part of one 12 MB buffer, and a barrier before each made the GPU run them
    /// one at a time. Off with Render::FastPaths or INFAMOUS_UNORDERED_DISPATCH=0.
    bool unordered_dispatch{};
    bool unordered_dispatches_allowed{true};
    u64 last_dispatch_sync_epoch{~0ULL};
    /// A draw sampling its own target needs no barrier from the last such draw of it if the game
    /// flushed nothing since: it couldn't rely on seeing that draw's writes on the console, and
    /// the barriers ended ~130 render passes a frame. INFAMOUS_FEEDBACK_KEEP=0 turns it off.
    [[nodiscard]] bool FeedbackKept(const Render::Image& image);
    u64 feedback_kept{};
    u64 feedback_barriers{};

    s32 last_dispatch_queue{-1};
    u32 last_dispatch_groups{~0u};
    u64 unordered_barriers_skipped{};
    u64 unordered_dispatches{};
    u64 unordered_log_frame{};
    bool IsUnorderedDispatch(u32 groups);
    /// Dispatches of this many workgroups or fewer may run unordered with each other.
    static constexpr u32 SmallDispatchGroups = 8;
    /// Whether a buffer hazard found while binding needs a barrier.
    bool NeedsBufferBarrier(bool hazard);

    /// Shadow detail (settings.ini shadow_detail, INFAMOUS_SHADOW_CULL = triangles). The sun's
    /// shadow map is a 2048x2048 depth-only atlas whose cascades each start with a full-tile
    /// clear draw (depth test Always). In city views from up high the far cascade alone takes
    /// ~1950 draws a frame, ~60% of them casters under 200 triangles (signs, rails, rooftop
    /// clutter) that add ~9% of its triangles and nothing visible at its texel size, while each
    /// costs a whole draw on this thread. Opaque casters (pixel shader sampling no texture)
    /// under the triangle count in cascades from shadow_cull_cascade on are left out. 0 = off.
    const u32 shadow_cull_start = [] {
        const char* env = std::getenv("INFAMOUS_SHADOW_CULL");
        return env ? static_cast<u32>(std::strtoul(env, nullptr, 10)) : 0u;
    }();
    /// The level now: PC settings changes it while playing (g_shadow_cull, ~0 = as started).
    u32 ShadowCullLevel() const {
        const u32 live = g_shadow_cull.load(std::memory_order_relaxed);
        return live == ~0u ? shadow_cull_start : live;
    }
    const u32 shadow_cull_cascade = [] {
        const char* env = std::getenv("INFAMOUS_SHADOW_CULL_CASCADE");
        return env ? static_cast<u32>(std::strtoul(env, nullptr, 10)) : 2u;
    }();
    /// Repeat draws: the distant city is ~2800 impostor draws a frame from up high, each the
    /// same shaders, buffers, textures and state as the draw before but for its index range.
    /// While nothing but the per-draw fields was written since the last draw (Liverpool's state
    /// serial and the shader registers), no memory the CPU or a DMA wrote since
    /// (cpu_modified_generation, memory_epoch), no image added or cleared, and its render pass
    /// still open, the draw only binds its index buffer and is recorded. The draw before must not
    /// have written memory, used buffer windows, address-based reads, feedback loops, or memory
    /// left CPU-writable (streamed or rewritten copies). Every 64th one is made the full way and
    /// compared; on a difference repeat draws are off for the session. Off with
    /// Render::FastPaths (Home), INFAMOUS_REPEAT_DRAW=0, the draw pipeline or a frame trace.
    struct RepeatDraw {
        bool valid{};
        bool indexed{};
        const GraphicsPipeline* pipeline{};
        u64 state_serial{};
        u64 nondynamic_serial{};
        u64 pipeline_serial{};
        /// DB_DEPTH_CONTROL: other depth/stencil tests are dynamic state, but its enable bits
        /// decide the depth target's layout in the render pass.
        u32 depth_control{};
        u64 pass{};
        u64 cpu_generation{};
        u64 image_generation{};
        u64 meta_clear_generation{};
        u64 memory_epoch{};
        u32 num_instances{};
        u32 index_type{};
        u32 vertex_offset{};
        u32 instance_offset{};
        std::array<AmdGpu::ShaderProgram, 6> programs{};
        Shader::PushData push_data{};
        /// What the draw's shaders bound (CollectStageSharps): a draw whose shader registers
        /// differ (impostors each point at their own vertex V# table) is still a repeat when its
        /// pipeline is the same and this comes out equal; its vertex buffers are bound anew.
        /// Image, sampler and vertex format part, and buffer part (with flattened user data).
        /// With only the buffer part different (objects with their own constants), the buffer
        /// descriptors are bound again in place, the textures and the rest kept.
        boost::container::small_vector<u32, 256> sharps;
        boost::container::small_vector<u32, 128> buffer_sharps;
        /// Whether `sharps` was collected for this draw (see repeat_scores).
        bool sharps_valid{};
        /// Whether it had a huge read binding: repeats bind their buffers again.
        bool has_huge_binding{};
        /// Its render targets (cb_descs, db_desc), marked as targets again by a repeat that
        /// binds its textures anew, so one sampling a target is seen.
        boost::container::small_vector<Render::ImageId, 9> targets;
        /// Per stage (as GetStages orders them), what its descriptors were made from when a
        /// repeat bound it (StageSignature); a stage whose registers changed but that comes out
        /// the same (impostors: only the vertex table pointer differs) keeps its bindings.
        /// Emptied by full draws and pipeline changes.
        std::array<boost::container::small_vector<u32, 320>, 8> stage_sigs;
        u32 stage_sigs_valid{};
    } repeat_draw;
    /// Every buffer, image and sampler descriptor of a stage and the flattened user data it
    /// uploads: what BindBuffers and BindTextures make its bindings from. `buffer_ends`: where
    /// each buffer's part ends (the textures' part follows the last).
    void StageSignature(const Shader::Info& stage, boost::container::small_vector<u32, 320>& out,
                        boost::container::small_vector<u32, 32>* buffer_ends = nullptr) const;
    /// Repeats bind only the buffers and textures of a changed stage that differ; every 64th
    /// such rebind is checked against a full one, a difference turning this off.
    bool repeat_partial_off{};
    u32 repeat_partial_check{};
    /// Per buffer/texture set rebinding within a changed stage: measured neutral in the city
    /// (2026-10-20, in-run A/B 64.8 vs 64.5 fps) while the GPU command thread was the limit; on
    /// since the draw recording thread is (it does less binding). INFAMOUS_RESOURCE_REBIND=0
    /// turns it off.
    const bool repeat_resource_rebind = [] {
        const char* env = std::getenv("INFAMOUS_RESOURCE_REBIND");
        return !(env && env[0] == '0');
    }();
    /// Repeats that bind everything anew: draws with other user data bind all their buffers and
    /// textures again (no sharps compared), and a draw with another pipeline in the same render
    /// pass is a repeat when its targets come out the same (RenderCompatible). Off with
    /// INFAMOUS_REPEAT_REBIND_ALL=0 (back to the sharps comparison).
    const bool repeat_rebind_all = [] {
        const char* env = std::getenv("INFAMOUS_REPEAT_REBIND_ALL");
        return !(env && env[0] == '0');
    }();
    /// Binds the draw's resources again, the render pass and targets kept; false if a texture
    /// is one of the targets or images were added on the way (the full way is taken then).
    /// `changed_hw_stages`: bits of the hardware stages whose registers differ from the draw
    /// before's, the only ones bound again (~0u = all, through BindResources).
    bool RebindRepeatAll(const GraphicsPipeline* pipeline, bool is_indexed, u32 index_offset,
                         u32 changed_hw_stages);
    /// INFAMOUS_REPEAT_LOOKUP=0: repeats with other user data look up the whole pipeline.
    const bool repeat_lookup_enabled = [] {
        const char* env = std::getenv("INFAMOUS_REPEAT_LOOKUP");
        return !(env && env[0] == '0');
    }();
    bool repeat_lookup_off{};
    /// Whether RebindRepeatAll bound any stage anew.
    bool repeat_stages_rebound{};
    u32 repeat_lookup_check{};
    /// INFAMOUS_REPEAT_PARTIAL=0: repeats bind all stages again.
    const bool repeat_partial_rebind = [] {
        const char* env = std::getenv("INFAMOUS_REPEAT_PARTIAL");
        return !(env && env[0] == '0');
    }();
    /// INFAMOUS_REPEAT_HUGE_PARTIAL=0: repeats of draws with a huge binding bind all stages.
    const bool repeat_huge_partial = [] {
        const char* env = std::getenv("INFAMOUS_REPEAT_HUGE_PARTIAL");
        return !(env && env[0] == '0');
    }();
    /// The pipeline a repeat checked by a full draw must have come out with.
    const GraphicsPipeline* repeat_verify_pipeline{};
    /// Where each stage's descriptor writes started in the last BindResources.
    struct StageBindStart {
        u32 set_write{};
        Shader::Backend::Bindings binding{};
    };
    std::array<StageBindStart, 8> stage_bind_starts{};
    /// Whether the n-th check of a fast path against the full way is made: every 64th for
    /// the first 256 checks, every 1024th after (each costs a full bind).
    static bool CheckDue(u32& counter) {
        ++counter;
        return counter <= 256 * 64 ? counter % 64 == 0 : counter % 1024 == 0;
    }
    /// Per pipeline, how often draws with other user data turned out repeats: collecting what a
    /// draw bound costs every draw, so pipelines whose draws each bind other buffers (most
    /// objects have their own constants) collect it only now and then. Collected while >= 0.
    std::unordered_map<const GraphicsPipeline*, s32> repeat_scores;
    void CollectStageSharps(const GraphicsPipeline* pipeline,
                            boost::container::small_vector<u32, 256>& out,
                            boost::container::small_vector<u32, 128>& buffers_out) const;
    /// Binds the draw's buffers again into the descriptor writes of the draw before.
    bool RebindRepeatBuffers(const GraphicsPipeline* pipeline, bool is_indexed, u32 index_offset);
    const bool repeat_draw_enabled = [] {
        const char* env = std::getenv("INFAMOUS_REPEAT_DRAW");
        return !(env && env[0] == '0');
    }();
    bool repeat_draw_off{};
    /// Why draws weren't repeats, logged every 600 frames: see RepeatReason in the .cpp, and
    /// which dwords of which shader stage's registers changed when those differed.
    std::array<u64, 24> repeat_reasons{};
    std::array<std::array<u32, sizeof(AmdGpu::ShaderProgram) / 4>, 6> repeat_sh_diffs{};
    u64 repeat_log_frame{};
    /// Draws in spans of draws one after another in one render pass (pipelines may switch),
    /// by span length: <8, 8-31, 32-63, 64-255, 256+ (with INFAMOUS_REPEAT_TIMING=1).
    std::array<u64, 5> draw_spans{};
    u64 span_pass{};
    u64 span_length{};
    void EndDrawSpan() {
        if (span_length != 0) {
            const u32 bucket = span_length < 8 ? 0 : span_length < 32 ? 1 : span_length < 64 ? 2
                               : span_length < 256 ? 3 : 4;
            draw_spans[bucket] += span_length;
        }
        span_length = 0;
    }
    /// INFAMOUS_REPEAT_TIMING=1: TSC ticks spent per part of DrawNow / TryRepeatDraw, logged
    /// with the repeat reasons (measurement).
    enum RepeatPart : u32 {
        RtLookup, RtCull, RtRebind, RtGeometry, RtDynamic, RtPush, RtRecord, RtTryFailed,
        RtRepeatDraw, RtFullDraw, RtRbSignature, RtRbBuffers, RtRbTextures, RtRbFull,
        RtRbChecks, RtIndex, RtOffsets, RtRbPrologue, RtRbResource, DsLookup, DsBind, DsBarrier, DsPush, DsRecord, DsReset, DsTotal, SwSameVs, SwSamePs, SwBothDiffer, SwOther, BufWritten, BufRead, BufInvalidate, NumRepeatParts,
    };
    const bool repeat_timing = [] {
        const char* env = std::getenv("INFAMOUS_REPEAT_TIMING");
        return env && env[0] == '1';
    }();
    std::array<u64, NumRepeatParts> repeat_ticks{};
    std::array<u64, NumRepeatParts> repeat_part_counts{};
    u64 repeat_mark{};
    u64 repeat_timing_tsc{};
    std::chrono::steady_clock::time_point repeat_timing_time{};
    /// Adds the ticks since start to part, the mark left as it is.
    void RepeatSpan(RepeatPart part, u64 start) {
        if (repeat_timing) [[unlikely]] {
            repeat_ticks[part] += __rdtsc() - start;
            ++repeat_part_counts[part];
        }
    }
    u64 RepeatNow() const {
        return repeat_timing ? __rdtsc() : 0;
    }
    void RepeatTick(RepeatPart part) {
        if (repeat_timing) [[unlikely]] {
            const u64 now = __rdtsc();
            repeat_ticks[part] += now - repeat_mark;
            ++repeat_part_counts[part];
            repeat_mark = now;
        }
    }
    /// First register of the write that last changed the state, when that stopped a repeat.
    std::unordered_map<u32, u32> repeat_reg_words;
    void LogRepeatReasons();
    /// Whether the draw being bound has a read binding of HugeBindingBytes or more.
    bool draw_has_huge_binding{};
    u32 repeat_draw_check{};
    /// The draw being made the full way to check a repeat draw.
    bool repeat_draw_verify{};
    /// Whether that check compares push constants (not when the buffers were bound anew).
    bool repeat_draw_verify_push{};
    /// Bumped by game thread faults, DMA and mapping changes: memory a draw reads may differ.
    std::atomic<u64> memory_epoch{};
    /// As memory_epoch, without game write faults: copies, fills and mapping changes.
    std::atomic<u64> ordered_epoch{};
    /// Counters of copies that leave memory CPU-writable, before binding a draw.
    std::array<u64, 4> unprotected_copy_counts{};
    std::array<u64, 4> UnprotectedCopyCounts() const;
    /// Makes the draw as a repeat of the one before if it can, or skips it if it is a small
    /// shadow caster; `early_cull` returns the shadow decision taken for the full path.
    /// `looked_up` returns the pipeline if it was looked up, for the full way to take.
    bool TryRepeatDraw(const AmdGpu::Regs& regs, bool is_indexed, u32 index_offset,
                       std::optional<int>& early_cull, const GraphicsPipeline*& looked_up);
    void RememberRepeatDraw(const GraphicsPipeline* pipeline, bool is_indexed,
                            bool eligible_bindings);
    /// settings.ini reflection_detail = reduced (INFAMOUS_REFLECTION_CULL = triangles): the
    /// quarter-resolution reflection view the water and glass sample (~350 draws of a simple
    /// shader over the whole city) leaves out objects under this many triangles, a pixel or two
    /// of a blurred reflection each. 0 = off.
    const u32 reflection_cull_start = [] {
        const char* env = std::getenv("INFAMOUS_REFLECTION_CULL");
        return env ? static_cast<u32>(std::strtoul(env, nullptr, 10)) : 0u;
    }();
    u32 ReflectionCull() const {
        const u32 live = g_reflection_cull.load(std::memory_order_relaxed);
        return live == ~0u ? reflection_cull_start : live;
    }
    bool IsSmallReflectionDraw(const AmdGpu::Regs& regs) const;
    const bool shadow_cull_middle = [] {
        const char* env = std::getenv("INFAMOUS_SHADOW_CULL_MIDDLE");
        return env && env[0] == '1';
    }();
    /// The shadow atlas being drawn and the cascade in it, from the clear draws seen this frame.
    VAddr shadow_atlas{};
    u32 shadow_cascade{};
    u64 shadow_frame{~0ULL};
    enum class ShadowCull { Draw, SkipIfOpaque, SkipIfOpaqueInMap, Skip };
    /// Draw: not thinned out. SkipIfOpaque: a far caster small enough to leave out if its pixel
    /// shader samples nothing; SkipIfOpaqueInMap the same in the rain occlusion map. Skip: part
    /// of a far cascade kept from the last pass.
    /// Objects under this many triangles are left out of the rain occlusion map (a 1024x1024
    /// depth map from above; 142 of its 231 draws in a city view), with shadow_detail on.
    static constexpr u32 OcclusionMapCullTriangles = 200;
    ShadowCull CheckShadowDraw(const AmdGpu::Regs& regs, const GraphicsPipeline* pipeline,
                               bool indirect);

    /// The draw recording thread's copy of what a draw or dispatch reads, and the view of it
    /// that thread installs (AmdGpu::Liverpool::draw_state).
    std::unique_ptr<AmdGpu::Regs> pipe_regs;
    /// The blocks of pipe_regs ever written by a packet: what a draw worker's copy can differ in
    /// from it, so a part copies these instead of all 208 KB (a few MB a frame otherwise).
    std::array<u64, AmdGpu::RegDirty::NumMaskWords> pipe_regs_touched{};
    /// Stage A: the registers as its packets left stage B's copy, so a packet carries only the
    /// words of a written block that changed (pipe_regs comes out the same).
    std::unique_ptr<AmdGpu::Regs> pipe_sent;
    AmdGpu::ComputeProgram pipe_cs_regs{};
    /// UpdateDynamicState: register state serial its values were worked out at, and counts.
    mutable u64 dynamic_state_memo_serial{};
    mutable bool dynamic_state_memo_valid{};
    /// DLSS upscaling: the HUD drawn at the output size (Dlss::Upscaler::PrepareHud). Armed at
    /// the resolve; the phase starts at the draw that resets the scene depth (depth only, always
    /// passing, writing) and ends at the first draw into another colour target.
    bool hud_armed{};
    /// Repeat draws, draw workers and the render memo skip UpdateHudRedirect, so they wait only
    /// while HUD draws are redirected (the phase, or the pause menu's rule), not for the whole
    /// wait for the depth reset: ~44% of Quality frames never showed it and ran 2000 draws the
    /// slow way (11-09 15:28 log).
    bool HudBlocksFastPaths() const {
        return hud_armed && (hud_phase || Render::GameMenu::game_paused.load(std::memory_order_relaxed));
    }
    bool hud_phase{};
    bool hud_redirect{};
    u32 hud_phase_draws{};
    u32 hud_armed_draws{};
    std::array<u64, 20> stretch_gate{};
    std::chrono::steady_clock::time_point stretch_gate_logged{};
    /// Phases ended at another depth target / without the marker (logged with the DLSS lines).
    std::array<u64, 2> hud_disarms{};
    vk::ImageView hud_color_view{};
    vk::ImageView hud_depth_view{};
    vk::Format hud_color_format{};
    /// The view of the full size HUD this draw goes into: hud_color_view or one in its format.
    vk::ImageView hud_draw_view{};
    vk::Format hud_depth_format{};
    vk::Extent2D hud_size{};
    bool hud_has_stencil{};
    float hud_scale_x = 1.0f;
    float hud_scale_y = 1.0f;
    void* hud_upscaler{}; ///< Dlss::Upscaler of the armed frame.
    void UpdateHudRedirect(const GraphicsPipeline* pipeline);
    mutable u64 dynamic_state_hits{};
    mutable u64 dynamic_state_misses{};
    /// Stage A's queue and sync epoch for the packet stage B is running (IsUnorderedDispatch).
    s32 pipe_queue{};
    u64 pipe_sync_epoch{};
    u64 pipe_flush_epoch{};
    std::array<AmdGpu::CbDbExtent, AmdGpu::NUM_COLOR_BUFFERS> pipe_cb_extent{};
    AmdGpu::CbDbExtent pipe_db_extent{};
    AmdGpu::Liverpool::DrawState pipe_state{};
    /// Whether RunInOrder hands tasks over; INFAMOUS_ORDERED_TASKS=0 runs them on the GPU
    /// command thread after the draw recording thread ran dry, as before.
    bool ordered_tasks{};
    /// The texture cache isn't thread safe. With the draw pipeline on, the draw recording thread
    /// holds this while it makes a draw, and game threads hold it while they work on the cache
    /// (page faults on images, freeing memory). Game threads changing the cache under a draw
    /// handed it freed images and crashed the driver.
    std::recursive_mutex cache_mutex;
    /// Stage B holds cache_mutex between packets (RunPipePacket, PipeIdle).
    bool pipe_lock_held{};

public:
    /// Locks the texture cache against the draw recording thread, for game threads.
    [[nodiscard]] std::unique_lock<std::recursive_mutex> LockCacheForGameThread() {
        std::unique_lock lock{cache_mutex, std::defer_lock};
        if (draw_pipe && !IsGpuSideThread()) {
            // Told to the draw recording thread, which otherwise takes the lock again right
            // after each draw, before a waiting thread gets it.
            cache_waiters.fetch_add(1, std::memory_order_seq_cst);
            lock.lock();
            cache_waiters.fetch_sub(1, std::memory_order_seq_cst);
        }
        return lock;
    }

private:
    /// Game threads waiting for cache_mutex.
    std::atomic<u32> cache_waiters{0};

    /// INFAMOUS_FRONT_LOOKUP=1 (settings.ini front_lookup, with the draw pipeline): the GPU
    /// command thread (stage A) finds each draw's and dispatch's pipeline itself and hands it
    /// over with the packet, so the draw recording thread (stage B) only binds and records, as in
    /// axylpup's command processor split. The pipeline cache then belongs to stage A; each
    /// thread keeps its own copy of a program's per-draw fields (Shader::t_draw_fields).
    bool front_lookup{};
    /// Stage B: the packet being run came with a pipeline found ahead, front_graphics or
    /// front_compute (null for a draw FilterDraw stops).
    bool front_packet{};
    const GraphicsPipeline* front_graphics{};
    const ComputePipeline* front_compute{};
    /// Stage B: the user data of each stage of front_graphics or front_compute, which the
    /// stages' info points at while the draw is made.
    std::array<std::array<u32, Shader::ShaderParams::NumShaderUserData>, Shader::MaxStageTypes>
        front_user_data{};
    /// The register state serials of the draw being made (AmdGpu::RegDirty): Liverpool's, or on
    /// stage B the ones stage A had when it handed the draw over. Memos keyed on them (repeat
    /// draws, dynamic state) work on stage B too that way.
    struct DrawSerials {
        u64 state{};
        u64 nondynamic{};
        u64 pipeline{};
        u32 last_bump_word{};
    };
    DrawSerials pipe_serials{};
    [[nodiscard]] DrawSerials Serials() const noexcept {
        if (DrawPipe::OnStageB()) {
            return pipe_serials;
        }
        const auto& dirty = liverpool->pipe_dirty;
        return {dirty.state_serial, dirty.nondynamic_serial, dirty.pipeline_serial,
                dirty.last_bump_word};
    }
    /// Stage A: vertex shaders whose buffer bounds were looked for (FindBufferBoundsAhead).
    tsl::robin_set<u64> front_bounds_found;
    /// Stage A: draws and dispatches not handed over while their shaders translate.
    u64 front_skipped{};

private:
    /// Draw workers: settings.ini [Advanced] draw_workers = N (INFAMOUS_DRAW_WORKERS, 1 to
    /// Shader::MaxDrawWorkers; needs the draw pipeline, the front lookup and the recording
    /// thread). After a draw that a repeat may follow, stage B looks at the packets published
    /// behind it; a run of repeats there (the same pipeline, render pass and non-dynamic state)
    /// is split over the workers and stage B itself. Each makes its part the way a repeat is
    /// made, but only with what reads the caches (ObtainBufferForWorker, texture sets B
    /// remembered, existing samplers), into a CommandSegment the recording thread replays in
    /// order. A part that meets anything else stops there: stage B replays the parts before,
    /// drops those after and makes the rest of the run itself. See RunRepeatStretch.
    struct DrawWorker;
    /// INFAMOUS_WORKER_DESC_SETS=0: draws of pipelines past the push descriptor limit stay on
    /// stage B (workers bind them through descriptor sets of their own heap otherwise).
    const bool worker_desc_sets = [] {
        const char* env = std::getenv("INFAMOUS_WORKER_DESC_SETS");
        return !(env && env[0] == '0');
    }();
    [[nodiscard]] bool WorkerCanBind(const Pipeline* pipeline) const {
        return worker_desc_sets || pipeline->UsesPushDescriptors();
    }
    /// INFAMOUS_STRETCH_ANY_PIPELINE=0: runs given to draw workers keep to one pipeline.
    const bool stretch_any_pipeline = [] {
        const char* env = std::getenv("INFAMOUS_STRETCH_ANY_PIPELINE");
        return !(env && env[0] == '0');
    }();
    /// INFAMOUS_RESUMABLE_PARTS=0: a part that meets a draw it can't make stops there, instead of
    /// leaving that draw to stage B and going on.
    const bool resumable_parts = [] {
        const char* env = std::getenv("INFAMOUS_RESUMABLE_PARTS");
        return !(env && env[0] == '0');
    }();
    /// INFAMOUS_HUGE_WORKER_WINDOWS=0: workers leave draws with huge bindings to stage B.
    const bool huge_worker_windows = [] {
        const char* env = std::getenv("INFAMOUS_HUGE_WORKER_WINDOWS");
        return !(env && env[0] == '0');
    }();
    /// INFAMOUS_WORKER_SYNCS=0: workers stop at memory that needs an upload, instead of binding
    /// it in place for stage B to upload before the part is replayed.
    const bool worker_syncs = [] {
        const char* env = std::getenv("INFAMOUS_WORKER_SYNCS");
        return !(env && env[0] == '0');
    }();
    /// INFAMOUS_WORKER_DEPTH_SUBSET=0: workers stop at any change of the depth enables, not only
    /// at more of them than the run's first draw has.
    const bool depth_subset = [] {
        const char* env = std::getenv("INFAMOUS_WORKER_DEPTH_SUBSET");
        return !(env && env[0] == '0');
    }();
    /// Stage B's own part of a run, in quarters of a worker's (INFAMOUS_OWN_PART_QUARTERS, 4 =
    /// even split).
    /// Set: the share stays there. Otherwise it follows how long stage B waits at each join.
    const u32 own_part_quarters = [] {
        const char* env = std::getenv("INFAMOUS_OWN_PART_QUARTERS");
        const u32 quarters = env ? static_cast<u32>(std::atoi(env)) : 0;
        return std::min(quarters, 16u);
    }();
    /// Stage B's own part now, in 16ths of a worker's.
    u32 own_part_share = own_part_quarters ? own_part_quarters * 4 : 20;
    /// Numbers runs, for the parts passing register state along (DrawWorker::chain_done).
    u64 chain_run{};
    /// The open render pass when the run began, without its clears (RunRepeatStretch).
    RenderState stretch_state{};
    struct StretchBase {
        const GraphicsPipeline* pipeline{};
        vk::Pipeline handle{};
        bool indexed{};
        u32 index_type{};
        u64 nondynamic_serial{};
        u32 depth_control{};
        u64 pass{};
        u64 cpu_generation{};
        u64 memory_epoch{};
        u64 ordered_epoch{};
        u64 image_generation{};
        u64 meta_clear_generation{};
        boost::container::small_vector<Render::ImageId, 9> targets;
        /// The depth target is in its writable layout: draws with more depth enables fit it too.
        bool depth_writable{};
    } stretch;
    /// Runs left that begin with the depth target writable: set after a run whose workers
    /// stopped at more depth enables than its first draw's (RunRepeatStretch).
    static constexpr u32 DepthStopRunsHint = 256;
    u32 depth_stop_runs_hint{};
    std::vector<std::unique_ptr<DrawWorker>> draw_workers;
    /// Stage B's own part of a run.
    std::unique_ptr<DrawWorker> own_worker;
    /// The packets of the run being made, and their payload sizes.
    std::vector<const u8*> stretch_packets;
    std::vector<u32> stretch_sizes;
    bool in_stretch{};
    /// Stage B's time by what it handled (rdtsc ticks): packet decode, repeat draws, full
    /// draws, worker runs, indirect draws, dispatches, tasks; logged every 600 frames.
    std::array<u64, 7> b_ticks{};
    std::array<u64, 7> b_counts{};
    /// Where dispatches' time goes (lookup, bind, barriers, push, record, reset), for the log.
    std::array<u64, 6> dispatch_ticks{};
    u64 dispatch_mark{};
    void DispatchTick(u32 part) {
        const u64 now = __rdtsc();
        dispatch_ticks[part] += now - dispatch_mark;
        dispatch_mark = now;
    }
    u64 b_log_frame{};
    u64 b_log_tsc{};
    u64 fence_ticks{};
    u64 fence_count{};
    std::chrono::steady_clock::time_point b_log_time{};
    bool draw_was_repeat{};
    void LogStageBTime();
    /// Behind a run found too short, the next packets aren't looked at again until here.
    u64 stretch_skip_until{};
    struct {
        u64 stretches{};
        std::array<u64, 32> lost_by{};
        std::array<u64, 32> pass_by{};
        std::array<u64, 32> memory_by{};
        u64 draws{};
        u64 serial_draws{};
        u64 stopped{};
        u64 first_draw_stops{};
        u64 dropped{};
        u64 parts{};
        /// Draws a part left to stage B and went on after (resumable parts), and parts whose
        /// later pieces were dropped after one.
        u64 resumed{};
        u64 pieces_dropped{};
        /// Render passes a draw of stage B's ended, begun again for the run to go on.
        u64 passes_resumed{};
        u64 passes_adopted{};
        /// Passes begun again at a run's start with the depth target writable.
        u64 passes_made_writable{};
        /// Why the rest of a run went to stage B after one of its draws: the render pass
        /// ended, memory or images changed.
        u64 broken_by_pass{};
        u64 broken_by_memory{};
        u64 broken_by_images{};
        /// Stage B's time in each phase of the runs, in ns: finding the run and handing it out,
        /// its own part, waiting for the workers, replaying and reporting, draws handed back
        /// between pieces, and the draws made serially after a part stopped for good.
        /// Parts that stopped for good: by a reason a part can't go on after, and for no piece
        /// left or at its last draw.
        std::array<u64, 32> final_reasons{};
        std::array<u64, 2> final_other{};
        u64 ns_setup{};
        u64 ns_own{};
        u64 ns_join{};
        u64 ns_replay{};
        u64 ns_handback{};
        u64 ns_rest{};
        /// Uploads made for the parts after the join, its time, and runs made by stage B as one
        /// of those would have been in order.
        u64 ns_syncs{};
        u64 syncs{};
        u64 syncs_in_order{};
        /// Of those, the ones left after the same range from several draws or parts was made
        /// one (INFAMOUS_SYNC_DEDUPE=0 off, INFAMOUS_AB=sync_dedupe).
        u64 syncs_unique{};
        /// Of ns_replay: reporting the parts' buffers and images; of that, the images; how many
        /// of each were reported.
        u64 ns_replay_reports{};
        u64 ns_replay_images{};
        /// Setup: the time looking through the packets for the run.
        u64 ns_setup_peek{};
        /// Reads reported at once over all threads (ReportShare): time, how many, the most
        /// one thread marked (summed over runs), pieces reported again one by one.
        u64 ns_bulk_reports{};
        u64 bulk_reports{};
        u64 bulk_reports_most{};
        u64 pieces_reported_again{};
        u64 access_reports{};
        u64 image_reports{};
        /// By WorkerStop (vk_rasterizer.cpp); room to spare.
        std::array<u64, 32> stop_reasons{};
        u64 log_frame{};
    } worker_stats;
    /// A run's deferred uploads from all its parts, made unique before stage B makes them.
    std::vector<std::pair<VAddr, u64>> run_syncs;
    void StartDrawWorkers(u32 count);
    /// Stage B, after running a draw packet: makes the run of repeats behind it on the
    /// workers if there is one, and has the pipe go on after it. Returns whether it did.
    bool RunRepeatStretch();
    void DrawWorkerLoop(DrawWorker& worker, std::stop_token token);
    /// Reports the run's buffer reads to their trackers, split over stage B and the workers:
    /// thread `thread` of `report_threads` marks the trackers that fall to it (one thread per
    /// buffer and tracker, so none is marked by two at once). Returns how many it marked.
    u64 ReportShare(u32 thread);
    /// The run being reported by ReportShare.
    u32 report_parts{};
    u32 report_threads{};
    u64 report_epoch{};
    u64 report_session{};
    const Render::Buffer* report_skip{};
    std::array<u64, 16> report_counts{};
    /// Makes a worker's part of the run, on the calling thread.
    void RunWorkerPart(DrawWorker& worker);
    /// A worker's draw of one packet. False: stage B is to make it (nothing of it recorded
    /// counts then).
    bool WorkerDraw(DrawWorker& w, const u8* data);
    bool WorkerBindBuffer(DrawWorker& w, const Shader::Info& stage,
                          const Shader::BufferResource& desc, u32 write_index,
                          u32 unified_binding, u32 buffer_binding);
    bool WorkerResolveTextures(DrawWorker& w, const Shader::Info& stage,
                               boost::container::small_vector<u32, 16>& array_sizes);
    bool WorkerBindTextures(DrawWorker& w, const Shader::Info& stage,
                            Shader::Backend::Bindings& binding, u32& write_index);
    bool WorkerBindVertexBuffers(DrawWorker& w, const GraphicsPipeline* pipeline);
    bool WorkerBindIndexBuffer(DrawWorker& w, u32 index_offset);
    void WorkerDynamicState(DrawWorker& w, const GraphicsPipeline* pipeline, bool is_indexed);
    /// Applies a packet's register blocks and render target extents to a register copy.
    static void ApplyPacketState(const u8* data, AmdGpu::Regs& regs,
                                 std::array<AmdGpu::CbDbExtent, AmdGpu::NUM_COLOR_BUFFERS>& cb,
                                 AmdGpu::CbDbExtent& db, u64* touched = nullptr,
                                 u32* changed_words = nullptr);
    void LogDrawWorkers();

    /// Declared last: its thread is stopped before the state above goes.
    std::unique_ptr<DrawPipe> draw_pipe;
    u64 traffic_bytes = 0;  ///< DrawPipeTraffic's totals at its last report.
    u64 traffic_frame = 0;
    u64 traffic_drains = 0;
    /// Stage A, packet bytes since then: registers, stage records, headers and state, tasks.
    std::array<u64, 4> traffic_parts{};
    u64 traffic_packets = 0;
};

} // namespace Render::Vk
