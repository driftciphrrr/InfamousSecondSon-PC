// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/ab_test.h"
#include "common/debug.h"
#include "common/perf_profiler.h"
#include "core/debug_state.h"
#include "core/game_waits.h"
#include "core/emulator_settings.h"
#include <mutex>
#include <unordered_map>

#include "core/memory.h"
#include "shader_translator/runtime_info.h"
#include "render/amdgpu/liverpool.h"
#include "render/buffer_cache/buffer.h"
#include "render/buffer_cache/buffer_cache.h"
#include "render/buffer_cache/region_manager.h"
#include "render/game_menu.h"
#include "render/copy_pool.h"
#include "render/fast_paths.h"
#include "render/frame_trace.h"
#include "render/vulkan/liverpool_to_vk.h"
#include "render/vulkan/vk_instance.h"
#include "render/vulkan/vk_pipeline_cache.h"
#include "render/vulkan/vk_rasterizer.h"
#include "render/vulkan/host_passes/pass_replace.h"
#include "render/vulkan/vk_dlss.h"
#include "render/vulkan/vk_dlss_upscale.h"
#include "render/vulkan/vk_fsr3.h"
#include "render/vulkan/vk_runtime.h"
#include "render/vulkan/vk_scheduler.h"
#include "render/vulkan/vk_shader_hle.h"
#include "render/texture_cache/image_view.h"
#include "render/texture_cache/texture_cache.h"

namespace Render::Vk {

struct Rasterizer::DrawWorker {
    u32 index{};
    /// Its copy of the programs' per-draw fields (Shader::t_draw_fields).
    u32 draw_fields{};

    /// The part of the run: packets [begin, end) of stretch_packets. `made` of them were made;
    /// `stopped` if the one after had to be left to stage B.
    u32 begin{};
    u32 end{};
    u32 made{};
    bool stopped{};
    /// The part ending the run keeps which register blocks its packets wrote, all of the run's:
    /// stage B takes the state after the run from it (see RunRepeatStretch).
    bool ends_run{};
    std::array<u64, AmdGpu::RegDirty::NumMaskWords> run_touched{};
    /// The packet the part stopped at (`end` if it didn't).
    u32 stop_at{};
    /// Why it stopped for good: a reason it can't go on after (0), no piece left (1), its last draw (2).
    u32 final_kind{};
    /// Why the part stopped (WorkerStop).
    u32 stop_reason{};
    std::atomic<u32> job{0};
    std::atomic<u32> finished{0};
    /// What the next job is: a part of the run (0) or its share of the run's reports (1). Set
    /// before `job` is raised.
    u32 job_kind{};
    /// Whether the thread is kept on the efficiency cores now (ab_test = stageb_batch).
    bool on_efficiency{};

    std::unique_ptr<AmdGpu::Regs> regs;
    AmdGpu::ComputeProgram cs_regs{};
    std::array<AmdGpu::CbDbExtent, AmdGpu::NUM_COLOR_BUFFERS> cb_extent{};
    AmdGpu::CbDbExtent db_extent{};
    AmdGpu::Liverpool::DrawState state{};
    DynamicState dynamic_state{};
    /// The part's commands, in pieces: a draw the worker can't make is left to stage B, which
    /// makes it between the piece before and the piece after (resumable parts).
    static constexpr u32 MaxPieces = 64;
    /// Two sets, a run using the one the last run didn't: a set can only be filled again once
    /// the recording thread replayed it, and stage B waited for that when each run started.
    std::array<std::array<CommandSegment, MaxPieces>, 2> piece_sets;
    u32 piece_set{};
    /// Pieces each set holds from its last use: only those need resetting.
    std::array<u32, 2> piece_set_used{};
    /// Registers before the part, passed along the parts: this part goes through only the packets
    /// of the part before it and takes the earlier changes from that part (else the last of N
    /// parts goes through (N-1)/N of the run before its first draw). Valid once chain_done is the
    /// run's number.
    bool chain_on{};
    bool chain_publish{};
    u32 chain_from{};
    u64 chain_run{};
    const DrawWorker* chain_prev{};
    std::vector<u32> chain_regs;
    std::vector<u32> chain_changed;
    std::array<u64, AmdGpu::RegDirty::NumMaskWords> chain_touched{};
    alignas(64) std::atomic<u64> chain_done{};
    CommandSegment* pieces = piece_sets[0].data();
    u32 num_pieces{};
    /// The packet index each piece but the last ended at, left to stage B, and why.
    std::array<u32, MaxPieces> piece_stop_at{};
    std::array<u32, MaxPieces> piece_stop_reason{};
    /// Where each piece's entries end in `accesses` and `images`, reported piece by piece.
    std::array<u32, MaxPieces> piece_accesses_end{};
    std::array<u32, MaxPieces> piece_images_end{};
    /// Whether each piece's entries were sorted and made unique by the worker (else stage B does
    /// it after the join; INFAMOUS_AB=piece_sort).
    bool sorted_pieces{};
    Render::BufferCache::WorkerStream stream{};

    /// What the draw before in this part bound, as stage B keeps it for repeats.
    Pipeline::DescriptorWrites set_writes;
    boost::container::static_vector<vk::DescriptorImageInfo, Shader::NUM_IMAGES * 8> image_infos;
    boost::container::static_vector<vk::DescriptorBufferInfo, Shader::NUM_BUFFERS * 8>
        buffer_infos;
    Shader::PushData push_data{};
    std::array<StageBindStart, 8> bind_starts{};
    std::array<boost::container::small_vector<u32, 320>, 8> sigs;
    std::array<AmdGpu::ShaderProgram, 6> programs{};
    bool have_last{};
    /// All of `regs` was copied once: later parts copy pipe_regs_touched only.
    bool regs_copied{};
    /// Game write faults seen by this part so far (a fault doesn't end the run, see WorkerDraw).
    bool keep_on_faults{};
    /// Vertex and index buffers CPU-modified since their upload: bound in place, stage B uploads.
    bool defer_mesh{};
    u64 seen_cpu_generation{};
    u64 seen_memory_epoch{};
    u64 state_serial{};
    u32 num_instances{};
    VertexInputs<vk::VertexInputAttributeDescription2EXT> vertex_attributes;
    VertexInputs<vk::VertexInputBindingDescription2EXT> vertex_bindings;
    std::array<std::array<u32, Shader::ShaderParams::NumShaderUserData>, Shader::MaxStageTypes>
        user_data{};
    /// The draw being bound, for the windows of huge bindings (BufferWindow), and their stats
    /// (this worker's own, not logged).
    DrawInfo draw{};
    BufferWindowStats window_stats{};

    /// What stage B reports for the part once it is replayed: buffers read (for barriers) and
    /// images used (marked used, tracked), and the draws made.
    std::vector<BoundBuffer> accesses;
    std::vector<Render::ImageId> images;
    /// Memory its draws bound in place that stage B makes current before replaying the part.
    std::vector<std::pair<VAddr, u64>> syncs;
    u32 draws{};
    /// The pipeline the part's draws bind now.
    const GraphicsPipeline* pipeline{};
    /// Stages whose textures were found one by one (WorkerResolveTextures).
    u32 textures_resolved{};

    std::jthread thread;

    ~DrawWorker() {
        if (thread.joinable()) {
            thread.request_stop();
            job.fetch_add(1, std::memory_order_seq_cst);
            job.notify_all();
        }
    }
};


/// The HUD drawn at the output size (Rasterizer::UpdateHudRedirect): screen-space positions of
/// clip-disabled draws scale with it. Set on the thread making the draws.
static thread_local float t_hud_push_scale_x = 1.0f;
static thread_local float t_hud_push_scale_y = 1.0f;

static Shader::PushData MakeUserData(const AmdGpu::Regs& regs) {
    // TODO(roamic): Add support for multiple viewports and geometry shaders when ViewportIndex
    // is encountered and implemented in the recompiler.
    Shader::PushData push_data{};
    push_data.xoffset = regs.viewport_control.xoffset_enable ? regs.viewports[0].xoffset : 0.f;
    push_data.xscale = regs.viewport_control.xscale_enable ? regs.viewports[0].xscale : 1.f;
    push_data.yoffset = regs.viewport_control.yoffset_enable ? regs.viewports[0].yoffset : 0.f;
    push_data.yscale = regs.viewport_control.yscale_enable ? regs.viewports[0].yscale : 1.f;
    push_data.xoffset *= t_hud_push_scale_x;
    push_data.xscale *= t_hud_push_scale_x;
    push_data.yoffset *= t_hud_push_scale_y;
    push_data.yscale *= t_hud_push_scale_y;
    // DLSS's jitter for the scene's draws (vk_dlss.h), 0 for the rest.
    const auto [jitter_x, jitter_y] = Dlss::SceneJitter(regs);
    push_data.jitter_x = jitter_x;
    // Vertex shaders don't read the jitter any more: this slot is the pixel shaders' LOD bias.
    push_data.jitter_y = Dlss::SceneLodBias(regs);
    return push_data;
}

/// Builds the key a binding's image is looked up by from everything its descriptor is built from.
template <size_t... Sizes>
static auto MakeKey(Render::TextureCache::BindingType type, u32 extra,
                    const std::array<u32, Sizes>&... parts) {
    std::array<u32, 2 + (Sizes + ...)> key{};
    key[0] = static_cast<u32>(type);
    key[1] = extra;
    size_t offset = 2;
    ((std::ranges::copy(parts, key.begin() + offset), offset += Sizes), ...);
    return key;
}

Rasterizer::Rasterizer(const Instance& instance_, Scheduler& scheduler_, Runtime& runtime_,
                       AmdGpu::Liverpool* liverpool_)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_}, page_manager{this},
      buffer_cache{instance, scheduler, runtime, liverpool_, texture_cache, page_manager},
      texture_cache{instance, scheduler, runtime, liverpool_, buffer_cache, page_manager},
      liverpool{liverpool_}, memory{Core::Memory::Instance()},
      pipeline_cache{instance, scheduler, liverpool, buffer_cache.GetSparsePageShift()},
      host_markers_enabled{EmulatorSettings.IsVkHostMarkersEnabled()},
      guest_markers_enabled{EmulatorSettings.IsVkGuestMarkersEnabled()} {

    // INFAMOUS_DRAW_PIPE=0 makes every draw on the GPU command thread, as before.
    const char* draw_pipe_env = std::getenv("INFAMOUS_DRAW_PIPE");
    const bool use_draw_pipe = !(draw_pipe_env && draw_pipe_env[0] == '0') &&
                               std::thread::hardware_concurrency() >= 8 &&
                               !host_markers_enabled;
    if (use_draw_pipe) {
        pipe_regs = std::make_unique<AmdGpu::Regs>(liverpool->regs);
        pipe_sent = std::make_unique<AmdGpu::Regs>(liverpool->regs);
        pipe_cb_extent = liverpool->last_cb_extent;
        pipe_db_extent = liverpool->last_db_extent;
        pipe_state = {
            .regs = pipe_regs.get(),
            .cs_regs = &pipe_cs_regs,
            .cb_extent = &pipe_cb_extent,
            .db_extent = &pipe_db_extent,
        };
        // The first packet takes all the registers along, whatever was written before.
        liverpool->pipe_dirty.MarkAll();
        draw_pipe =
            std::make_unique<DrawPipe>(&Rasterizer::RunPipePacket, this, &Rasterizer::PipeIdle);
        const char* ordered_env = std::getenv("INFAMOUS_ORDERED_TASKS");
        ordered_tasks = !(ordered_env && ordered_env[0] == '0');
        const char* front_env = std::getenv("INFAMOUS_FRONT_LOOKUP");
        // On unless turned off (settings.ini front_lookup = false): the draw workers need it.
        const bool front_wanted = !(front_env && front_env[0] == '0');
        front_lookup = front_wanted && pipeline_cache.CanLookUpAhead();
        if (front_wanted && !front_lookup) {
            LOG_WARNING(Render_Vulkan,
                        "Pipelines not looked up ahead: shaders are translated in place");
        }
        pipeline_cache.SetLookUpAhead(front_lookup);
    }
    LOG_INFO(Render_Vulkan, "Draw pipeline: {}{}{}", draw_pipe ? "on" : "off",
             draw_pipe ? (ordered_tasks ? ", fences in order" : ", fences drain") : "",
             front_lookup ? ", pipelines looked up ahead" : "");
    // With the draw pipeline, each packet carries the queue and sync epoch stage A was at.
    // Off unless INFAMOUS_UNORDERED_DISPATCH=1 (settings.ini unordered_dispatch = true): on a
    // GTX 1650 the host GPU took 83-112 ms a frame instead of 15-20 at the same draws, clocks
    // full and nothing throttling, before the device was lost; the hang checkpoint of 2026-10-20
    // was the particle indirect draw whose counts these dispatches write.
    const char* unordered_env = std::getenv("INFAMOUS_UNORDERED_DISPATCH");
    // On unless INFAMOUS_UNORDERED_DISPATCH=0 (settings.ini unordered_dispatch = false): 43 -> 59
    // fps on an RTX 5060, GPU 14 -> 8.5 ms a frame (2026-10-25 benchmark).
    unordered_dispatches_allowed = !(unordered_env && unordered_env[0] == '0');
    LOG_INFO(Render_Vulkan, "Barriers between dispatches the game left unordered: {}",
             unordered_dispatches_allowed ? "skipped" : "kept");
    if (ShadowCullLevel() != 0) {
        LOG_INFO(Render_Vulkan,
                 "Shadow detail: opaque casters under {} triangles left out of shadow cascades "
                 "from the {} on",
                 ShadowCullLevel(), shadow_cull_cascade + 1);
    } else {
        LOG_INFO(Render_Vulkan, "Shadow detail: full");
    }
    LOG_INFO(Render_Vulkan, "Reflection detail: {}",
             ReflectionCull() != 0
                 ? fmt::format("objects under {} triangles left out", ReflectionCull())
                 : std::string{"full"});
    // Vulkan commands are recorded on a thread of their own (CommandRecorder), which takes the
    // driver's share off this one. It takes commands from one thread at a time: with the draw
    // pipeline that is stage B, and stage A only after draining it, which orders the two.
    // INFAMOUS_RECORD_THREAD=0 records them here as before.
    const char* record_env = std::getenv("INFAMOUS_RECORD_THREAD");
    const bool record_thread = !(record_env && record_env[0] == '0');
    if (record_thread) {
        scheduler.EnableRecordingThread();
    }
    LOG_INFO(Render_Vulkan, "Vulkan commands recorded {}",
             record_thread ? "on a thread of their own"
             : draw_pipe   ? "on the draw recording thread"
                           : "on the GPU command thread");
    if (!EmulatorSettings.IsNullGPU()) {
        liverpool->BindRasterizer(this);
    }
    memory->SetRasterizer(this);

    scheduler.SetSubmitCallback([this](Render::Vk::SubmitInfo& info) {
        runtime.FlushBarriers();
        buffer_cache.SubmitPendingArenaBinds(info);
    });
    scheduler.SetSubmitNeedsQueueCallback([this] { return buffer_cache.HasPendingArenaBinds(); });

    // settings.ini [Advanced] draw_workers (see RunRepeatStretch).
    const char* workers_env = std::getenv("INFAMOUS_DRAW_WORKERS");
    const u32 workers = workers_env ? static_cast<u32>(std::strtoul(workers_env, nullptr, 10)) : 0;
    const char* profile_env = std::getenv("INFAMOUS_GPU_PROFILE");
    if (workers != 0) {
        if (draw_pipe && front_lookup && scheduler.CanRecordSegments() &&
            !(profile_env && profile_env[0] == '1')) {
            StartDrawWorkers(workers);
        } else {
            LOG_WARNING(Render_Vulkan, "Draw workers need the draw thread, the pipeline lookup "
                                       "ahead and the recording thread, without GPU diagnostics "
                                       "or profiling: off");
        }
    }
}

Rasterizer::~Rasterizer() = default;

/// Whether FilterDraw lets a draw with these registers through, without doing what it does
/// for those it stops (clears, resolves, copies).
static bool DrawsWithPipeline(const AmdGpu::Regs& regs) {
    using Mode = AmdGpu::ColorControl::OperationMode;
    const auto mode = regs.color_control.mode;
    if (mode == Mode::EliminateFastClear || mode == Mode::FmaskDecompress ||
        mode == Mode::Resolve || regs.primitive_type == AmdGpu::PrimitiveType::None) {
        return false;
    }
    const auto& db = regs.depth_buffer;
    const auto& ovr = regs.depth_render_override;
    const bool depth_copy = ovr.force_z_dirty && ovr.force_z_valid && db.DepthValid() &&
                            db.DepthWriteValid() && db.DepthAddress() != db.DepthWriteAddress();
    const bool stencil_copy = ovr.force_stencil_dirty && ovr.force_stencil_valid &&
                              db.StencilValid() && db.StencilWriteValid() &&
                              db.StencilAddress() != db.StencilWriteAddress();
    return !(mode == Mode::Disable && (depth_copy || stencil_copy));
}

bool Rasterizer::FilterDraw() {
    const auto& regs = liverpool->ActiveRegs();
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::EliminateFastClear) {
        // Clears the render target if FCE is launched before any draws
        EliminateFastClear();
        return false;
    }
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::FmaskDecompress) {
        // TODO: check for a valid MRT1 to promote the draw to the resolve pass.
        LOG_TRACE(Render_Vulkan, "FMask decompression pass skipped");
        ScopedMarkerInsert("FmaskDecompress");
        return false;
    }
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Resolve) {
        LOG_TRACE(Render_Vulkan, "Resolve pass");
        Resolve();
        return false;
    }
    if (regs.primitive_type == AmdGpu::PrimitiveType::None) {
        LOG_TRACE(Render_Vulkan, "Primitive type 'None' skipped");
        ScopedMarkerInsert("PrimitiveTypeNone");
        return false;
    }

    const bool cb_disabled =
        regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable;
    const auto depth_copy =
        regs.depth_render_override.force_z_dirty && regs.depth_render_override.force_z_valid &&
        regs.depth_buffer.DepthValid() && regs.depth_buffer.DepthWriteValid() &&
        regs.depth_buffer.DepthAddress() != regs.depth_buffer.DepthWriteAddress();
    const auto stencil_copy =
        regs.depth_render_override.force_stencil_dirty &&
        regs.depth_render_override.force_stencil_valid && regs.depth_buffer.StencilValid() &&
        regs.depth_buffer.StencilWriteValid() &&
        regs.depth_buffer.StencilAddress() != regs.depth_buffer.StencilWriteAddress();
    if (cb_disabled && (depth_copy || stencil_copy)) {
        // Games may disable color buffer and enable force depth/stencil dirty and valid to
        // do a copy from one depth-stencil surface to another, without a pixel shader.
        // We need to detect this case and perform the copy, otherwise it will have no effect.
        LOG_TRACE(Render_Vulkan, "Performing depth-stencil override copy");
        DepthStencilCopy(depth_copy, stencil_copy);
        return false;
    }

    if (Dlss::Enabled()) [[unlikely]] {
        Dlss::NoteDraw(regs);
        if (Dlss::IsResolve(regs.ps_program.Address<VAddr>()) && DlssResolve()) {
            return false;
        }
    }

    return true;
}

namespace {
std::mutex g_occlusion_mutex;
/// Samples each end address counted last time (read back once the GPU got there).
std::unordered_map<VAddr, u64> g_occlusion_samples;
bool g_occlusion_begun = false;
} // Anonymous namespace

void Rasterizer::OcclusionEvent(VAddr address, u32 pairs) {
    // The game brackets the draws it tests (car lights' glare, flares) with two pixel count dumps
    // and takes end - begin summed over the render backends; nonzero = seen. These used to be
    // made up (every count growing), so every light showed through walls. Now real occlusion
    // queries count the samples (Scheduler::OcclusionBegin); the end dump gets last time's count
    // for the same address (the game reads it without waiting for the GPU), a frame stale.
    constexpr u64 Valid = 0x8000000000000000ULL;
    const auto write = [&](VAddr at, u64 value) {
        if (Core::Memory::Instance()->TryWriteBacking(reinterpret_cast<void*>(at), &value,
                                                     sizeof(value))) {
            OnBackingWritten(at, sizeof(value));
        }
    };
    if (!g_occlusion_begun) {
        g_occlusion_begun = true;
        for (u32 i = 0; i < pairs; ++i) {
            write(address + i * 16, Valid);
        }
        scheduler.OcclusionBegin();
        return;
    }
    g_occlusion_begun = false;
    auto queries = scheduler.OcclusionEnd();
    u64 last = 1; // Not counted yet: seen, as before.
    {
        std::scoped_lock lock{g_occlusion_mutex};
        if (const auto it = g_occlusion_samples.find(address); it != g_occlusion_samples.end()) {
            last = it->second;
        }
    }
    for (u32 i = 0; i < pairs; ++i) {
        write(address + i * 16, Valid | (i == 0 ? last : 0));
    }
    if (!queries.pool) {
        return;
    }
    scheduler.DeferPriorityOperation([device = instance.GetDevice(), q = std::move(queries),
                                      address] {
        u64 total = q.incomplete ? 1 : 0;
        for (const u32 query : q.queries) {
            u64 samples = 0;
            if (device.getQueryPoolResults(q.pool, query, 1, sizeof(samples), &samples,
                                           sizeof(samples), vk::QueryResultFlagBits::e64) !=
                vk::Result::eSuccess) {
                samples = 1;
            }
            total += samples;
        }
        std::scoped_lock lock{g_occlusion_mutex};
        g_occlusion_samples[address] = total;
    });
}

bool Rasterizer::DlssResolve() {
    // DLSS from the tonemapped frame, motion vectors and depth: into the resolve's target (DLAA),
    // or, upscaling, into an image at the window size, the target then cleared to become the HUD
    // layer (vk_dlss_upscale.h). Without its inputs, or if the evaluate fails, the game's own
    // resolve draw runs (false).
    ++dlss_stats.calls;
    ++dlss_stats.phases[Dlss::t_phase & 3];
    const auto& regs = liverpool->ActiveRegs();
    Render::TextureCache::ImageDesc out_desc{regs.color_buffers[0], liverpool->ActiveCbExtent(0)};
    auto& out = texture_cache.GetImage(texture_cache.FindImage(out_desc, true));
    const u32 width = out.info.size.width;
    const u32 height = out.info.size.height;
    // The inputs are what the resolve samples, at whatever resolution the game renders; by
    // address and size, as 0x26b200000 also holds the minimap's 768x768 depth later in the frame.
    const auto addresses = Dlss::ResolveTextures(regs, std::array{Dlss::MotionSlot, Dlss::ColorSlot});
    // The game reuses this memory for images of other formats earlier in the frame (an RGBA16F
    // one at the colour's address at 1080p): the format the resolve reads is picked.
    const auto is_ldr = [](vk::Format f) {
        return f == vk::Format::eR8G8B8A8Unorm || f == vk::Format::eR8G8B8A8Srgb ||
               f == vk::Format::eB8G8R8A8Unorm || f == vk::Format::eB8G8R8A8Srgb ||
               f == vk::Format::eA2B10G10R10UnormPack32;
    };
    const auto find = [&](VAddr address, auto prefer) -> Render::Image* {
        if (address == 0) {
            return nullptr;
        }
        const Render::ImageId id =
            texture_cache.FindImageAtSize(address, width, height, prefer);
        return id ? &texture_cache.GetImage(id) : nullptr;
    };
    Render::Image* motion = find(addresses[0], [](const Render::Image& image) {
        return image.info.pixel_format == vk::Format::eR16G16Sfloat;
    });
    Render::Image* in = find(addresses[1], [&](const Render::Image& image) {
        return is_ldr(image.info.pixel_format);
    });
    Render::Image* depth = find(Dlss::DepthAddr, [](const Render::Image& image) {
        return static_cast<bool>(image.info.props.is_depth);
    });
    if (in && !is_ldr(in->info.pixel_format)) {
        // Not the tonemapped frame: DLSS takes it as LDR (colorBuffersHDR off).
        in = nullptr;
    }
    Dlss::g_hud_layer_addr.store(regs.color_buffers[0].Address(), std::memory_order_relaxed);
    Dlss::g_render_width.store(width, std::memory_order_relaxed);
    Dlss::g_render_height.store(height, std::memory_order_relaxed);
    Dlss::Upscaler* const upscaler =
        Dlss::HudLayerActive() ? Dlss::GetUpscaler(instance) : nullptr;
    const bool storage_out =
        upscaler || static_cast<bool>(out.usage_flags & vk::ImageUsageFlagBits::eStorage);
    // DLAA writes into the game's target, which then has to match the input's format; upscaling
    // writes an image of its own.
    const bool format_ok = upscaler || (in && in->info.pixel_format == out.info.pixel_format);
    if (!in || !motion || !depth || !storage_out || !format_ok) [[unlikely]] {
        ++dlss_stats.missing;
        if (dlss_stats.missing <= 8 || (dlss_stats.missing & 1023) == 0) {
            LOG_WARNING(Render_Vulkan,
                        "DLSS: inputs for {:#x} ({}x{}, {}): colour {:#x} {} ({}), motion vectors "
                        "{:#x} {}, depth {}, output {}; the game's own anti-aliasing runs ({} "
                        "times)",
                        regs.color_buffers[0].Address(), width, height,
                        vk::to_string(out.info.pixel_format), addresses[1],
                        in ? "found" : "missing",
                        in ? vk::to_string(in->info.pixel_format) : std::string{"-"},
                        addresses[0], motion ? "found" : "missing", depth ? "found" : "missing",
                        storage_out ? "fine" : "not storage", dlss_stats.missing);
        }
        return false;
    }
    scheduler.EndRendering();
    runtime.Transit(in, vk::ImageLayout::eShaderReadOnlyOptimal,
                    vk::PipelineStageFlagBits2::eComputeShader, vk::AccessFlagBits2::eShaderRead);
    runtime.Transit(motion, vk::ImageLayout::eShaderReadOnlyOptimal,
                    vk::PipelineStageFlagBits2::eComputeShader, vk::AccessFlagBits2::eShaderRead);
    // FSR 3 reads depth in the shader-read layout (its resource state), DLSS in the depth one.
    const vk::ImageLayout depth_layout = Fsr3::Active() ? vk::ImageLayout::eShaderReadOnlyOptimal
                                                        : vk::ImageLayout::eDepthStencilReadOnlyOptimal;
    runtime.Transit(depth, depth_layout,
                    vk::PipelineStageFlagBits2::eComputeShader, vk::AccessFlagBits2::eShaderRead);
    if (!upscaler) {
        runtime.Transit(&out, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eComputeShader,
                        vk::AccessFlagBits2::eShaderWrite | vk::AccessFlagBits2::eShaderRead);
    }
    runtime.FlushBarriers();
    const auto eval_image = [](Render::Image& image, vk::ImageLayout layout, bool storage,
                               vk::Format view_format) {
        Render::ImageViewInfo view_info{};
        view_info.type = AmdGpu::ImageType::Color2D;
        view_info.format = view_format;
        view_info.is_storage = storage;
        const auto& view = image.FindView(view_info);
        return Dlss::EvalImage{
            .image = image.GetImage(),
            .view = *view.image_view,
            .format = image.info.pixel_format,
            .layout = layout,
            .usage = image.usage_flags,
            .width = image.info.size.width,
            .height = image.info.size.height,
        };
    };
    // The game's two jitter phases are +-0.25 px diagonally (the signs as axylpup measured),
    // plus the offset of ours its scene was drawn with: the Halton position (vk_dlss.h).
    const u64 window_extent = Dlss::g_window_extent.load(std::memory_order_relaxed);
    const auto [jx, jy] = Dlss::ResolveJitter(Dlss::t_phase, width, height,
                                              static_cast<u32>(window_extent >> 32));
    const auto cmdbuf = scheduler.CommandBuffer();
    const auto target = upscaler ? upscaler->SceneTarget(cmdbuf)
                                 : eval_image(out, vk::ImageLayout::eGeneral, true,
                                              out.info.pixel_format);
    const auto motion_eval = eval_image(*motion, vk::ImageLayout::eShaderReadOnlyOptimal, false,
                                        motion->info.pixel_format);
    // A depth-only view: the format is taken as the image's own, with the depth aspect.
    const auto depth_eval = eval_image(*depth, depth_layout,
                                       false, vk::Format::eR32Sfloat);
    const auto color_eval = eval_image(*in, vk::ImageLayout::eShaderReadOnlyOptimal, false,
                                       in->info.pixel_format);
    const u32 span = scheduler.BeginGpuSpan(cmdbuf);
    const bool evaluated =
        Dlss::Evaluate(cmdbuf, color_eval, motion_eval, depth_eval, target, jx, jy, false);
    scheduler.EndGpuSpan(cmdbuf, span, 0);
    // Streamline binds its own compute state: nothing may be taken as still bound.
    scheduler.GetDynamicState().Invalidate();
    if (!evaluated) {
        return false;
    }
    ++dlss_stats.evaluated;
    // Frame generation's inputs, before the HUD goes on: the DLSS output is the frame without
    // it (at the window size when upscaling; DLAA's is the game's size, only taken when the
    // window is that size too).
    {
        const u64 window = Dlss::g_window_extent.load(std::memory_order_relaxed);
        const bool hudless_fits =
            upscaler || (target.width == (window >> 32) && target.height == (window & 0xFFFFFFFF));
        Dlss::TagFrameGenInputs(cmdbuf, depth_eval, motion_eval, hudless_fits ? &target : nullptr);
        if (Fsr3::Active()) {
            Fsr3::TagFrameGenInputs(cmdbuf, depth_eval, motion_eval, jx, jy, scheduler.CurrentTick());
        }
        scheduler.GetDynamicState().Invalidate();
    }
    if (upscaler) {
        // What the game draws onto its frame after the resolve (the HUD, wet ground, rain...)
        // blends onto the DLSS output scaled down into its target; the presenter takes the pixels
        // it changed from there and the rest from the full size output. A layer cleared to zero
        // for the HUD alone left effects that blend with the frame as flat grey ground.
        // INFAMOUS_DLSS_LAYER_FILL=0 clears it as before.
        static const bool fill_layer = [] {
            const char* env = std::getenv("INFAMOUS_DLSS_LAYER_FILL");
            return !(env && env[0] == '0');
        }();
        const vk::Format format = out.info.pixel_format;
        const bool srgb = format == vk::Format::eR8G8B8A8Srgb || format == vk::Format::eB8G8R8A8Srgb;
        if (fill_layer && !srgb) {
            const vk::Extent2D size{width, height};
            runtime.Transit(&out, vk::ImageLayout::eTransferDstOptimal,
                            vk::PipelineStageFlagBits2::eTransfer,
                            vk::AccessFlagBits2::eTransferWrite);
            runtime.FlushBarriers();
            upscaler->FillTarget(cmdbuf, out.GetImage(), size);
            runtime.Transit(&out, vk::ImageLayout::eTransferSrcOptimal,
                            vk::PipelineStageFlagBits2::eTransfer,
                            vk::AccessFlagBits2::eTransferRead);
            runtime.FlushBarriers();
            upscaler->KeepBase(cmdbuf, out.GetImage(), format, size);
            upscaler->SceneWritten(cmdbuf);
        } else {
            upscaler->SceneWritten(cmdbuf);
            // The HUD draws blend onto zero and write coverage into alpha (ApplyHudLayerMask).
            runtime.ClearImage(&out, Render::SubresourceRange{},
                               vk::ClearValue{.color = vk::ClearColorValue{
                                                  std::array{0.0f, 0.0f, 0.0f, 0.0f}}});
        }
        // The HUD at the window size instead of scaled up with the frame (text was blurred in
        // every mode but DLAA). INFAMOUS_HUD_FULL_SIZE=0 draws it at the render size as before.
        static const bool hud_full_size = [] {
            const char* env = std::getenv("INFAMOUS_HUD_FULL_SIZE");
            return !(env && env[0] == '0');
        }();
        const vk::Extent2D output = upscaler->OutputSize();
        hud_armed = false;
        hud_phase = false;
        if (hud_full_size && (output.width != width || output.height != height)) {
            const auto targets =
                upscaler->PrepareHud(cmdbuf, out.info.pixel_format, depth->info.pixel_format);
            hud_color_view = targets.color;
            hud_draw_view = targets.color;
            hud_depth_view = targets.depth;
            hud_size = targets.size;
            hud_has_stencil = targets.has_stencil;
            hud_color_format = out.info.pixel_format;
            hud_depth_format = depth->info.pixel_format;
            hud_scale_x = static_cast<float>(targets.size.width) / static_cast<float>(width);
            hud_scale_y = static_cast<float>(targets.size.height) / static_cast<float>(height);
            hud_upscaler = upscaler;
            hud_armed = true;
            hud_armed_draws = 0;
        }
    }
    out.flags |= Render::ImageFlagBits::GpuModified;
    out.flags &= ~Render::ImageFlagBits::Dirty;
    if ((dlss_stats.calls & 1023) == 1) {
        LOG_INFO(Render_Vulkan,
                 "DLSS: {} frames ({} by DLSS, {} without inputs) at {}x{}{}; jitter phase 1 {} / "
                 "2 {} / T2x off {} / unknown {}; our jitter {} (~{} draws a frame, {} phases "
                 "mispredicted)",
                 dlss_stats.calls, dlss_stats.evaluated, dlss_stats.missing, width, height,
                 upscaler ? ", upscaled" : "", dlss_stats.phases[1], dlss_stats.phases[2],
                 dlss_stats.phases[3], dlss_stats.phases[0],
                 std::array{"off (game's)", "Halton", "Halton, both flipped", "Halton, x flipped",
                            "Halton, y flipped"}[std::min<u32>(
                     Dlss::g_jitter_mode.load(std::memory_order_relaxed), 4)],
                 Dlss::g_jittered_draws.exchange(0, std::memory_order_relaxed) / 1024,
                 Dlss::g_jitter_mispredicted.load(std::memory_order_relaxed));
        LOG_INFO(Render_Vulkan,
                 "DLSS jitter misses a frame: {} on other depth (last {:#x}), {} depth test off, "
                 "{} rect lists, {} depth pitch unlike {} (last {})",
                 Dlss::g_jitter_miss_addr.exchange(0, std::memory_order_relaxed) / 1024,
                 Dlss::g_jitter_miss_last_addr.load(std::memory_order_relaxed),
                 Dlss::g_jitter_miss_test.exchange(0, std::memory_order_relaxed) / 1024,
                 Dlss::g_jitter_miss_rect.exchange(0, std::memory_order_relaxed) / 1024,
                 Dlss::g_jitter_miss_pitch.exchange(0, std::memory_order_relaxed) / 1024, width,
                 Dlss::g_jitter_miss_last_pitch.load(std::memory_order_relaxed));
        LOG_INFO(Render_Vulkan,
                 "DLSS HUD layer a frame: {} passes after the resolve, {} with depth, {} with "
                 "clipping off; preset {}, sharpness {:.2f}, full-size HUD ended at a shadow pass {} / without its marker {}",
                 Dlss::g_hud_passes.exchange(0, std::memory_order_relaxed) / 1024,
                 Dlss::g_hud_passes_depth.exchange(0, std::memory_order_relaxed) / 1024,
                 Dlss::g_hud_passes_noclip.exchange(0, std::memory_order_relaxed) / 1024,
                 Dlss::g_preset.load(std::memory_order_relaxed),
                 Dlss::g_sharpness.load(std::memory_order_relaxed),
                 std::exchange(hud_disarms[0], 0), std::exchange(hud_disarms[1], 0));
    }
    return true;
}

Rasterizer::ShadowCull Rasterizer::CheckShadowDraw(const AmdGpu::Regs& regs,
                                                  const GraphicsPipeline* pipeline,
                                                  bool indirect) {
    const auto& db = regs.depth_buffer;
    // Like PrepareRenderState: a colour buffer counts only if the pixel shader exports to it.
    // The shadow pass leaves one set up that its shaders don't write.
    const u32 mrt_mask = pipeline->GetGraphicsKey().mrt_mask;
    bool has_color = false;
    if (regs.color_control.mode != AmdGpu::ColorControl::OperationMode::Disable) {
        for (u32 cb = 0; cb < AmdGpu::NUM_COLOR_BUFFERS; ++cb) {
            if ((mrt_mask & (1u << cb)) && regs.color_buffers[cb] &&
                regs.color_target_mask.GetMask(cb)) {
                has_color = true;
                break;
            }
        }
    }
    const bool depth_only_square = !has_color && regs.depth_control.depth_enable &&
                                   db.DepthValid() &&
                                   db.z_info.format == AmdGpu::DepthBuffer::ZFormat::Z32Float &&
                                   !db.StencilValid() && db.Pitch() == db.Height();
    if (depth_only_square && db.Pitch() == 1024 && !indirect && ShadowCullLevel() != 0) {
        // A 1024x1024 depth map of the area seen from above, read by a full-screen pass that
        // makes the G-buffer wet (rain occlusion): small casters cover a texel or two of it.
        if (regs.depth_control.depth_func == AmdGpu::CompareFunc::Always ||
            regs.primitive_type != AmdGpu::PrimitiveType::TriangleList ||
            regs.num_indices <= 6) {
            return ShadowCull::Draw;
        }
        const u64 vertices = u64{regs.num_indices} * regs.num_instances.NumInstances();
        return vertices < u64{OcclusionMapCullTriangles} * 3 && AB_TEST_ON("occlusion_cull")
                   ? ShadowCull::SkipIfOpaqueInMap
                   : ShadowCull::Draw;
    }
    const bool atlas_draw = depth_only_square && db.Pitch() >= 2048;
    if (!atlas_draw) {
        return ShadowCull::Draw;
    }
    Common::Perf::Count(Common::Perf::Counter::ShadowAtlasDraws);
    const VAddr address = db.DepthAddress();
    if (!indirect && regs.depth_control.depth_func == AmdGpu::CompareFunc::Always &&
        regs.depth_control.depth_write_enable) {
        // A cascade's tile cleared: the first of the frame, or the next cascade. Counted per
        // frame, as other draws come between the cascades.
        Common::Perf::Count(Common::Perf::Counter::ShadowCascadeClears);
        const u64 frame = Common::Perf::FrameNumber();
        shadow_cascade =
            address == shadow_atlas && frame == shadow_frame ? shadow_cascade + 1 : 0;
        shadow_atlas = address;
        shadow_frame = frame;
        return ShadowCull::Draw;
    }
    // The cascade before the far ones is thinned at half the triangle count: its casters are
    // nearer, and only ~10% of it is small opaque ones.
    // Off unless INFAMOUS_SHADOW_CULL_MIDDLE=1: with it (and 200 triangles far) the user saw
    // slight shadow flicker, nearer casters popping in and out as their LOD crosses the count.
    const bool middle = shadow_cull_middle && shadow_cull_cascade > 0 &&
                        shadow_cascade + 1 == shadow_cull_cascade;
    if (address != shadow_atlas || (shadow_cascade < shadow_cull_cascade && !middle)) {
        return ShadowCull::Draw;
    }
    if (!middle) {
        Common::Perf::Count(Common::Perf::Counter::ShadowFarCascadeDraws);
    }
    if (indirect || ShadowCullLevel() == 0 ||
        regs.primitive_type != AmdGpu::PrimitiveType::TriangleList) {
        return ShadowCull::Draw;
    }
    const u64 vertices = u64{regs.num_indices} * regs.num_instances.NumInstances();
    const u64 triangles = middle ? ShadowCullLevel() / 2 : ShadowCullLevel();
    return vertices < triangles * 3 && AB_TEST_ON("shadow_cull")
               ? ShadowCull::SkipIfOpaque
               : ShadowCull::Draw;
}

std::array<u64, 4> Rasterizer::UnprotectedCopyCounts() const {
    using Common::Perf::Counter;
    return {Common::Perf::ThreadCount(Counter::SmallBuffersRewritten),
            Common::Perf::ThreadCount(Counter::SmallBuffersStreamed),
            Common::Perf::ThreadCount(Counter::InOrderUploadsStreamed),
            Common::Perf::ThreadCount(Counter::RewrittenBuffersCopied)};
}

static bool SameShaderPrograms(const AmdGpu::Regs& regs,
                               const std::array<AmdGpu::ShaderProgram, 6>& programs) {
    for (u32 i = 0; i < programs.size(); ++i) {
        if (std::memcmp(regs.ProgramForStage(i), &programs[i], sizeof(AmdGpu::ShaderProgram)) !=
            0) {
            return false;
        }
    }
    return true;
}

void Rasterizer::CollectStageSharps(const GraphicsPipeline* pipeline,
                                    boost::container::small_vector<u32, 256>& out,
                                    boost::container::small_vector<u32, 128>& buffers_out) const {
    // Everything the shaders bind, worked out from the user data the last GetProgram took:
    // each stage's buffer, image and sampler descriptors, the flattened user data uploaded for
    // stages reading it, and the vertex V#s without address and size (bound anew anyway).
    out.clear();
    buffers_out.clear();
    const auto add = [&](const auto& sharp) {
        const auto* words = reinterpret_cast<const u32*>(&sharp);
        out.insert(out.end(), words, words + sizeof(sharp) / sizeof(u32));
    };
    for (const auto* stage : pipeline->GetStages()) {
        if (!stage) {
            out.push_back(0xFFFFFFFF);
            continue;
        }
        for (const auto& buffer : stage->buffers) {
            if (buffer.buffer_type == Shader::BufferType::Flatbuf) {
                buffers_out.insert(buffers_out.end(), stage->FlatBuf().begin(),
                                   stage->FlatBuf().end());
            } else if (!buffer.IsSpecial()) {
                const auto sharp = buffer.GetSharp(*stage);
                const auto* words = reinterpret_cast<const u32*>(&sharp);
                buffers_out.insert(buffers_out.end(), words, words + sizeof(sharp) / sizeof(u32));
            }
        }
        for (const auto& image : stage->images) {
            add(image.GetSharp(*stage));
        }
        for (const auto& sampler : stage->samplers) {
            add(sampler.GetSharp(*stage));
        }
    }
    const auto& vs = pipeline->GetStage(Shader::SwStage::Vertex);
    for (const auto& attribute : pipeline->GetFetchShader().attributes) {
        auto vsharp = attribute.GetSharp(vs);
        vsharp.base_address = 0;
        vsharp.num_records = 0;
        add(vsharp);
    }
}

namespace {
/// A draw's checkpoint detail: its vertex shader, and its pixel shader in the high half.
u64 DrawCheckpointDetail(const GraphicsPipeline* pipeline) {
    const auto* ps = pipeline->GetStages()[static_cast<u32>(Shader::SwStage::Fragment)];
    return (pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash & 0xffffffff) |
           (ps ? u64{ps->pgm_hash} << 32 : 0);
}

/// Why a draw wasn't made as a repeat; the first ones say why the draw before couldn't be one.
enum RepeatReason : u32 {
    BeforeWrites,
    BeforeHugeBinding,
    BeforeUntracked,
    BeforeFeedback,
    BeforeCopies,
    BeforeNoPass,
    BeforeOff,
    NotIndexedSame,
    StateSerial,
    RenderPass,
    Instances,
    IndexType,
    CpuGeneration,
    MemoryEpoch,
    ImageGeneration,
    MetaClear,
    ShaderRegisters,
    Disabled,
    IndexBarrier,
    VsResources,
    TargetSampled,
    DepthEnables,
    NumRepeatReasons,
};
static_assert(NumRepeatReasons <= 24);
constexpr std::array<std::string_view, NumRepeatReasons> RepeatReasonNames = {
    "draw before wrote memory", "draw before had a huge binding",
    "draw before read memory by address", "draw before had a feedback loop",
    "draw before copied CPU-writable memory", "no render pass", "off",
    "indexed or not", "registers", "render pass", "instances", "index type",
    "CPU-written pages", "game thread fault/DMA", "images added", "meta clear",
    "shader registers", "fast paths off/trace", "buffer barrier or pass ended",
    "other vertex shader descriptors", "texture is a target or images added",
    "depth/stencil enables",
};

/// Whether draws of either pipeline begin the same rendering from the same registers: the
/// attachments BeginRendering makes come from the targets and these key fields only.
bool RenderCompatible(const GraphicsPipelineKey& a, const GraphicsPipelineKey& b) {
    // Write masks are dynamic state. Only a target written by one and not the other may change
    // how it is attached (layouts, access).
    for (size_t cb = 0; cb < a.write_masks.size(); ++cb) {
        if (!a.write_masks[cb] != !b.write_masks[cb]) {
            return false;
        }
    }
    return a.mrt_mask == b.mrt_mask && a.color_samples == b.color_samples &&
           a.num_samples == b.num_samples && a.depth_samples == b.depth_samples &&
           a.z_format == b.z_format && a.stencil_format == b.stencil_format;
}

/// Whether a draw of this pipeline can be the draw before of a repeat (RememberRepeatDraw).
bool RepeatablePipeline(const GraphicsPipeline* pipeline) {
    for (const auto* stage : pipeline->GetStages()) {
        if (!stage) {
            continue;
        }
        if (stage->uses_dma ||
            std::ranges::any_of(stage->buffers, [](const auto& b) { return b.is_written; }) ||
            std::ranges::any_of(stage->images, [](const auto& i) { return i.is_written; })) {
            return false;
        }
    }
    return true;
}
} // Anonymous namespace

void Rasterizer::LogRepeatReasons() {
    const u64 frame = Common::Perf::FrameNumber();
    if (frame < repeat_log_frame + 600) {
        return;
    }
    repeat_log_frame = frame;
    std::string out;
    for (u32 i = 0; i < NumRepeatReasons; ++i) {
        if (repeat_reasons[i] != 0) {
            out += fmt::format("{}{} {}", out.empty() ? "" : ", ", repeat_reasons[i],
                               RepeatReasonNames[i]);
        }
    }
    std::string sh;
    static constexpr std::array<std::string_view, 6> StageNames = {"ps", "vs", "gs",
                                                                   "es", "hs", "ls"};
    for (u32 stage = 0; stage < repeat_sh_diffs.size(); ++stage) {
        for (u32 dword = 0; dword < repeat_sh_diffs[stage].size(); ++dword) {
            if (const u32 count = repeat_sh_diffs[stage][dword]; count != 0) {
                sh += fmt::format("{}{} dword {}: {}", sh.empty() ? "" : ", ", StageNames[stage],
                                  dword, count);
            }
        }
    }
    // Registers whose writes changed the state between draws, by register number (the first of
    // each write), most first.
    std::vector<std::pair<u32, u32>> words(repeat_reg_words.begin(), repeat_reg_words.end());
    std::ranges::sort(words, [](const auto& a, const auto& b) { return a.second > b.second; });
    std::string regs_out;
    for (size_t i = 0; i < std::min<size_t>(words.size(), 16); ++i) {
        regs_out += fmt::format("{}{:#x}: {}", regs_out.empty() ? "" : ", ", words[i].first,
                                words[i].second);
    }
    LOG_INFO(Render_Vulkan, "Repeat draws: not made over 600 frames as: {}; shader registers "
                            "that changed: {}; state registers written: {}",
             out.empty() ? "-" : out, sh.empty() ? "-" : sh, regs_out.empty() ? "-" : regs_out);
    if (repeat_timing) {
        const auto now = std::chrono::steady_clock::now();
        const u64 tsc = __rdtsc();
        if (repeat_timing_tsc != 0) {
            const double secs = std::chrono::duration<double>(now - repeat_timing_time).count();
            const double ticks_per_ms = double(tsc - repeat_timing_tsc) / (secs * 1000.0);
            static constexpr std::array<std::string_view, NumRepeatParts> Names = {
                "lookup", "cull+sharps", "rebind", "vertex+index", "dynamic state", "push",
                "record", "failed tries", "repeat draws", "full draws", "rebind: signatures",
                "rebind: buffers", "rebind: textures", "rebind: all stages", "rebind: checks",
                "index buffer", "offsets+stages", "rebind: prologue", "rebind: changed resources",
                "dispatch: lookup", "dispatch: bind", "dispatch: barriers", "dispatch: push",
                "dispatch: record", "dispatch: reset", "dispatches", "switch: same vs",
                "switch: same ps", "switch: both differ", "switch: other", "buffer: written",
                "buffer: read", "buffer: image invalidate"};
            std::string parts;
            for (u32 i = 0; i < NumRepeatParts; ++i) {
                parts += fmt::format("{}{} {:.3f} ms ({:.0f}, {:.2f} us each)", i ? ", " : "",
                                     Names[i], repeat_ticks[i] / ticks_per_ms / 600.0,
                                     repeat_part_counts[i] / 600.0,
                                     repeat_part_counts[i]
                                         ? repeat_ticks[i] / ticks_per_ms * 1000.0 /
                                               repeat_part_counts[i]
                                         : 0.0);
            }
            LOG_INFO(Render_Vulkan, "Repeat timing per frame: {}", parts);
            LOG_INFO(Render_Vulkan,
                     "Draw spans in one render pass per frame, draws by span length: <8: {:.0f}, "
                     "8-31: {:.0f}, 32-63: {:.0f}, 64-255: {:.0f}, 256+: {:.0f}",
                     draw_spans[0] / 600.0, draw_spans[1] / 600.0, draw_spans[2] / 600.0,
                     draw_spans[3] / 600.0, draw_spans[4] / 600.0);
        }
        repeat_timing_tsc = tsc;
        repeat_timing_time = now;
        repeat_ticks = {};
        repeat_part_counts = {};
        draw_spans = {};
    }
    repeat_reasons = {};
    repeat_sh_diffs = {};
    repeat_reg_words.clear();
}

static std::pair<u32, u32> GetDrawOffsets(const AmdGpu::Regs& regs, const Shader::Info& info,
                                          const Shader::Gcn::FetchShaderData& fetch_shader);
static u64 DrawProfileHash(const GraphicsPipeline* pipeline);

bool Rasterizer::TryRepeatDraw(const AmdGpu::Regs& regs, bool is_indexed, u32 index_offset,
                               std::optional<int>& early_cull,
                               const GraphicsPipeline*& looked_up) {
    auto& last = repeat_draw;
    if (repeat_timing) [[unlikely]] {
        repeat_mark = __rdtsc();
    }
    bool vs_differs = false;
    bool dynamic_differs = false;
    // Registers the pipeline is made from changed (not just stencil references/depth tests).
    bool pipeline_regs_differ = false;
    bool rebind_buffers = false;
    // Another pipeline drawing into the same targets: bound with everything anew.
    const GraphicsPipeline* new_pipeline = nullptr;
    const auto reason = [&]() -> s32 {
        if (last.indexed != is_indexed) return NotIndexedSame;
        if (Serials().nondynamic != last.nondynamic_serial) {
            ++repeat_reg_words[Serials().last_bump_word];
            return StateSerial;
        }
        dynamic_differs = Serials().state != last.state_serial;
        pipeline_regs_differ = Serials().pipeline != last.pipeline_serial;
        // Stencil, depth and depth write enables (bits 0-2) set the depth target's layout.
        if (dynamic_differs &&
            ((std::bit_cast<u32>(regs.depth_control) ^ last.depth_control) & 0x7) != 0) {
            return DepthEnables;
        }
        if (scheduler.OpenRenderPass() != last.pass) return RenderPass;
        if (static_cast<u32>(regs.index_buffer_type.index_type) != last.index_type) {
            return IndexType;
        }
        if (Render::cpu_modified_generation.load(std::memory_order_acquire) !=
            last.cpu_generation) {
            return CpuGeneration;
        }
        if (memory_epoch.load(std::memory_order_acquire) != last.memory_epoch) return MemoryEpoch;
        if (texture_cache.ImageGeneration() != last.image_generation) return ImageGeneration;
        if (texture_cache.MetaClearGeneration() != last.meta_clear_generation) return MetaClear;
        if (!Render::FastPaths::Enabled() || Render::FrameTrace::Active() ||
            !AB_TEST_ON("repeat_draw")) {
            return Disabled;
        }
        vs_differs = !SameShaderPrograms(regs, last.programs);
        if (front_packet && front_graphics != last.pipeline) {
            // Stage A found another pipeline: handled as one, whatever the registers say.
            pipeline_regs_differ = true;
        }
        // The polygon control is in the pipeline key too (polygon mode, provoking vertex); depth
        // tests and stencil references aren't, and need no lookup.
        if (vs_differs || pipeline_regs_differ) {
            // With the same register state and only stage user data different (each object's
            // constants), only those stages are looked up again; they must come out as the
            // pipeline's. Otherwise looked up as the full way would, which also works out the
            // descriptors again.
            u32 user_data_stages = 0;
            bool only_user_data = !pipeline_regs_differ && repeat_lookup_enabled;
            for (u32 i = 0; only_user_data && i < last.programs.size(); ++i) {
                const auto* now = regs.ProgramForStage(i);
                if (std::memcmp(now, &last.programs[i], sizeof(AmdGpu::ShaderProgram)) == 0) {
                    continue;
                }
                only_user_data = std::memcmp(now, &last.programs[i],
                                             offsetof(AmdGpu::ShaderProgram, user_data)) == 0;
                user_data_stages |= 1u << i;
            }
            if (front_packet) {
                // Stage A looked the pipeline up already, the full way.
                looked_up = front_graphics;
            } else if (only_user_data && !repeat_lookup_off &&
                       pipeline_cache.RepeatLookup(last.pipeline, user_data_stages)) {
                looked_up = last.pipeline;
                Common::Perf::Count(Common::Perf::Counter::RepeatStageLookups);
                if (++repeat_lookup_check % 64 == 0) {
                    // Now and then looked up in full too: it must be the same pipeline.
                    looked_up = pipeline_cache.GetGraphicsPipeline();
                    if (looked_up != last.pipeline) {
                        LOG_ERROR(Render_Vulkan,
                                  "A repeat draw's stage lookup differed from the full one; "
                                  "stage lookups are off for the session");
                        repeat_lookup_off = true;
                    }
                }
            } else {
                looked_up = pipeline_cache.GetGraphicsPipeline();
            }
            if (looked_up && looked_up != last.pipeline && repeat_rebind_all &&
                RenderCompatible(looked_up->GetGraphicsKey(), last.pipeline->GetGraphicsKey()) &&
                RepeatablePipeline(looked_up)) {
                new_pipeline = looked_up;
            } else if (looked_up != last.pipeline) {
                for (u32 stage = 0; stage < last.programs.size(); ++stage) {
                    const auto* now = reinterpret_cast<const u32*>(regs.ProgramForStage(stage));
                    const auto* before = reinterpret_cast<const u32*>(&last.programs[stage]);
                    for (u32 dword = 0; dword < repeat_sh_diffs[stage].size(); ++dword) {
                        repeat_sh_diffs[stage][dword] += now[dword] != before[dword];
                    }
                }
                return ShaderRegisters;
            }
        }
        return -1;
    }();
    RepeatTick(RtLookup);
    if (reason >= 0) {
        ++repeat_reasons[reason];
        LogRepeatReasons();
        last.valid = false;
        return false;
    }
    const GraphicsPipeline* pipeline = new_pipeline ? new_pipeline : last.pipeline;
    if (repeat_timing && new_pipeline) [[unlikely]] {
        const auto* vs_old = last.pipeline->GetStages()[static_cast<u32>(Shader::SwStage::Vertex)];
        const auto* vs_new = new_pipeline->GetStages()[static_cast<u32>(Shader::SwStage::Vertex)];
        const auto* ps_old = last.pipeline->GetStages()[static_cast<u32>(Shader::SwStage::Fragment)];
        const auto* ps_new = new_pipeline->GetStages()[static_cast<u32>(Shader::SwStage::Fragment)];
        const RepeatPart kind = last.has_huge_binding ? SwOther
                                : vs_old == vs_new    ? SwSameVs
                                : ps_old == ps_new    ? SwSamePs
                                                      : SwBothDiffer;
        ++repeat_part_counts[kind];
    }
    if (ShadowCullLevel() != 0) {
        const ShadowCull cull = CheckShadowDraw(regs, pipeline, false);
        early_cull = static_cast<int>(cull);
        if (cull == ShadowCull::Skip) {
            Common::Perf::Count(Common::Perf::Counter::ShadowCascadeDrawsKept);
            return true;
        }
        if (cull != ShadowCull::Draw) {
            const auto* fragment =
                pipeline->GetStages()[static_cast<u32>(Shader::SwStage::Fragment)];
            if (!fragment || fragment->images.empty()) {
                Common::Perf::Count(cull == ShadowCull::SkipIfOpaque
                                        ? Common::Perf::Counter::ShadowCastersCulled
                                        : Common::Perf::Counter::OcclusionMapDrawsCulled);
                return true;
            }
        }
    }
    // Other user data or another pipeline: every buffer and texture is bound again (textures
    // mostly from the texture set memo), the render pass, targets and pipeline state kept.
    const bool rebind_all = new_pipeline || (vs_differs && repeat_rebind_all);
    if (vs_differs && !rebind_all) {
        // Other user data (impostors each point at their own vertex V# table): what the shaders
        // bind must have come out the same, but for the vertex buffers.
        s32& score = repeat_scores[last.pipeline];
        if (!last.sharps_valid) {
            // Not collected for this pipeline lately: tried again after enough draws.
            score = std::min(score + 1, 0);
            ++repeat_reasons[VsResources];
            LogRepeatReasons();
            last.valid = false;
            return false;
        }
        boost::container::small_vector<u32, 256> sharps;
        boost::container::small_vector<u32, 128> buffer_sharps;
        CollectStageSharps(last.pipeline, sharps, buffer_sharps);
        const bool same = sharps == last.sharps;
        score = same ? std::min(score + 4, 32) : std::max(score - 8, -64);
        rebind_buffers = same && buffer_sharps != last.buffer_sharps;
        if (rebind_buffers) {
            last.buffer_sharps = buffer_sharps;
        }
        if (!same) {
            ++repeat_reasons[VsResources];
            LogRepeatReasons();
            last.valid = false;
            return false;
        }
    }
    rebind_buffers = !rebind_all && (rebind_buffers || last.has_huge_binding);
    RepeatTick(RtCull);
    if (CheckDue(repeat_draw_check)) {
        repeat_draw_verify = true;
        // Rebound buffers sit elsewhere, so the push constants' offsets may differ.
        repeat_draw_verify_push = !rebind_buffers && !rebind_all;
        repeat_verify_pipeline = pipeline;
        return false;
    }

    const u64 offsets_start = RepeatNow();
    // The base vertex (VGT_INDX_OFFSET) may differ: it doesn't count as state.
    const auto [vertex_offset, instance_offset] = GetDrawOffsets(
        regs, pipeline->GetStage(Shader::SwStage::Vertex), pipeline->GetFetchShader());
    last.vertex_offset = vertex_offset;
    last.instance_offset = instance_offset;
    // With the same pipeline, the stages whose registers changed; a huge binding's window
    // follows the index range, so those draws bind all of them.
    // Only the vertex stage's window of a huge binding follows the draw (BufferWindow), so with
    // one that stage is bound again too and the others are kept as with none.
    u32 changed_hw_stages = ~0u;
    if (rebind_all && !new_pipeline && (!last.has_huge_binding || repeat_huge_partial)) {
        changed_hw_stages = 0;
        for (u32 i = 0; i < last.programs.size(); ++i) {
            if (std::memcmp(regs.ProgramForStage(i), &last.programs[i],
                            sizeof(AmdGpu::ShaderProgram)) != 0) {
                changed_hw_stages |= 1u << i;
            }
        }
        // Stages that read V#s from memory (a table the game rewrites between draws) can bind
        // other buffers with the same registers: their signature decides, as for changed ones.
        // (12:2x log: a kept pixel shader's constant buffer had moved 3584 bytes.)
        for (const auto* stage : pipeline->GetStages()) {
            if (stage && stage->has_flatbuf) {
                changed_hw_stages |= 1u << static_cast<u32>(stage->hw_stage);
            }
        }
        if (last.has_huge_binding) {
            const auto* vertex = pipeline->GetStages()[static_cast<u32>(Shader::SwStage::Vertex)];
            changed_hw_stages = vertex ? changed_hw_stages | 1u << static_cast<u32>(vertex->hw_stage)
                                       : ~0u;
        }
    }
    RepeatSpan(RtOffsets, offsets_start);
    const bool rebound =
        !rebind_all || RebindRepeatAll(pipeline, is_indexed, index_offset, changed_hw_stages);
    if (!rebound) {
        ++repeat_reasons[TargetSampled];
        LogRepeatReasons();
        last.valid = false;
        return false;
    }
    const bool buffers_rebound =
        !rebind_buffers || RebindRepeatBuffers(last.pipeline, is_indexed, index_offset);
    if (!buffers_rebound) {
        ++repeat_reasons[BeforeHugeBinding];
        LogRepeatReasons();
        last.valid = false;
        return false;
    }
    RepeatTick(RtRebind);
    const u32 instances = regs.num_instances.NumInstances();
    if (vs_differs || new_pipeline || instances != last.num_instances) {
        BindVertexBuffers(pipeline);
    }
    if (is_indexed) {
        const u64 index_start = RepeatNow();
        BindIndexBuffer(index_offset);
        RepeatSpan(RtIndex, index_start);
    }
    RepeatTick(RtGeometry);
    if (needs_barrier || scheduler.OpenRenderPass() != last.pass) {
        // A buffer was written by the GPU since, or an upload ended the render pass: the full
        // way flushes and begins it again.
        ++repeat_reasons[IndexBarrier];
        LogRepeatReasons();
        last.valid = false;
        return false;
    }
    if (dynamic_differs || new_pipeline) {
        // Stencil references, cull mode, front face or depth bias changed, or the pipeline's
        // write masks.
        UpdateDynamicState(pipeline, is_indexed);
        last.state_serial = Serials().state;
        last.pipeline_serial = Serials().pipeline;
        last.depth_control = std::bit_cast<u32>(regs.depth_control);
    }
    // Every stage kept as it was (impostors): the descriptors and push constants recorded for the
    // draw before still hold in this render pass.
    RepeatTick(RtDynamic);
    const bool all_kept = rebind_all && !new_pipeline && !repeat_stages_rebound &&
                          std::memcmp(&push_data, &last.push_data, sizeof(push_data)) == 0;
    if (all_kept) {
        last.cpu_generation = Render::cpu_modified_generation.load(std::memory_order_acquire);
        Common::Perf::Count(Common::Perf::Counter::RepeatDescriptorsKept);
        Common::Perf::Count(Common::Perf::Counter::RepeatFullRebinds);
    } else if (rebind_buffers || rebind_all) {
        pipeline->BindResources(set_writes, push_data);
        last.push_data = push_data;
        // Its own uploads can mark pages (hot pages left writable), which isn't a change since.
        last.cpu_generation = Render::cpu_modified_generation.load(std::memory_order_acquire);
        Common::Perf::Count(rebind_all ? Common::Perf::Counter::RepeatFullRebinds
                                       : Common::Perf::Counter::RepeatBufferRebinds);
    }
    RepeatTick(RtPush);
    scheduler.CountWork();
    const auto cmdbuf = scheduler.Cmd();
    if (new_pipeline) {
        scheduler.GetDynamicState().BindGraphicsPipeline(cmdbuf, new_pipeline->Handle());
        Common::Perf::Count(Common::Perf::Counter::RepeatPipelineSwitches);
    }
    if (rebind_all) {
        // The draw before of the next repeat is this one.
        last.pipeline = pipeline;
        for (u32 i = 0; i < last.programs.size(); ++i) {
            std::memcpy(&last.programs[i], regs.ProgramForStage(i),
                        sizeof(AmdGpu::ShaderProgram));
        }
        last.num_instances = instances;
        last.has_huge_binding = draw_has_huge_binding;
        last.sharps_valid = false;
    }
    scheduler.ProfileWorkBegin();
    if (is_indexed) {
        cmdbuf.drawIndexed(regs.num_indices, instances, 0, s32(last.vertex_offset),
                           last.instance_offset);
    } else {
        cmdbuf.draw(regs.num_indices, instances, last.vertex_offset, last.instance_offset);
    }
    scheduler.ProfileWorkEnd(static_cast<u8>(CheckpointKind::Draw), DrawProfileHash(pipeline));
    scheduler.Checkpoint(static_cast<u8>(CheckpointKind::Draw), DrawCheckpointDetail(pipeline),
                         u64{regs.num_indices} << 32 | instances);
    Render::GameMenu::OnDraw(pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash);
    DebugState.IncDrawCall();
    Common::Perf::Count(Common::Perf::Counter::Draws);
    Common::Perf::Count(Common::Perf::Counter::RepeatDraws);
    ResetBindings(false);
    RepeatTick(RtRecord);
    return true;
}

void Rasterizer::RememberRepeatDraw(const GraphicsPipeline* pipeline, bool is_indexed,
                                    bool eligible_bindings) {
    const auto& regs = liverpool->ActiveRegs();
    auto& last = repeat_draw;
    if (std::exchange(repeat_draw_verify, false) && last.valid) {
        // A draw that would have been a repeat, made the full way: it must have come out the same.
        if (pipeline != repeat_verify_pipeline ||
            (repeat_draw_verify_push &&
             std::memcmp(&push_data, &last.push_data, sizeof(push_data)) != 0)) {
            LOG_ERROR(Render_Vulkan,
                      "A repeat draw would have differed from the full one (vs {:#x}); repeat "
                      "draws are off for the session",
                      pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash);
            repeat_draw_off = true;
        }
    }
    if (PassReplace::AnyEnabled()) [[unlikely]] {
        // A replaced pass's draws, made the game's way in the A/B test's phase B, mustn't come
        // back as repeat draws, which go past the replacement.
        const auto* fs = pipeline->GetStages()[static_cast<u32>(Shader::SwStage::Fragment)];
        if (fs && PassReplace::Covers(fs->pgm_hash)) {
            last.valid = false;
            return;
        }
    }
    bool written = false;
    for (const auto* stage : pipeline->GetStages()) {
        if (!stage) {
            continue;
        }
        written |= std::ranges::any_of(stage->buffers, [](const auto& b) { return b.is_written; });
        written |= std::ranges::any_of(stage->images, [](const auto& i) { return i.is_written; });
    }
    // A huge binding is bound by the part of it the draw reads (BufferWindow), so a repeat of
    // it binds its buffers again for its own index range.
    last.has_huge_binding = !eligible_bindings;
    const s32 reason = written                                              ? BeforeWrites
                       : untracked_access                                   ? BeforeUntracked
                       : attachment_feedback_loop                           ? BeforeFeedback
                       : scheduler.OpenRenderPass() == 0                    ? BeforeNoPass
                       : (repeat_draw_off || !repeat_draw_enabled ||
                          (draw_pipe && !front_lookup) || !Render::FastPaths::Enabled())
                           ? BeforeOff
                           : -1;
    last.valid = reason < 0;
    if (!last.valid) {
        ++repeat_reasons[reason];
        LogRepeatReasons();
        return;
    }
    last.indexed = is_indexed;
    last.pipeline = pipeline;
    last.state_serial = Serials().state;
    last.nondynamic_serial = Serials().nondynamic;
    last.pipeline_serial = Serials().pipeline;
    last.depth_control = std::bit_cast<u32>(regs.depth_control);
    last.pass = scheduler.OpenRenderPass();
    last.cpu_generation = Render::cpu_modified_generation.load(std::memory_order_acquire);
    last.memory_epoch = memory_epoch.load(std::memory_order_acquire);
    last.image_generation = texture_cache.ImageGeneration();
    last.meta_clear_generation = texture_cache.MetaClearGeneration();
    last.num_instances = regs.num_instances.NumInstances();
    last.index_type = static_cast<u32>(regs.index_buffer_type.index_type);
    last.vertex_offset = current_draw.vertex_offset;
    last.instance_offset = current_draw.instance_offset;
    for (u32 i = 0; i < last.programs.size(); ++i) {
        std::memcpy(&last.programs[i], regs.ProgramForStage(i), sizeof(AmdGpu::ShaderProgram));
    }
    last.push_data = push_data;
    last.stage_sigs_valid = 0;
    last.targets.clear();
    for (u32 cb = 0; cb < std::bit_width(pipeline->GetGraphicsKey().mrt_mask); ++cb) {
        if (const auto image_id = cb_descs[cb].image_id) {
            last.targets.push_back(image_id);
        }
    }
    if (const auto image_id = db_desc.first) {
        last.targets.push_back(image_id);
    }

    // Binding everything anew needs no comparison of what the shaders bound.
    last.sharps_valid = !repeat_rebind_all && repeat_scores[pipeline] >= 0;
    if (last.sharps_valid) {
        CollectStageSharps(pipeline, last.sharps, last.buffer_sharps);
    }
}

void Rasterizer::StageSignature(const Shader::Info& stage,
                                boost::container::small_vector<u32, 320>& out,
                                boost::container::small_vector<u32, 32>* buffer_ends) const {
    out.clear();
    if (buffer_ends) {
        buffer_ends->clear();
    }
    const auto add = [&](const auto& sharp) {
        const auto* words = reinterpret_cast<const u32*>(&sharp);
        out.insert(out.end(), words, words + sizeof(sharp) / sizeof(u32));
    };
    // Other special buffers are the same handles each time, or made from registers that are
    // the same for a repeat (clip planes).
    for (const auto& buffer : stage.buffers) {
        if (buffer.buffer_type == Shader::BufferType::Flatbuf) {
            out.insert(out.end(), stage.FlatBuf().begin(), stage.FlatBuf().end());
        } else if (!buffer.IsSpecial()) {
            add(buffer.GetSharp(stage));
        }
        if (buffer_ends) {
            buffer_ends->push_back(static_cast<u32>(out.size()));
        }
    }
    for (const auto& image : stage.images) {
        add(image.GetSharp(stage));
    }
    for (const auto& sampler : stage.samplers) {
        add(sampler.GetSharp(stage));
    }
}

void Rasterizer::SnapshotDescriptors(std::vector<DescriptorEntry>& out) {
    out.clear();
    u32 buffer_index = 0;
    for (const auto& write : set_writes) {
        const u32 type = static_cast<u32>(write.descriptorType);
        if (write.descriptorType == vk::DescriptorType::eStorageBuffer) {
            const auto& info = *write.pBufferInfo;
            out.push_back({type, write.dstBinding,
                           reinterpret_cast<u64>(static_cast<VkBuffer>(info.buffer)), info.offset,
                           info.range, push_data.buf_offsets[buffer_index++]});
            continue;
        }
        for (u32 i = 0; i < write.descriptorCount; ++i) {
            const auto& info = write.pImageInfo[i];
            out.push_back({type, write.dstBinding + i,
                           reinterpret_cast<u64>(static_cast<VkImageView>(info.imageView)),
                           reinterpret_cast<u64>(static_cast<VkSampler>(info.sampler)),
                           static_cast<u64>(info.imageLayout), 0});
        }
    }
    // The viewport transform part of the push constants.
    out.push_back({~0u, 0, std::bit_cast<u32>(push_data.xoffset),
                   std::bit_cast<u32>(push_data.yoffset), std::bit_cast<u32>(push_data.xscale),
                   std::bit_cast<u32>(push_data.yscale)});
}

bool Rasterizer::SameDescriptors(const std::vector<DescriptorEntry>& a,
                                 const std::vector<DescriptorEntry>& b) {
    if (a.size() != b.size()) {
        return false;
    }
    const u64 stream =
        reinterpret_cast<u64>(static_cast<VkBuffer>(buffer_cache.GetStreamBuffer().Handle()));
    for (size_t i = 0; i < a.size(); ++i) {
        const auto& x = a[i];
        const auto& y = b[i];
        if (x.type != y.type || x.binding != y.binding) {
            return false;
        }
        if (x.type == static_cast<u32>(vk::DescriptorType::eStorageBuffer) &&
            (x.handle == stream || y.handle == stream)) {
            // A copy made for one draw (the same memory, copied then or now) or bound in place:
            // what is read is the same size of the same memory.
            if (x.range - x.extra != y.range - y.extra) {
                return false;
            }
            continue;
        }
        if (x.handle != y.handle || x.offset != y.offset || x.range != y.range ||
            x.extra != y.extra) {
            return false;
        }
    }
    return true;
}

bool Rasterizer::RebindRepeatAll(const GraphicsPipeline* pipeline, bool is_indexed,
                                 u32 index_offset, u32 changed_hw_stages) {
    const u64 prologue_start = RepeatNow();
    const auto& last = repeat_draw;
    const u64 generation = texture_cache.ImageGeneration();
    const u64 meta_generation = texture_cache.MetaClearGeneration();
    // Marked as PrepareRenderState does, for BindTextures and the texture cache to see them.
    for (const auto image_id : last.targets) {
        texture_cache.GetImage(image_id).binding.is_target = 1u;
        bound_images.emplace_back(image_id);
    }
    current_draw = {true, is_indexed, index_offset, last.vertex_offset, last.instance_offset};
    unprotected_copy_counts = UnprotectedCopyCounts();
    draw_has_huge_binding = false;
    // Stages whose registers are as the draw before's bind the same, so their descriptor writes
    // and push constant offsets are kept and only the others are bound, in place. Their infos
    // are added after the kept ones, which stay where they are; the full way empties them.
    const auto stages = pipeline->GetStages();
    bool partial = changed_hw_stages != ~0u && repeat_partial_rebind && !repeat_partial_off;
    if (partial) {
        size_t buffers = buffer_infos.size();
        size_t images = image_infos.size();
        for (const auto* stage : stages) {
            if (stage && (changed_hw_stages >> static_cast<u32>(stage->hw_stage) & 1)) {
                buffers += stage->buffers.size();
                for (const auto& image : stage->images) {
                    images += image.NumBindings(*stage);
                }
                images += stage->samplers.size();
            }
        }
        partial = buffers <= buffer_infos.capacity() && images <= image_infos.capacity();
    }
    RepeatSpan(RtRbPrologue, prologue_start);
    bool bound = true;
    repeat_stages_rebound = !partial;
    auto& sigs = repeat_draw.stage_sigs;
    u32& sigs_valid = repeat_draw.stage_sigs_valid;
    // Every 64th partial rebind is made in full as well, and must have come out the same.
    const bool verify = partial && CheckDue(repeat_partial_check);
    if (partial) {
        push_data = last.push_data;
        boost::container::small_vector<u32, 320> sig;
        boost::container::small_vector<u32, 32> ends;
        u32 index = 0;
        for (const auto* stage : stages) {
            if (stage && (changed_hw_stages >> static_cast<u32>(stage->hw_stage) & 1)) {
                // Other registers, but maybe the same descriptors: then bound as it was.
                const u64 sig_start = RepeatNow();
                StageSignature(*stage, sig, &ends);
                RepeatSpan(RtRbSignature, sig_start);
                const bool known = (sigs_valid >> index & 1) && sigs[index].size() == sig.size();
                if (known && sig == sigs[index]) {
                    Common::Perf::Count(Common::Perf::Counter::RepeatStagesKept);
                    Common::Perf::Count(Common::Perf::Counter::RepeatStagesSameDescriptors);
                } else if (known && repeat_resource_rebind && AB_TEST_ON("resource_rebind")) {
                    const u64 resource_start = RepeatNow();
                    // Only the buffers and textures made from what changed (an object's own
                    // constants, mostly) are bound again, in their own descriptor writes; the
                    // others are kept as the draw before bound them.
                    const auto& old = sigs[index];
                    u32 write = stage_bind_starts[index].set_write;
                    auto binding = stage_bind_starts[index].binding;
                    u32 begin = 0;
                    for (size_t b = 0; b < stage->buffers.size(); ++b) {
                        const u32 end = ends[b];
                        if (!std::equal(sig.begin() + begin, sig.begin() + end,
                                        old.begin() + begin)) {
                            if (binding.buffer < push_data.buf_offsets.size()) {
                                push_data.buf_offsets[binding.buffer] = 0;
                            }
                            BindBuffer(*stage, stage->buffers[b], write, binding.unified,
                                       binding.buffer, push_data);
                        } else {
                            Common::Perf::Count(Common::Perf::Counter::RepeatBuffersKept);
                        }
                        ++write;
                        ++binding.unified;
                        ++binding.buffer;
                        begin = end;
                    }
                    if (!std::equal(sig.begin() + begin, sig.end(), old.begin() + begin)) {
                        set_write_index = write;
                        BindTextures(*stage, binding);
                    } else if (!stage->images.empty() || !stage->samplers.empty()) {
                        Common::Perf::Count(Common::Perf::Counter::RepeatTextureSetsKept);
                    }
                    repeat_stages_rebound = true;
                    sigs[index] = sig;
                    RepeatSpan(RtRbResource, resource_start);
                } else {
                    set_write_index = stage_bind_starts[index].set_write;
                    auto binding = stage_bind_starts[index].binding;
                    // A binding left null adds no offset: none must be left from the draw
                    // before, which had a buffer there.
                    const size_t end = std::min<size_t>(binding.buffer + stage->buffers.size(),
                                                        push_data.buf_offsets.size());
                    for (size_t b = binding.buffer; b < end; ++b) {
                        push_data.buf_offsets[b] = 0;
                    }
                    const u64 buffers_start = RepeatNow();
                    BindBuffers(*stage, binding, push_data);
                    RepeatSpan(RtRbBuffers, buffers_start);
                    const u64 textures_start = RepeatNow();
                    BindTextures(*stage, binding);
                    RepeatSpan(RtRbTextures, textures_start);
                    repeat_stages_rebound = true;
                    sigs[index] = sig;
                    sigs_valid |= 1u << index;
                }
            } else if (stage) {
                Common::Perf::Count(Common::Perf::Counter::RepeatStagesKept);
            }
            ++index;
        }
        // A stage bound again here that moved an image to another layout (the depth target,
        // sampled through a view the stencil layout doesn't allow) leaves kept stages' writes
        // of that image in the layout before; the barrier it needs sends the draw the full way
        // (the check after the geometry), so those writes are never used. Comparing them with a
        // full bind would only find that and turn partial rebinding off for the session (11-17
        // log: 15 s in, every repeat binding all stages from then on).
        if (verify && !needs_barrier) {
            std::vector<DescriptorEntry> kept;
            SnapshotDescriptors(kept);
            bound = BindResources(pipeline);
            sigs_valid = 0;
            repeat_stages_rebound = true;
            std::vector<DescriptorEntry> full;
            SnapshotDescriptors(full);
            if (bound && !SameDescriptors(kept, full)) {
                std::string diff = fmt::format("{} vs {} entries", kept.size(), full.size());
                for (size_t i = 0; i < std::min(kept.size(), full.size()); ++i) {
                    const auto& x = kept[i];
                    const auto& y = full[i];
                    if (x.type != y.type || x.binding != y.binding || x.handle != y.handle ||
                        x.offset != y.offset || x.range != y.range || x.extra != y.extra) {
                        diff += fmt::format(
                            "; first at {}: type {}/{} binding {}/{} handle {:#x}/{:#x} offset "
                            "{}/{} range {}/{} extra {}/{}",
                            i, x.type, y.type, x.binding, y.binding, x.handle, y.handle,
                            x.offset, y.offset, x.range, y.range, x.extra, y.extra);
                        break;
                    }
                }
                std::string starts;
                for (u32 s = 0; s < stage_bind_starts.size(); ++s) {
                    starts += fmt::format(" {}:{}", s, stage_bind_starts[s].set_write);
                }
                LOG_ERROR(Render_Vulkan,
                          "A repeat draw's partly bound descriptors (vs {:#x}, ps {:#x}, stages "
                          "{:#x} bound again, pipeline switch {}) differed from the ones bound "
                          "in full ({}; starts{}); partial rebinding is off for the session",
                          pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash,
                          pipeline->GetStages()[0] ? pipeline->GetStages()[0]->pgm_hash : 0,
                          changed_hw_stages, pipeline != repeat_draw.pipeline, diff, starts);
                repeat_partial_off = true;
            }
        }
    } else {
        const u64 full_start = RepeatNow();
        bound = BindResources(pipeline);
        RepeatSpan(RtRbFull, full_start);
        sigs_valid = 0;
    }
    const u64 checks_start = RepeatNow();
    current_draw.valid = false;
    if (!bound || texture_cache.ImageGeneration() != generation ||
        texture_cache.MetaClearGeneration() != meta_generation) {
        return false;
    }
    // A target sampled is a feedback loop, which BeginRendering sets up.
    const bool no_loop = std::ranges::none_of(last.targets, [&](Render::ImageId image_id) {
        return texture_cache.GetImage(image_id).binding.is_bound != 0;
    });
    RepeatSpan(RtRbChecks, checks_start);
    return no_loop;
}

bool Rasterizer::RebindRepeatBuffers(const GraphicsPipeline* pipeline, bool is_indexed,
                                     u32 index_offset) {
    // The descriptor writes of the draw before are still there; the buffers' are made again in
    // place, stage by stage from where BindResources put them, after the same lookups.
    const auto& last = repeat_draw;
    current_draw = {true, is_indexed, index_offset, last.vertex_offset, last.instance_offset};
    push_data = MakeUserData(liverpool->ActiveRegs());
    buffer_infos.clear();
    draw_has_huge_binding = false;
    u32 index = 0;
    for (const auto* stage : pipeline->GetStages()) {
        if (stage) {
            set_write_index = stage_bind_starts[index].set_write;
            auto binding = stage_bind_starts[index].binding;
            BindBuffers(*stage, binding, push_data);
        }
        ++index;
    }
    current_draw.valid = false;
    return true;
}

bool Rasterizer::IsSmallReflectionDraw(const AmdGpu::Regs& regs) const {
    const auto& db = regs.depth_buffer;
    // The reflection view has its own quarter-resolution depth buffer (640x360 at 1440p,
    // 480x270 at 1080p); shadow maps are square, half-resolution passes have no depth buffer
    // and are over 704x400 anyway. Its clears (depth test Always) and
    // full-screen triangles are kept.
    // The registers give the padded pitch and height; the extent the game set is the real size.
    const auto& extent = liverpool->ActiveDbExtent();
    const u32 width = extent.Valid() ? extent.width : db.Pitch();
    const u32 height = extent.Valid() ? extent.height : db.Height();
    if (!regs.depth_control.depth_enable || !db.DepthValid() || width == height || width > 704 ||
        height > 400) {
        return false;
    }
    Common::Perf::Count(Common::Perf::Counter::ReflectionViewDraws);
    if (regs.depth_control.depth_func == AmdGpu::CompareFunc::Always ||
        regs.primitive_type != AmdGpu::PrimitiveType::TriangleList || regs.num_indices <= 6) {
        return false;
    }
    const u64 vertices = u64{regs.num_indices} * regs.num_instances.NumInstances();
    return vertices < u64{ReflectionCull()} * 3 && AB_TEST_ON("reflection_cull");
}

void Rasterizer::PrepareRenderState(const GraphicsPipeline* pipeline) {
    // Prefetch render targets to handle overlaps with bound textures (e.g. mipgen)
    const auto& key = pipeline->GetGraphicsKey();
    const auto& regs = liverpool->ActiveRegs();
    if (regs.color_control.degamma_enable) {
        LOG_WARNING(Render_Vulkan, "Color buffers require gamma correction");
    }

    const bool skip_cb_binding =
        regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable;
    for (s32 cb = 0; cb < std::bit_width(key.mrt_mask); ++cb) {
        auto& [image_id, desc] = cb_descs[cb];
        const auto& col_buf = regs.color_buffers[cb];
        const u32 target_mask = regs.color_target_mask.GetMask(cb);
        if (skip_cb_binding || !col_buf || !target_mask || (key.mrt_mask & (1 << cb)) == 0) {
            image_id = {};
            continue;
        }
        const auto& hint = liverpool->ActiveCbExtent(cb);
        const auto key = MakeKey(Render::TextureCache::BindingType::RenderTarget, hint.raw,
                                 std::bit_cast<std::array<u32, sizeof(col_buf) / 4>>(col_buf));
        image_id = bound_images.emplace_back(texture_cache.FindImageCached(
            key, desc, [&](auto& new_desc) { std::construct_at(&new_desc, col_buf, hint); }));
        auto& image = texture_cache.GetImage(image_id);
        image.binding.is_target = 1u;
    }

    if ((regs.depth_control.depth_enable && regs.depth_buffer.DepthValid()) ||
        (regs.depth_control.stencil_enable && regs.depth_buffer.StencilValid())) {
        const auto htile_address = regs.depth_htile_data_base.GetAddress();
        const auto& hint = liverpool->ActiveDbExtent();
        auto& [image_id, desc] = db_desc;
        const auto key = MakeKey(
            Render::TextureCache::BindingType::DepthTarget, hint.raw,
            std::bit_cast<std::array<u32, sizeof(regs.depth_buffer) / 4>>(regs.depth_buffer),
            std::array<u32, 4>{
                std::bit_cast<u32>(regs.depth_view), u32{regs.depth_control.depth_write_enable},
                static_cast<u32>(htile_address), static_cast<u32>(htile_address >> 32)});
        image_id =
            bound_images.emplace_back(texture_cache.FindImageCached(key, desc, [&](auto& new_desc) {
                std::construct_at(&new_desc, regs.depth_buffer, regs.depth_view, regs.depth_control,
                                  htile_address, hint);
            }));
        auto& image = texture_cache.GetImage(image_id);
        image.binding.is_target = 1u;
    } else {
        db_desc.first = {};
    }
}

namespace Trace = Render::FrameTrace;

/// Resources bound for the draw or dispatch being traced, written after its own line.
static thread_local std::string trace_resources;

static std::string TraceImage(const Render::Image& image) {
    const auto& info = image.info;
    return fmt::format("{:#x} {}x{}x{} layers {} mips {} {} {}{}{}", info.guest_address,
                       info.size.width, info.size.height, info.size.depth, info.resources.layers,
                       info.resources.levels, vk::to_string(info.pixel_format),
                       magic_enum::enum_name(info.type), info.props.is_depth ? " depth" : "",
                       info.num_samples > 1 ? fmt::format(" msaa{}", info.num_samples) : "");
}

static u64 StageHash(const Pipeline* pipeline, Shader::SwStage stage) {
    const auto* info = pipeline->GetStages()[static_cast<u32>(stage)];
    return info ? info->pgm_hash : 0;
}

void Rasterizer::TraceSkip(std::string_view kind, std::string_view why, u64 hash) {
    if (!Trace::Active()) {
        return;
    }
    Trace::Line("{}{} skipped: {} {:#x}", kind, Trace::NextItem(), why, hash);
    trace_resources.clear();
}

void Rasterizer::TraceDraw(const GraphicsPipeline* pipeline, std::string_view kind, u32 count) {
    if (!Trace::Active()) {
        return;
    }
    const auto& regs = liverpool->ActiveRegs();
    std::string out = fmt::format(
        "{}{} vs={:#x} gs={:#x} ps={:#x} prim={} count={} inst={} color_mode={}", kind,
        Trace::NextItem(), StageHash(pipeline, Shader::SwStage::Vertex),
        StageHash(pipeline, Shader::SwStage::Geometry),
        StageHash(pipeline, Shader::SwStage::Fragment), magic_enum::enum_name(regs.primitive_type),
        count, regs.num_instances.NumInstances(),
        magic_enum::enum_name(regs.color_control.mode));
    const auto& key = pipeline->GetGraphicsKey();
    {
        const auto& cc = regs.clipper_control;
        out += fmt::format("\n  clip ucp {:#x} disable {} near off {} far off {} space {} | "
                           "depth clip {} clamp {}",
                           u32{cc.user_clip_plane_enable}, u32{cc.clip_disable},
                           u32{cc.zclip_near_disable}, u32{cc.zclip_far_disable},
                           magic_enum::enum_name(cc.clip_space), bool(key.depth_clip_enable),
                           bool(key.depth_clamp_enable));
        for (u32 i = 0; i < AmdGpu::NUM_CLIP_PLANES; ++i) {
            if (cc.user_clip_plane_enable & (1u << i)) {
                const auto& p = regs.clip_user_data[i];
                out += fmt::format(" plane{} ({:.3f} {:.3f} {:.3f} {:.3f})", i,
                                   std::bit_cast<float>(p.data_x), std::bit_cast<float>(p.data_y),
                                   std::bit_cast<float>(p.data_z), std::bit_cast<float>(p.data_w));
            }
        }
    }
    for (u32 cb = 0; cb < std::bit_width(key.mrt_mask); ++cb) {
        const auto& [image_id, desc] = cb_descs[cb];
        if (!image_id) {
            continue;
        }
        const auto& blend = regs.blend_control[cb];
        out += fmt::format(
            "\n  rt{} {} view mip {} layer {} | blend {} color {}*{} {} {} alpha {}*{} {} {} "
            "| write mask {:#x}",
            cb, TraceImage(texture_cache.GetImage(image_id)), desc.view_info.range.base.level,
            desc.view_info.range.base.layer, blend.enable ? "on" : "off",
            magic_enum::enum_name(blend.color_src_factor),
            magic_enum::enum_name(blend.color_func),
            magic_enum::enum_name(blend.color_dst_factor),
            blend.separate_alpha_blend ? "separate" : "",
            magic_enum::enum_name(blend.alpha_src_factor),
            magic_enum::enum_name(blend.alpha_func),
            magic_enum::enum_name(blend.alpha_dst_factor), "",
            regs.color_target_mask.GetMask(cb));
    }
    if (const auto image_id = db_desc.first; image_id) {
        out += fmt::format("\n  depth {} | test {} write {} func {}",
                           TraceImage(texture_cache.GetImage(image_id)),
                           u32{regs.depth_control.depth_enable},
                           u32{regs.depth_control.depth_write_enable},
                           magic_enum::enum_name(regs.depth_control.depth_func));
    }
    Trace::Line("{}{}", out, trace_resources);
    trace_resources.clear();
}

/// What a draw is told apart by in GPU work timing: its fragment shader, which most of the time
/// of a draw goes to, or its vertex shader for a draw without one.
static u64 DrawProfileHash(const GraphicsPipeline* pipeline) {
    const auto* fragment = pipeline->GetStages()[static_cast<u32>(Shader::SwStage::Fragment)];
    return fragment ? fragment->pgm_hash
                    : pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash;
}

static std::pair<u32, u32> GetDrawOffsets(const AmdGpu::Regs& regs, const Shader::Info& info,
                                          const Shader::Gcn::FetchShaderData& fetch_shader) {
    u32 vertex_offset = regs.index_offset;
    u32 instance_offset = 0;
    if (!fetch_shader.Empty()) {
        if (vertex_offset == 0 && fetch_shader.vertex_offset_sgpr != -1) {
            vertex_offset = info.UserData()[fetch_shader.vertex_offset_sgpr];
        }
        if (fetch_shader.instance_offset_sgpr != -1) {
            instance_offset = info.UserData()[fetch_shader.instance_offset_sgpr];
        }
    }
    return {vertex_offset, instance_offset};
}

void Rasterizer::EliminateFastClear() {
    auto& col_buf = liverpool->ActiveRegs().color_buffers[0];
    if (!col_buf || !col_buf.info.fast_clear) {
        return;
    }
    Render::TextureCache::ImageDesc desc(col_buf, liverpool->ActiveCbExtent(0));
    const auto image_id = texture_cache.FindImage(desc);
    const auto& image_view = texture_cache.FindRenderTarget(image_id, desc);
    if (!texture_cache.IsMetaCleared(col_buf.CmaskAddress(), col_buf.view.slice_start)) {
        return;
    }
    for (u32 slice = col_buf.view.slice_start; slice <= col_buf.view.slice_max; ++slice) {
        texture_cache.TouchMeta(col_buf.CmaskAddress(), slice, false);
    }
    auto& image = texture_cache.GetImage(image_id);
    const auto clear_value = LiverpoolToVK::ColorBufferClearValue(col_buf);

    ScopeMarkerBegin(fmt::format("EliminateFastClear:MRT={:#x}:M={:#x}", col_buf.Address(),
                                 col_buf.CmaskAddress()));
    runtime.ClearImage(&image, desc.view_info.range, clear_value);
    ScopeMarkerEnd();
}

namespace {

struct PipePacket {
    u32 kind;
    u32 is_indexed;
    u32 index_offset;
    u32 num_blocks;
    /// Where stage A was in the game's commands, for telling unordered dispatches apart.
    s32 queue;
    /// With the front lookup: whether the pipeline was looked up ahead, and how many stage
    /// records follow the register blocks.
    u16 front;
    u16 num_stages;
    u64 sync_epoch;
    u64 flush_epoch;
    /// The pipeline looked up ahead, or null.
    const Pipeline* pipeline;
    /// Stage A's register state serials at the draw.
    u64 state_serial;
    u64 nondynamic_serial;
    u64 pipeline_serial;
    u32 last_bump_word;
    /// Bytes of the register blocks (PackedBlock each, then its changed words).
    u32 blocks_bytes;
};

/// A written register block in a packet: its words that changed since the last packet (bit i
/// = word i), which follow it in order.
struct PackedBlock {
    u32 block;
    u32 changed;
};

/// Applies a packet's register blocks to a copy of the registers.
inline void ApplyPackedBlocks(const u8* in, u32 num_blocks, u32* reg_words,
                              u64* touched = nullptr, u32* changed_words = nullptr) {
    for (u32 i = 0; i < num_blocks; ++i) {
        PackedBlock header;
        std::memcpy(&header, in, sizeof(header));
        in += sizeof(header);
        if (touched) {
            touched[header.block / 64] |= u64{1} << (header.block % 64);
        }
        if (changed_words) {
            changed_words[header.block] |= header.changed;
        }
        u32* dst = reg_words + header.block * AmdGpu::RegDirty::BlockWords;
        for (u32 bits = header.changed; bits != 0; bits &= bits - 1) {
            std::memcpy(dst + std::countr_zero(bits), in, sizeof(u32));
            in += sizeof(u32);
        }
    }
}

/// Follows the register blocks for each stage of a pipeline looked up ahead, then its user
/// data and flattened user data dwords.
struct FrontStageRecord {
    u32 stage; ///< Index in Pipeline::GetStages()
    u32 num_user_data;
    u32 num_flat;
    u32 reserved;
    VAddr pgm_base;
};

/// Follows a PipePacket of kind Task, then the task's bytes.
struct TaskPacket {
    Rasterizer::OrderedTask task;
    u32 extra;
    u32 size;
};

constexpr u32 BlockBytes = AmdGpu::RegDirty::BlockWords * sizeof(u32);

constexpr u32 AlignUp4(u32 size) {
    return (size + 3) & ~3u;
}

} // Anonymous namespace

bool Rasterizer::IsGpuSideThread() {
    return DrawPipe::OnStageB() ||
           std::this_thread::get_id() == liverpool->GetGpuCommandProcessorThread();
}

void Rasterizer::HandOver(PipeKind kind, bool is_indexed, u32 index_offset,
                          const IndirectDraw* indirect, bool front, const Pipeline* looked_up) {
    auto& dirty = liverpool->pipe_dirty;
    const auto& regs = liverpool->regs;
    const u32 num_blocks = dirty.Count();
    const bool is_draw = kind == PipeKind::Draw || kind == PipeKind::DrawIndirect;
    const u32 extent_bytes = sizeof(pipe_cb_extent) + sizeof(pipe_db_extent);
    const u32 state_bytes = kind == PipeKind::DrawIndirect ? extent_bytes + sizeof(IndirectDraw)
                            : is_draw                      ? extent_bytes
                                                           : sizeof(AmdGpu::ComputeProgram);
    // What this thread's lookup left in each stage's info (its own copy of the per-draw
    // fields), for stage B to bind with.
    const auto stages = looked_up ? looked_up->GetStages() : std::span<const Shader::Info* const>{};
    u32 num_stages = 0;
    u32 stage_bytes = 0;
    for (const auto* stage : stages) {
        if (stage) {
            ++num_stages;
            stage_bytes += sizeof(FrontStageRecord) +
                           static_cast<u32>(stage->UserData().size_bytes()) +
                           static_cast<u32>(stage->FlatBuf().size() * sizeof(u32));
        }
    }
    const u32 blocks_room = num_blocks * (sizeof(PackedBlock) + BlockBytes);
    const u32 size = sizeof(PipePacket) + state_bytes + blocks_room + stage_bytes;
    ++traffic_packets;

    u8* out = draw_pipe->Begin(size);
    u8* state = out + sizeof(PipePacket);
    if (is_draw) {
        std::memcpy(state, liverpool->last_cb_extent.data(), sizeof(pipe_cb_extent));
        std::memcpy(state + sizeof(pipe_cb_extent), &liverpool->last_db_extent,
                    sizeof(pipe_db_extent));
        if (indirect) {
            std::memcpy(state + extent_bytes, indirect, sizeof(IndirectDraw));
        }
    } else {
        std::memcpy(state, &liverpool->GetCsRegs(), sizeof(AmdGpu::ComputeProgram));
    }
    // Each written block's words that differ from what stage B's copy holds; a block written
    // with the same values is left out. Most draws change a few words of ~6 blocks (shader
    // user data, counts), and whole blocks were 3-4 MB a frame to copy, twice.
    u8* blocks_out = state + state_bytes;
    u32 packed_blocks = 0;
    const bool delta = AB_TEST_ON("reg_delta");
    dirty.Take([&](u32 block) {
        const u32* now = regs.reg_array.data() + block * AmdGpu::RegDirty::BlockWords;
        u32* sent = pipe_sent->reg_array.data() + block * AmdGpu::RegDirty::BlockWords;
        u32 changed = 0;
        for (u32 w = 0; w < AmdGpu::RegDirty::BlockWords; ++w) {
            changed |= static_cast<u32>(now[w] != sent[w]) << w;
        }
        if (!delta) {
            changed = ~0u; // INFAMOUS_AB=reg_delta: whole blocks, as before.
        }
        if (changed == 0) {
            return;
        }
        const PackedBlock header{.block = block, .changed = changed};
        std::memcpy(blocks_out, &header, sizeof(header));
        blocks_out += sizeof(header);
        for (u32 bits = changed; bits != 0; bits &= bits - 1) {
            const u32 w = static_cast<u32>(std::countr_zero(bits));
            std::memcpy(blocks_out, now + w, sizeof(u32));
            blocks_out += sizeof(u32);
            sent[w] = now[w];
        }
        ++packed_blocks;
    });
    const u32 blocks_bytes = static_cast<u32>(blocks_out - (state + state_bytes));
    traffic_parts[0] += blocks_bytes;
    traffic_parts[1] += stage_bytes;
    traffic_parts[2] += sizeof(PipePacket) + state_bytes;
    const PipePacket packet{
        .kind = static_cast<u32>(kind),
        .is_indexed = is_indexed,
        .index_offset = index_offset,
        .num_blocks = packed_blocks,
        .queue = liverpool->CurrentQueue(),
        .front = static_cast<u16>(front),
        .num_stages = static_cast<u16>(num_stages),
        .sync_epoch = liverpool->GuestSyncEpoch(),
        .flush_epoch = liverpool->GuestFlushEpoch(),
        .pipeline = looked_up,
        .state_serial = dirty.state_serial,
        .nondynamic_serial = dirty.nondynamic_serial,
        .pipeline_serial = dirty.pipeline_serial,
        .last_bump_word = dirty.last_bump_word,
        .blocks_bytes = blocks_bytes,
    };
    std::memcpy(out, &packet, sizeof(packet));
    u8* record_out = blocks_out;
    for (u32 i = 0; i < stages.size(); ++i) {
        const auto* stage = stages[i];
        if (!stage) {
            continue;
        }
        const auto user_data = stage->UserData();
        const auto& flat = stage->FlatBuf();
        const FrontStageRecord record{
            .stage = i,
            .num_user_data = static_cast<u32>(user_data.size()),
            .num_flat = static_cast<u32>(flat.size()),
            .pgm_base = stage->PgmBase(),
        };
        std::memcpy(record_out, &record, sizeof(record));
        record_out += sizeof(record);
        std::memcpy(record_out, user_data.data(), user_data.size_bytes());
        record_out += user_data.size_bytes();
        std::memcpy(record_out, flat.data(), flat.size() * sizeof(u32));
        record_out += flat.size() * sizeof(u32);
    }
    draw_pipe->Commit(static_cast<u32>(record_out - out));
}

bool Rasterizer::RunInOrder(OrderedTask task, const void* data, u32 size, u32 extra) {
    if (!draw_pipe || DrawPipe::OnStageB() || !ordered_tasks) {
        DrainDrawPipe();
        task(*this, static_cast<const u8*>(data), extra);
        return false;
    }
    // Registers written since the last draw stay marked and go along with the next one.
    const u32 total = sizeof(PipePacket) + sizeof(TaskPacket) + size;
    traffic_parts[3] += total;
    u8* out = draw_pipe->Begin(total);
    const PipePacket packet{.kind = static_cast<u32>(PipeKind::Task)};
    const TaskPacket task_packet{.task = task, .extra = extra, .size = size};
    std::memcpy(out, &packet, sizeof(packet));
    std::memcpy(out + sizeof(packet), &task_packet, sizeof(task_packet));
    std::memcpy(out + sizeof(packet) + sizeof(task_packet), data, size);
    draw_pipe->Commit(total);
    return true;
}

void Rasterizer::PipeIdle(void* context) {
    auto* rasterizer = static_cast<Rasterizer*>(context);
    if (rasterizer->pipe_lock_held) {
        rasterizer->cache_mutex.unlock();
        rasterizer->pipe_lock_held = false;
    }
}

void Rasterizer::RunPipePacket(void* context, const u8* data, u32 size) {
    auto* rasterizer = static_cast<Rasterizer*>(context);
    // Game threads working on the texture cache wait for the draw being made, see cache_mutex.
    // The lock is kept from one packet to the next (taking it for each cost ~2% of this thread)
    // and let go when the pipe runs dry (PipeIdle) or a game thread asks for it. That one then
    // goes first (for at most ~0.2 ms), as unfair locks let this thread take it straight back.
    if (rasterizer->cache_waiters.load(std::memory_order_relaxed) != 0) [[unlikely]] {
        if (rasterizer->pipe_lock_held) {
            rasterizer->cache_mutex.unlock();
            rasterizer->pipe_lock_held = false;
        }
        for (u32 spins = 0;
             rasterizer->cache_waiters.load(std::memory_order_acquire) != 0 && spins < 64; ++spins) {
            std::this_thread::yield();
        }
    }
    if (!rasterizer->pipe_lock_held) {
        rasterizer->cache_mutex.lock();
        rasterizer->pipe_lock_held = true;
    }
    AmdGpu::Liverpool::draw_state = &rasterizer->pipe_state;

    // Packets a run makes itself (in_stretch) count as the run's.
    const bool timed = !rasterizer->in_stretch;
    u64 mark = timed ? __rdtsc() : 0;
    const auto lap = [&](u32 slot) {
        if (timed) {
            const u64 now = __rdtsc();
            rasterizer->b_ticks[slot] += now - mark;
            ++rasterizer->b_counts[slot];
            mark = now;
        }
    };

            auto& total = Core::GameWaits::Detail::g_stage_b_ticks[slot];
            total.store(total.load(std::memory_order_relaxed) + (now - mark),
                        std::memory_order_relaxed);
    PipePacket packet;
    std::memcpy(&packet, data, sizeof(packet));
    const auto kind = static_cast<PipeKind>(packet.kind);
    if (kind == PipeKind::Task) {
        TaskPacket task_packet;
        std::memcpy(&task_packet, data + sizeof(packet), sizeof(task_packet));
        task_packet.task(*rasterizer, data + sizeof(packet) + sizeof(task_packet),
                         task_packet.extra);
        lap(6);
        if (timed) {
            rasterizer->LogStageBTime();
        }
        return;
    }
    const u8* state = data + sizeof(packet);
    u32 state_bytes;
    IndirectDraw indirect{};
    if (kind == PipeKind::Draw || kind == PipeKind::DrawIndirect) {
        std::memcpy(rasterizer->pipe_cb_extent.data(), state, sizeof(rasterizer->pipe_cb_extent));
        std::memcpy(&rasterizer->pipe_db_extent, state + sizeof(rasterizer->pipe_cb_extent),
                    sizeof(rasterizer->pipe_db_extent));
        state_bytes = sizeof(rasterizer->pipe_cb_extent) + sizeof(rasterizer->pipe_db_extent);
        if (kind == PipeKind::DrawIndirect) {
            std::memcpy(&indirect, state + state_bytes, sizeof(indirect));
            state_bytes += sizeof(indirect);
        }
    } else {
        std::memcpy(&rasterizer->pipe_cs_regs, state, sizeof(AmdGpu::ComputeProgram));
        state_bytes = sizeof(AmdGpu::ComputeProgram);
    }
    const u8* words = state + state_bytes;
    auto& regs = *rasterizer->pipe_regs;
    ApplyPackedBlocks(words, packet.num_blocks, regs.reg_array.data(),
                      rasterizer->pipe_regs_touched.data());

    // A pipeline looked up ahead: its stages' info gets the per-draw fields stage A's lookup
    // set, in this thread's copy of them.
    rasterizer->front_packet = packet.front != 0;
    rasterizer->front_graphics = nullptr;
    rasterizer->front_compute = nullptr;
    if (packet.pipeline) {
        const auto stages = packet.pipeline->GetStages();
        const u8* record_in = words + packet.blocks_bytes;
        for (u32 i = 0; i < packet.num_stages; ++i) {
            FrontStageRecord record;
            std::memcpy(&record, record_in, sizeof(record));
            record_in += sizeof(record);
            ASSERT(record.stage < stages.size() && stages[record.stage] &&
                   record.num_user_data <= Shader::ShaderParams::NumShaderUserData);
            auto& info = *const_cast<Shader::Info*>(stages[record.stage]);
            auto& user_data = rasterizer->front_user_data[record.stage];
            std::memcpy(user_data.data(), record_in, record.num_user_data * sizeof(u32));
            record_in += record.num_user_data * sizeof(u32);
            info.UserData() = std::span<const u32>{user_data.data(), record.num_user_data};
            auto& flat = info.FlatBuf();
            flat.resize(record.num_flat);
            std::memcpy(flat.data(), record_in, record.num_flat * sizeof(u32));
            record_in += record.num_flat * sizeof(u32);
            info.PgmBase() = record.pgm_base;
        }
        if (packet.pipeline->IsCompute()) {
            rasterizer->front_compute = static_cast<const ComputePipeline*>(packet.pipeline);
        } else {
            rasterizer->front_graphics = static_cast<const GraphicsPipeline*>(packet.pipeline);
        }
    }

    rasterizer->pipe_queue = packet.queue;
    rasterizer->pipe_sync_epoch = packet.sync_epoch;
    rasterizer->pipe_flush_epoch = packet.flush_epoch;
    rasterizer->pipe_serials = {packet.state_serial, packet.nondynamic_serial,
                                packet.pipeline_serial, packet.last_bump_word};
    if (kind == PipeKind::Draw) {
        lap(0);
        rasterizer->DrawNow(packet.is_indexed != 0, packet.index_offset);
        lap(rasterizer->draw_was_repeat ? 1 : 2);
        if (rasterizer->repeat_timing) [[unlikely]] {
            const u64 pass = rasterizer->scheduler.OpenRenderPass();
            if (pass == 0 || pass != rasterizer->span_pass) {
                rasterizer->EndDrawSpan();
                rasterizer->span_pass = pass;
            }
            rasterizer->span_length += pass != 0;
        }
        if (!rasterizer->draw_workers.empty() && !rasterizer->in_stretch) {
            rasterizer->front_packet = false;
            rasterizer->RunRepeatStretch();
            lap(3); // Runs, and looking for them.
        }
    } else if (kind == PipeKind::DrawIndirect) {
        rasterizer->EndDrawSpan();
        rasterizer->DrawIndirectNow(packet.is_indexed != 0, indirect);
        lap(4);
    } else {
        rasterizer->EndDrawSpan();
        rasterizer->DispatchDirectNow();
        lap(5);
    }
    if (timed) {
        rasterizer->LogStageBTime();
    }
    rasterizer->front_packet = false;
}

namespace {
/// settings.ini skip_vertex_shaders (INFAMOUS_SKIP_VS=<hash>,<hash>): draws with these vertex
/// shaders are left out, to tell whether a GPU hang comes from them.
bool IsSkippedVertexShader(const GraphicsPipeline* pipeline) {
    static const std::vector<u64> hashes = [] {
        std::vector<u64> list;
        const char* env = std::getenv("INFAMOUS_SKIP_VS");
        for (const char* p = env; p && *p;) {
            char* end = nullptr;
            const u64 hash = std::strtoull(p, &end, 16);
            if (end == p) {
                ++p;
                continue;
            }
            list.push_back(hash);
            LOG_WARNING(Render_Vulkan, "Draws with vertex shader {:#x} are left out", hash);
            p = end;
        }
        return list;
    }();
    if (hashes.empty()) [[likely]] {
        return false;
    }
    const u64 vs = pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash;
    if (std::find(hashes.begin(), hashes.end(), vs) == hashes.end()) {
        return false;
    }
    static std::atomic<u32> skipped{};
    if (const u32 n = ++skipped; n <= 4 || std::has_single_bit(n)) {
        LOG_INFO(Render_Vulkan, "Left out draw {} with vertex shader {:#x}", n, vs);
    }
    return true;
}
} // Anonymous namespace

void Rasterizer::Draw(bool is_indexed, u32 index_offset) {
    if (draw_pipe && !DrawPipe::OnStageB()) {
        if (front_lookup) {
            // This thread's copy of the programs' per-draw fields from here on.
            Shader::t_draw_fields = 1;
            const auto& regs = liverpool->regs;
            const GraphicsPipeline* pipeline = nullptr;
            if (DrawsWithPipeline(regs) && regs.num_indices != 0) {
                pipeline = pipeline_cache.GetGraphicsPipeline();
                if (!pipeline) {
                    // Its shaders are being translated: skipped, as stage B would. The
                    // registers stay marked and go along with the next packet.
                    ++front_skipped;
                    return;
                }
                FindBufferBoundsAhead(pipeline);
            }
            HandOver(PipeKind::Draw, is_indexed, index_offset, nullptr, true, pipeline);
            return;
        }
        HandOver(PipeKind::Draw, is_indexed, index_offset);
        return;
    }
    DrawNow(is_indexed, index_offset);
}

void Rasterizer::FindBufferBoundsAhead(const GraphicsPipeline* pipeline) {
    const auto* vs = pipeline->GetStages()[static_cast<u32>(Shader::SwStage::Vertex)];
    if (!vs || !buffer_windows_enabled || front_bounds_found.contains(vs->pgm_hash)) {
        return;
    }
    front_bounds_found.insert(vs->pgm_hash);
    pipeline_cache.GetBufferBounds(*vs);
}

void Rasterizer::UpdateHudRedirect(const GraphicsPipeline* pipeline) {
    const bool was = hud_redirect;
    hud_redirect = false;
    if (hud_armed) {
        const auto& regs = liverpool->ActiveRegs();
        const auto& key = pipeline->GetGraphicsKey();
        const bool depth_valid = regs.depth_buffer.DepthValid();
        const bool scene_depth = depth_valid && regs.depth_buffer.DepthAddress() == Dlss::DepthAddr;
        // The scene depth at the render size: the minimap's 3D icons draw on a 768x768 view of the
        // same memory, with a depth reset of their own that was taken for the HUD's (11-09 trace:
        // the phase began there, ended at the next minimap draw, and the real HUD came later at
        // the render size: blurred text, and the armed state ran on).
        const u32 render_w = Dlss::g_render_width.load(std::memory_order_relaxed);
        const u32 depth_pitch = regs.depth_buffer.Pitch();
        const bool scene_full = scene_depth && depth_pitch >= render_w && depth_pitch < render_w + 64;
        // The game resets its depth before the HUD: a depth-only draw that always passes.
        const bool marker = key.mrt_mask == 0 && scene_full && regs.depth_control.depth_enable &&
                            regs.depth_control.depth_write_enable &&
                            regs.depth_control.depth_func == AmdGpu::CompareFunc::Always;
        const bool to_hud =
            key.mrt_mask == 1 &&
            regs.color_buffers[0].Address() ==
                Dlss::g_hud_layer_addr.load(std::memory_order_relaxed);
        // The pause menu was still drawn at the render size (11-08: the menu probe copied
        // 1706x958 in quality): with the game's clock stopped the phase also starts at the first
        // draw into the layer, and passes into other targets off the scene depth (the pause
        // screen's own) don't end it. Logged ('HUD in pause') to tell which of those it was.
        const bool paused = Render::GameMenu::game_paused.load(std::memory_order_relaxed);
        static std::atomic<u32> pause_lines{0};
        // Armed, the draw workers and the render memo are off. The phase ended only at a colour
        // draw, so the next frame's shadow maps (~3k depth-only draws) ran armed: no worker runs
        // at all in upscaling modes (11-08/09 logs), the draw thread the limit, DLAA as fast as
        // Quality. A depth-only draw on another depth target ends it, and so does a long wait
        // for the marker.
        ++hud_armed_draws;
        const bool other_depth_only = key.mrt_mask == 0 && depth_valid && !scene_depth;
        if (other_depth_only || (!hud_phase && !paused && hud_armed_draws > 2000)) {
            ++hud_disarms[other_depth_only ? 0 : 1];
            hud_armed = false;
            hud_phase = false;
            t_hud_push_scale_x = 1.0f;
            t_hud_push_scale_y = 1.0f;
            if (was) {
                dynamic_state_memo_valid = false;
            }
            return;
        }
        if (!hud_phase && (marker || (paused && to_hud))) {
            hud_phase = true;
            hud_phase_draws = 0;
            if (!marker && pause_lines.load() < 8) {
                ++pause_lines;
                LOG_INFO(Render_Vulkan, "HUD in pause: began at a draw into the layer, no depth "
                                        "reset before it (depth {} scene {})",
                         depth_valid, scene_depth);
            }
        }
        if (hud_phase) {
            bool formats_match = true;
            hud_draw_view = hud_color_view;
            if (to_hud) {
                const auto& cb = key.color_buffers[0];
                const auto format = instance.GetSupportedFormat(
                    LiverpoolToVK::SurfaceFormat(cb.data_format, cb.num_format),
                    vk::FormatFeatureFlagBits2::eColorAttachment);
                formats_match = format == hud_color_format && key.color_samples[0] <= 1;
                if (!formats_match && key.color_samples[0] <= 1) {
                    // The layer drawn in another format of its texel size (the map and some menu
                    // text were left at the render size, blurred under DLSS: 11-13).
                    const vk::ImageView other =
                        static_cast<Dlss::Upscaler*>(hud_upscaler)->HudColorView(format);
                    if (other) {
                        hud_draw_view = other;
                        formats_match = true;
                    }
                }
            }
            if (marker || (to_hud && formats_match && (scene_full || !depth_valid))) {
                hud_redirect = true;
                ++hud_phase_draws;
            } else if (key.mrt_mask != 0 && !to_hud) {
                if (paused && !scene_depth) {
                    if (pause_lines.load() < 24) {
                        ++pause_lines;
                        LOG_INFO(Render_Vulkan,
                                 "HUD in pause: a pass into {:#x} (depth {}) after {} HUD draws, "
                                 "going on",
                                 regs.color_buffers[0].Address(), depth_valid, hud_phase_draws);
                    }
                } else {
                    // Past the HUD: the copy to the display buffer and the next frame.
                    if (paused && pause_lines.load() < 24) {
                        ++pause_lines;
                        LOG_INFO(Render_Vulkan,
                                 "HUD in pause: ended at a pass into {:#x} on the scene depth "
                                 "after {} HUD draws",
                                 regs.color_buffers[0].Address(), hud_phase_draws);
                    }
                    hud_armed = false;
                    hud_phase = false;
                }
            } else if (to_hud) {
                // Says what kept it (paused or not): the format, or a depth target that isn't
                // the scene's at the render size.
                static std::atomic<u32> kept_lines{0};
                if (kept_lines.load() < 32) {
                    ++kept_lines;
                    const auto& cb = key.color_buffers[0];
                    LOG_INFO(Render_Vulkan,
                             "HUD: a draw into the layer kept at render size{} (format {} vs "
                             "{}, {} samples; depth {} scene {} pitch {} render width {})",
                             paused ? " in pause" : "",
                             vk::to_string(instance.GetSupportedFormat(
                                 LiverpoolToVK::SurfaceFormat(cb.data_format, cb.num_format),
                                 vk::FormatFeatureFlagBits2::eColorAttachment)),
                             vk::to_string(hud_color_format), key.color_samples[0], depth_valid,
                             scene_depth, depth_pitch, render_w);
                }
            }
        }
    }
    t_hud_push_scale_x = hud_redirect ? hud_scale_x : 1.0f;
    t_hud_push_scale_y = hud_redirect ? hud_scale_y : 1.0f;
    if (hud_redirect != was) {
        // Viewports and scissors are worked out again for the other size.
        dynamic_state_memo_valid = false;
    }
}

void Rasterizer::DrawNow(bool is_indexed, u32 index_offset) {
    draw_was_repeat = false;
    RENDERER_TRACE;

    scheduler.ResumeRecordingThread();
    scheduler.PopPendingOperations();

    if (!FilterDraw()) {
        TraceSkip("D", fmt::format("color mode {} prim {}",
                                   magic_enum::enum_name(liverpool->ActiveRegs().color_control.mode),
                                   magic_enum::enum_name(liverpool->ActiveRegs().primitive_type)));
        return;
    }

    const auto& regs = liverpool->ActiveRegs();
    // A draw of no vertices runs no shader, so it needn't be bound or recorded at all.
    if (regs.num_indices == 0) {
        Common::Perf::Count(Common::Perf::Counter::EmptyDrawsSkipped);
        TraceSkip("D", "no vertices");
        return;
    }
    if (ReflectionCull() != 0 && IsSmallReflectionDraw(regs)) {
        Common::Perf::Count(Common::Perf::Counter::ReflectionDrawsCulled);
        TraceSkip("D", "small object in the reflection view");
        return;
    }
    std::optional<int> early_cull;
    const GraphicsPipeline* looked_up = nullptr;
    const u64 draw_start = repeat_timing ? __rdtsc() : 0;
    // While the full-size HUD is armed every draw goes the full way, so UpdateHudRedirect sees it:
    // repeat draws skipped it, the shadow pass that ends the armed state went unseen, and in
    // Quality the workers stayed off for most of the frame (11-09: 'HUD armed' 2.5M draws in 10 s,
    // DLAA faster than Quality).
    if (repeat_draw.valid && !HudBlocksFastPaths() &&
        TryRepeatDraw(regs, is_indexed, index_offset, early_cull, looked_up)) {
        draw_was_repeat = true;
        if (repeat_timing) [[unlikely]] {
            repeat_ticks[RtRepeatDraw] += __rdtsc() - draw_start;
            ++repeat_part_counts[RtRepeatDraw];
        }
        return;
    }
    if (repeat_timing && repeat_draw.valid) [[unlikely]] {
        repeat_ticks[RtTryFailed] += __rdtsc() - draw_start;
        ++repeat_part_counts[RtTryFailed];
    }
    // Times the full way to its end, whichever return it takes.
    struct FullTimer {
        Rasterizer* r;
        u64 start;
        ~FullTimer() {
            if (r->repeat_timing) [[unlikely]] {
                r->repeat_ticks[RtFullDraw] += __rdtsc() - start;
                ++r->repeat_part_counts[RtFullDraw];
            }
        }
    } full_timer{this, draw_start};
    const GraphicsPipeline* pipeline = looked_up      ? looked_up
                                       : front_packet ? front_graphics
                                                      : pipeline_cache.GetGraphicsPipeline();
    if (!pipeline) {
        TraceSkip("D", "no pipeline (shader translating or not drawable)");
        return;
    }
    UpdateHudRedirect(pipeline);
    if (IsSkippedVertexShader(pipeline)) [[unlikely]] {
        repeat_draw.valid = false;
        TraceSkip("D", "vertex shader in skip_vertex_shaders");
        return;
    }
    if (PassReplace::AnyEnabled() &&
        RunHostPass(pipeline, regs, &liverpool->ActiveCbExtent(0), liverpool->ActiveDbExtent()))
        [[unlikely]] {
        repeat_draw.valid = false;
        return;
    }
    if (Dlss::Enabled()) [[unlikely]] {
        // The resolve's shader at an address FilterDraw didn't know (another copy of it, or
        // looked up where GetProgram didn't run): taken from here on.
        const auto* ps = pipeline->GetStages()[static_cast<u32>(Shader::SwStage::Fragment)];
        const VAddr ps_address = regs.ps_program.Address<VAddr>();
        if (ps && ps->pgm_hash == Dlss::ResolvePsHash &&
            Dlss::g_resolve_ps.load(std::memory_order_relaxed) != ps_address) {
            if (++dlss_stats.relocated <= 8) {
                LOG_INFO(Render_Vulkan, "DLSS: the resolve shader now at {:#x} (was {:#x})",
                         ps_address, Dlss::g_resolve_ps.load(std::memory_order_relaxed));
            }
            Dlss::g_resolve_info.store(ps, std::memory_order_relaxed);
            Dlss::g_resolve_ps.store(ps_address, std::memory_order_release);
            if (Dlss::IsResolve(ps_address) && DlssResolve()) {
                return;
            }
        }
    }
    if (ShadowCullLevel() != 0) {
        const ShadowCull cull = early_cull ? static_cast<ShadowCull>(*early_cull)
                                           : CheckShadowDraw(regs, pipeline, false);
        if (cull == ShadowCull::Skip) {
            Common::Perf::Count(Common::Perf::Counter::ShadowCascadeDrawsKept);
            TraceSkip("D", "far shadow cascade kept from the last pass",
                      StageHash(pipeline, Shader::SwStage::Vertex));
            return;
        }
        // Alpha-tested casters (foliage, fences) sample their texture and are kept.
        const auto* fragment = pipeline->GetStages()[static_cast<u32>(Shader::SwStage::Fragment)];
        const bool opaque = !fragment || fragment->images.empty();
        if (cull == ShadowCull::SkipIfOpaque && opaque) {
            Common::Perf::Count(Common::Perf::Counter::ShadowCastersCulled);
            TraceSkip("D", "small far shadow caster",
                      StageHash(pipeline, Shader::SwStage::Vertex));
            return;
        }
        if (cull == ShadowCull::SkipIfOpaqueInMap && opaque) {
            Common::Perf::Count(Common::Perf::Counter::OcclusionMapDrawsCulled);
            TraceSkip("D", "small object in the rain occlusion map",
                      StageHash(pipeline, Shader::SwStage::Vertex));
            return;
        }
    }

    PrepareRenderState(pipeline);
    {
        const auto [vertex_offset, instance_offset] =
            GetDrawOffsets(regs, pipeline->GetStage(Shader::SwStage::Vertex),
                           pipeline->GetFetchShader());
        current_draw = {true, is_indexed, index_offset, vertex_offset, instance_offset};
    }
    unprotected_copy_counts = UnprotectedCopyCounts();
    draw_has_huge_binding = false;
    const bool bound = BindResources(pipeline);
    current_draw.valid = false;
    if (!bound) {
        repeat_draw.valid = false;
        TraceSkip("D", "resources", StageHash(pipeline, Shader::SwStage::Fragment));
        return;
    }
    const auto state = BeginRendering(pipeline);
    TraceDraw(pipeline, is_indexed ? "D(indexed)" : "D", regs.num_indices);
    // Before anything of the draw itself is recorded, which has to go with it.
    scheduler.SubmitIfWorkPiledUp(state);
    scheduler.CountWork();

    BindVertexBuffers(pipeline);
    if (is_indexed) {
        BindIndexBuffer(index_offset);
    }

    if (needs_barrier) {
        if (last_work_compute) {
            Common::Perf::Count(Common::Perf::Counter::SwitchBarriers);
        }
        runtime.FlushBarriers();
    }

    pipeline->BindResources(set_writes, push_data);
    UpdateDynamicState(pipeline, is_indexed);
    scheduler.BeginRendering(state);
    RememberRenderState(pipeline, state);

    const auto& vs_info = pipeline->GetStage(Shader::SwStage::Vertex);
    // Worked out before binding, from the same registers.
    const u32 vertex_offset = current_draw.vertex_offset;
    const u32 instance_offset = current_draw.instance_offset;

    const auto cmdbuf = scheduler.Cmd();
    scheduler.GetDynamicState().BindGraphicsPipeline(cmdbuf, pipeline->Handle());

    scheduler.ProfileWorkBegin();
    if (is_indexed) {
        cmdbuf.drawIndexed(regs.num_indices, regs.num_instances.NumInstances(), 0,
                           s32(vertex_offset), instance_offset);
    } else {
        cmdbuf.draw(regs.num_indices, regs.num_instances.NumInstances(), vertex_offset,
                    instance_offset);
    }
    scheduler.ProfileWorkEnd(static_cast<u8>(CheckpointKind::Draw), DrawProfileHash(pipeline));
    scheduler.Checkpoint(static_cast<u8>(CheckpointKind::Draw), DrawCheckpointDetail(pipeline),
                         u64{regs.num_indices} << 32 | regs.num_instances.NumInstances());
    Render::GameMenu::OnDraw(vs_info.pgm_hash);
    DebugState.IncDrawCall();
    Common::Perf::Count(Common::Perf::Counter::Draws);
    if (std::exchange(last_work_compute, false)) {
        Common::Perf::Count(Common::Perf::Counter::WorkSwitches);
    }

    RememberRepeatDraw(pipeline, is_indexed, !draw_has_huge_binding);
    ResetBindings(false);
}

void Rasterizer::DrawIndirect(bool is_indexed, VAddr arg_address, u32 offset, u32 stride,
                              u32 max_count, VAddr count_address, u16 vertex_sgpr_offset,
                              u16 instance_sgpr_offset) {
    const IndirectDraw indirect{
        .arg_address = arg_address,
        .count_address = count_address,
        .offset = offset,
        .stride = stride,
        .max_count = max_count,
        .vertex_sgpr_offset = vertex_sgpr_offset,
        .instance_sgpr_offset = instance_sgpr_offset,
    };
    // The arguments are read by the GPU, so the draw can be made later like a direct one.
    if (draw_pipe && !DrawPipe::OnStageB()) {
        if (front_lookup) {
            Shader::t_draw_fields = 1;
            const GraphicsPipeline* pipeline = nullptr;
            if (DrawsWithPipeline(liverpool->regs)) {
                pipeline = pipeline_cache.GetGraphicsPipeline({
                    .vertex_sgpr_offset = vertex_sgpr_offset,
                    .instance_sgpr_offset = instance_sgpr_offset,
                });
                if (!pipeline) {
                    ++front_skipped;
                    return;
                }
            }
            HandOver(PipeKind::DrawIndirect, is_indexed, 0, &indirect, true, pipeline);
            return;
        }
        HandOver(PipeKind::DrawIndirect, is_indexed, 0, &indirect);
        return;
    }
    DrawIndirectNow(is_indexed, indirect);
}

void Rasterizer::DrawIndirectNow(bool is_indexed, const IndirectDraw& indirect) {
    RENDERER_TRACE;

    const auto [arg_address, count_address, offset, stride, max_count, vertex_sgpr_offset,
                instance_sgpr_offset] = indirect;

    // It binds its own pipeline, descriptors and push constants within the same render pass,
    // which a repeat of the direct draw before would otherwise draw with.
    repeat_draw.valid = false;
    scheduler.ResumeRecordingThread();
    scheduler.PopPendingOperations();

    if (!FilterDraw()) {
        TraceSkip("DI", fmt::format("color mode {}",
                                    magic_enum::enum_name(liverpool->ActiveRegs().color_control.mode)));
        return;
    }

    const DrawIndirectParams params = {
        .vertex_sgpr_offset = vertex_sgpr_offset,
        .instance_sgpr_offset = instance_sgpr_offset,
    };
    const GraphicsPipeline* pipeline =
        front_packet ? front_graphics : pipeline_cache.GetGraphicsPipeline(params);
    if (!pipeline) {
        TraceSkip("DI", "no pipeline (shader translating or not drawable)");
        return;
    }
    UpdateHudRedirect(pipeline);
    if (IsSkippedVertexShader(pipeline)) [[unlikely]] {
        TraceSkip("DI", "vertex shader in skip_vertex_shaders");
        return;
    }

    PrepareRenderState(pipeline);
    if (!BindResources(pipeline)) {
        TraceSkip("DI", "resources", StageHash(pipeline, Shader::SwStage::Fragment));
        return;
    }
    const auto state = BeginRendering(pipeline);
    TraceDraw(pipeline, is_indexed ? "DI(indexed)" : "DI", max_count);
    // Before anything of the draw itself is recorded, which has to go with it.
    scheduler.SubmitIfWorkPiledUp(state);
    scheduler.CountWork();

    BindVertexBuffers(pipeline);
    if (is_indexed) {
        BindIndexBuffer();
    }

    const auto [buffer, base] =
        buffer_cache.ObtainBuffer(arg_address + offset, stride * max_count, false);
    needs_barrier |= runtime.IsBufferAccessed(buffer, base, stride * max_count);
    runtime.NoteBufferRead(buffer, base, stride * max_count);

    const Render::Buffer* count_buffer;
    u64 count_offset;
    if (count_address != 0) {
        std::tie(count_buffer, count_offset) = buffer_cache.ObtainBuffer(count_address, 4, false);
        needs_barrier |= runtime.IsBufferAccessed(count_buffer, count_offset, 4);
        runtime.NoteBufferRead(count_buffer, count_offset, 4);
    }

    if (needs_barrier) {
        if (last_work_compute) {
            Common::Perf::Count(Common::Perf::Counter::SwitchBarriers);
        }
        runtime.FlushBarriers();
    }

    pipeline->BindResources(set_writes, push_data);
    UpdateDynamicState(pipeline, is_indexed);
    // Diagnostic (INFAMOUS_DIAG_DISCARD_VS=<vs hash>): that vertex shader's indirect draws run
    // with rasterization off, to time their vertex work alone with INFAMOUS_GPU_PROFILE.
    static const u64 diag_discard_vs = [] {
        const char* env = std::getenv("INFAMOUS_DIAG_DISCARD_VS");
        return env ? std::strtoull(env, nullptr, 16) : 0ull;
    }();
    if (diag_discard_vs != 0 &&
        pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash == diag_discard_vs) {
        scheduler.GetDynamicState().SetRasterizerDiscardEnabled(true);
    }
    scheduler.BeginRendering(state);
    RememberRenderState(pipeline, state);

    const auto cmdbuf = scheduler.Cmd();
    scheduler.GetDynamicState().BindGraphicsPipeline(cmdbuf, pipeline->Handle());

    scheduler.ProfileWorkBegin();
    if (is_indexed) {
        ASSERT(sizeof(VkDrawIndexedIndirectCommand) == stride);

        if (count_address != 0) {
            cmdbuf.drawIndexedIndirectCount(buffer->Handle(), base, count_buffer->Handle(),
                                            count_offset, max_count, stride);
        } else {
            cmdbuf.drawIndexedIndirect(buffer->Handle(), base, max_count, stride);
        }
        scheduler.Checkpoint(static_cast<u8>(CheckpointKind::DrawIndirect),
                             pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash);
        DebugState.IncDrawCall();
        Common::Perf::Count(Common::Perf::Counter::Draws);
    } else {
        ASSERT(sizeof(VkDrawIndirectCommand) == stride);

        if (count_address != 0) {
            cmdbuf.drawIndirectCount(buffer->Handle(), base, count_buffer->Handle(), count_offset,
                                     max_count, stride);
        } else {
            cmdbuf.drawIndirect(buffer->Handle(), base, max_count, stride);
        }
        scheduler.Checkpoint(static_cast<u8>(CheckpointKind::DrawIndirect),
                             pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash);
        DebugState.IncDrawCall();
        Common::Perf::Count(Common::Perf::Counter::Draws);
    }
    scheduler.ProfileWorkEnd(static_cast<u8>(CheckpointKind::DrawIndirect),
                             DrawProfileHash(pipeline));
    if (std::exchange(last_work_compute, false)) {
        Common::Perf::Count(Common::Perf::Counter::WorkSwitches);
    }

    ResetBindings(false);
}

void Rasterizer::PrefetchCompute(const AmdGpu::ComputeProgram& cs) {
    // With the draw pipe the pipeline cache belongs to the draw recording thread.
    if (draw_pipe || !pipeline_cache.WantsComputePrefetch()) {
        return;
    }
    // The registers may not be all set for the dispatch yet, so nothing is assumed: the shader
    // and its binary info must be where the usual header says, in mapped memory.
    const VAddr address = cs.Address<VAddr>();
    if (address == 0 || !memory->IsValidGpuMapping(address, 2 * sizeof(u32))) {
        return;
    }
    const auto* code = cs.Address<const u32*>();
    constexpr u32 TokenMovVccHi = 0xBEEB03FF;
    if (code[0] != TokenMovVccHi) {
        return;
    }
    const auto* bininfo = reinterpret_cast<const AmdGpu::BinaryInfo*>(code + (code[1] + 1) * 2);
    if (!memory->IsValidGpuMapping(reinterpret_cast<VAddr>(bininfo), sizeof(AmdGpu::BinaryInfo)) ||
        !bininfo->Valid() || bininfo->length == 0 ||
        !memory->IsValidGpuMapping(address, bininfo->length)) {
        return;
    }
    const Shader::ShaderParams params = {
        .user_data = cs.user_data,
        .code = std::span{code, bininfo->length / sizeof(u32)},
        .hash = bininfo->shader_hash,
    };
    pipeline_cache.PrefetchCompute(cs, params);
}

void Rasterizer::DispatchDirect() {
    if (draw_pipe && !DrawPipe::OnStageB()) {
        if (front_lookup) {
            Shader::t_draw_fields = 1;
            const ComputePipeline* pipeline = pipeline_cache.GetComputePipeline();
            if (!pipeline) {
                ++front_skipped;
                return;
            }
            HandOver(PipeKind::Dispatch, false, 0, nullptr, true, pipeline);
            return;
        }
        HandOver(PipeKind::Dispatch, false, 0);
        return;
    }
    DispatchDirectNow();
}

void Rasterizer::DispatchDirectNow() {
    RENDERER_TRACE;
    // Its binding overwrites the descriptor writes and push constants repeats bind from.
    repeat_draw.valid = false;
    const u64 dispatch_start = RepeatNow();
    repeat_mark = dispatch_start;
    dispatch_mark = __rdtsc();

    scheduler.ResumeRecordingThread();
    scheduler.PopPendingOperations();

    const auto& cs_program = liverpool->ActiveCsRegs();
    const ComputePipeline* pipeline =
        front_packet ? front_compute : pipeline_cache.GetComputePipeline();
    if (!pipeline) {
        TraceSkip("C", "no pipeline (shader translating)");
        return;
    }

    const auto& cs = pipeline->GetStage(Shader::SwStage::Compute);
    if (ExecuteShaderHLE(cs, liverpool->ActiveRegs(), cs_program, *this)) {
        TraceSkip("C", "replaced by HLE", cs.pgm_hash);
        return;
    }

    RepeatTick(DsLookup);
    DispatchTick(0);
    unordered_dispatch = IsUnorderedDispatch(cs_program.NumWorkgroups());
    // The game's exposure meter, and shaders in INFAMOUS_STALE_READ_SHADERS: their output may
    // be read back stale (BufferCache).
    const bool stale_read_writer = buffer_cache.IsStaleReadShader(cs.pgm_hash);
    buffer_cache.tolerant_writer = stale_read_writer;
    buffer_cache.SetWriterShader(cs.pgm_hash);
    const bool bound = BindResources(pipeline);
    RepeatTick(DsBind);
    DispatchTick(1);
    buffer_cache.SetWriterShader(0);
    buffer_cache.tolerant_writer = false;
    unordered_dispatch = false;
    if (!bound) {
        TraceSkip("C", trace_resources.empty() ? "resources" : trace_resources, cs.pgm_hash);
        return;
    }
    if (Trace::Active()) {
        Trace::Line("C{} cs={:#x} groups {}x{}x{} threads {}x{}x{}{}", Trace::NextItem(),
                    cs.pgm_hash, cs_program.dim_x, cs_program.dim_y, cs_program.dim_z,
                    cs_program.num_thread_x.full, cs_program.num_thread_y.full,
                    cs_program.num_thread_z.full, trace_resources);
        trace_resources.clear();
    }

    if (needs_barrier) {
        if (!last_work_compute) {
            Common::Perf::Count(Common::Perf::Counter::SwitchBarriers);
        }
        runtime.FlushBarriers();
    }

    scheduler.EndRendering();
    RepeatTick(DsBarrier);
    DispatchTick(2);
    pipeline->BindResources(set_writes, push_data);
    RepeatTick(DsPush);
    DispatchTick(3);

    vk::Pipeline handle = pipeline->Handle();
    if (PassReplace::AnyEnabled()) [[unlikely]] {
        // A native shader on the game's layout and resources (host_passes/pass_replace.h).
        if (const vk::Pipeline native = PassReplace::ComputePipeline(
                instance, cs, pipeline->GetLayout(),
                {cs_program.num_thread_x.full, cs_program.num_thread_y.full,
                 cs_program.num_thread_z.full})) {
            handle = native;
        }
    }
    const auto cmdbuf = scheduler.Cmd();
    scheduler.GetDynamicState().BindComputePipeline(cmdbuf, handle);
    scheduler.ProfileWorkBegin();
    cmdbuf.dispatch(cs_program.dim_x, cs_program.dim_y, cs_program.dim_z);
    scheduler.ProfileWorkEnd(static_cast<u8>(CheckpointKind::Dispatch), cs.pgm_hash);
    scheduler.Checkpoint(static_cast<u8>(CheckpointKind::Dispatch), cs.pgm_hash);
    DebugState.IncDispatch();
    Common::Perf::Count(Common::Perf::Counter::Dispatches);
    if (!std::exchange(last_work_compute, true)) {
        Common::Perf::Count(Common::Perf::Counter::WorkSwitches);
    }
    scheduler.CountWork();
    if (stale_read_writer) {
        buffer_cache.ReleaseTolerantAhead();
    }
    RepeatTick(DsRecord);
    DispatchTick(4);

    ResetBindings(true);
    RepeatTick(DsReset);
    DispatchTick(5);
    RepeatSpan(DsTotal, dispatch_start);
}

void Rasterizer::DispatchIndirect(VAddr address, u32 offset, u32 size) {
    RENDERER_TRACE;
    repeat_draw.valid = false;
    // Made here on stage A after the draw pipe ran dry, with this thread's lookup.
    if (front_lookup && !DrawPipe::OnStageB()) {
        Shader::t_draw_fields = 1;
    }

    scheduler.ResumeRecordingThread();
    scheduler.PopPendingOperations();

    const auto& cs_program = liverpool->ActiveCsRegs();
    const ComputePipeline* pipeline = pipeline_cache.GetComputePipeline();
    if (!pipeline) {
        TraceSkip("CI", "no pipeline (shader translating)");
        return;
    }

    // Indirect: its size is unknown here, never counted as small.
    unordered_dispatch = IsUnorderedDispatch(~0u);
    const bool bound = BindResources(pipeline);
    unordered_dispatch = false;
    if (!bound) {
        TraceSkip("CI", trace_resources.empty() ? "resources" : trace_resources,
                  pipeline->GetStage(Shader::SwStage::Compute).pgm_hash);
        return;
    }
    if (Trace::Active()) {
        Trace::Line("CI{} cs={:#x} indirect{}", Trace::NextItem(),
                    pipeline->GetStage(Shader::SwStage::Compute).pgm_hash, trace_resources);
        trace_resources.clear();
    }

    const auto [buffer, base] = buffer_cache.ObtainBuffer(address + offset, size, false);
    needs_barrier |= runtime.IsBufferAccessed(buffer, base, size);
    runtime.NoteBufferRead(buffer, base, size);

    if (needs_barrier) {
        if (!last_work_compute) {
            Common::Perf::Count(Common::Perf::Counter::SwitchBarriers);
        }
        runtime.FlushBarriers();
    }

    scheduler.EndRendering();
    pipeline->BindResources(set_writes, push_data);

    vk::Pipeline handle = pipeline->Handle();
    if (PassReplace::AnyEnabled()) [[unlikely]] {
        // A native shader on the game's layout and resources (host_passes/pass_replace.h).
        if (const vk::Pipeline native = PassReplace::ComputePipeline(
                instance, pipeline->GetStage(Shader::SwStage::Compute), pipeline->GetLayout(),
                {cs_program.num_thread_x.full, cs_program.num_thread_y.full,
                 cs_program.num_thread_z.full})) {
            handle = native;
        }
    }
    const auto cmdbuf = scheduler.Cmd();
    scheduler.GetDynamicState().BindComputePipeline(cmdbuf, handle);
    scheduler.ProfileWorkBegin();
    cmdbuf.dispatchIndirect(buffer->Handle(), base);
    scheduler.ProfileWorkEnd(static_cast<u8>(CheckpointKind::DispatchIndirect),
                             pipeline->GetStage(Shader::SwStage::Compute).pgm_hash);
    scheduler.Checkpoint(static_cast<u8>(CheckpointKind::DispatchIndirect),
                         pipeline->GetStage(Shader::SwStage::Compute).pgm_hash);
    DebugState.IncDispatch();
    Common::Perf::Count(Common::Perf::Counter::Dispatches);
    if (!std::exchange(last_work_compute, true)) {
        Common::Perf::Count(Common::Perf::Counter::WorkSwitches);
    }
    scheduler.CountWork();

    ResetBindings(true);
}

u64 Rasterizer::Flush() {
    const u64 current_tick = scheduler.CurrentTick();
    SubmitInfo info{};
    scheduler.Flush(info);
    return current_tick;
}

void Rasterizer::Finish() {
    scheduler.Finish();
}

void Rasterizer::OnSubmit() {
    buffer_cache.TickFrame();
    texture_cache.ProcessDownloadImages();
    texture_cache.RunGarbageCollector();
    runtime.TickFrame();
}

void Rasterizer::OnFence() {
    // The game is about to learn the work before this is done, and may read what it wrote.
    page_manager.FlushDeferredProtects();
    texture_cache.ProcessDownloadImages();
    const u64 start = __rdtsc();
    buffer_cache.PrefetchReadbacks();
    fence_ticks += __rdtsc() - start;
    ++fence_count;
}

bool Rasterizer::BindResources(const Pipeline* pipeline) {
    trace_resources.clear();
    if (IsComputeImageCopy(pipeline)) {
        trace_resources = "done as an image copy";
        return false;
    }
    if (IsComputeMetaClear(pipeline)) {
        trace_resources = "done as a metadata clear";
        return false;
    }
    if (IsComputeImageClear(pipeline)) {
        trace_resources = "done as an image clear";
        return false;
    }

    set_write_index = 0;
    set_writes.clear();
    buffer_infos.clear();
    image_infos.clear();

    bool uses_dma = false;

    // Bind resource buffers and textures.
    Shader::Backend::Bindings binding{};
    push_data = MakeUserData(liverpool->ActiveRegs());
    u32 stage_index = 0;
    for (const auto* stage : pipeline->GetStages()) {
        if (!stage) {
            ++stage_index;
            continue;
        }
        stage_bind_starts[stage_index++] = {set_write_index, binding};
        set_writes.resize(set_writes.size() + stage->buffers.size() + stage->images.size() +
                          stage->samplers.size());
        BindBuffers(*stage, binding, push_data);
        BindTextures(*stage, binding);
        uses_dma |= stage->uses_dma;
    }

    if (uses_dma) {
        buffer_cache.SynchronizeDmaBuffers();
        // Its shaders read memory through addresses, which no access is kept for. Noted once
        // the draw is recorded, as a submit can come in between.
        untracked_access = true;
    }

    return true;
}

void Rasterizer::BindVertexBuffers(const GraphicsPipeline* pipeline) {
    const auto& regs = liverpool->ActiveRegs();
    VertexInputs<vk::VertexInputAttributeDescription2EXT> attributes;
    VertexInputs<vk::VertexInputBindingDescription2EXT> bindings;
    VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT> divisors;
    VertexInputs<AmdGpu::Buffer> guest_buffers;
    pipeline->GetVertexInputs(attributes, bindings, divisors, guest_buffers,
                              regs.vgt_instance_step_rate_0, regs.vgt_instance_step_rate_1);

    if (instance.IsVertexInputDynamicState()) {
        // Update current vertex inputs. Draws mostly use the inputs the draw before did, and
        // setting them again for every draw took a good part of its time in the driver.
        auto& dirty = scheduler.GetDynamicState().dirty_state;
        if (dirty.vertex_input || bindings != last_vertex_bindings ||
            attributes != last_vertex_attributes) {
            scheduler.Cmd().setVertexInputEXT(bindings, attributes);
            last_vertex_bindings = bindings;
            last_vertex_attributes = attributes;
            dirty.vertex_input = false;
        }
    }

    if (bindings.empty()) {
        // If there are no bindings, there is nothing further to do.
        return;
    }


    struct BufferRange {
        VAddr base_address;
        VAddr end_address;
        const Render::Buffer* buffer;
        u64 offset;

        [[nodiscard]] size_t GetSize() const {
            return end_address - base_address;
        }
    };

    // Build list of ranges covering the requested buffers
    VertexInputs<BufferRange> ranges{};
    for (const auto& buffer : guest_buffers) {
        if (buffer.base_address != 0 && buffer.GetSize() > 0) {
            ranges.emplace_back(buffer.base_address, buffer.base_address + buffer.GetSize());
        }
    }

    // Merge connecting ranges together
    VertexInputs<BufferRange> ranges_merged{};
    if (!ranges.empty()) {
        std::ranges::sort(ranges, [](const BufferRange& lhv, const BufferRange& rhv) {
            return lhv.base_address < rhv.base_address;
        });
        ranges_merged.emplace_back(ranges[0]);
        for (auto range : ranges) {
            auto& prev_range = ranges_merged.back();
            if (prev_range.end_address < range.base_address) {
                ranges_merged.emplace_back(range);
            } else {
                prev_range.end_address = std::max(prev_range.end_address, range.end_address);
            }
        }
    }

    // Map buffers for merged ranges. Their reads are reported to the runtime with the bound
    // buffers after the draw, so an upload over them waits for it.
    for (auto& range : ranges_merged) {
        const u64 size = memory->ClampRangeSize(range.base_address, range.GetSize());
        std::tie(range.buffer, range.offset) =
            buffer_cache.ObtainBuffer(range.base_address, size, false, false, true);
        needs_barrier |= runtime.IsBufferAccessed(range.buffer, range.offset, size);
        bound_buffers.emplace_back(range.buffer, range.offset, static_cast<u32>(size), false);
    }

    // Bind vertex buffers
    VertexInputs<vk::Buffer> host_buffers;
    VertexInputs<vk::DeviceSize> host_offsets;
    VertexInputs<vk::DeviceSize> host_sizes;
    VertexInputs<vk::DeviceSize> host_strides;
    for (const auto& buffer : guest_buffers) {
        if (buffer.base_address != 0 && buffer.GetSize() > 0) {
            const auto host_buffer_info =
                std::ranges::find_if(ranges_merged, [&](const BufferRange& range) {
                    return buffer.base_address >= range.base_address &&
                           buffer.base_address < range.end_address;
                });
            ASSERT(host_buffer_info != ranges_merged.cend());
            host_buffers.emplace_back(host_buffer_info->buffer->Handle());
            host_offsets.push_back(host_buffer_info->offset + buffer.base_address -
                                   host_buffer_info->base_address);
        } else {
            host_buffers.emplace_back(VK_NULL_HANDLE);
            host_offsets.push_back(0);
        }
        host_sizes.push_back(buffer.GetSize());
        host_strides.push_back(buffer.GetStride());
    }

    const auto cmdbuf = scheduler.Cmd();
    if (instance.IsVertexInputDynamicState()) {
        cmdbuf.bindVertexBuffers(0, host_buffers, host_offsets);
    } else {
        cmdbuf.bindVertexBuffers2(0, host_buffers, host_offsets, host_sizes, host_strides);
    }
}

void Rasterizer::BindIndexBuffer(u32 index_offset) {
    const auto& regs = liverpool->ActiveRegs();

    // Figure out index type and size.
    const bool is_index16 = regs.index_buffer_type.index_type == AmdGpu::IndexType::Index16;
    const vk::IndexType index_type = is_index16 ? vk::IndexType::eUint16 : vk::IndexType::eUint32;
    const u32 index_size = is_index16 ? sizeof(u16) : sizeof(u32);
    const VAddr index_address =
        regs.index_base_address.Address<VAddr>() + index_offset * index_size;

    // Bind index buffer.
    const u32 index_buffer_size = regs.num_indices * index_size;
    const auto [buffer, offset] =
        buffer_cache.ObtainBuffer(index_address, index_buffer_size, false, false, true);
    needs_barrier |= runtime.IsBufferAccessed(buffer, offset, index_buffer_size);
    if (index_buffer_size != 0) {
        bound_buffers.emplace_back(buffer, offset, index_buffer_size, false);
    }
    scheduler.Cmd().bindIndexBuffer(buffer->Handle(), offset, index_type);
}

void Rasterizer::ResetBindings(bool is_compute) {
    for (auto& image_id : bound_images) {
        texture_cache.GetImage(image_id).binding = {};
    }
    const Render::Buffer* stream_buffer = &buffer_cache.GetStreamBuffer();
    for (const auto [buffer, offset, size, is_written] : bound_buffers) {
        // Stream buffer memory is only written again once the GPU is done with it, so reads of
        // it need no tracking, and most small buffers are read from there.
        if (buffer == stream_buffer && !is_written) {
            continue;
        }
        const auto dst_stage = is_compute ? vk::PipelineStageFlagBits2::eComputeShader
                                          : vk::PipelineStageFlagBits2::eAllGraphics;
        const auto write_flag =
            is_written ? vk::AccessFlagBits2::eShaderWrite : vk::AccessFlagBits2::eNone;
        runtime.AccessBuffer(buffer, offset, size, dst_stage,
                             vk::AccessFlagBits2::eShaderRead | write_flag, is_compute);
    }
    if (std::exchange(untracked_access, false)) {
        runtime.NoteUntrackedAccess();
    }
    bound_images.clear();
    bound_buffers.clear();
    needs_barrier = false;
}

/// Draws marking stencil and draws sampling the depth of the same target took turns between the
/// two read-only depth layouts: ~53 barriers a frame each way (11-05 log), each ending the render
/// pass. The stencil attachment layout allows both, depth being read-only in it and sampled by
/// depth aspect views, so a target in it stays there while it is the target.
/// INFAMOUS_DEPTH_STENCIL_KEEP=0 off.
static bool DepthStencilKeep() {
    static const bool enabled = [] {
        const char* env = std::getenv("INFAMOUS_DEPTH_STENCIL_KEEP");
        return !(env && env[0] == '0');
    }();
    return enabled && Render::FastPaths::Enabled() && AB_TEST_ON("depth_stencil_keep");
}

static bool InStencilAttachmentLayout(const Render::Image& image) {
    return image.info.props.has_stencil && image.backing->subresource_states.empty() &&
           image.backing->state.layout == vk::ImageLayout::eDepthReadOnlyStencilAttachmentOptimal;
}

bool Rasterizer::FeedbackKept(const Render::Image& image) {
    static const bool enabled = [] {
        const char* env = std::getenv("INFAMOUS_FEEDBACK_KEEP");
        return !(env && env[0] == '0');
    }();
    const u64 epoch = DrawPipe::OnStageB() ? pipe_flush_epoch : liverpool->GuestFlushEpoch();
    return enabled && image.feedback_epoch == epoch && Render::FastPaths::Enabled() &&
           AB_TEST_ON("feedback_keep") && image.backing->subresource_states.empty() &&
           image.backing->state.layout == vk::ImageLayout::eAttachmentFeedbackLoopOptimalEXT;
}

bool Rasterizer::IsUnorderedDispatch(u32 groups) {
    // On the draw recording thread, where stage A was when it handed the dispatch over.
    const bool on_b = DrawPipe::OnStageB();
    const u64 epoch = on_b ? pipe_sync_epoch : liverpool->GuestSyncEpoch();
    const s32 queue = on_b ? pipe_queue : liverpool->CurrentQueue();
    // Only between small dispatches (the particle updates: hundreds of 1-group dispatches a
    // frame): left out between any dispatches, the barriers broke the lighting passes, which
    // cover the screen (black walls and sky, 2026-10-25).
    const bool unordered = unordered_dispatches_allowed && Render::FastPaths::Enabled() &&
                           last_work_compute && epoch == last_dispatch_sync_epoch &&
                           queue == last_dispatch_queue && groups <= SmallDispatchGroups &&
                           last_dispatch_groups <= SmallDispatchGroups;
    last_dispatch_sync_epoch = epoch;
    last_dispatch_queue = queue;
    last_dispatch_groups = groups;
    unordered_dispatches += unordered ? 1 : 0;

    const u64 frame = Common::Perf::FrameNumber();
    if (frame - unordered_log_frame >= 450) {
        const u64 frames = std::max<u64>(frame - unordered_log_frame, 1);
        unordered_log_frame = frame;
        LOG_INFO(Render_Vulkan,
                 "Unordered dispatches: {:.0f} a frame ran unordered with the one before in the "
                 "game, {:.0f} barriers a frame left out for them",
                 static_cast<double>(unordered_dispatches) / static_cast<double>(frames),
                 static_cast<double>(unordered_barriers_skipped) / static_cast<double>(frames));
        unordered_dispatches = 0;
        unordered_barriers_skipped = 0;
    }
    return unordered;
}

bool Rasterizer::NeedsBufferBarrier(bool hazard) {
    if (hazard && unordered_dispatch && runtime.OnlyGuestDispatchesSinceBarrier()) {
        ++unordered_barriers_skipped;
        return false;
    }
    return hazard;
}

bool Rasterizer::IsComputeMetaClear(const Pipeline* pipeline) {
    if (!pipeline->IsCompute()) {
        return false;
    }

    // Most of the time when a metadata is updated with a shader it gets cleared. It means
    // we can skip the whole dispatch and update the tracked state instead. Also, it is not
    // intended to be consumed and in such rare cases (e.g. HTile introspection, CRAA) we
    // will need its full emulation anyways.
    const auto& info = pipeline->GetStage(Shader::SwStage::Compute);

    // Assume if a shader reads metadata, it is a copy shader.
    for (const auto& desc : info.buffers) {
        const VAddr address = desc.GetSharp(info).base_address;
        if (!desc.IsSpecial() && !desc.is_written && texture_cache.IsMeta(address)) {
            return false;
        }
    }

    // Metadata surfaces are tiled and thus need address calculation to be written properly.
    // If a shader wants to encode HTILE, for example, from a depth image it will have to compute
    // proper tile address from dispatch invocation id. This address calculation contains an xor
    // operation so use it as a heuristic for metadata writes that are probably not clears.
    if (!info.has_bitwise_xor) {
        // Assume if a shader writes metadata without address calculation, it is a clear shader.
        for (const auto& desc : info.buffers) {
            const VAddr address = desc.GetSharp(info).base_address;
            if (!desc.IsSpecial() && desc.is_written && texture_cache.ClearMeta(address)) {
                // Assume all slices were updates
                LOG_TRACE(Render_Vulkan, "Metadata update skipped");
                return true;
            }
        }
    }
    return false;
}

bool Rasterizer::IsComputeImageCopy(const Pipeline* pipeline) {
    if (!pipeline->IsCompute()) {
        return false;
    }

    // Ensure shader only has 2 bound buffers
    const auto& cs_pgm = liverpool->ActiveCsRegs();
    const auto& info = pipeline->GetStage(Shader::SwStage::Compute);
    if (cs_pgm.num_thread_x.full != 64 || info.buffers.size() != 2 || !info.images.empty()) {
        return false;
    }

    // Those 2 buffers must both be formatted. One must be source and another destination.
    const auto& desc0 = info.buffers[0];
    const auto& desc1 = info.buffers[1];
    if (!desc0.is_formatted || !desc1.is_formatted || desc0.is_written == desc1.is_written) {
        return false;
    }

    // Buffers must have the same size and each thread of the dispatch must copy 1 dword of data
    const AmdGpu::Buffer buf0 = desc0.GetSharp(info);
    const AmdGpu::Buffer buf1 = desc1.GetSharp(info);
    if (buf0.GetSize() != buf1.GetSize() || cs_pgm.dim_x != (buf0.GetSize() / 256)) {
        return false;
    }

    // Find images the buffer alias
    const auto image0_id = texture_cache.FindImageFromRange(buf0.base_address, buf0.GetSize());
    if (!image0_id) {
        return false;
    }
    const auto image1_id =
        texture_cache.FindImageFromRange(buf1.base_address, buf1.GetSize(), false);
    if (!image1_id) {
        return false;
    }

    // Image copy must be valid
    Render::Image& image0 = texture_cache.GetImage(image0_id);
    Render::Image& image1 = texture_cache.GetImage(image1_id);
    if (image0.info.guest_size != image1.info.guest_size ||
        image0.info.pitch != image1.info.pitch || image0.info.guest_size != buf0.GetSize() ||
        image0.info.num_bits != image1.info.num_bits) {
        return false;
    }

    // Perform image copy
    Render::Image& src_image = desc0.is_written ? image1 : image0;
    Render::Image& dst_image = desc0.is_written ? image0 : image1;
    runtime.CopyColorAndDepth(&src_image, &dst_image);
    return true;
}

bool Rasterizer::IsComputeImageClear(const Pipeline* pipeline) {
    if (!pipeline->IsCompute()) {
        return false;
    }

    // Ensure shader only has 2 bound buffers
    const auto& cs_pgm = liverpool->ActiveCsRegs();
    const auto& info = pipeline->GetStage(Shader::SwStage::Compute);
    if (cs_pgm.num_thread_x.full != 64 || info.buffers.size() != 2 || !info.images.empty()) {
        return false;
    }

    // From those 2 buffers, first must hold the clear vector and second the image being cleared
    const auto& desc0 = info.buffers[0];
    const auto& desc1 = info.buffers[1];
    if (desc0.is_formatted || !desc1.is_formatted || desc0.is_written || !desc1.is_written) {
        return false;
    }

    // First buffer must have size of vec4 and second the size of a single layer
    const AmdGpu::Buffer buf0 = desc0.GetSharp(info);
    const AmdGpu::Buffer buf1 = desc1.GetSharp(info);
    const u32 buf1_bpp = AmdGpu::NumBitsPerBlock(buf1.GetDataFmt());
    if (buf0.GetSize() != 16 || (cs_pgm.dim_x * 128ULL * (buf1_bpp / 8)) != buf1.GetSize()) {
        return false;
    }

    // Find image the buffer alias
    const auto image1_id =
        texture_cache.FindImageFromRange(buf1.base_address, buf1.GetSize(), false);
    if (!image1_id) {
        return false;
    }

    // Image clear must be valid
    Render::Image& image1 = texture_cache.GetImage(image1_id);
    if (image1.info.guest_size != buf1.GetSize() || image1.info.num_bits != buf1_bpp ||
        image1.info.props.is_depth) {
        return false;
    }

    // Perform image clear
    const float* values = reinterpret_cast<float*>(buf0.base_address);
    const vk::ClearValue clear = {
        .color = {.float32 = std::array<float, 4>{values[0], values[1], values[2], values[3]}},
    };
    const Render::SubresourceRange range = {
        .base =
            {
                .level = 0,
                .layer = 0,
            },
        .extent = image1.info.resources,
    };
    runtime.ClearImage(&image1, range, clear);
    return true;
}

void Rasterizer::BindBuffers(const Shader::Info& stage, Shader::Backend::Bindings& binding,
                             Shader::PushData& push_data) {
    for (const auto& desc : stage.buffers) {
        BindBuffer(stage, desc, set_write_index++, binding.unified++, binding.buffer++, push_data);
    }
}

void Rasterizer::BindBuffer(const Shader::Info& stage, const Shader::BufferResource& desc,
                            u32 write_index, u32 unified_binding, u32 buffer_binding,
                            Shader::PushData& push_data) {
    const u64 alignment = instance.StorageMinAlignment();
    {
        if (desc.IsSpecial()) {
            if (desc.buffer_type == Shader::BufferType::GdsBuffer) {
                const auto* gds_buf = buffer_cache.GetGdsBuffer();
                buffer_infos.emplace_back(gds_buf->Handle(), 0, gds_buf->SizeBytes());
                needs_barrier |= NeedsBufferBarrier(
                    runtime.IsBufferAccessed(gds_buf, 0, gds_buf->SizeBytes(), desc.is_written));
                bound_buffers.emplace_back(gds_buf, 0, gds_buf->SizeBytes(), desc.is_written);
            } else if (desc.buffer_type == Shader::BufferType::Flatbuf) {
                auto& vk_buffer = buffer_cache.GetStreamBuffer();
                const u32 ubo_size = stage.FlatBuf().size() * sizeof(u32);
                const u64 offset =
                    vk_buffer.Copy(stage.FlatBuf().data(), ubo_size, alignment);
                buffer_infos.emplace_back(vk_buffer.Handle(), offset, ubo_size);
            } else if (desc.buffer_type == Shader::BufferType::ClipPlanes) {
                // Permutations compiled without enabled planes never read the buffer, so the
                // declared binding is satisfied with a null descriptor instead of a copy.
                if (liverpool->ActiveRegs().clipper_control.user_clip_plane_enable == 0) {
                    buffer_infos.emplace_back(VK_NULL_HANDLE, 0, VK_WHOLE_SIZE);
                } else {
                    auto& vk_buffer = buffer_cache.GetStreamBuffer();
                    std::array<float, AmdGpu::NUM_CLIP_PLANES * 4> planes{};
                    for (u32 i = 0; i < AmdGpu::NUM_CLIP_PLANES; ++i) {
                        const auto& plane = liverpool->ActiveRegs().clip_user_data[i];
                        planes[i * 4 + 0] = std::bit_cast<float>(plane.data_x);
                        planes[i * 4 + 1] = std::bit_cast<float>(plane.data_y);
                        planes[i * 4 + 2] = std::bit_cast<float>(plane.data_z);
                        planes[i * 4 + 3] = std::bit_cast<float>(plane.data_w);
                    }
                    const u32 ubo_size = static_cast<u32>(sizeof(planes));
                    const u64 offset = vk_buffer.Copy(planes.data(), ubo_size, alignment);
                    buffer_infos.emplace_back(vk_buffer.Handle(), offset, ubo_size);
                }
            } else if (desc.buffer_type == Shader::BufferType::BdaPagetable) {
                const auto* bda_buffer = buffer_cache.GetBdaPageTableBuffer();
                buffer_infos.emplace_back(bda_buffer->Handle(), 0, bda_buffer->SizeBytes());
            } else if (desc.buffer_type == Shader::BufferType::FaultBuffer) {
                const auto* fault_buffer = buffer_cache.GetFaultBuffer();
                buffer_infos.emplace_back(fault_buffer->Handle(), 0, fault_buffer->SizeBytes());
            } else if (desc.buffer_type == Shader::BufferType::SharedMemory) {
                auto& lds_buffer = buffer_cache.GetStreamBuffer();
                const auto& cs_program = liverpool->ActiveCsRegs();
                const auto lds_size = cs_program.SharedMemSize() * cs_program.NumWorkgroups();
                Common::Perf::Count(Common::Perf::Counter::SharedMemoryDispatches);
                Common::Perf::Count(Common::Perf::Counter::SharedMemoryBytes, lds_size);
                const auto [data, offset] = lds_buffer.Map(lds_size, alignment);
                std::memset(data, 0, lds_size);
                lds_buffer.Commit();
                buffer_infos.emplace_back(lds_buffer.Handle(), offset, lds_size);
            } else {
                UNREACHABLE_MSG("Unexpected buffer type {}", u32(desc.buffer_type));
            }
        } else {
            const auto vsharp = desc.GetSharp(stage);
            if (vsharp.base_address == 0 || vsharp.GetSize() == 0) {
                buffer_infos.emplace_back(VK_NULL_HANDLE, 0, VK_WHOLE_SIZE);
            } else {
                const u64 size = memory->ClampRangeSize(vsharp.base_address, vsharp.GetSize());
                if (size != vsharp.GetSize()) {
                    LOG_ERROR(Render, "Clamped size from {} to {} for stage {:#x}",
                              vsharp.GetSize(), size, stage.pgm_hash);
                }
                // Only the part a draw reads of a huge buffer is kept on the GPU when it can be
                // told; it is bound whole as the shader addresses it from its start.
                BufferWindows windows;
                draw_has_huge_binding |= size >= HugeBindingBytes;
                const bool windowed =
                    !desc.is_written && size >= HugeBindingBytes &&
                    BufferWindow(stage, static_cast<u32>(&desc - &stage.buffers[0]), size, current_draw,
                                 buffer_window_stats,
                                 windows);
                const u64 obtain_start = RepeatNow();
                // Accesses are reported to the runtime with the bound buffers after the draw.
                const auto [buffer, offset] =
                    windowed ? buffer_cache.ObtainBufferWindow(vsharp.base_address, size, windows)
                             : buffer_cache.ObtainBuffer(vsharp.base_address, size,
                                                         desc.is_written, desc.is_formatted, true);
                RepeatSpan(desc.is_written ? BufWritten : BufRead, obtain_start);
                // Hazards are tracked over what the windows span.
                const u64 used_offset =
                    windowed ? (windows.empty() ? offset : offset + windows.front().first)
                             : offset;
                const u64 used_size =
                    windowed ? (windows.empty() ? 0 : windows.back().second - windows.front().first)
                             : size;
                const u64 offset_aligned = Common::AlignDown(offset, alignment);
                const u64 adjust = offset - offset_aligned;
                if (adjust % 4 != 0) {
                    LOG_WARNING(Render_Vulkan, "Buffer binding in shader {:#x} isn't dword aligned",
                                stage.pgm_hash);
                }
                push_data.AddOffset(buffer_binding, adjust);
                buffer_infos.emplace_back(buffer->Handle(), offset_aligned, size + adjust);
                if (used_size != 0) {
                    bound_buffers.emplace_back(buffer, used_offset, used_size, desc.is_written);
                }
                if (Trace::Active()) {
                    trace_resources += fmt::format(
                        "\n    {:#x} buffer {} {:#x} size {} stride {}{}", stage.pgm_hash,
                        desc.is_written ? "write" : "read", vsharp.base_address, size,
                        vsharp.GetStride(),
                        desc.is_formatted
                            ? fmt::format(" format {}/{}", magic_enum::enum_name(vsharp.GetDataFmt()),
                                          magic_enum::enum_name(vsharp.GetNumberFmt()))
                            : "");
                    // Small constant buffers of pixel shaders as floats (the water shadow's
                    // matrix, 11-13). Guest memory as the CPU left it.
                    if (!desc.is_written && stage.sw_stage == Shader::SwStage::Fragment &&
                        size <= 1024 && size >= 16 &&
                        memory->IsValidGpuMapping(vsharp.base_address, size)) {
                        const auto* f = reinterpret_cast<const float*>(vsharp.base_address);
                        trace_resources += "\n      =";
                        for (u64 k = 0; k < size / 4; ++k) {
                            trace_resources += fmt::format("{}{:.6g}", k % 4 == 0 ? " |" : " ",
                                                           f[k]);
                        }
                    }
                }
                if (desc.is_written) {
                    // Raw storage-buffer writes can also make an aliased cached image stale.
                    const u64 invalidate_start = RepeatNow();
                    texture_cache.InvalidateMemoryFromGPU(vsharp.base_address, size);
                    RepeatSpan(BufInvalidate, invalidate_start);
                }
                // Unordered dispatches leave the barrier out whatever a look would find.
                if (used_size != 0 &&
                    !(unordered_dispatch && runtime.OnlyGuestDispatchesSinceBarrier())) {
                    needs_barrier |= NeedsBufferBarrier(runtime.IsBufferAccessed(
                        buffer, used_offset, used_size, desc.is_written));
                }
            }
        }

        auto& set_write = set_writes[write_index];
        set_write.dstSet = VK_NULL_HANDLE;
        set_write.dstBinding = unified_binding;
        set_write.dstArrayElement = 0;
        set_write.descriptorCount = 1;
        set_write.descriptorType = vk::DescriptorType::eStorageBuffer;
        set_write.pBufferInfo = &buffer_infos.back();
    }
}

std::optional<std::pair<u32, u32>> Rasterizer::DrawIndexRange(const DrawInfo& draw) {
    const auto& regs = liverpool->ActiveRegs();
    const bool is_index16 = regs.index_buffer_type.index_type == AmdGpu::IndexType::Index16;
    const u32 index_size = is_index16 ? sizeof(u16) : sizeof(u32);
    const u32 count = regs.num_indices;
    if (count == 0 || count > (1u << 20)) {
        return std::nullopt;
    }
    const VAddr address =
        regs.index_base_address.Address<VAddr>() + u64{draw.index_offset} * index_size;
    const u64 bytes = u64{count} * index_size;
    if (!memory->IsValidGpuMapping(address, bytes) ||
        buffer_cache.IsRegionGpuModified(address, bytes)) {
        return std::nullopt;
    }
    const bool restart = (regs.enable_primitive_restart & 1) != 0;
    u32 lo = ~0u;
    u32 hi = 0;
    // Branch-free so it vectorizes: with a branch per index this was ~1% of the GPU thread.
    const auto scan = [&]<typename T>(const T* indices) {
        constexpr T restart_index = static_cast<T>(~T{0});
        T min_index = restart_index;
        T max_index = 0;
        if (restart) {
            for (u32 i = 0; i < count; ++i) {
                const T index = indices[i];
                min_index = std::min(min_index, index);
                max_index = std::max(max_index, index == restart_index ? T{0} : index);
            }
            // Restart indices don't count as the smallest either: all of them means none.
            if (max_index == 0 && min_index == restart_index) {
                return;
            }
        } else {
            for (u32 i = 0; i < count; ++i) {
                const T index = indices[i];
                min_index = std::min(min_index, index);
                max_index = std::max(max_index, index);
            }
        }
        lo = min_index;
        hi = max_index;
    };
    if (is_index16) {
        scan(std::bit_cast<const u16*>(address));
    } else {
        scan(std::bit_cast<const u32*>(address));
    }
    if (lo > hi) {
        return std::nullopt;
    }
    return std::pair{lo, hi};
}

bool Rasterizer::BufferWindow(const Shader::Info& stage, u32 buffer_index, u64 size, DrawInfo& draw,
                              BufferWindowStats& window_stats,
                              BufferWindows& windows) {
    auto& stats = window_stats;
    if (!buffer_windows_enabled || !draw.valid ||
        stage.sw_stage != Shader::SwStage::Vertex) {
        ++stats.no_draw;
        return false;
    }
    const auto& regs = liverpool->ActiveRegs();
    // Vertex and instance numbers are the host's only for primitives drawn as they are.
    switch (regs.primitive_type) {
    case AmdGpu::PrimitiveType::PointList:
    case AmdGpu::PrimitiveType::LineList:
    case AmdGpu::PrimitiveType::LineStrip:
    case AmdGpu::PrimitiveType::TriangleList:
    case AmdGpu::PrimitiveType::TriangleStrip:
        break;
    default:
        ++stats.no_draw;
        return false;
    }
    const auto* all_bounds = pipeline_cache.GetBufferBounds(stage);
    const Shader::BufferBounds* bounds = nullptr;
    if (all_bounds) {
        for (const auto& candidate : *all_bounds) {
            if (candidate.buffer == buffer_index) {
                bounds = &candidate;
                break;
            }
        }
    }
    if (!bounds) {
        ++stats.no_bounds;
        return false;
    }
    const u32 num_instances = regs.num_instances.NumInstances();
    if (num_instances == 0 || num_instances > 4096 || regs.num_indices == 0) {
        ++stats.no_draw;
        return false;
    }
    Shader::BoundsContext ctx{};
    if (draw.indexed) {
        if (!draw.index_range_scanned) {
            draw.index_range = DrawIndexRange(draw);
            draw.index_range_scanned = true;
        }
        auto range = draw.index_range;
        if (!range) {
            // GPU-written (culled) or huge index lists can't be scanned. A 16-bit index can't
            // go past 0xffff, so that still bounds the part read; binding the whole multi-GB
            // buffer instead uploaded 3 GB in one frame and kept it resident.
            if (regs.index_buffer_type.index_type != AmdGpu::IndexType::Index16) {
                ++stats.index_unreadable;
                return false;
            }
            ++stats.index_type_bounded;
            range = std::pair<u32, u32>{0u, 0xffffu};
        }
        ctx.vertex_lo = u64{range->first} + draw.vertex_offset;
        ctx.vertex_hi = u64{range->second} + draw.vertex_offset;
    } else {
        ctx.vertex_lo = draw.vertex_offset;
        ctx.vertex_hi = u64{draw.vertex_offset} + regs.num_indices - 1;
    }
    ctx.base_vertex = draw.vertex_offset;
    ctx.base_instance = draw.instance_offset;
    ctx.user_data = stage.UserData();
    enum class ReadFailure { None, GpuWritten, Outside };
    ReadFailure read_failure{};
    ctx.read = [&](u32 buffer, u64 offset, u32 bytes, u32& value) {
        read_failure = ReadFailure::Outside;
        if (buffer >= stage.buffers.size()) {
            return false;
        }
        const auto& desc = stage.buffers[buffer];
        if (desc.IsSpecial()) {
            const u64 dword = offset / 4;
            if (desc.buffer_type != Shader::BufferType::Flatbuf || bytes != 4 || offset % 4 != 0 ||
                dword >= stage.FlatBuf().size()) {
                return false;
            }
            value = stage.FlatBuf()[dword];
            read_failure = ReadFailure::None;
            return true;
        }
        const auto sharp = desc.GetSharp(stage);
        if (sharp.base_address == 0 || offset + bytes > sharp.GetSize()) {
            return false;
        }
        const VAddr address = sharp.base_address + offset;
        if (!memory->IsValidGpuMapping(address, bytes)) {
            return false;
        }
        // Memory the GPU wrote may not be in guest memory yet, and is protected against reads.
        if (buffer_cache.IsRegionGpuModified(address, bytes)) {
            read_failure = ReadFailure::GpuWritten;
            return false;
        }
        value = 0;
        std::memcpy(&value, std::bit_cast<const void*>(address), bytes);
        read_failure = ReadFailure::None;
        return true;
    };
    // Each instance's part separately: instances of a draw often read far apart, and one range
    // around all of them made tens of MB resident for a few KB read.
    windows.clear();
    for (u32 i = 0; i < num_instances; ++i) {
        ctx.instance = u64{draw.instance_offset} + i;
        const auto range = Shader::EvalBufferBounds(*bounds, ctx);
        if (!range) {
            switch (read_failure) {
            case ReadFailure::GpuWritten:
                ++stats.value_gpu_written;
                break;
            case ReadFailure::Outside:
                ++stats.value_outside;
                break;
            default:
                ++stats.eval_other;
                break;
            }
            return false;
        }
        const u64 hi = std::min(range->second, size);
        if (range->first < hi) {
            windows.emplace_back(Common::AlignDown(range->first, 4),
                                 std::min(Common::AlignUp(hi, 4), size));
        }
    }
    // Ranges closer than this are taken as one, as each costs a residency and upload check.
    u64 merge_gap = 64ULL << 10;
    std::ranges::sort(windows);
    while (true) {
        BufferWindows merged;
        for (const auto& window : windows) {
            if (!merged.empty() && window.first <= merged.back().second + merge_gap) {
                merged.back().second = std::max(merged.back().second, window.second);
            } else {
                merged.push_back(window);
            }
        }
        windows = std::move(merged);
        if (windows.size() <= 16) {
            break;
        }
        merge_gap *= 4;
    }
    ++stats.windowed;
    stats.ranges += windows.size();
    for (const auto& [lo, hi] : windows) {
        stats.window_bytes += hi - lo;
    }
    return true;
}

void Rasterizer::BindTextures(const Shader::Info& stage, Shader::Backend::Bindings& binding) {
    const u32 first_image_idx = image_infos.size();
    // To emulate storing to explicit mip levels, build a descriptor array with each mip level.
    // Sized for this game's material shaders (up to 16 textures), so no draw allocates here.
    boost::container::small_vector<u32, 16> image_descriptor_array_sizes;

    // The texture set of this stage, as TextureSetMemo keys it: every T# and how it is bound.
    const u32 memo_slot = static_cast<u32>(stage.sw_stage);
    bool memo_eligible = Render::FastPaths::Enabled() && !texture_memo_off &&
                         !Trace::Active() && memo_slot < texture_memos.size() &&
                         !stage.images.empty();
    boost::container::small_vector<u32, 9 * 16> memo_key;
    boost::container::small_vector<VAddr, 16> memo_addresses;
    if (memo_eligible) {
        for (const auto& image_desc : stage.images) {
            if (image_desc.is_written) {
                memo_eligible = false;
                break;
            }
            const auto tsharp = image_desc.GetSharp(stage);
            memo_addresses.push_back(tsharp.Address());
            const auto words = std::bit_cast<std::array<u32, sizeof(tsharp) / 4>>(tsharp);
            memo_key.insert(memo_key.end(), words.begin(), words.end());
            memo_key.push_back(u32{image_desc.is_depth} | u32{image_desc.is_array} << 1 |
                               static_cast<u32>(image_desc.mip_fallback_mode) << 2 |
                               u32{image_desc.constant_mip_index} << 8);
        }
    }
    auto& stage_memos = texture_memos[memo_eligible ? memo_slot : 0];
    // The pair of slots this texture set may be kept in.
    size_t memo_pair = 0;
    if (memo_eligible) {
        u64 h = stage.pgm_hash * 0x9E3779B97F4A7C15ull;
        for (const u32 word : memo_key) {
            h = (h ^ word) * 0x100000001B3ull;
        }
        memo_pair = static_cast<size_t>((h ^ (h >> 29)) % (TextureMemosPerStage / 2));
    }
    TextureSetMemo* found_memo = nullptr;
    bool memo_hit = false;
    bool memo_verify = false;
    if (memo_eligible) {
        const auto usable = [&](const TextureSetMemo& entry) {
            for (size_t i = 0; i < entry.ids.size(); ++i) {
                if (!entry.ids[i]) {
                    continue;
                }
                const auto& image = texture_cache.GetImage(entry.ids[i]);
                if (image.binding.needs_rebind || image.binding.is_target ||
                    image.binding.force_general ||
                    True(image.flags & Render::ImageFlagBits::Dirty) ||
                    image.backing->state.layout != entry.infos[i].imageLayout) {
                    return false;
                }
            }
            return true;
        };
        const u64 generation = texture_cache.ImageGeneration();
        for (size_t way = 0; way < 2; ++way) {
            auto& entry = stage_memos.entries[memo_pair * 2 + way];
            // The images are only looked at once nothing was added or removed over them, which
            // also tells they still exist.
            if (entry.valid && entry.pgm_hash == stage.pgm_hash && entry.key == memo_key &&
                (entry.image_generation == generation ||
                 texture_cache.ImagesUnchangedSince(entry.image_generation, entry.ranges)) &&
                usable(entry)) {
                // Holds as of now, so the next use needn't look at the pages again.
                entry.image_generation = generation;
                found_memo = &entry;
                // The other one of the pair is the less recently used.
                stage_memos.next_victim[memo_pair] = static_cast<u8>(way ^ 1);
                break;
            }
        }
        if (found_memo) {
            ++texture_memo_hits;
            memo_hit = ++texture_memo_check % 64 != 0;
            memo_verify = !memo_hit;
        } else {
            ++texture_memo_misses;
        }
    }
    // A hit is kept in its entry; a miss replaces the less recently used one of its pair, and
    // the other becomes that.
    const auto victim = [&]() -> TextureSetMemo& {
        u8& next = stage_memos.next_victim[memo_pair];
        const u8 way = next & 1;
        next = static_cast<u8>(way ^ 1);
        return stage_memos.entries[memo_pair * 2 + way];
    };
    auto& memo = found_memo ? *found_memo : memo_eligible ? victim() : stage_memos.entries[0];

    u32 num_images{};
    if (memo_hit) {
        for (size_t i = 0; i < memo.ids.size(); ++i) {
            if (const auto image_id = memo.ids[i]) {
                // As FindTexture does: tracked for CPU writes, marked used.
                texture_cache.UpdateImage(image_id);
                texture_cache.GetImage(image_id).binding.is_bound = 1u;
                bound_images.emplace_back(image_id);
            }
            image_infos.push_back(memo.infos[i]);
        }
        image_descriptor_array_sizes.assign(memo.array_sizes.begin(), memo.array_sizes.end());
    } else {
    for (const auto& image_desc : stage.images) {
        const auto tsharp = image_desc.GetSharp(stage);
        const auto data_fmt = tsharp.GetDataFmt();
        const auto num_fmt = tsharp.GetNumberFmt();
        if (tsharp.Address() == 0 || data_fmt == AmdGpu::DataFormat::FormatInvalid) {
            image_bindings[num_images++].image_id = {};
            image_descriptor_array_sizes.push_back(1);
            continue;
        }

        if (!memory->IsValidGpuMapping(tsharp.Address(), 0) ||
            !magic_enum::enum_contains(data_fmt) || !magic_enum::enum_contains(num_fmt)) {
            LOG_WARNING(Render_Vulkan,
                        "Rejecting invalid T# address={:#x}, pitch={}, width={}, "
                        "data_format={}, num_format={}",
                        tsharp.Address(), tsharp.pitch, tsharp.width, static_cast<u32>(data_fmt),
                        static_cast<u32>(num_fmt));
            image_bindings[num_images++].image_id = {};
            image_descriptor_array_sizes.push_back(1);
            continue;
        }

        const Shader::MipStorageFallbackMode mip_fallback_mode = image_desc.mip_fallback_mode;
        const u32 num_bindings = image_desc.NumBindings(stage);

        for (auto i = 0; i < num_bindings; i++) {
            auto& [image_id, desc] = image_bindings[num_images++];
            // Everything the descriptor is built from.
            const u32 flags = u32{image_desc.is_written} | u32{image_desc.is_depth} << 1 |
                              u32{image_desc.is_array} << 2 |
                              static_cast<u32>(mip_fallback_mode) << 3;
            const u32 level = mip_fallback_mode == Shader::MipStorageFallbackMode::ConstantIndex
                                  ? u32{image_desc.constant_mip_index}
                                  : static_cast<u32>(i);
            const auto key = MakeKey(Render::TextureCache::BindingType::Texture, flags,
                                     std::bit_cast<std::array<u32, sizeof(tsharp) / 4>>(tsharp),
                                     std::array<u32, 1>{level});
            image_id = texture_cache.FindImageCached(key, desc, [&](auto& new_desc) {
                std::construct_at(&new_desc, tsharp, image_desc);
                if (mip_fallback_mode == Shader::MipStorageFallbackMode::ConstantIndex) {
                    ASSERT(num_bindings == 1);
                    new_desc.view_info.range.base.level += image_desc.constant_mip_index;
                    new_desc.view_info.range.extent.levels = 1;
                } else if (mip_fallback_mode == Shader::MipStorageFallbackMode::DynamicIndex) {
                    new_desc.view_info.range.base.level += i;
                    new_desc.view_info.range.extent.levels = 1;
                }
            });
            auto* image = &texture_cache.GetImage(image_id);
            if (auto depth_image_id = texture_cache.GetAssociatedDepth(*image)) {
                // If this image has an associated depth image, it's a stencil attachment.
                // Redirect the access to the actual depth-stencil buffer.
                image_id = depth_image_id;
                image = &texture_cache.GetImage(image_id);
            }
            if (image->binding.is_bound) {
                // The image is already bound. In case if it is about to be used as storage we
                // need to force general layout on it.
                image->binding.force_general |= image_desc.is_written;
            }
            image->binding.is_bound = 1u;
        }

        image_descriptor_array_sizes.push_back(num_bindings);
    }

    // Second pass to re-bind images that were updated after binding
    for (u32 i = 0; i < num_images; ++i) {
        auto& [image_id, desc] = image_bindings[i];
        bool is_storage = desc.type == Render::TextureCache::BindingType::Storage;
        if (!image_id) {
            image_infos.emplace_back(VK_NULL_HANDLE, VK_NULL_HANDLE, vk::ImageLayout::eGeneral);
            if (Trace::Active()) {
                trace_resources +=
                    fmt::format("\n    {:#x} image{} NULL (no address or invalid T#)",
                                stage.pgm_hash, i);
            }
        } else {
            if (auto& old_image = texture_cache.GetImage(image_id);
                old_image.binding.needs_rebind) {
                old_image.binding = {};
                image_id = texture_cache.FindImage(desc);
            }

            bound_images.emplace_back(image_id);

            auto& image = texture_cache.GetImage(image_id);
            if (image.usage.render_target || image.usage.depth_target) {
                if (const auto name = Trace::ImageToDump(image.info.guest_address)) {
                    texture_cache.DumpForTrace(image_id, *name, Trace::image_folder);
                }
            }
            auto& image_view = texture_cache.FindTexture(image_id, desc);
            const auto binding = image.binding;

            // The image is either bound as storage in a separate descriptor or bound as render
            // target in feedback loop. Depth images are excluded because they can't be bound as
            // storage and feedback loop doesn't make sense for them
            if ((binding.force_general || binding.is_target) && !image.info.props.is_depth) {
                if (instance.IsAttachmentFeedbackLoopLayoutSupported() && image.binding.is_target) {
                    if (FeedbackKept(image)) {
                        ++feedback_kept;
                    } else {
                        ++feedback_barriers;
                        needs_barrier |= runtime.Transit(
                            &image, vk::ImageLayout::eAttachmentFeedbackLoopOptimalEXT,
                            vk::PipelineStageFlagBits2::eAllGraphics,
                            vk::AccessFlagBits2::eShaderRead);
                    }
                } else {
                    needs_barrier |= runtime.Transit(
                        &image, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eAllCommands,
                        vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
                        desc.view_info.range);
                }
            } else {
                if (is_storage) {
                    needs_barrier |= runtime.Transit(
                        &image, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eAllCommands,
                        vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
                        desc.view_info.range);
                } else if (image.info.props.is_depth && binding.is_target &&
                           InStencilAttachmentLayout(image) && DepthStencilKeep() &&
                           LiverpoolToVK::IsFormatDepthCompatible(image_view.info.format)) {
                    // Its own depth, read-only in this layout: visible to shaders since the
                    // barrier into it (BeginRendering).
                } else {
                    // The read-only depth layout is the one BeginRendering gives a depth target
                    // it doesn't write, so a draw sampling its own depth needs no barrier.
                    const auto new_layout =
                        !image.info.props.is_depth ? vk::ImageLayout::eShaderReadOnlyOptimal
                        : image.info.props.has_stencil
                            ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                            : vk::ImageLayout::eDepthReadOnlyOptimal;
                    needs_barrier |= runtime.Transit(
                        &image, new_layout, vk::PipelineStageFlagBits2::eAllCommands,
                        vk::AccessFlagBits2::eShaderRead, desc.view_info.range);
                }
            }
            image.usage.storage |= is_storage;
            image.usage.texture |= !is_storage;

            image_infos.emplace_back(VK_NULL_HANDLE, *image_view.image_view,
                                     image.backing->state.layout);
            if (Trace::Active()) {
                trace_resources += fmt::format(
                    "\n    {:#x} image{} {} {} view mip {}+{} layer {}+{}", stage.pgm_hash, i,
                    is_storage ? "write" : "read", TraceImage(image),
                    desc.view_info.range.base.level, desc.view_info.range.extent.levels,
                    desc.view_info.range.base.layer, desc.view_info.range.extent.layers);
            }
        }
    }

    if (memo_verify) {
        // Every so often a hit is made the full way too; a difference turns the memo off.
        bool same = memo.infos.size() == num_images;
        for (u32 i = 0; same && i < num_images; ++i) {
            same = memo.ids[i] == image_bindings[i].image_id &&
                   memo.infos[i] == image_infos[first_image_idx + i];
        }
        if (!same) {
            texture_memo_off = true;
            LOG_ERROR(Render_Vulkan,
                      "Fast paths: a reused texture set of shader {:#x} differed from the one "
                      "made in full; texture set reuse is off for this session",
                      stage.pgm_hash);
        }
    }
    if (memo_eligible) {
        // Kept only if no image of it went to a layout for writing or feedback in this draw.
        memo.valid = std::ranges::none_of(
            std::span{image_bindings}.first(num_images), [&](const auto& image_binding) {
                if (!image_binding.image_id) {
                    return false;
                }
                const auto& image = texture_cache.GetImage(image_binding.image_id);
                return image.binding.is_target || image.binding.force_general;
            });
        memo.pgm_hash = stage.pgm_hash;
        memo.image_generation = texture_cache.ImageGeneration();
        memo.key = memo_key;
        memo.ids.clear();
        memo.infos.clear();
        memo.ranges.clear();
        for (u32 i = 0; i < num_images; ++i) {
            memo.ids.push_back(image_bindings[i].image_id);
            memo.infos.push_back(image_infos[first_image_idx + i]);
            if (const auto image_id = image_bindings[i].image_id) {
                const auto& info = texture_cache.GetImage(image_id).info;
                memo.ranges.emplace_back(info.guest_address, info.guest_size);
            }
        }
        for (const VAddr address : memo_addresses) {
            if (address != 0) {
                memo.ranges.emplace_back(address, 1);
            }
        }
        memo.array_sizes.assign(image_descriptor_array_sizes.begin(),
                                image_descriptor_array_sizes.end());
    }
    } // Not reused.

    u32 image_info_idx = first_image_idx;
    u32 image_binding_idx = 0;
    for (u32 array_size : image_descriptor_array_sizes) {
        const auto& [_, desc] = image_bindings[image_binding_idx];
        // A reused set has no storage images, and image_bindings still holds another stage's.
        const bool is_storage =
            !memo_hit && desc.type == Render::TextureCache::BindingType::Storage;
        auto& set_write = set_writes[set_write_index++];
        set_write.dstSet = VK_NULL_HANDLE;
        set_write.dstBinding = binding.unified;
        set_write.dstArrayElement = 0;
        set_write.descriptorCount = array_size;
        set_write.descriptorType =
            is_storage ? vk::DescriptorType::eStorageImage : vk::DescriptorType::eSampledImage;
        set_write.pImageInfo = &image_infos[image_info_idx];

        image_info_idx += array_size;
        image_binding_idx += array_size;
        binding.unified += array_size;
    }

    for (const auto& sampler : stage.samplers) {
        auto ssharp = sampler.GetSharp(stage);
        if (!ssharp.Valid() || (ssharp.border_color_type.Value() == AmdGpu::BorderColor::Custom &&
                                liverpool->ActiveRegs().ta_bc_base.Address() == 0)) {
            LOG_WARNING(Render_Vulkan,
                        "Rejecting invalid S# max_aniso={}, filter_mode={}, mip_filter={}, "
                        "border_color_type={}, border_color_base={:#x}",
                        static_cast<u32>(ssharp.max_aniso.Value()),
                        static_cast<u32>(ssharp.filter_mode.Value()),
                        static_cast<u32>(ssharp.mip_filter.Value()),
                        static_cast<u32>(ssharp.border_color_type.Value()),
                        liverpool->ActiveRegs().ta_bc_base.Address());
            ssharp = AmdGpu::Sampler{};
        }
        const auto vk_sampler =
            texture_cache.GetSampler(ssharp, liverpool->ActiveRegs().ta_bc_base, sampler.is_depth);
        if (Trace::Active()) {
            // The S# as the game set it: water shadow streaks (11-13) compared against the
            // deferred sun shadow's sampler of the same atlas.
            trace_resources += fmt::format(
                "\n    {:#x} sampler clamp {} {} {} border {} ptr {} compare {} depth {} filter "
                "{}/{} mip {} lod {:.2f}-{:.2f} bias {:.2f}",
                stage.pgm_hash, static_cast<u32>(ssharp.clamp_x.Value()),
                static_cast<u32>(ssharp.clamp_y.Value()), static_cast<u32>(ssharp.clamp_z.Value()),
                static_cast<u32>(ssharp.border_color_type.Value()),
                static_cast<u32>(ssharp.border_color_ptr.Value()),
                static_cast<u32>(ssharp.depth_compare_func.Value()), sampler.is_depth,
                static_cast<u32>(ssharp.xy_mag_filter.Value()),
                static_cast<u32>(ssharp.xy_min_filter.Value()),
                static_cast<u32>(ssharp.mip_filter.Value()), ssharp.MinLod(), ssharp.MaxLod(),
                ssharp.LodBias());
        }
        image_infos.emplace_back(vk_sampler, VK_NULL_HANDLE, vk::ImageLayout::eGeneral);
        auto& set_write = set_writes[set_write_index++];
        set_write.dstSet = VK_NULL_HANDLE;
        set_write.dstBinding = binding.unified++;
        set_write.dstArrayElement = 0;
        set_write.descriptorCount = 1;
        set_write.descriptorType = vk::DescriptorType::eSampler;
        set_write.pImageInfo = &image_infos.back();
    }
}

bool Rasterizer::RenderMemoMatches(const GraphicsPipeline* pipeline) {
    if (render_memo.pass == 0 || render_memo.pass != scheduler.OpenRenderPass() ||
        render_memo.meta_clear_generation != texture_cache.MetaClearGeneration()) {
        return false;
    }
    const auto& key = pipeline->GetGraphicsKey();
    const u32 num_color = std::bit_width(key.mrt_mask);
    const auto& regs = liverpool->ActiveRegs();
    if (num_color != render_memo.num_color ||
        std::bit_cast<u32>(regs.depth_control) != render_memo.depth_control ||
        std::bit_cast<u32>(regs.depth_render_control) != render_memo.depth_render_control) {
        return false;
    }
    // Targets must be the same and untouched since: not sampled by this draw (feedback loop),
    // not to be looked up again, nothing written to them by the CPU to upload.
    const auto usable = [&](Render::ImageId image_id) {
        const auto& image = texture_cache.GetImage(image_id);
        return !image.binding.is_bound && !image.binding.needs_rebind &&
               False(image.flags & Render::ImageFlagBits::Dirty);
    };
    for (u32 cb = 0; cb < num_color; ++cb) {
        const auto& [image_id, desc] = cb_descs[cb];
        if (image_id != render_memo.color_ids[cb] ||
            key.color_samples[cb] != render_memo.color_samples[cb]) {
            return false;
        }
        if (image_id && (desc.view_info != render_memo.color_views[cb] || !usable(image_id))) {
            return false;
        }
    }
    const auto& [depth_id, depth_desc] = db_desc;
    if (depth_id != render_memo.depth_id) {
        return false;
    }
    if (depth_id && (depth_desc.view_info != render_memo.depth_view || !usable(depth_id))) {
        return false;
    }
    // A depth target may have stayed in or gone to another layout since (DepthStencilKeep).
    if (depth_id && texture_cache.GetImage(depth_id).backing->state.layout !=
                        render_memo.state.depth_stencil_attachment.image_layout) {
        return false;
    }
    // Images added or removed since only matter over the targets' memory: a target freed and
    // its slot taken by another image would show there, as both change their pages' stamps.
    const u64 generation = texture_cache.ImageGeneration();
    if (render_memo.image_generation != generation) {
        boost::container::small_vector<std::pair<VAddr, u64>, 9> ranges;
        for (u32 cb = 0; cb < num_color; ++cb) {
            if (const auto image_id = cb_descs[cb].image_id) {
                const auto& info = texture_cache.GetImage(image_id).info;
                ranges.emplace_back(info.guest_address, info.guest_size);
            }
        }
        if (depth_id) {
            const auto& info = texture_cache.GetImage(depth_id).info;
            ranges.emplace_back(info.guest_address, info.guest_size);
        }
        if (!texture_cache.ImagesUnchangedSince(render_memo.image_generation, ranges)) {
            return false;
        }
        render_memo.image_generation = generation;
    }
    return true;
}

void Rasterizer::RememberRenderState(const GraphicsPipeline* pipeline, const RenderState& state) {
    if (const u64 frame = Common::Perf::FrameNumber(); frame >= render_memo_log_frame + 450) {

        if (render_memo_hits + render_memo_misses != 0) {
            LOG_INFO(Render_Vulkan,
                     "Fast paths: render state reused for {:.1f}% of draws, texture sets for "
                     "{:.1f}% of shader stages binding textures, dynamic state for {:.1f}% of "
                     "draws",
                     100.0 * render_memo_hits / (render_memo_hits + render_memo_misses),
                     100.0 * texture_memo_hits /
                         std::max<u64>(texture_memo_hits + texture_memo_misses, 1),
                     100.0 * dynamic_state_hits /
                         std::max<u64>(dynamic_state_hits + dynamic_state_misses, 1));

        }
        dynamic_state_hits = dynamic_state_misses = 0;
        render_memo_hits = render_memo_misses = 0;
        texture_memo_hits = texture_memo_misses = 0;
        if (auto& s = buffer_window_stats;
            s.windowed + s.no_bounds + s.no_draw + s.index_unreadable + s.value_gpu_written +
            s.value_outside + s.eval_other) {
            const double windowed = static_cast<double>(std::max<u64>(s.windowed, 1));
            LOG_INFO(Render_Vulkan,
                     "Buffer windows: {} huge read bindings bound by the parts read ({:.1f} "
                     "ranges, {:.1f} KB on average; {} of them by the 16-bit index range as the "
                     "index buffer was GPU-written or too big); whole: {} shader not bounded, {} "
                     "not a draw it applies to, {} 32-bit index buffer GPU-written or too big, {} "
                     "values in GPU-written memory, {} values outside their buffer, {} not "
                     "boundable",
                     s.windowed, s.ranges / windowed, s.window_bytes / 1024.0 / windowed,
                     s.index_type_bounded, s.no_bounds, s.no_draw, s.index_unreadable,
                     s.value_gpu_written, s.value_outside, s.eval_other);
            s = {};
        }
        render_memo_log_frame = frame;
    }
    if (render_memo_hit) {
        // A submit in between may have begun the same pass anew.
        render_memo.pass = scheduler.OpenRenderPass();
        return;
    }
    if (!render_memo_candidate) {
        render_memo.pass = 0;
        return;
    }
    const auto& key = pipeline->GetGraphicsKey();
    const auto& regs = liverpool->ActiveRegs();
    render_memo.pass = scheduler.OpenRenderPass();
    render_memo.image_generation = texture_cache.ImageGeneration();
    render_memo.meta_clear_generation = texture_cache.MetaClearGeneration();
    render_memo.num_color = std::bit_width(key.mrt_mask);
    for (u32 cb = 0; cb < render_memo.num_color; ++cb) {
        render_memo.color_ids[cb] = cb_descs[cb].image_id;
        render_memo.color_views[cb] = cb_descs[cb].desc.view_info;
        render_memo.color_samples[cb] = key.color_samples[cb];
    }
    render_memo.depth_id = db_desc.first;
    render_memo.depth_view = db_desc.second.view_info;
    render_memo.depth_control = std::bit_cast<u32>(regs.depth_control);
    render_memo.depth_render_control = std::bit_cast<u32>(regs.depth_render_control);
    render_memo.state = state;
}

RenderState Rasterizer::BeginRendering(const GraphicsPipeline* pipeline) {
    if (Dlss::HudLayerActive()) [[unlikely]] {
        const auto& hud_regs = liverpool->ActiveRegs();
        if ((pipeline->GetGraphicsKey().mrt_mask & 1) != 0 &&
            hud_regs.color_buffers[0].Address() ==
                Dlss::g_hud_layer_addr.load(std::memory_order_relaxed)) {
            Dlss::g_hud_passes.fetch_add(1, std::memory_order_relaxed);
            if (db_desc.first) {
                Dlss::g_hud_passes_depth.fetch_add(1, std::memory_order_relaxed);
            }
            if (hud_regs.IsClipDisabled()) {
                Dlss::g_hud_passes_noclip.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    render_memo_hit = false;
    render_memo_candidate = false;
    bool verify_memo = false;
    if (Render::FastPaths::Enabled() && !render_memo_off && !HudBlocksFastPaths()) {
        if (RenderMemoMatches(pipeline)) {
            ++render_memo_hits;
            if (++render_memo_check % 64 != 0) {
                render_memo_hit = true;
                attachment_feedback_loop = false;
                return render_memo.state;
            }
            verify_memo = true;
        } else {
            ++render_memo_misses;
        }
    }
    attachment_feedback_loop = false;
    // Targets only read by a draw take read-only accesses, and a depth target stays writable
    // between draws, so reads share layouts without barriers (see SharedReads in image.cpp).
    static const bool shared_reads_env = [] {
        const char* env = std::getenv("INFAMOUS_SHARED_READS");
        return !(env && env[0] == '0');
    }();
    const bool shared_reads =
        shared_reads_env && Render::FastPaths::Enabled() && AB_TEST_ON("shared_reads");
    const auto& regs = liverpool->ActiveRegs();
    const auto& key = pipeline->GetGraphicsKey();
    RenderState state;
    state.width = instance.GetMaxFramebufferWidth();
    state.height = instance.GetMaxFramebufferHeight();
    state.num_layers = std::numeric_limits<u16>::max();
    state.num_color_attachments = std::bit_width(key.mrt_mask);
    for (auto cb = 0u; cb < state.num_color_attachments; ++cb) {
        auto& [image_id, desc] = cb_descs[cb];
        if (!image_id) {
            state.color_attachments[cb] = {};
            continue;
        }
        auto* image = &texture_cache.GetImage(image_id);
        if (image->binding.needs_rebind) {
            image_id = bound_images.emplace_back(texture_cache.FindImage(desc));
            image = &texture_cache.GetImage(image_id);
        }
        texture_cache.UpdateImage(image_id);
        runtime.SetBackingSamples(image, key.color_samples[cb]);
        const auto& image_view = texture_cache.FindRenderTarget(image_id, desc);
        const auto slice = image_view.info.range.base.layer;
        const auto mip = image_view.info.range.base.level;

        const auto& col_buf = regs.color_buffers[cb];
        const bool is_clear = texture_cache.IsMetaCleared(col_buf.CmaskAddress(), slice);
        texture_cache.TouchMeta(col_buf.CmaskAddress(), slice, false);

        if (image->binding.is_bound) {
            ASSERT_MSG(!image->binding.force_general,
                       "Having image both as storage and render target is unsupported");
            const bool kept = FeedbackKept(*image);
            if (!kept) {
            runtime.FlushBarriers();
            // Sampled and attached but not written (write mask 0): only reads, which share the
            // feedback layout without a barrier between the draws.
            vk::AccessFlags2 access = vk::AccessFlagBits2::eColorAttachmentRead;
            if (!shared_reads || key.write_masks[cb]) {
                access |= vk::AccessFlagBits2::eColorAttachmentWrite;
            }
            needs_barrier |=
                runtime.Transit(image,
                                instance.IsAttachmentFeedbackLoopLayoutSupported()
                                    ? vk::ImageLayout::eAttachmentFeedbackLoopOptimalEXT
                                    : vk::ImageLayout::eGeneral,
                                vk::PipelineStageFlagBits2::eColorAttachmentOutput, access);
            }
            image->feedback_epoch =
                DrawPipe::OnStageB() ? pipe_flush_epoch : liverpool->GuestFlushEpoch();
            attachment_feedback_loop = true;
        } else {
            needs_barrier |= runtime.Transit(image, vk::ImageLayout::eColorAttachmentOptimal,
                                             vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                             vk::AccessFlagBits2::eColorAttachmentWrite |
                                                 vk::AccessFlagBits2::eColorAttachmentRead,
                                             desc.view_info.range);
        }

        state.width = std::min<u32>(state.width, std::max(image->info.size.width >> mip, 1u));
        state.height = std::min<u32>(state.height, std::max(image->info.size.height >> mip, 1u));
        state.num_layers = std::min<u32>(state.num_layers, image_view.info.range.extent.layers);

        const auto clear_value =
            is_clear ? LiverpoolToVK::ColorBufferClearValue(col_buf) : vk::ClearValue{};
        auto& attachment = state.color_attachments[cb];
        attachment.image_view = *image_view.image_view;
        attachment.image_layout = image->backing->state.layout;
        attachment.clear_value = clear_value.color.uint32;
        attachment.is_clear = is_clear;

        image->usage.render_target = 1u;
    }
    for (u32 cb = state.num_color_attachments; cb < state.color_attachments.size(); ++cb) {
        state.color_attachments[cb] = {};
    }

    if (auto image_id = db_desc.first; image_id) {
        auto& desc = db_desc.second;
        const auto htile_address = regs.depth_htile_data_base.GetAddress();
        const auto& image_view = texture_cache.FindDepthTarget(image_id, desc);
        auto& image = texture_cache.GetImage(image_id);

        const auto slice = image_view.info.range.base.layer;
        const bool is_depth_clear =
            (regs.depth_render_control.depth_clear_enable && regs.depth_control.depth_enable &&
             regs.depth_control.depth_write_enable) ||
            texture_cache.IsMetaCleared(htile_address, slice);
        const bool is_stencil_clear = regs.depth_render_control.stencil_clear_enable;
        texture_cache.TouchMeta(htile_address, slice, false);
        ASSERT(desc.view_info.range.extent.levels == 1 && !image.binding.needs_rebind);

        const bool has_stencil = image.info.props.has_stencil;
        // Stencil writes can be enabled while depth writes are off.
        const bool stencil_write =
            has_stencil && regs.depth_control.stencil_enable && !desc.view_info.is_storage;
        const auto writable_layout = has_stencil ? vk::ImageLayout::eDepthStencilAttachmentOptimal
                                                 : vk::ImageLayout::eDepthAttachmentOptimal;
        // A draw that neither writes nor samples the depth target keeps it in the writable layout
        // it is in: switching layouts between depth-writing and depth-testing-only draws ended
        // the render pass each time.
        const bool keep_writable = shared_reads && !image.binding.is_bound &&
                                   image.backing->state.layout == writable_layout;
        const bool stencil_keep_on = shared_reads && DepthStencilKeep();
        const bool keep_stencil_layout = stencil_keep_on && !desc.view_info.is_storage &&
                                         !is_depth_clear && !is_stencil_clear &&
                                         InStencilAttachmentLayout(image);
        constexpr auto StencilLayout = vk::ImageLayout::eDepthReadOnlyStencilAttachmentOptimal;
        const auto new_layout = desc.view_info.is_storage || keep_writable ? writable_layout
                          : stencil_write || keep_stencil_layout ? StencilLayout
                          : has_stencil   ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                                          : vk::ImageLayout::eDepthReadOnlyOptimal;
        const bool read_only = new_layout == vk::ImageLayout::eDepthStencilReadOnlyOptimal ||
                               new_layout == vk::ImageLayout::eDepthReadOnlyOptimal;
        vk::AccessFlags2 access = vk::AccessFlagBits2::eDepthStencilAttachmentRead;
        if (!read_only || !shared_reads) {
            access |= vk::AccessFlagBits2::eDepthStencilAttachmentWrite;
        }
        vk::PipelineStageFlags2 stages = vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                                         vk::PipelineStageFlagBits2::eLateFragmentTests;
        if (stencil_keep_on && new_layout == StencilLayout) {
            // Draws sample its depth in this layout without a barrier of their own.
            stages |= vk::PipelineStageFlagBits2::eAllGraphics;
            access |= vk::AccessFlagBits2::eShaderRead;
        }
        // Still the attachment of the open pass, in this layout: only the stencil is written, and
        // draws of a pass see each other's in order. A barrier (write access is never current)
        // would end the pass at every full draw.
        const auto& open_depth = scheduler.GetRenderState().depth_stencil_attachment;
        const bool open_in_layout = keep_stencil_layout && scheduler.OpenRenderPass() != 0 &&
                                    open_depth.image_view == *image_view.image_view &&
                                    open_depth.image_layout == StencilLayout;
        if (!open_in_layout) {
            needs_barrier |= runtime.Transit(&image, new_layout, stages, access,
                                             desc.view_info.range);
        }

        state.width = std::min<u32>(state.width, image.info.size.width);
        state.height = std::min<u32>(state.height, image.info.size.height);
        state.num_layers = std::min<u32>(state.num_layers, image_view.info.range.extent.layers);

        auto& attachment = state.depth_stencil_attachment;
        attachment.image_view = *image_view.image_view;
        attachment.image_layout = image.backing->state.layout;
        attachment.clear_value = {};
        attachment.is_clear = 0;

        if (regs.depth_buffer.DepthValid()) {
            attachment.clear_value[0] = is_depth_clear ? std::bit_cast<u32>(regs.depth_clear) : 0u;
            attachment.has_depth = true;
            attachment.depth_clear = is_depth_clear;
        }
        if (regs.depth_buffer.StencilValid()) {
            attachment.clear_value[1] = is_stencil_clear ? regs.stencil_clear : 0u;
            attachment.has_stencil = true;
            attachment.stencil_clear = is_stencil_clear;
        }

        image.usage.depth_target = true;
    } else {
        state.depth_stencil_attachment = {};
    }

    if (state.num_layers == std::numeric_limits<u16>::max()) {
        state.num_layers = 1;
    }
    if (hud_redirect) {
        // Into the output size HUD targets (UpdateHudRedirect) instead of the game's.
        auto& color = state.color_attachments[0];
        color.image_view = hud_draw_view ? hud_draw_view : hud_color_view;
        color.image_layout = vk::ImageLayout::eColorAttachmentOptimal;
        color.is_clear = false;
        color.clear_value = {};
        auto& depth = state.depth_stencil_attachment;
        if (depth.image_view) {
            depth.image_view = hud_depth_view;
            depth.image_layout = hud_has_stencil ? vk::ImageLayout::eDepthStencilAttachmentOptimal
                                                 : vk::ImageLayout::eDepthAttachmentOptimal;
        }
        state.width = hud_size.width;
        state.height = hud_size.height;
        state.num_layers = 1;
        static_cast<Dlss::Upscaler*>(hud_upscaler)->HudDrawn();
        // The HUD targets are outside the texture cache's tracking: a new pass on them waits for
        // the one before (the depth reset, or a HUD pass a barrier split).
        const auto& open = scheduler.GetRenderState();
        const bool same_pass = scheduler.OpenRenderPass() != 0 && open.num_color_attachments > 0 &&
                               open.color_attachments[0].image_view == color.image_view;
        if (!same_pass) {
            scheduler.EndRendering();
            constexpr auto stages = vk::PipelineStageFlagBits2::eColorAttachmentOutput |
                                    vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                                    vk::PipelineStageFlagBits2::eLateFragmentTests;
            const vk::MemoryBarrier2 barrier{
                .srcStageMask = stages,
                .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite |
                                 vk::AccessFlagBits2::eDepthStencilAttachmentWrite,
                .dstStageMask = stages,
                .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentRead |
                                 vk::AccessFlagBits2::eColorAttachmentWrite |
                                 vk::AccessFlagBits2::eDepthStencilAttachmentRead |
                                 vk::AccessFlagBits2::eDepthStencilAttachmentWrite,
            };
            scheduler.Cmd().pipelineBarrier2(vk::DependencyInfo{
                .memoryBarrierCount = 1,
                .pMemoryBarriers = &barrier,
            });
        }
    }

    if (verify_memo && !(state == render_memo.state)) {
        render_memo_off = true;
        const auto& memo = render_memo.state;
        LOG_ERROR(Render_Vulkan,
                  "Fast paths: a reused render state differed from the one made in full "
                  "(colors {} vs {}, depth view {} vs {}, size {}x{} vs {}x{}); render state "
                  "reuse is off for this session",
                  memo.num_color_attachments, state.num_color_attachments,
                  reinterpret_cast<const void*>(static_cast<VkImageView>(
                      memo.depth_stencil_attachment.image_view)),
                  reinterpret_cast<const void*>(static_cast<VkImageView>(
                      state.depth_stencil_attachment.image_view)),
                  memo.width, memo.height, state.width, state.height);
    }
    // States with clears differ for the next draw, which loads what this one cleared.
    render_memo_candidate =
        !attachment_feedback_loop && !state.depth_stencil_attachment.depth_clear &&
        !state.depth_stencil_attachment.stencil_clear &&
        std::ranges::none_of(std::span{state.color_attachments}.first(state.num_color_attachments),
                             [](const auto& attachment) { return attachment.is_clear; });
    // A memo of the HUD targets would come back for the game's own target later.
    render_memo_candidate = render_memo_candidate && !hud_redirect;
    return state;
}

void Rasterizer::Resolve() {
    const auto& mrt0_hint = liverpool->ActiveCbExtent(0);
    const auto& mrt1_hint = liverpool->ActiveCbExtent(1);
    Render::TextureCache::ImageDesc mrt0_desc{liverpool->ActiveRegs().color_buffers[0], mrt0_hint};
    Render::TextureCache::ImageDesc mrt1_desc{liverpool->ActiveRegs().color_buffers[1], mrt1_hint};
    auto& mrt0_image = texture_cache.GetImage(texture_cache.FindImage(mrt0_desc, true));
    auto& mrt1_image = texture_cache.GetImage(texture_cache.FindImage(mrt1_desc, true));

    ScopeMarkerBegin(fmt::format("Resolve:MRT0={:#x}:MRT1={:#x}",
                                 liverpool->ActiveRegs().color_buffers[0].Address(),
                                 liverpool->ActiveRegs().color_buffers[1].Address()));
    runtime.ResolveImage(&mrt0_image, &mrt1_image, mrt0_desc.view_info.range,
                         mrt1_desc.view_info.range);
    ScopeMarkerEnd();
}

void Rasterizer::DepthStencilCopy(bool is_depth, bool is_stencil) {
    auto& regs = liverpool->ActiveRegs();

    auto read_desc = Render::TextureCache::ImageDesc(
        regs.depth_buffer, regs.depth_view, regs.depth_control,
        regs.depth_htile_data_base.GetAddress(), liverpool->ActiveDbExtent(), false);
    auto write_desc = Render::TextureCache::ImageDesc(
        regs.depth_buffer, regs.depth_view, regs.depth_control,
        regs.depth_htile_data_base.GetAddress(), liverpool->ActiveDbExtent(), true);

    auto& read_image = texture_cache.GetImage(texture_cache.FindImage(read_desc));
    auto& write_image = texture_cache.GetImage(texture_cache.FindImage(write_desc));

    Render::SubresourceRange sub_range;
    sub_range.base.layer = liverpool->ActiveRegs().depth_view.slice_start;
    sub_range.extent.layers = liverpool->ActiveRegs().depth_view.NumSlices() - sub_range.base.layer;

    ScopeMarkerBegin(fmt::format(
        "DepthStencilCopy:DR={:#x}:SR={:#x}:DW={:#x}:SW={:#x}", regs.depth_buffer.DepthAddress(),
        regs.depth_buffer.StencilAddress(), regs.depth_buffer.DepthWriteAddress(),
        regs.depth_buffer.StencilWriteAddress()));

    runtime.CopyDepthStencil(&read_image, &write_image, sub_range);

    ScopeMarkerEnd();
}

void Rasterizer::FillBuffer(VAddr address, u32 num_bytes, u32 value, bool is_gds) {
    ordered_epoch.fetch_add(1, std::memory_order_release);
    memory_epoch.fetch_add(1, std::memory_order_release);
    ASSERT_MSG(address % 4 == 0 && num_bytes % 4 == 0,
               "FillBuffer address and size must be a multiple of 4 bytes");
    if (!is_gds) {
        texture_cache.ClearMeta(address);
        if (!buffer_cache.IsRegionGpuModified(address, num_bytes)) {
            u32* buffer = std::bit_cast<u32*>(address);
            std::fill(buffer, buffer + (num_bytes / sizeof(u32)), value);
            return;
        }
    }
    const auto [buffer, offset] = [&] -> std::pair<const Render::Buffer*, u64> {
        if (is_gds) {
            return {buffer_cache.GetGdsBuffer(), address};
        }
        return buffer_cache.ObtainBuffer(address, num_bytes, true);
    }();
    runtime.FillBuffer(buffer, offset, num_bytes, value);
}

/// DMA copies in host memory from this size on mark their destination at once (CopyBuffer).
static constexpr u32 LargeDmaCopy = 64u << 10;

void Rasterizer::CopyBuffer(VAddr dst, VAddr src, u32 num_bytes, bool dst_gds, bool src_gds) {
    ordered_epoch.fetch_add(1, std::memory_order_release);
    memory_epoch.fetch_add(1, std::memory_order_release);
    if (!dst_gds && !buffer_cache.IsRegionGpuModified(dst, num_bytes)) {
        if (!src_gds && !buffer_cache.IsRegionGpuModified(src, num_bytes) &&
            !texture_cache.FindImageFromRange(src, num_bytes)) {
            // Both buffers were not transferred to GPU yet. Can safely copy in host memory.
            if (num_bytes >= LargeDmaCopy) {
                // Written into memory textures are made from, a large copy faulted on each of
                // its pages, every fault marking it for upload again: 31000 faults a frame while
                // inFAMOUS Second Son copied in lighting for a new time of day. It is marked
                // once instead, and copied on several threads.
                InvalidateMemory(dst, num_bytes, false);
                Render::CopyPool::Instance().Copy(memory, src, std::bit_cast<u8*>(dst),
                                                     num_bytes);
                return;
            }
            std::memcpy(std::bit_cast<void*>(dst), std::bit_cast<void*>(src), num_bytes);
            return;
        }
    }
    texture_cache.InvalidateMemoryFromGPU(dst, num_bytes);
    const auto* gds_buffer = buffer_cache.GetGdsBuffer();
    const auto [src_buffer, src_offset] = [&] -> std::pair<const Render::Buffer*, u64> {
        if (src_gds) {
            return {gds_buffer, src};
        }
        return buffer_cache.ObtainBuffer(src, num_bytes, false, true);
    }();
    const auto [dst_buffer, dst_offset] = [&] -> std::pair<const Render::Buffer*, u64> {
        if (dst_gds) {
            return {gds_buffer, dst};
        }
        return buffer_cache.ObtainBuffer(dst, num_bytes, true, true);
    }();
    const vk::BufferCopy copy = {
        .srcOffset = src_offset,
        .dstOffset = dst_offset,
        .size = num_bytes,
    };
    runtime.CopyBuffer(src_buffer, dst_buffer, std::span{&copy, 1});
}

u32 Rasterizer::ReadDataFromGds(u32 gds_offset) {
    auto* gds_buf = buffer_cache.GetGdsBuffer();
    u32 value;
    std::memcpy(&value, gds_buf->mapped_data.data() + gds_offset, sizeof(u32));
    return value;
}

bool Rasterizer::InvalidateMemory(VAddr addr, u64 size, bool assume_locks) {
    memory_epoch.fetch_add(1, std::memory_order_release);
    if (!IsMapped(addr, size)) {
        // Not GPU mapped memory, can skip invalidation logic entirely.
        return false;
    }
    {
        Common::Perf::ScopedStall stall{Common::Perf::Stall::FaultBuffers};
        buffer_cache.InvalidateMemory(addr, size, assume_locks);
    }
    // Most faults are on buffers. With the draw pipeline, a game thread taking the cache's lock
    // for them waited for the draw recording thread, which holds it for every draw: the game's
    // main thread spent two thirds of its time in faults. Images are counted on their pages
    // before they are tracked, so pages without any can't be one's.
    const VAddr pages_start = Render::PageManager::GetPageAddr(addr);
    const VAddr pages_end = Render::PageManager::GetNextPageAddr(addr + size - 1);
    if (draw_pipe && !texture_cache.MayHaveImages(pages_start, pages_end - pages_start)) {
        return true;
    }
    Common::Perf::ScopedStall stall{Common::Perf::Stall::FaultImages};
    const auto cache_lock = LockCacheForGameThread();
    texture_cache.InvalidateMemory(addr, size);
    return true;
}

void Rasterizer::InvalidateBuffersAhead(VAddr addr, u64 size) {
    memory_epoch.fetch_add(1, std::memory_order_release);
    // Memory the GPU modified would have to be read back first, which costs more than the faults
    // this saves. Images watch their pages separately, so writes to them still fault.
    if (!IsMapped(addr, size) || buffer_cache.IsRegionGpuModified(addr, size)) {
        return;
    }
    buffer_cache.InvalidateMemory(addr, size);
}

bool Rasterizer::ReadMemory(VAddr addr, u64 size, bool assume_locks) {
    if (!IsMapped(addr, size)) {
        // Not GPU mapped memory, can skip invalidation logic entirely.
        return false;
    }
    buffer_cache.ReadMemory(addr, size, false, assume_locks);
    return true;
}

void Rasterizer::OnBackingWritten(VAddr addr, u64 size) {
    ordered_epoch.fetch_add(1, std::memory_order_release);
    memory_epoch.fetch_add(1, std::memory_order_release);
    buffer_cache.OnBackingWritten(addr, size);
}

bool Rasterizer::IsMapped(VAddr addr, u64 size) {
    if (size == 0) {
        // There is no memory, so not mapped.
        return false;
    }
    if (static_cast<u64>(addr) > std::numeric_limits<u64>::max() - size) {
        // Memory range wrapped the address space, cannot be mapped.
        return false;
    }
    const auto range = decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);

    Common::RecursiveSharedLock lock{mapped_ranges_mutex};
    return boost::icl::contains(mapped_ranges, range);
}

void Rasterizer::MapMemory(VAddr addr, u64 size) {
    ordered_epoch.fetch_add(1, std::memory_order_release);
    memory_epoch.fetch_add(1, std::memory_order_release);
    {
        std::scoped_lock lock{mapped_ranges_mutex};
        mapped_ranges += decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);
    }
}

void Rasterizer::RegisterMemory(VAddr addr, u64 size) {
    page_manager.OnGpuMap(addr, size);
}

void Rasterizer::UnmapMemory(VAddr addr, u64 size) {
    ordered_epoch.fetch_add(1, std::memory_order_release);
    memory_epoch.fetch_add(1, std::memory_order_release);
    // Game threads free memory here, which deletes the images in it. The draw recording thread
    // first makes the draws handed to it, and makes no new one until the images are gone: it
    // recorded with an image freed under it, which crashed the driver. The buffer cache may ask
    // the GPU command thread for a copy back, which waits for the draw recording thread, so the
    // lock is only taken for the texture cache.
    DrainDrawPipe();
    page_manager.FlushDeferredProtects();
    buffer_cache.InvalidateMemory(addr, size);
    {
        const auto cache_lock = LockCacheForGameThread();
        texture_cache.UnmapMemory(addr, size);
    }
    {
        std::scoped_lock lock{mapped_ranges_mutex};
        mapped_ranges -= decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);
    }
}

void Rasterizer::UpdateDynamicState(const GraphicsPipeline* pipeline, const bool is_indexed) const {
    auto& dynamic_state = scheduler.GetDynamicState();
    // Viewports, scissors, depth, stencil and rasterizer state come from registers only. While
    // none but shader user data and per-draw counts were written since the draw before (most
    // draws), they come out the same, and working them out again was a good part of each draw.
    // Values only change through here, and a new command buffer or the blit helper invalidates
    // them, which Commit sends again. Off with the draw pipeline (its own register copy), the
    // Home key, or INFAMOUS_DYNAMIC_STATE_MEMO=0.
    static const bool memo_env = [] {
        const char* env = std::getenv("INFAMOUS_DYNAMIC_STATE_MEMO");
        return !(env && env[0] == '0');
    }();
    const u64 serial = Serials().state;
    // With the draw pipe the serial is the one stage A handed over with the draw (Serials()),
    // which needs the front lookup's packets.
    const bool reuse = memo_env && (!draw_pipe || front_lookup) && dynamic_state_memo_valid &&
                       serial == dynamic_state_memo_serial && Render::FastPaths::Enabled() &&
                       AB_TEST_ON("dynamic_state_memo");
    if (!reuse) {
        UpdateViewportScissorState();
        UpdateDepthStencilState();
        UpdatePrimitiveState(is_indexed);
        UpdateRasterizationState();
        dynamic_state.SetBlendConstants(liverpool->ActiveRegs().blend_constants);
        dynamic_state_memo_serial = serial;
        dynamic_state_memo_valid = true;
        ++dynamic_state_misses;
    } else {
        ++dynamic_state_hits;
    }
    // From the pipeline and the draw's targets rather than registers.
    {
        auto masks = pipeline->GetGraphicsKey().write_masks;
        Dlss::ApplyHudLayerMask(masks, liverpool->ActiveRegs().color_buffers[0].Address());
        dynamic_state.SetColorWriteMasks(masks);
    }
    dynamic_state.SetAttachmentFeedbackLoopEnabled(attachment_feedback_loop);

    dynamic_state.Commit(instance, scheduler.Cmd());
}

/// The bound depth target's host size over the guest's: the sun shadow atlas at shadow_detail's
/// resolution (Render::SunShadowScale), else 1. From the registers, as the draw workers have their
/// own; bound as PrepareRenderState binds it.
static float DepthTargetScale(const AmdGpu::Regs& regs) {
    const float scale = Render::SunShadowScale();
    if (scale == 1.0f || !regs.depth_control.depth_enable || !regs.depth_buffer.DepthValid()) {
        return 1.0f;
    }
    return Render::IsSunShadowAtlas(regs.depth_buffer, regs.depth_view.NumSlices()) ? scale
                                                                                    : 1.0f;
}

void Rasterizer::UpdateViewportScissorState() const {
    const auto& regs = liverpool->ActiveRegs();
    const float depth_target_scale = hud_redirect ? 1.0f : DepthTargetScale(regs);

    const auto combined_scissor_value_tl = [](s16 scr, s16 win, s16 gen, s16 win_offset) {
        return std::max({scr, s16(win + win_offset), s16(gen + win_offset)});
    };
    const auto combined_scissor_value_br = [](s16 scr, s16 win, s16 gen, s16 win_offset) {
        return std::min({scr, s16(win + win_offset), s16(gen + win_offset)});
    };
    const bool enable_offset = !regs.window_scissor.window_offset_disable;

    AmdGpu::Scissor scsr{};
    scsr.top_left_x = combined_scissor_value_tl(
        regs.screen_scissor.top_left_x, s16(regs.window_scissor.top_left_x),
        s16(regs.generic_scissor.top_left_x),
        enable_offset ? regs.window_offset.window_x_offset : 0);
    scsr.top_left_y = combined_scissor_value_tl(
        regs.screen_scissor.top_left_y, s16(regs.window_scissor.top_left_y),
        s16(regs.generic_scissor.top_left_y),
        enable_offset ? regs.window_offset.window_y_offset : 0);
    scsr.bottom_right_x = combined_scissor_value_br(
        regs.screen_scissor.bottom_right_x, regs.window_scissor.bottom_right_x,
        regs.generic_scissor.bottom_right_x,
        enable_offset ? regs.window_offset.window_x_offset : 0);
    scsr.bottom_right_y = combined_scissor_value_br(
        regs.screen_scissor.bottom_right_y, regs.window_scissor.bottom_right_y,
        regs.generic_scissor.bottom_right_y,
        enable_offset ? regs.window_offset.window_y_offset : 0);

    boost::container::static_vector<vk::Viewport, AmdGpu::NUM_VIEWPORTS> viewports;
    boost::container::static_vector<vk::Rect2D, AmdGpu::NUM_VIEWPORTS> scissors;

    if (regs.polygon_control.enable_window_offset &&
        (regs.window_offset.window_x_offset != 0 || regs.window_offset.window_y_offset != 0)) {
        LOG_ERROR(Render_Vulkan,
                  "PA_SU_SC_MODE_CNTL.VTX_WINDOW_OFFSET_ENABLE support is not yet implemented.");
    }

    const auto& vp_ctl = regs.viewport_control;
    for (u32 i = 0; i < AmdGpu::NUM_VIEWPORTS; i++) {
        const auto& vp = regs.viewports[i];
        const auto& vp_d = regs.viewport_depths[i];
        if (vp.xscale == 0) {
            continue;
        }

        const auto zoffset = vp_ctl.zoffset_enable ? vp.zoffset : 0.f;
        const auto zscale = vp_ctl.zscale_enable ? vp.zscale : 1.f;

        vk::Viewport viewport{};

        // https://gitlab.freedesktop.org/mesa/mesa/-/blob/209a0ed/src/amd/vulkan/radv_pipeline_graphics.c#L688-689
        // https://gitlab.freedesktop.org/mesa/mesa/-/blob/209a0ed/src/amd/vulkan/radv_cmd_buffer.c#L3103-3109
        // When the clip space is ranged [-1...1], the zoffset is centered.
        // By reversing the above viewport calculations, we get the following:
        if (regs.clipper_control.clip_space == AmdGpu::ClipSpace::MinusWToW) {
            viewport.minDepth = zoffset - zscale;
            viewport.maxDepth = zoffset + zscale;
        } else {
            viewport.minDepth = zoffset;
            viewport.maxDepth = zoffset + zscale;
        }

        if (!instance.IsDepthRangeUnrestrictedSupported()) {
            // Unrestricted depth range not supported by device. Restrict to valid range.
            viewport.minDepth = std::max(viewport.minDepth, 0.f);
            viewport.maxDepth = std::min(viewport.maxDepth, 1.f);
        }

        if (regs.IsClipDisabled()) {
            // In case if clipping is disabled we patch the shader to convert vertex position
            // from screen space coordinates to NDC by defining a render space as full hardware
            // window range [0..16383, 0..16383] and setting the viewport to its size.
            viewport.x = 0.f;
            viewport.y = 0.f;
            viewport.width = float(std::min<u32>(instance.GetMaxViewportWidth(), 16_KB));
            viewport.height = float(std::min<u32>(instance.GetMaxViewportHeight(), 16_KB));
        } else {
            const auto xoffset = vp_ctl.xoffset_enable ? vp.xoffset : 0.f;
            const auto xscale = vp_ctl.xscale_enable ? vp.xscale : 1.f;
            const auto yoffset = vp_ctl.yoffset_enable ? vp.yoffset : 0.f;
            const auto yscale = vp_ctl.yscale_enable ? vp.yscale : 1.f;

            viewport.x = xoffset - xscale;
            viewport.y = yoffset - yscale;
            viewport.width = xscale * 2.0f;
            viewport.height = yscale * 2.0f;
        }

        if (depth_target_scale != 1.0f) {
            // Into the host-scaled sun shadow atlas: each cascade's tile at the same share of it.
            const float s = depth_target_scale;
            viewport.x *= s;
            viewport.y *= s;
            viewport.width = std::min(viewport.width * s, float(instance.GetMaxViewportWidth()));
            viewport.height =
                std::min(viewport.height * s, float(instance.GetMaxViewportHeight()));
        }
        if (hud_redirect && !regs.IsClipDisabled()) {
            viewport.x *= hud_scale_x;
            viewport.y *= hud_scale_y;
            viewport.width *= hud_scale_x;
            viewport.height *= hud_scale_y;
        }
        viewports.push_back(viewport);

        auto vp_scsr = scsr;
        if (regs.mode_control.vport_scissor_enable) {
            vp_scsr.top_left_x =
                std::max(vp_scsr.top_left_x, s16(regs.viewport_scissors[i].top_left_x));
            vp_scsr.top_left_y =
                std::max(vp_scsr.top_left_y, s16(regs.viewport_scissors[i].top_left_y));
            vp_scsr.bottom_right_x = std::min(AmdGpu::Scissor::Clamp(vp_scsr.bottom_right_x),
                                              regs.viewport_scissors[i].bottom_right_x);
            vp_scsr.bottom_right_y = std::min(AmdGpu::Scissor::Clamp(vp_scsr.bottom_right_y),
                                              regs.viewport_scissors[i].bottom_right_y);
        }
        if (hud_redirect) {
            const auto scale = [](s32 v, float s) {
                return static_cast<s32>(std::floor(static_cast<float>(v) * s));
            };
            const s32 x0 = scale(vp_scsr.top_left_x, hud_scale_x);
            const s32 y0 = scale(vp_scsr.top_left_y, hud_scale_y);
            const s32 x1 = static_cast<s32>(std::ceil(static_cast<float>(vp_scsr.top_left_x + static_cast<s32>(vp_scsr.GetWidth())) * hud_scale_x));
            const s32 y1 = static_cast<s32>(std::ceil(static_cast<float>(vp_scsr.top_left_y + static_cast<s32>(vp_scsr.GetHeight())) * hud_scale_y));
            scissors.push_back({
                .offset = {x0, y0},
                .extent = {static_cast<u32>(std::max(x1 - x0, 0)), static_cast<u32>(std::max(y1 - y0, 0))},
            });
            continue;
        }
        if (depth_target_scale != 1.0f) {
            const float s = depth_target_scale;
            const auto x0 = static_cast<s32>(std::floor(vp_scsr.top_left_x * s));
            const auto y0 = static_cast<s32>(std::floor(vp_scsr.top_left_y * s));
            const auto x1 = static_cast<s32>(
                std::ceil((vp_scsr.top_left_x + static_cast<s32>(vp_scsr.GetWidth())) * s));
            const auto y1 = static_cast<s32>(
                std::ceil((vp_scsr.top_left_y + static_cast<s32>(vp_scsr.GetHeight())) * s));
            scissors.push_back({
                .offset = {x0, y0},
                .extent = {static_cast<u32>(std::max(x1 - x0, 0)),
                           static_cast<u32>(std::max(y1 - y0, 0))},
            });
            continue;
        }
        scissors.push_back({
            .offset = {vp_scsr.top_left_x, vp_scsr.top_left_y},
            .extent = {vp_scsr.GetWidth(), vp_scsr.GetHeight()},
        });
    }

    if (viewports.empty()) {
        // Vulkan requires providing at least one viewport.
        constexpr vk::Viewport empty_viewport = {
            .x = -1.0f,
            .y = -1.0f,
            .width = 1.0f,
            .height = 1.0f,
            .minDepth = 0.0f,
            .maxDepth = 1.0f,
        };
        constexpr vk::Rect2D empty_scissor = {
            .offset = {0, 0},
            .extent = {1, 1},
        };
        viewports.push_back(empty_viewport);
        scissors.push_back(empty_scissor);
    }

    auto& dynamic_state = scheduler.GetDynamicState();
    dynamic_state.SetViewports(viewports);
    dynamic_state.SetScissors(scissors);
}

struct StencilFaceState {
    vk::StencilOp fail_op;
    vk::StencilOp pass_op;
    vk::StencilOp depth_fail_op;
    u32 reference;
};

// GCN has separate stencil test (STENCILTESTVAL) and replace (STENCILOPVAL) values, while a Vulkan
// face has a single reference for both. Finds a reference that keeps the test exact and still
// writes what every replacing op should, turning such ops into equivalent ones (zero, keep,
// invert, increment, decrement) where the stencil value is known. Returns nullopt if it can't.
static std::optional<StencilFaceState> ResolveStencilFace(AmdGpu::CompareFunc func,
                                                          const AmdGpu::StencilRefMask& ref,
                                                          u32 write_mask, AmdGpu::StencilFunc fail,
                                                          AmdGpu::StencilFunc zpass,
                                                          AmdGpu::StencilFunc zfail) {
    using AmdGpu::CompareFunc;
    using AmdGpu::StencilFunc;
    const u32 test_val = ref.stencil_test_val;
    const u32 compare_mask = ref.stencil_mask;
    write_mask &= 0xFF;
    const bool test_uses_reference = func != CompareFunc::Always && func != CompareFunc::Never;

    const auto written_value = [&](StencilFunc op) -> std::optional<u32> {
        switch (op) {
        case StencilFunc::ReplaceTest:
            return test_val;
        case StencilFunc::ReplaceOp:
            return ref.stencil_op_val;
        case StencilFunc::Ones:
            return 0xFFU;
        default:
            return std::nullopt;
        }
    };

    // An EQUAL test that passed, or a NOTEQUAL test that failed, means the stencil value matches
    // test_val in the compared bits, which is enough to know what a write will change.
    const bool written_bits_compared = (write_mask & ~compare_mask) == 0;
    const bool whole_value_known = compare_mask == 0xFF && write_mask == 0xFF;
    const bool known_on_pass = func == CompareFunc::Equal && written_bits_compared;
    const bool known_on_fail = func == CompareFunc::NotEqual && written_bits_compared;

    const auto resolve = [&](StencilFunc op, u32 reference,
                             bool value_known) -> std::optional<vk::StencilOp> {
        const auto value = written_value(op);
        if (!value) {
            return LiverpoolToVK::StencilOp(op);
        }
        const u32 target = *value & write_mask;
        if (target == (reference & write_mask)) {
            return vk::StencilOp::eReplace;
        }
        if (target == 0) {
            return vk::StencilOp::eZero;
        }
        if (value_known) {
            if (target == (test_val & write_mask)) {
                return vk::StencilOp::eKeep;
            }
            if (target == (~test_val & write_mask)) {
                return vk::StencilOp::eInvert;
            }
            if (whole_value_known && *value == ((test_val + 1) & 0xFF)) {
                return vk::StencilOp::eIncrementAndWrap;
            }
            if (whole_value_known && *value == ((test_val - 1) & 0xFF)) {
                return vk::StencilOp::eDecrementAndWrap;
            }
        }
        return std::nullopt;
    };

    // Try each written value as the reference. When the test reads the reference, its compared
    // bits must stay those of test_val, and only the rest can carry the written value.
    const std::array<std::optional<u32>, 4> candidates = {
        written_value(zpass), written_value(zfail), written_value(fail), test_val};
    for (const auto& candidate : candidates) {
        if (!candidate) {
            continue;
        }
        const u32 reference = test_uses_reference
                                  ? (test_val & compare_mask) | (*candidate & ~compare_mask & 0xFF)
                                  : *candidate;
        const auto fail_op = resolve(fail, reference, known_on_fail);
        const auto pass_op = resolve(zpass, reference, known_on_pass);
        const auto depth_fail_op = resolve(zfail, reference, known_on_pass);
        if (fail_op && pass_op && depth_fail_op) {
            return StencilFaceState{*fail_op, *pass_op, *depth_fail_op, reference};
        }
    }
    return std::nullopt;
}

void Rasterizer::UpdateDepthStencilState() const {
    const auto& regs = liverpool->ActiveRegs();
    auto& dynamic_state = scheduler.GetDynamicState();

    const auto depth_test_enabled =
        regs.depth_control.depth_enable && regs.depth_buffer.DepthValid();
    dynamic_state.SetDepthTestEnabled(depth_test_enabled);
    if (depth_test_enabled) {
        dynamic_state.SetDepthWriteEnabled(regs.depth_control.depth_write_enable &&
                                           !regs.depth_render_control.depth_clear_enable);
        dynamic_state.SetDepthCompareOp(LiverpoolToVK::CompareOp(regs.depth_control.depth_func));
    }

    const auto depth_bounds_test_enabled = regs.depth_control.depth_bounds_enable;
    dynamic_state.SetDepthBoundsTestEnabled(depth_bounds_test_enabled);
    if (depth_bounds_test_enabled) {
        dynamic_state.SetDepthBounds(regs.depth_bounds_min, regs.depth_bounds_max);
    }

    const auto depth_bias_enabled = regs.polygon_control.NeedsBias();
    dynamic_state.SetDepthBiasEnabled(depth_bias_enabled);
    if (depth_bias_enabled) {
        const bool front = regs.polygon_control.enable_polygon_offset_front;
        dynamic_state.SetDepthBias(
            front ? regs.poly_offset.front_offset : regs.poly_offset.back_offset,
            regs.poly_offset.depth_bias,
            // The slope is per pixel: on a finer (coarser) atlas the same bias in depth takes a
            // larger (smaller) factor, so shadows keep the game's offset from their casters.
            (front ? regs.poly_offset.front_scale : regs.poly_offset.back_scale) / 16.f *
                DepthTargetScale(regs));
    }

    const auto stencil_test_enabled =
        regs.depth_control.stencil_enable && regs.depth_buffer.StencilValid();
    dynamic_state.SetStencilTestEnabled(stencil_test_enabled);
    if (stencil_test_enabled) {
        const bool stencil_clear = regs.depth_render_control.stencil_clear_enable;
        const auto front = regs.stencil_ref_front;
        const auto back =
            regs.depth_control.backface_enable ? regs.stencil_ref_back : regs.stencil_ref_front;
        const u32 front_write_mask = !stencil_clear ? front.stencil_write_mask : 0U;
        const u32 back_write_mask = !stencil_clear ? back.stencil_write_mask : 0U;

        const auto setup_face = [](AmdGpu::CompareFunc func, const AmdGpu::StencilRefMask& ref,
                                   u32 write_mask, AmdGpu::StencilFunc fail,
                                   AmdGpu::StencilFunc zpass,
                                   AmdGpu::StencilFunc zfail) -> std::pair<StencilOps, u32> {
            if (const auto face = ResolveStencilFace(func, ref, write_mask, fail, zpass, zfail)) {
                return {StencilOps{
                            .fail_op = face->fail_op,
                            .pass_op = face->pass_op,
                            .depth_fail_op = face->depth_fail_op,
                            .compare_op = LiverpoolToVK::CompareOp(func),
                        },
                        face->reference};
            }
            // GCN REPLACE_OP writes DB_STENCILREFMASK.STENCILOPVAL, so when both values can't be
            // honored a face whose stencil ops include ReplaceOp takes its reference from op_val.
            const bool uses_op_val = fail == AmdGpu::StencilFunc::ReplaceOp ||
                                     zpass == AmdGpu::StencilFunc::ReplaceOp ||
                                     zfail == AmdGpu::StencilFunc::ReplaceOp;
            const u32 reference = uses_op_val ? ref.stencil_op_val : ref.stencil_test_val;
            LOG_WARNING(Render_Vulkan,
                        "Stencil func {} test_val {:#x} mask {:#x} can't be combined with ops "
                        "{}/{}/{} op_val {:#x} write mask {:#x}; using reference {:#x}",
                        static_cast<u32>(func), ref.stencil_test_val, ref.stencil_mask,
                        static_cast<u32>(fail), static_cast<u32>(zpass), static_cast<u32>(zfail),
                        ref.stencil_op_val, write_mask, reference);
            return {StencilOps{
                        .fail_op = LiverpoolToVK::StencilOp(fail),
                        .pass_op = LiverpoolToVK::StencilOp(zpass),
                        .depth_fail_op = LiverpoolToVK::StencilOp(zfail),
                        .compare_op = LiverpoolToVK::CompareOp(func),
                    },
                    reference};
        };

        const auto& sc = regs.stencil_control;
        const auto [front_ops, front_reference] =
            setup_face(regs.depth_control.stencil_ref_func, front, front_write_mask,
                       sc.stencil_fail_front, sc.stencil_zpass_front, sc.stencil_zfail_front);
        const auto [back_ops, back_reference] =
            regs.depth_control.backface_enable
                ? setup_face(regs.depth_control.stencil_bf_func, back, back_write_mask,
                             sc.stencil_fail_back, sc.stencil_zpass_back, sc.stencil_zfail_back)
                : std::pair{front_ops, front_reference};
        dynamic_state.SetStencilOps(front_ops, back_ops);
        dynamic_state.SetStencilReferences(front_reference, back_reference);
        dynamic_state.SetStencilWriteMasks(front_write_mask, back_write_mask);
        dynamic_state.SetStencilCompareMasks(front.stencil_mask, back.stencil_mask);
    }
}

void Rasterizer::UpdatePrimitiveState(const bool is_indexed) const {
    const auto& regs = liverpool->ActiveRegs();
    auto& dynamic_state = scheduler.GetDynamicState();

    const auto is_list_topology = [](const AmdGpu::PrimitiveType type) {
        const auto topology = LiverpoolToVK::PrimitiveType(type);
        return topology == vk::PrimitiveTopology::ePointList ||
               topology == vk::PrimitiveTopology::eLineList ||
               topology == vk::PrimitiveTopology::eTriangleList ||
               topology == vk::PrimitiveTopology::eLineListWithAdjacency ||
               topology == vk::PrimitiveTopology::eTriangleListWithAdjacency;
    };
    const auto is_patch_list_topology = [](const AmdGpu::PrimitiveType type) {
        // Quad and rect lists are emulated using tessellation.
        return type == AmdGpu::PrimitiveType::PatchPrimitive ||
               type == AmdGpu::PrimitiveType::QuadList || type == AmdGpu::PrimitiveType::RectList;
    };

    const auto prim_restart =
        (regs.enable_primitive_restart & 1) != 0 &&
        (instance.IsListRestartSupported() || !is_list_topology(regs.primitive_type)) &&
        (instance.IsPatchListRestartSupported() || !is_patch_list_topology(regs.primitive_type));
    ASSERT_MSG(!is_indexed || !prim_restart || regs.primitive_restart_index == 0xFFFF ||
                   regs.primitive_restart_index == 0xFFFFFFFF,
               "Primitive restart index other than -1 is not supported yet");

    const auto cull_mode = LiverpoolToVK::IsPrimitiveCulled(regs.primitive_type)
                               ? LiverpoolToVK::CullMode(regs.polygon_control.CullingMode())
                               : vk::CullModeFlagBits::eNone;
    const auto front_face = LiverpoolToVK::FrontFace(regs.polygon_control.front_face);

    dynamic_state.SetPrimitiveRestartEnabled(prim_restart);
    dynamic_state.SetRasterizerDiscardEnabled(regs.clipper_control.dx_rasterization_kill);
    dynamic_state.SetCullMode(cull_mode);
    dynamic_state.SetFrontFace(front_face);
}

void Rasterizer::UpdateRasterizationState() const {
    const auto& regs = liverpool->ActiveRegs();
    auto& dynamic_state = scheduler.GetDynamicState();
    dynamic_state.SetLineWidth(regs.line_control.Width());
}

void Rasterizer::UpdateColorBlendingState(const GraphicsPipeline* pipeline) const {
    const auto& regs = liverpool->ActiveRegs();
    auto& dynamic_state = scheduler.GetDynamicState();
    dynamic_state.SetBlendConstants(regs.blend_constants);
    {
        auto masks = pipeline->GetGraphicsKey().write_masks;
        Dlss::ApplyHudLayerMask(masks, liverpool->ActiveRegs().color_buffers[0].Address());
        dynamic_state.SetColorWriteMasks(masks);
    }
    dynamic_state.SetAttachmentFeedbackLoopEnabled(attachment_feedback_loop);
}

void Rasterizer::ScopeMarkerBegin(const std::string_view& str, bool from_guest) {
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.beginDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
        .pLabelName = str.data(),
    });
}

void Rasterizer::ScopeMarkerEnd(bool from_guest) {
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.endDebugUtilsLabelEXT();
}

void Rasterizer::ScopedMarkerInsert(const std::string_view& str, bool from_guest) {
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.insertDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
        .pLabelName = str.data(),
    });
}

void Rasterizer::ScopedMarkerInsertColor(const std::string_view& str, const u32 color,
                                         bool from_guest) {
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.insertDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
        .pLabelName = str.data(),
        .color = std::array<f32, 4>(
            {(f32)((color >> 16) & 0xff) / 255.0f, (f32)((color >> 8) & 0xff) / 255.0f,
             (f32)(color & 0xff) / 255.0f, (f32)((color >> 24) & 0xff) / 255.0f})});
}

std::thread::id Rasterizer::GetGpuCommandProcessorThread() {
    return liverpool->GetGpuCommandProcessorThread();
}


// Draw workers -------------------------------------------------------------------------------

namespace {

/// Runs shorter than this are made by stage B alone: splitting them costs more than it saves.
/// INFAMOUS_MIN_RUN, 48 as before.
const u32 MinStretchDraws = [] {
    const char* env = std::getenv("INFAMOUS_MIN_RUN");
    const u32 draws = env ? static_cast<u32>(std::atoi(env)) : 24;
    return std::max(draws, 16u);
}();
/// The least draws a part gets.
const u32 MinPartDraws = MinStretchDraws / 2;
constexpr u32 MaxStretchDraws = 4096;
/// Each part's share of the stream buffer, for the memory its draws copy: by its draws, as short
/// runs would otherwise wrap the ring many times more often.
constexpr u64 WorkerStreamBytes = 1ULL << 20;
constexpr u64 WorkerStreamUnit = 256ULL << 10;
/// Pauses a worker spins between runs before sleeping: long enough for the next run on PCs with
/// threads to spare (waking took a good part of the short runs), short on the rest.
const u32 WorkerSpins = [] {
    const char* env = std::getenv("INFAMOUS_WORKER_SPINS");
    return env ? static_cast<u32>(std::atoi(env))
               : std::thread::hardware_concurrency() >= 12 ? 32768u
                                                           : 4096u;
}();

/// Why a worker left a draw to stage B.
enum WorkerStop : u32 {
    StopRecord,
    StopNotDrawable,
    StopDepthBits,
    StopDepthAlways,
    StopGeneration,
    StopDma,
    StopSpecialBuffer,
    StopWrittenBuffer,
    StopHugeBuffer,
    StopUploadTexel,
    StopUploadInOrderSmall,
    StopUploadInOrderBig,
    StopUploadHugeWindow,
    StopBufferUpload,
    StopBufferHazard,
    StopTextureMemo,
    StopTextureLookup,
    StopSampler,
    StopVertexBuffer,
    StopIndexBuffer,
    StopSignature,
    StopRoom,
    StopRoomBufferInfos,
    StopRoomStream,
    StopRoomImageInfos,
    StopIndirectArgs,
    NumWorkerStops,
};
constexpr std::array<std::string_view, NumWorkerStops> WorkerStopNames = {
    "bad record",       "not drawn by pipeline", "depth enables", "depth always",
    "memory or images changed",
    "DMA",              "special buffer",        "written buffer", "huge buffer",
    "upload texel",     "upload in order <=64K", "upload in order >64K", "upload huge window",
    "buffer upload",    "buffer barrier",        "texture set",   "texture lookup",
    "new sampler",
    "vertex buffer",    "index buffer",          "signature size", "no room",
    "no room (buffer infos)", "no room (stream)", "no room (image infos)", "indirect arguments",
};

/// In the worker functions: the draw is left to stage B, for this reason.
#define WORKER_STOP(reason)                                                                        \
    do {                                                                                           \
        w.stop_reason = (reason);                                                                  \
        return false;                                                                              \
    } while (false)

} // Anonymous namespace

/// Why WorkerResolveTextures gave up: no lookup, the image's state, no view, its layout.
static std::array<std::atomic<u64>, 4> g_texture_peek_fails{};

void Rasterizer::StartDrawWorkers(u32 count) {
    count = std::min(count, Shader::MaxDrawWorkers);
    const auto make = [&](u32 index) {
        auto worker = std::make_unique<DrawWorker>();
        worker->index = index;
        worker->regs = std::make_unique<AmdGpu::Regs>();
        worker->state = {
            .regs = worker->regs.get(),
            .cs_regs = &worker->cs_regs,
            .cb_extent = &worker->cb_extent,
            .db_extent = &worker->db_extent,
        };
        worker->set_writes.reserve(Shader::NUM_BUFFERS + Shader::NUM_IMAGES * 2);
        worker->chain_regs.resize(AmdGpu::Regs::NumRegs);
        worker->chain_changed.resize(AmdGpu::RegDirty::NumBlocks);
        return worker;
    };
    own_worker = make(0);
    own_worker->draw_fields = 0; // Stage B's own copy.
    for (u32 i = 0; i < count; ++i) {
        auto worker = make(i + 1);
        worker->draw_fields = Shader::FirstWorkerDrawFields + i;
        DrawWorker* raw = worker.get();
        worker->thread = std::jthread{
            [this, raw](std::stop_token token) { DrawWorkerLoop(*raw, token); }};
        draw_workers.push_back(std::move(worker));
    }
    LOG_INFO(Render_Vulkan, "Draw workers: {} besides the draw recording thread", count);
}

void Rasterizer::DrawWorkerLoop(DrawWorker& w, std::stop_token token) {
    Common::SetCurrentThreadName(fmt::format("InfamousSecondSon:DrawWorker{}", w.index).c_str());
    Common::SetCurrentThreadPriority(Common::ThreadPriority::High);
    Common::PinCurrentThreadToPerformanceCores();
    DrawPipe::MarkStageB();
    // Descriptor sets for pipelines past the push descriptor limit (32 on NVIDIA), from a heap
    // of this thread's own: ~300 draws a frame were left to stage B for want of one.
    DescriptorHeap desc_heap{instance, scheduler.GetWorkSemaphore(),
                             PipelineCache::DescriptorPoolSizes()};
    Pipeline::t_desc_heap = &desc_heap;
    u32 seen = 0;
    while (!token.stop_requested()) {
        u32 job = w.job.load(std::memory_order_acquire);
        // Runs come a few times a frame: spin briefly, then sleep.
        for (u32 spins = 0; job == seen && !token.stop_requested(); ++spins) {
            if (spins < WorkerSpins) {
                _mm_pause();
            } else {
                w.job.wait(seen, std::memory_order_acquire);
            }
            job = w.job.load(std::memory_order_acquire);
        }
        if (token.stop_requested()) {
            break;
        }
        seen = job;
        if (w.job_kind == 1) {
            report_counts[w.index] = ReportShare(w.index);
        } else {
            // The workers on the efficiency cores: 8 threads (stage B, the GPU command thread,
            // the recording thread and 5 workers) were kept on the 8 performance cores of a
            // 255HX, the game's main thread (90%+ busy) among them, 12 efficiency cores idle.
            // INFAMOUS_WORKER_EFFICIENCY_CORES=0 off, ab_test = stageb_batch.
            static const bool efficiency_on = [] {
                const char* env = std::getenv("INFAMOUS_WORKER_EFFICIENCY_CORES");
                return !(env && env[0] == '0');
            }();
            const bool want_efficiency = efficiency_on && AB_TEST_ON("stageb_batch");
            if (want_efficiency != w.on_efficiency) {
                if (want_efficiency) {
                    // Nothing moves on a CPU without efficiency cores.
                    w.on_efficiency = Common::PinCurrentThreadToEfficiencyCores();
                } else {
                    Common::PinCurrentThreadToPerformanceCores();
                    w.on_efficiency = false;
                }
            }
            RunWorkerPart(w);
        }
        w.finished.store(seen, std::memory_order_release);
        w.finished.notify_all();
    }
    Pipeline::t_desc_heap = nullptr;
}

u64 Rasterizer::ReportShare(u32 thread) {
    // Each buffer's two trackers go to a thread each, by its address: ~31k reads a frame on the
    // bridge, mostly into a few arena buffers, so a buffer's reads and its session marks are
    // split at least. Workers' accesses are all reads (WorkerDraw records nothing it writes).
    u64 marked = 0;
    const u32 threads = report_threads;
    const auto part_worker = [&](u32 part) -> const DrawWorker& {
        return part == 0 ? *own_worker : *draw_workers[part - 1];
    };
    for (u32 part = 0; part < report_parts; ++part) {
        for (const auto& [buffer, offset, size, is_written] : part_worker(part).accesses) {
            if (buffer == report_skip) {
                continue;
            }
            const u64 key = (reinterpret_cast<uintptr_t>(buffer) >> 6) * 0x9E3779B97F4A7C15ull;
            const u32 unit = static_cast<u32>((key >> 32) * 2 % threads);
            if (unit == thread) {
                buffer->accesses.reads.Add(offset, offset + size, report_epoch);
                ++marked;
            }
            if ((unit + 1) % threads == thread) {
                buffer->accesses.session.Add(offset, offset + size, report_session);
            }
        }
    }
    return marked;
}

void Rasterizer::ApplyPacketState(const u8* data, AmdGpu::Regs& regs,
                                  std::array<AmdGpu::CbDbExtent, AmdGpu::NUM_COLOR_BUFFERS>& cb,
                                  AmdGpu::CbDbExtent& db, u64* touched, u32* changed_words) {
    PipePacket packet;
    std::memcpy(&packet, data, sizeof(packet));
    const u8* state = data + sizeof(packet);
    u32 state_bytes = 0;
    const auto kind = static_cast<PipeKind>(packet.kind);
    if (kind == PipeKind::Draw || kind == PipeKind::DrawIndirect) {
        std::memcpy(cb.data(), state, sizeof(cb));
        std::memcpy(&db, state + sizeof(cb), sizeof(db));
        state_bytes = sizeof(cb) + sizeof(db);
        if (kind == PipeKind::DrawIndirect) {
            state_bytes += sizeof(IndirectDraw);
        }
    } else if (kind == PipeKind::Dispatch) {
        state_bytes = sizeof(AmdGpu::ComputeProgram);
    } else {
        return;
    }
    ApplyPackedBlocks(state + state_bytes, packet.num_blocks, regs.reg_array.data(), touched,
                      changed_words);
}

/// Ends the worker's current piece in `accesses` and `images`: its entries are sorted and made
/// unique here, on the worker, so stage B only walks them after the join (sorting them there
/// took ~2% of stage B).
template <typename Worker>
static void ClosePieceAccesses(Worker& w) {
    const u32 piece = w.num_pieces - 1;
    if (!w.sorted_pieces) {
        w.piece_accesses_end[piece] = static_cast<u32>(w.accesses.size());
        w.piece_images_end[piece] = static_cast<u32>(w.images.size());
        return;
    }
    const u32 accesses_begin = piece ? w.piece_accesses_end[piece - 1] : 0;
    const u32 images_begin = piece ? w.piece_images_end[piece - 1] : 0;
    const auto access_key = [](const auto& b) {
        return std::tuple{reinterpret_cast<uintptr_t>(b.buffer), b.offset, b.size};
    };
    const auto accesses = std::span{w.accesses}.subspan(accesses_begin);
    std::ranges::sort(accesses, {}, access_key);
    auto accesses_end = std::ranges::unique(accesses, {}, access_key).begin();
    // Reads of one buffer that overlap or touch are reported as one range: stage B reports each
    // to the barrier tracker (~1 ms a frame on the bridge, 11-12 16:22 log), and the tracker keeps
    // the same coverage either way. Only with INFAMOUS_ACCESS_MERGE=1: the 11-12 16:25 A/B found
    // nothing to merge (~31k ranges a frame either way).
    static const bool access_merge_on = [] {
        const char* env = std::getenv("INFAMOUS_ACCESS_MERGE");
        return env && env[0] == '1';
    }();
    if (access_merge_on && AB_TEST_ON("access_merge") && accesses_end - accesses.begin() > 1) {
        auto out = accesses.begin();
        for (auto it = accesses.begin() + 1; it != accesses_end; ++it) {
            const u64 out_end = out->offset + out->size;
            const u64 it_end = it->offset + it->size;
            const u64 merged_end = std::max(out_end, it_end);
            if (it->buffer == out->buffer && it->is_written == out->is_written &&
                it->offset <= out_end && merged_end - out->offset <= 0xFFFFFFFFull) {
                out->size = static_cast<decltype(out->size)>(merged_end - out->offset);
            } else {
                *++out = *it;
            }
        }
        accesses_end = out + 1;
    }
    w.accesses.resize(accesses_begin + static_cast<size_t>(accesses_end - accesses.begin()));
    const auto image_key = [](Render::ImageId id) { return id.index; };
    const auto images = std::span{w.images}.subspan(images_begin);
    std::ranges::sort(images, {}, image_key);
    const auto images_end = std::ranges::unique(images, {}, image_key).begin();
    w.images.resize(images_begin + static_cast<size_t>(images_end - images.begin()));
    w.piece_accesses_end[piece] = static_cast<u32>(w.accesses.size());
    w.piece_images_end[piece] = static_cast<u32>(w.images.size());
}

void Rasterizer::RunWorkerPart(DrawWorker& w) {
    // This thread's view of the draw: its registers, segment, dynamic state and per-draw fields.
    const auto* saved_state = AmdGpu::Liverpool::draw_state;
    const u32 saved_fields = Shader::t_draw_fields;
    AmdGpu::Liverpool::draw_state = &w.state;
    Shader::t_draw_fields = w.draw_fields;
    w.num_pieces = 1;
    t_record_segment = &w.pieces[0];
    Scheduler::t_dynamic_state = &w.dynamic_state;

    // The registers as of the first packet of the part: stage B's (left alone until the
    // workers are done) and the blocks of the packets before it.
    // Packets only write registers: every block the worker's last part wrote reached pipe_regs
    // too by the end of that run, so the copies differ only in touched blocks.
    if (!w.regs_copied) {
        std::memcpy(w.regs.get(), pipe_regs.get(), sizeof(AmdGpu::Regs));
        w.regs_copied = true;
    } else {
        const u32* from = pipe_regs->reg_array.data();
        u32* to = w.regs->reg_array.data();
        for (u32 word = 0; word < pipe_regs_touched.size(); ++word) {
            for (u64 bits = pipe_regs_touched[word]; bits != 0; bits &= bits - 1) {
                const u32 block = word * 64 + static_cast<u32>(std::countr_zero(bits));
                std::memcpy(to + block * AmdGpu::RegDirty::BlockWords,
                            from + block * AmdGpu::RegDirty::BlockWords,
                            AmdGpu::RegDirty::BlockWords * sizeof(u32));
            }
        }
    }
    w.cs_regs = pipe_cs_regs;
    w.cb_extent = pipe_cb_extent;
    w.db_extent = pipe_db_extent;
    w.ends_run = w.end == stretch_packets.size();
    if (w.ends_run) {
        w.run_touched = {};
    }
    u64* const run_touched = w.ends_run ? w.run_touched.data() : nullptr;
    if (!w.chain_on) {
        for (u32 i = 0; i < w.begin; ++i) {
            ApplyPacketState(stretch_packets[i], *w.regs, w.cb_extent, w.db_extent, run_touched);
        }
    } else if (w.begin != 0) {
        const auto for_blocks = [](const auto& mask, auto&& func) {
            for (u32 word = 0; word < mask.size(); ++word) {
                for (u64 bits = mask[word]; bits != 0; bits &= bits - 1) {
                    func(word * 64 + static_cast<u32>(std::countr_zero(bits)));
                }
            }
        };
        constexpr u32 BlockWords = AmdGpu::RegDirty::BlockWords;
        u32* const regs = w.regs->reg_array.data();
        for_blocks(w.chain_touched, [&](u32 block) { w.chain_changed[block] = 0; });
        w.chain_touched = {};
        // Later packets win: the part before's changes only fill the words these leave.
        for (u32 i = w.chain_from; i < w.begin; ++i) {
            ApplyPacketState(stretch_packets[i], *w.regs, w.cb_extent, w.db_extent,
                             w.chain_touched.data(), w.chain_changed.data());
        }
        if (const DrawWorker* prev = w.chain_prev) {
            for (u32 spins = 0; prev->chain_done.load(std::memory_order_acquire) != w.chain_run;
                 ++spins) {
                if (spins < 4096) {
                    _mm_pause();
                } else {
                    std::this_thread::yield();
                }
            }
            for_blocks(prev->chain_touched, [&](u32 block) {
                const u32 fill = prev->chain_changed[block] & ~w.chain_changed[block];
                const u32 at = block * BlockWords;
                for (u32 bits = fill; bits != 0; bits &= bits - 1) {
                    const u32 word = at + static_cast<u32>(std::countr_zero(bits));
                    regs[word] = prev->chain_regs[word];
                }
                w.chain_changed[block] |= fill;
                w.chain_touched[block / 64] |= u64{1} << (block % 64);
            });
        }
        if (w.chain_publish) {
            for_blocks(w.chain_touched, [&](u32 block) {
                std::memcpy(w.chain_regs.data() + block * BlockWords, regs + block * BlockWords,
                            BlockWords * sizeof(u32));
            });
            w.chain_done.store(w.chain_run, std::memory_order_release);
        }
        if (run_touched) {
            for (u32 word = 0; word < w.chain_touched.size(); ++word) {
                run_touched[word] |= w.chain_touched[word];
            }
        }
    }
    w.dynamic_state = {};
    w.dynamic_state.Invalidate();
    w.have_last = false;
    w.keep_on_faults = AB_TEST_ON("fault_keep_run");
    w.defer_mesh = AB_TEST_ON("defer_mesh");
    w.seen_cpu_generation = stretch.cpu_generation;
    w.seen_memory_epoch = stretch.memory_epoch;
    w.pipeline = nullptr;
    w.accesses.clear();
    w.images.clear();
    w.sorted_pieces = AB_TEST_ON("piece_sort");
    w.syncs.clear();
    w.draws = 0;
    w.made = 0;
    w.stopped = false;
    w.stop_at = w.end;
    for (u32 i = w.begin; i < w.end; ++i) {
        if (WorkerDraw(w, stretch_packets[i])) {
            ++w.made;
            continue;
        }
        // Memory or images changed under the run, or the stream share is full: the draws after
        // can't be made here either.
        // A draw that writes memory is left out too: draws after it in the part may read what it
        // writes, which needs a barrier between them.
        const bool resumable = resumable_parts && w.stop_reason != StopGeneration &&
                               w.stop_reason != StopRoomStream && w.stop_reason != StopDma &&
                               w.stop_reason != StopSpecialBuffer &&
                               w.stop_reason != StopWrittenBuffer &&
                               w.stop_reason != StopBufferHazard;
        if (!resumable || w.num_pieces == DrawWorker::MaxPieces || i + 1 == w.end) {
            w.stopped = true;
            w.stop_at = i;
            w.final_kind = !resumable ? 0 : i + 1 == w.end ? 2 : 1;
            break;
        }
        // Stage B makes this draw between this piece and the next. The next binds everything
        // anew, as B's draw leaves its own pipeline, state and descriptors bound.
        w.pieces[w.num_pieces - 1].Finish();
        w.piece_stop_at[w.num_pieces - 1] = i;
        w.piece_stop_reason[w.num_pieces - 1] = w.stop_reason;
        ClosePieceAccesses(w);
        CommandSegment& next = w.pieces[w.num_pieces++];
        next.Arm();
        t_record_segment = &next;
        w.have_last = false;
        w.pipeline = nullptr;
        w.dynamic_state.Invalidate();
    }
    ClosePieceAccesses(w);
    w.pieces[w.num_pieces - 1].Finish();

    t_record_segment = nullptr;
    Scheduler::t_dynamic_state = nullptr;
    Shader::t_draw_fields = saved_fields;
    AmdGpu::Liverpool::draw_state = saved_state;
}

bool Rasterizer::RunRepeatStretch() {
    const auto& last = repeat_draw;
    // Why no run starts, by draw (logged every 10 s): in Quality the workers ran ~0 times a
    // frame in busy views, ~15 in DLAA (11-09 15:00 log), cause unknown.
    const auto gate = [&](u32 why) {
        ++stretch_gate[why];
        if (const auto now = std::chrono::steady_clock::now();
            now - stretch_gate_logged >= std::chrono::seconds{10}) {
            stretch_gate_logged = now;
            static constexpr const char* Names[] = {
                "HUD armed",      "workers off",    "in a run",     "no repeat draw",
                "no push descs",  "huge binding",   "fast paths off", "trace",
                "repeats off",    "texture memo off", "needs barrier", "no pass",
                "other pass",     "skipping",       "too short",    "started",
                "ends: not a draw", "ends: not looked up", "ends: state changed",
                "ends: other pipeline"};
            std::string text;
            for (u32 i = 0; i < stretch_gate.size(); ++i) {
                if (stretch_gate[i] != 0) {
                    text += fmt::format("{}{} {}", text.empty() ? "" : ", ", Names[i],
                                        stretch_gate[i]);
                }
            }
            LOG_INFO(Render_Vulkan, "Draw workers: draws by why no run started there (10 s): {}",
                     text);
            stretch_gate.fill(0);
        }
        return false;
    };
    // Draw parts don't know about the HUD targets (UpdateHudRedirect).
    if (HudBlocksFastPaths()) {
        return gate(0);
    }
    if (draw_workers.empty() || !AB_TEST_ON("draw_workers")) {
        return gate(1);
    }
    if (in_stretch) {
        return gate(2);
    }
    if (!last.valid || !last.pipeline) {
        return gate(3);
    }
    if (!WorkerCanBind(last.pipeline)) {
        return gate(4);
    }
    if (last.has_huge_binding) {
        return gate(5);
    }
    if (!Render::FastPaths::Enabled()) {
        return gate(6);
    }
    if (Trace::Active()) {
        return gate(7);
    }
    if (repeat_draw_off) {
        return gate(8);
    }
    if (texture_memo_off) {
        return gate(9);
    }
    if (needs_barrier) {
        return gate(10);
    }
    if (scheduler.OpenRenderPass() == 0) {
        return gate(11);
    }
    if (scheduler.OpenRenderPass() != last.pass) {
        return gate(12);
    }
    // The repeats published behind this draw.
    // Time spent in each phase of a run (logged by LogDrawWorkers).
    auto mark = std::chrono::steady_clock::now();
    const auto lap = [&](u64& slot) {
        const auto now = std::chrono::steady_clock::now();
        slot += static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - mark).count());
        mark = now;
    };
    const u64 position = draw_pipe->NextPosition();
    if (position < stretch_skip_until) {
        return gate(13);
    }
    stretch_packets.clear();
    stretch_sizes.clear();
    const bool indirect_too = AB_TEST_ON("worker_indirect");
    u64 end_position = position;
    while (stretch_packets.size() < MaxStretchDraws) {
        u64 next = end_position;
        u32 payload = 0;
        const u8* data = draw_pipe->Peek(next, payload);
        if (!data) {
            break;
        }
        PipePacket packet;
        std::memcpy(&packet, data, sizeof(packet));
        // Draws of the same render state, with any pipeline drawing into the same targets:
        // a part binds anew where the pipeline changes.
        const auto* packet_pipeline = static_cast<const GraphicsPipeline*>(packet.pipeline);
        const auto packet_kind = static_cast<PipeKind>(packet.kind);
        if ((packet_kind != PipeKind::Draw &&
             !(indirect_too && packet_kind == PipeKind::DrawIndirect)) ||
            !packet.front ||
            packet.nondynamic_serial != last.nondynamic_serial || !packet_pipeline ||
            packet_pipeline->IsCompute() ||
            (packet_pipeline != last.pipeline &&
             (!stretch_any_pipeline || !WorkerCanBind(packet_pipeline) ||
              !RenderCompatible(packet_pipeline->GetGraphicsKey(),
                                last.pipeline->GetGraphicsKey())))) {
            // Why the run ends here, for the gate line.
            ++stretch_gate[packet_kind != PipeKind::Draw && packet_kind != PipeKind::DrawIndirect ? 16
                           : !packet.front || !packet_pipeline                              ? 17
                           : packet.nondynamic_serial != last.nondynamic_serial             ? 18
                                                                                            : 19];
            break;
        }
        stretch_packets.push_back(data);
        stretch_sizes.push_back(payload);
        end_position = next;
    }
    lap(worker_stats.ns_setup_peek);
    const u32 count = static_cast<u32>(stretch_packets.size());
    // Up to 7 workers since they run on the efficiency cores (12 on a 255HX, mostly idle);
    // ab_test = more_workers holds runs to the 5 there were before in its off half.
    const u32 workers_used = AB_TEST_ON("more_workers")
                                 ? static_cast<u32>(draw_workers.size())
                                 : std::min<u32>(static_cast<u32>(draw_workers.size()), 5);
    const u32 parts = std::min<u32>(workers_used + 1, count / MinPartDraws);
    if (count < MinStretchDraws || parts < 2) {
        // Those found are made one by one; the run isn't looked for again within them.
        stretch_skip_until = end_position;
        return gate(14);
    }
    ++stretch_gate[15];
    auto& stream_buffer = buffer_cache.GetStreamBuffer();
    // 2 KB a draw, in 256 KB units.
    const u64 stream_share = std::clamp<u64>(
        Common::AlignUp(u64{count} / parts * 2048, WorkerStreamUnit), WorkerStreamUnit,
        WorkerStreamBytes);
    // Aligned for both kinds of binding made from it; the shares are at 256 KB offsets from here.
    const auto [stream_data, stream_offset] = stream_buffer.Map(
        parts * stream_share,
        std::max<u64>(instance.UniformMinAlignment(), instance.StorageMinAlignment()));
    if (!stream_data) {
        return false;
    }

    // Depth target in a read-only layout while the run's draws turn depth writes on: each such
    // draw stopped its worker (the "depth enables" stop: 450-1800 draws a frame went to stage B
    // one by one in the 11-11 17:12 log). After a run that met such stops, runs begin their pass
    // again with the depth target writable (workers stop at draws that sample a target, so none
    // of theirs needs the read-only layout). INFAMOUS_RUN_DEPTH_WRITABLE=0 off.
    bool depth_made_writable = false;
    static const bool run_depth_writable = [] {
        const char* env = std::getenv("INFAMOUS_RUN_DEPTH_WRITABLE");
        return !(env && env[0] == '0');
    }();
    if (run_depth_writable && depth_stop_runs_hint > 0 && AB_TEST_ON("run_depth_writable")) {
        --depth_stop_runs_hint;
        if (const auto id = db_desc.first;
            id && std::ranges::find(last.targets, id) != last.targets.end()) {
            auto& image = texture_cache.GetImage(id);
            const bool has_stencil = image.info.props.has_stencil;
            const auto writable = has_stencil ? vk::ImageLayout::eDepthStencilAttachmentOptimal
                                              : vk::ImageLayout::eDepthAttachmentOptimal;
            const auto layout = image.backing->state.layout;
            const bool read_only_depth =
                layout == vk::ImageLayout::eDepthStencilReadOnlyOptimal ||
                layout == vk::ImageLayout::eDepthReadOnlyOptimal ||
                layout == vk::ImageLayout::eDepthReadOnlyStencilAttachmentOptimal;
            auto state = scheduler.GetRenderState();
            auto& depth = state.depth_stencil_attachment;
            if (read_only_depth && image.backing->subresource_states.empty() &&
                depth.image_view && depth.image_layout == layout) {
                for (auto& color : state.color_attachments) {
                    color.is_clear = 0;
                }
                depth.depth_clear = false;
                depth.stencil_clear = false;
                scheduler.EndRendering();
                runtime.Transit(&image, writable,
                                vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                                    vk::PipelineStageFlagBits2::eLateFragmentTests,
                                vk::AccessFlagBits2::eDepthStencilAttachmentRead |
                                    vk::AccessFlagBits2::eDepthStencilAttachmentWrite);
                runtime.FlushBarriers();
                depth.image_layout = writable;
                scheduler.BeginRendering(state);
                depth_made_writable = true;
                ++worker_stats.passes_made_writable;
            }
        }
    }

    stretch = {
        .pipeline = last.pipeline,
        .handle = last.pipeline->Handle(),
        .indexed = last.indexed,
        .index_type = last.index_type,
        .nondynamic_serial = last.nondynamic_serial,
        .depth_control = last.depth_control,
        .pass = last.pass,
        .cpu_generation = Render::cpu_modified_generation.load(std::memory_order_acquire),
        .memory_epoch = memory_epoch.load(std::memory_order_acquire),
        .ordered_epoch = ordered_epoch.load(std::memory_order_acquire),
        .image_generation = texture_cache.ImageGeneration(),
        .meta_clear_generation = texture_cache.MetaClearGeneration(),
        .targets = last.targets,
    };
    if (depth_made_writable) {
        stretch.pass = scheduler.OpenRenderPass();
    }
    // To begin the pass again if a draw of stage B's ends it: its clears are done by now.
    stretch_state = scheduler.GetRenderState();
    for (auto& color : stretch_state.color_attachments) {
        color.is_clear = 0;
    }
    stretch_state.depth_stencil_attachment.depth_clear = false;
    stretch_state.depth_stencil_attachment.stencil_clear = false;
    if (const auto id = db_desc.first; id && std::ranges::find(last.targets, id) != last.targets.end()) {
        const auto& image = texture_cache.GetImage(id);
        stretch.depth_writable =
            image.backing->state.layout == (image.info.props.has_stencil
                                                ? vk::ImageLayout::eDepthStencilAttachmentOptimal
                                                : vk::ImageLayout::eDepthAttachmentOptimal);
    }
    scheduler.ResumeRecordingThread();
    const auto part_worker = [&](u32 part) -> DrawWorker& {
        return part == 0 ? *own_worker : *draw_workers[part - 1];
    };
    const bool chain_on = AB_TEST_ON("prefix_chain");
    ++chain_run;
    for (u32 part = 0; part < parts; ++part) {
        DrawWorker& w = part_worker(part);
        // Its set must have been recorded before it is filled again: the one the last run didn't
        // use mostly has been by now.
        w.piece_set_used[w.piece_set] = w.num_pieces;
        if (AB_TEST_ON("piece_sets")) {
            w.piece_set ^= 1;
            w.pieces = w.piece_sets[w.piece_set].data();
        }
        for (u32 k = 0; k < w.piece_set_used[w.piece_set]; ++k) {
            w.pieces[k].Reset();
        }
        w.pieces[0].Reset();
        w.pieces[0].Arm();
        // Stage B's own part is weighted (own_part_share / 16 of a worker's).
        const auto split = [&](u32 p) {
            const u64 total = own_part_share + 16ull * (parts - 1);
            const u64 at = p == 0 ? 0 : own_part_share + 16ull * (p - 1);
            return static_cast<u32>(u64{count} * at / total);
        };
        w.begin = split(part);
        w.end = part + 1 == parts ? count : split(part + 1);
        w.chain_on = chain_on;
        w.chain_run = chain_run;
        w.chain_from = part >= 2 ? split(part - 1) : 0;
        w.chain_prev = part >= 2 ? &part_worker(part - 1) : nullptr;
        w.chain_publish = part >= 1 && part + 1 < parts;
        w.stream = {
            .data = stream_data + part * stream_share,
            .base_offset = stream_offset + part * stream_share,
            .size = stream_share,
            .used = 0,
        };
    }
    in_stretch = true;
    for (u32 part = 1; part < parts; ++part) {
        DrawWorker& w = part_worker(part);
        w.job.fetch_add(1, std::memory_order_seq_cst);
        w.job.notify_one();
    }
    lap(worker_stats.ns_setup);
    const u64 own_before = worker_stats.ns_own;
    const u64 join_before = worker_stats.ns_join;
    RunWorkerPart(*own_worker);
    lap(worker_stats.ns_own);
    for (u32 part = 1; part < parts; ++part) {
        DrawWorker& w = part_worker(part);
        const u32 job = w.job.load(std::memory_order_relaxed);
        for (u32 spins = 0; w.finished.load(std::memory_order_acquire) != job; ++spins) {
            if (spins < 4096) {
                _mm_pause();
            } else {
                std::this_thread::yield();
            }
        }
    }
    lap(worker_stats.ns_join);
    // Stage B takes more when it waited for the workers, less when they waited for it. A step a
    // run: runs differ, it should only follow what lasts.
    if (own_part_quarters == 0 && count >= 128) {
        const u64 own_ns = worker_stats.ns_own - own_before;
        const u64 join_ns = worker_stats.ns_join - join_before;
        if (join_ns * 8 > own_ns) {
            own_part_share = std::min(own_part_share + 1, 40u);
        } else if (join_ns * 32 < own_ns) {
            own_part_share = std::max(own_part_share - 1, 8u);
        }
    }
    stream_buffer.Commit();

    // In order: each part's draws are recorded, and where a part stopped, stage B makes the rest
    // of its draws itself before the next part's. Those are reads with the same pipeline and
    // targets, so the parts after still hold, as long as B leaves a render pass open for them;
    // if it doesn't, the rest of the run is B's too.
    u32 applied = 0;
    bool rest_serial = false;
    u32 rest_cause = 0;
    // Memory the parts bound in place before it was current: uploaded ahead now, before any of
    // their draws is recorded. Should one of those uploads have to go in order instead (it would
    // end the render pass the parts draw in), the whole run is made by stage B.
    {
        // The parts' draws defer the same ranges many times over (a mesh or texel buffer every
        // part draws from): ~770 a frame on the bridge, ~40% the same. Made one each first only
        // with INFAMOUS_SYNC_DEDUPE=1: a repeat is cheap (11-12 16:22 log: 0.50 ms with, 0.47
        // without), so the sort gained nothing.
        static const bool sync_dedupe_on = [] {
            const char* env = std::getenv("INFAMOUS_SYNC_DEDUPE");
            return env && env[0] == '1';
        }();
        run_syncs.clear();
        for (u32 part = 0; part < parts; ++part) {
            const auto& syncs = part_worker(part).syncs;
            run_syncs.insert(run_syncs.end(), syncs.begin(), syncs.end());
        }
        const u64 syncs = run_syncs.size();
        if (sync_dedupe_on && syncs > 1 && AB_TEST_ON("sync_dedupe")) {
            std::ranges::sort(run_syncs);
            run_syncs.erase(std::unique(run_syncs.begin(), run_syncs.end()), run_syncs.end());
        }
        for (const auto& [address, size] : run_syncs) {
            if (buffer_cache.WorkerSyncInOrder(address, size)) {
                rest_serial = true;
                break;
            }
        }
        if (rest_serial) {
            ++worker_stats.syncs_in_order;
        } else {
            for (const auto& [address, size] : run_syncs) {
                buffer_cache.SyncForWorker(address, size);
            }
            worker_stats.syncs += syncs;
            worker_stats.syncs_unique += run_syncs.size();
        }
        lap(worker_stats.ns_syncs);
    }
    const Render::Buffer* stream_vk = &stream_buffer;

    // The parts' buffer reads, reported to their trackers at once, split over stage B and the
    // workers (stage B reported them piece by piece: ~1.1 ms a frame on the bridge, 31k ranges).
    // Reported early, a read can only find a hazard sooner than its draw would (a barrier more,
    // never one less), as long as they count in the epoch they would have: should one of stage
    // B's draws between pieces flush barriers (or submit), the pieces from there on are reported
    // again one by one. INFAMOUS_PARALLEL_REPORTS=0 off, ab_test = stageb_batch.
    static const bool parallel_reports_on = [] {
        const char* env = std::getenv("INFAMOUS_PARALLEL_REPORTS");
        return !(env && env[0] == '0');
    }();
    bool bulk_reported = false;
    if (!rest_serial && parallel_reports_on && !draw_workers.empty() &&
        AB_TEST_ON("stageb_batch")) {
        // Only the run's own workers, still spinning from their parts (one asleep would put its
        // wake-up on stage B's path). Part p's worker has index p.
        report_parts = parts;
        report_threads = parts;
        report_epoch = runtime.BarrierEpoch();
        report_session = scheduler.SessionId();
        report_skip = stream_vk;
        for (u32 part = 1; part < parts; ++part) {
            auto& worker = draw_workers[part - 1];
            worker->job_kind = 1;
            worker->job.fetch_add(1, std::memory_order_seq_cst);
            worker->job.notify_one();
        }
        report_counts[0] = ReportShare(0);
        u64 most = report_counts[0];
        u64 total = report_counts[0];
        for (u32 part = 1; part < parts; ++part) {
            auto& worker = draw_workers[part - 1];
            const u32 job = worker->job.load(std::memory_order_relaxed);
            for (u32 spins = 0; worker->finished.load(std::memory_order_acquire) != job;
                 ++spins) {
                if (spins < 4096) {
                    _mm_pause();
                } else {
                    std::this_thread::yield();
                }
            }
            worker->job_kind = 0;
            most = std::max(most, report_counts[worker->index]);
            total += report_counts[worker->index];
        }
        runtime.NoteGraphicsReads();
        bulk_reported = true;
        worker_stats.bulk_reports += total;
        worker_stats.bulk_reports_most += most;
        lap(worker_stats.ns_bulk_reports);
    }
    const auto apply_to = [&](u32 to) {
        for (; applied < to; ++applied) {
            ApplyPacketState(stretch_packets[applied], *pipe_regs, pipe_cb_extent,
                             pipe_db_extent, pipe_regs_touched.data());
        }
        if (to != 0) {
            PipePacket packet;
            std::memcpy(&packet, stretch_packets[to - 1], sizeof(packet));
            pipe_queue = packet.queue;
            pipe_sync_epoch = packet.sync_epoch;
            pipe_flush_epoch = packet.flush_epoch;

            pipe_serials = {packet.state_serial, packet.nondynamic_serial, packet.pipeline_serial,
                            packet.last_bump_word};
        }
    };
    const auto make_serially = [&](u32 from, u32 to) {
        apply_to(from);
        for (u32 i = from; i < to; ++i) {
            RunPipePacket(this, stretch_packets[i], stretch_sizes[i]);
            ++worker_stats.serial_draws;
            ++worker_stats.lost_by[rest_cause];
        }
        applied = to;
    };
    // Whether the pieces after one of stage B's draws between them still hold: the same render
    // pass open, and no memory or image changed under the run.
    const auto run_holds = [&] {
        // Not the CPU-modified generation: game threads bump it on every write fault (~100 a
        // frame), and the worker draws already checked it against the run's snapshot.
        if (AB_TEST_ON("fault_keep_run")
                ? ordered_epoch.load(std::memory_order_acquire) != stretch.ordered_epoch
                : memory_epoch.load(std::memory_order_acquire) != stretch.memory_epoch) {
            ++worker_stats.broken_by_memory;
            ++worker_stats.memory_by[rest_cause];
            return false;
        }
        if (texture_cache.ImageGeneration() != stretch.image_generation ||
            texture_cache.MetaClearGeneration() != stretch.meta_clear_generation) {
            ++worker_stats.broken_by_images;
            return false;
        }
        static const bool adopt_depth_pass = [] {
            const char* env = std::getenv("INFAMOUS_ADOPT_DEPTH_PASS");
            return !(env && env[0] == '0');
        }();
        if (scheduler.OpenRenderPass() != stretch.pass && adopt_depth_pass &&
            !stretch.depth_writable && scheduler.OpenRenderPass() != 0) {
            // Stage B's draw had more depth enables than the run (~1 a frame, ~550 draws after it
            // went to stage B): it began the pass again with the depth target writable. Every
            // piece after holds draws with no more enables than the run's, which the writable
            // layout serves as well, and none samples a target, so its pass is kept as the run's
            // when it differs only there and clears nothing.
            auto now = scheduler.GetRenderState();
            auto& depth = now.depth_stencil_attachment;
            const auto& was = stretch_state.depth_stencil_attachment;
            const bool writable = depth.image_layout ==
                                      vk::ImageLayout::eDepthStencilAttachmentOptimal ||
                                  depth.image_layout == vk::ImageLayout::eDepthAttachmentOptimal;
            if (writable && was.image_view && depth.image_view == was.image_view &&
                !depth.depth_clear && !depth.stencil_clear &&
                std::ranges::none_of(now.color_attachments,
                                     [](const auto& c) { return c.is_clear != 0; })) {
                const auto layout = depth.image_layout;
                depth.image_layout = was.image_layout;
                if (now == stretch_state) {
                    stretch_state.depth_stencil_attachment.image_layout = layout;
                    stretch.pass = scheduler.OpenRenderPass();
                    stretch.depth_writable = true;
                    ++worker_stats.passes_adopted;
                    return true;
                }
            }
        }
        if (scheduler.OpenRenderPass() != stretch.pass) {
            // Stage B's draw ended the pass, mostly to upload a texture coming in (the city seen
            // from high up: ~860 draws a frame went to stage B, what the workers had made for
            // them thrown away). The pieces only need their targets: the pass is begun again as
            // it was, loading what it drew, if the targets are still in its layouts.
            static const bool resume_passes = [] {
                const char* env = std::getenv("INFAMOUS_RESUME_PASS");
                return !(env && env[0] == '0');
            }();
            const auto in_pass_layout = [&](Render::ImageId id) {
                const auto layout = texture_cache.GetImage(id).backing->state.layout;
                for (u32 i = 0; i < stretch_state.num_color_attachments; ++i) {
                    if (stretch_state.color_attachments[i].image_layout == layout) {
                        return true;
                    }
                }
                return stretch_state.depth_stencil_attachment.image_layout == layout;
            };
            if (!resume_passes || !std::ranges::all_of(stretch.targets, in_pass_layout)) {
                ++worker_stats.broken_by_pass;
                ++worker_stats.pass_by[rest_cause];
                return false;
            }
            scheduler.EndRendering();
            runtime.FlushBarriers();
            scheduler.BeginRendering(stretch_state);
            stretch.pass = scheduler.OpenRenderPass();
            ++worker_stats.passes_resumed;
        }
        return true;
    };
    for (u32 part = 0; part < parts; ++part) {
        DrawWorker& w = part_worker(part);
        if (rest_serial) {
            for (u32 k = 0; k < w.num_pieces; ++k) {
                w.pieces[k].Discard();
            }
            ++worker_stats.dropped;
            lap(worker_stats.ns_replay);
            make_serially(w.begin, w.end);
            lap(worker_stats.ns_rest);
            continue;
        }
        u32 accesses_begin = 0;
        u32 images_begin = 0;
        // Where the part's draws went to stage B for good after a piece (`end` if they didn't).
        u32 serial_from = w.end;
        for (u32 k = 0; k < w.num_pieces; ++k) {
            if (serial_from != w.end) {
                w.pieces[k].Discard();
                continue;
            }
            scheduler.ReplaySegment(&w.pieces[k]);
            // The segment set its own state in the command buffer.
            scheduler.GetDynamicState().Invalidate();
            repeat_draw.valid = false;
            const auto reports_start = std::chrono::steady_clock::now();
            // Its draws mostly read the same buffers and images: each is reported once, before
            // anything stage B records after the piece.
            // Sorted and made unique by the worker as it closed the piece (ClosePieceAccesses),
            // or here.
            auto unique_accesses = std::span{w.accesses}.subspan(
                accesses_begin, w.piece_accesses_end[k] - accesses_begin);
            accesses_begin = w.piece_accesses_end[k];
            auto unique_images =
                std::span{w.images}.subspan(images_begin, w.piece_images_end[k] - images_begin);
            images_begin = w.piece_images_end[k];
            if (!w.sorted_pieces) {
                const auto access_key = [](const BoundBuffer& b) {
                    return std::tuple{reinterpret_cast<uintptr_t>(b.buffer), b.offset, b.size};
                };
                std::ranges::sort(unique_accesses, {}, access_key);
                unique_accesses = unique_accesses.first(static_cast<size_t>(
                    std::ranges::unique(unique_accesses, {}, access_key).begin() -
                    unique_accesses.begin()));
                const auto image_key = [](Render::ImageId id) { return id.index; };
                std::ranges::sort(unique_images, {}, image_key);
                unique_images = unique_images.first(static_cast<size_t>(
                    std::ranges::unique(unique_images, {}, image_key).begin() -
                    unique_images.begin()));
            }
            // Reported at once before the replay, while still in the same epoch and command
            // buffer; else one by one here, as before.
            const bool reported = bulk_reported && runtime.BarrierEpoch() == report_epoch &&
                                  scheduler.SessionId() == report_session;
            if (bulk_reported && !reported) {
                ++worker_stats.pieces_reported_again;
            }
            for (const auto& [buffer, offset, size, is_written] : unique_accesses) {
                if (buffer != stream_vk && !reported) {
                    runtime.AccessBuffer(buffer, offset, size,
                                         vk::PipelineStageFlagBits2::eAllGraphics,
                                         vk::AccessFlagBits2::eShaderRead, false);
                }
            }
            const auto images_start = std::chrono::steady_clock::now();
            worker_stats.access_reports += unique_accesses.size();
            worker_stats.image_reports += unique_images.size();
            for (const auto image_id : unique_images) {
                texture_cache.UpdateImage(image_id);
            }
            worker_stats.ns_replay_images += static_cast<u64>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - images_start)
                    .count());
            worker_stats.ns_replay_reports += static_cast<u64>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - reports_start)
                    .count());
            if (k + 1 < w.num_pieces) {
                // The draw the worker left to stage B, made between the pieces.
                const u32 at = w.piece_stop_at[k];
                ++worker_stats.resumed;
                ++worker_stats.stop_reasons[std::min<u32>(w.piece_stop_reason[k],
                                                          NumWorkerStops - 1)];
                rest_cause = std::min<u32>(w.piece_stop_reason[k], NumWorkerStops - 1);
                if (rest_cause == StopDepthBits) {
                    depth_stop_runs_hint = DepthStopRunsHint;
                }
                lap(worker_stats.ns_replay);
                make_serially(at, at + 1);
                lap(worker_stats.ns_handback);
                if (!run_holds()) {
                    serial_from = at + 1;
                }
            }
        }
        if (serial_from != w.end) {
            ++worker_stats.pieces_dropped;
            lap(worker_stats.ns_replay);
            make_serially(serial_from, w.end);
            lap(worker_stats.ns_rest);
            rest_serial = true;
        }
        // Counted at once: ~13k draws a frame on the bridge, an atomic add each.
        scheduler.CountWork(w.draws);
        DebugState.AddDrawCalls(static_cast<s32>(w.draws));
        worker_stats.draws += w.made;
        ++worker_stats.parts;
        if (w.stopped && serial_from == w.end) {
            ++worker_stats.stopped;
            worker_stats.first_draw_stops += w.stop_at == w.begin ? 1 : 0;
            ++worker_stats.stop_reasons[std::min<u32>(w.stop_reason, NumWorkerStops - 1)];
            if (w.final_kind == 0) {
                ++worker_stats.final_reasons[std::min<u32>(w.stop_reason, NumWorkerStops - 1)];
            } else {
                ++worker_stats.final_other[w.final_kind - 1];
            }
            rest_cause = std::min<u32>(w.stop_reason, NumWorkerStops - 1);
            if (rest_cause == StopDepthBits) {
                depth_stop_runs_hint = DepthStopRunsHint;
            }
            lap(worker_stats.ns_replay);
            make_serially(w.stop_at, w.end);
            lap(worker_stats.ns_rest);
            rest_serial = !run_holds();
        }
    }
    lap(worker_stats.ns_replay);
    // The registers after the run: the part ending it holds them, having gone through all its
    // packets, so only the blocks they wrote are copied instead of every packet applied again
    // (~10k a frame). A part that stopped didn't get to the end.
    if (DrawWorker& tail = part_worker(parts - 1);
        applied < count && tail.ends_run && !tail.stopped && AB_TEST_ON("run_regs_copy")) {
        const u32* from = tail.regs->reg_array.data();
        u32* to = pipe_regs->reg_array.data();
        for (u32 word = 0; word < tail.run_touched.size(); ++word) {
            pipe_regs_touched[word] |= tail.run_touched[word];
            for (u64 bits = tail.run_touched[word]; bits != 0; bits &= bits - 1) {
                const u32 block = word * 64 + static_cast<u32>(std::countr_zero(bits));
                std::memcpy(to + block * AmdGpu::RegDirty::BlockWords,
                            from + block * AmdGpu::RegDirty::BlockWords,
                            AmdGpu::RegDirty::BlockWords * sizeof(u32));
            }
        }
        pipe_cb_extent = tail.cb_extent;
        pipe_db_extent = tail.db_extent;
        applied = count;
    }
    apply_to(count);
    ++worker_stats.stretches;
    // The segments set their own state in the command buffer.
    scheduler.GetDynamicState().Invalidate();
    repeat_draw.valid = false;
    in_stretch = false;
    draw_pipe->ResumeAt(end_position);
    LogDrawWorkers();
    return true;
}

void Rasterizer::LogStageBTime() {
    const u64 frame = Common::Perf::FrameNumber();
    if (frame < b_log_frame + 600) {
        return;
    }
    const u64 tsc = __rdtsc();
    const auto now = std::chrono::steady_clock::now();
    if (b_log_tsc != 0) {
        const double frames = static_cast<double>(std::max<u64>(frame - b_log_frame, 1));
        const double ns = std::chrono::duration<double, std::nano>(now - b_log_time).count();
        const double ms_per_tick = ns / static_cast<double>(tsc - b_log_tsc) / 1e6;
        const auto part = [&](u32 i) { return b_ticks[i] * ms_per_tick / frames; };
        const auto count = [&](u32 i) { return b_counts[i] / frames; };
        LOG_INFO(Render_Vulkan,
                 "Stage B ms a frame: decode {:.2f}, repeat draws {:.2f} ({:.0f}), full draws "
                 "{:.2f} ({:.0f}), runs and looking for them {:.2f}, indirect draws {:.2f} "
                 "({:.0f}), dispatches {:.2f} ({:.0f}), tasks {:.2f} ({:.0f})",
                 part(0), part(1), count(1), part(2), count(2), part(3), part(4), count(4),
                 part(5), count(5), part(6), count(6));
        const auto dispatch = [&](u32 i) { return dispatch_ticks[i] * ms_per_tick / frames; };
        const auto [memo_hits, memo_misses] = buffer_cache.TakeWrittenMemoStats();
        const auto long_way = buffer_cache.TakeWrittenLongWay();
        const auto long_ticks = buffer_cache.TakeWrittenLongWayTicks();
        LOG_INFO(Render_Vulkan, "In-order tasks: {:.0f} fences a frame, {:.2f} ms a frame copying back ahead",
                 fence_count / frames, fence_ticks * ms_per_tick / frames);
        fence_ticks = 0;
        fence_count = 0;
        LOG_INFO(Render_Vulkan,
                 "Dispatches ms a frame: lookup {:.2f}, bind {:.2f}, barriers {:.2f}, push {:.2f}, "
                 "record {:.2f}, reset {:.2f}; written buffers a frame: {:.0f} found ready, {:.0f} "
                 "the long way ({:.0f} not resident, {:.0f} CPU modified, {:.0f} not all marked; ms resident "
                 "{:.2f}, sync {:.2f}, ranges {:.2f})",
                 dispatch(0), dispatch(1), dispatch(2), dispatch(3), dispatch(4), dispatch(5),
                 memo_hits / frames, memo_misses / frames, long_way[0] / frames,
                 long_way[1] / frames, long_way[2] / frames,
                 long_ticks[0] * ms_per_tick / frames, long_ticks[1] * ms_per_tick / frames,
                 long_ticks[2] * ms_per_tick / frames);
    }
    dispatch_ticks = {};
    b_ticks = {};
    b_counts = {};
    b_log_frame = frame;
    b_log_tsc = tsc;
    b_log_time = now;
}

void Rasterizer::LogDrawWorkers() {
    const u64 frame = Common::Perf::FrameNumber();
    // With an in-run A/B test, also at each switch, so a period is one half's only.
    static const bool ab_active = std::getenv("INFAMOUS_AB") != nullptr;
    static bool logged_phase = false;
    const bool phase = Common::AbTest::PhaseB();
    if (frame < worker_stats.log_frame + 600 && !(ab_active && phase != logged_phase)) {
        return;
    }
    if (ab_active) {
        LOG_INFO(Render_Vulkan, "Draw workers: the lines below are of the A/B test's {} half",
                 logged_phase ? "off" : "on");
    }
    logged_phase = phase;
    const double frames = static_cast<double>(std::max<u64>(frame - worker_stats.log_frame, 1));
    worker_stats.log_frame = frame;
    const auto& s = worker_stats;
    std::string reasons;
    for (u32 i = 0; i < NumWorkerStops; ++i) {
        if (s.stop_reasons[i] != 0) {
            reasons += fmt::format("{}{} {:.1f}", reasons.empty() ? "" : ", ", WorkerStopNames[i],
                                   static_cast<double>(s.stop_reasons[i]) / frames);
        }
    }
    reasons += fmt::format("; for good: no piece left {:.1f}, last draw {:.1f}",
                           s.final_other[0] / frames, s.final_other[1] / frames);
    for (u32 i = 0; i < NumWorkerStops; ++i) {
        if (s.final_reasons[i] != 0) {
            reasons += fmt::format(", {} {:.1f}", WorkerStopNames[i],
                                   static_cast<double>(s.final_reasons[i]) / frames);
        }
    }
    LOG_INFO(Render_Vulkan,
             "Draw workers: texture lookups given up as no lookup {}, image state {}, no view {}, "
             "layout {} (over the period)",
             g_texture_peek_fails[0].exchange(0), g_texture_peek_fails[1].exchange(0),
             g_texture_peek_fails[2].exchange(0), g_texture_peek_fails[3].exchange(0));
    LOG_INFO(Render_Vulkan,
             "Draw workers: {:.1f} runs a frame in {:.1f} parts each, {:.0f} draws a frame made "
             "by the workers and stage B's part, {:.0f} left to stage B after a part stopped "
             "(stage B ms a frame: setup {:.2f}, own part {:.2f}, join {:.2f}, replay {:.2f}, "
             "hand-backs {:.2f}, serial rest {:.2f}, uploads for parts {:.2f}: {:.1f} a frame, {:.2f} runs given up as in order) "
             "({:.1f} stops a frame, {:.1f} at a part's first draw, {:.1f} parts dropped; {:.1f} "
             "draws left to stage B with the part going on, {:.1f} parts ended after one; runs "
             "broken by pass end {:.1f}, memory {:.1f}, images {:.1f}); stops a frame by why: {}",
             static_cast<double>(s.stretches) / frames,
             s.stretches ? static_cast<double>(s.parts + s.dropped) / s.stretches : 0.0,
             static_cast<double>(s.draws) / frames, static_cast<double>(s.serial_draws) / frames,
             s.ns_setup / frames / 1e6, s.ns_own / frames / 1e6, s.ns_join / frames / 1e6,
             s.ns_replay / frames / 1e6, s.ns_handback / frames / 1e6, s.ns_rest / frames / 1e6,
             s.ns_syncs / frames / 1e6, s.syncs / frames, s.syncs_in_order / frames,
             static_cast<double>(s.stopped) / frames,
             static_cast<double>(s.first_draw_stops) / frames,
             static_cast<double>(s.dropped) / frames, static_cast<double>(s.resumed) / frames,
             static_cast<double>(s.pieces_dropped) / frames,
             static_cast<double>(s.broken_by_pass) / frames,
             static_cast<double>(s.broken_by_memory) / frames,
             static_cast<double>(s.broken_by_images) / frames, reasons.empty() ? "-" : reasons);
    LOG_INFO(Render_Vulkan,
             "Draw workers: {:.1f} render passes a frame begun again for a run, {:.1f} kept as "
             "the run's with the depth target made writable, {:.1f} begun again writable at a "
             "run's start; stage B's part {}/16 of a worker's",
             static_cast<double>(s.passes_resumed) / frames,
             static_cast<double>(s.passes_adopted) / frames,
             static_cast<double>(s.passes_made_writable) / frames, own_part_share);
    std::string lost;
    for (u32 i = 0; i < NumWorkerStops; ++i) {
        if (s.lost_by[i] != 0 || s.pass_by[i] != 0 || s.memory_by[i] != 0) {
            lost += fmt::format("{}: {:.0f} draws, pass {:.2f}, memory {:.2f}; ", WorkerStopNames[i],
                                s.lost_by[i] / frames, s.pass_by[i] / frames,
                                s.memory_by[i] / frames);
        }
    }
    LOG_INFO(Render_Vulkan,
             "Draw workers: stage B's draws by the stop before them: {}", lost);
    LOG_INFO(Render_Vulkan,
             "Draw workers: replay {:.2f} ms a frame, {:.2f} of it reporting buffers and images "
             "({:.0f} buffer ranges a frame, {:.0f} images in {:.2f} ms); uploads for parts "
             "{:.1f} a frame made {:.1f} once the same ranges were one",
             s.ns_replay / frames / 1e6, s.ns_replay_reports / frames / 1e6,
             s.access_reports / frames, s.image_reports / frames,
             s.ns_replay_images / frames / 1e6, s.syncs / frames, s.syncs_unique / frames);
    LOG_INFO(Render_Vulkan,
             "Draw workers: looking for runs {:.2f} ms a frame (also where none was made; rest of "
             "setup above); reads reported at once {:.0f} a frame in {:.2f} ms, the busiest "
             "thread {:.0f}%, {:.1f} pieces a frame reported again one by one; workers on the "
             "efficiency cores: {}",
             s.ns_setup_peek / frames / 1e6, s.bulk_reports / frames,
             s.ns_bulk_reports / frames / 1e6,
             s.bulk_reports ? 100.0 * static_cast<double>(s.bulk_reports_most) /
                                  static_cast<double>(s.bulk_reports)
                            : 0.0,
             s.pieces_reported_again / frames,
             !draw_workers.empty() && draw_workers[0]->on_efficiency ? "yes" : "no");
    LOG_INFO(Render_Vulkan,
             "Feedback draws a frame: {:.1f} kept the render pass (nothing flushed since the last), "
             "{:.1f} with barriers",
             std::exchange(feedback_kept, 0) / frames, std::exchange(feedback_barriers, 0) / frames);
    worker_stats = {.log_frame = frame};
}

bool Rasterizer::WorkerDraw(DrawWorker& w, const u8* data) {
    PipePacket packet;
    std::memcpy(&packet, data, sizeof(packet));
    ApplyPacketState(data, *w.regs, w.cb_extent, w.db_extent,
                     w.ends_run ? w.run_touched.data() : nullptr);
    const auto* pipeline = static_cast<const GraphicsPipeline*>(packet.pipeline);
    const bool is_indirect = static_cast<PipeKind>(packet.kind) == PipeKind::DrawIndirect;
    IndirectDraw indirect{};
    // The pipeline's stages get this draw's user data, flattened user data and program base,
    // in this thread's copy of them, as RunPipePacket does.
    {
        const u8* state = data + sizeof(packet) + sizeof(w.cb_extent) + sizeof(w.db_extent);
        if (is_indirect) {
            std::memcpy(&indirect, state, sizeof(indirect));
            state += sizeof(indirect);
        }
        const u8* record_in = state + packet.blocks_bytes;
        const auto stages = pipeline->GetStages();
        for (u32 i = 0; i < packet.num_stages; ++i) {
            FrontStageRecord record;
            std::memcpy(&record, record_in, sizeof(record));
            record_in += sizeof(record);
            if (record.stage >= stages.size() || !stages[record.stage] ||
                record.num_user_data > Shader::ShaderParams::NumShaderUserData) {
                WORKER_STOP(StopRecord);
            }
            auto& info = *const_cast<Shader::Info*>(stages[record.stage]);
            auto& user_data = w.user_data[record.stage];
            std::memcpy(user_data.data(), record_in, record.num_user_data * sizeof(u32));
            record_in += record.num_user_data * sizeof(u32);
            info.UserData() = std::span<const u32>{user_data.data(), record.num_user_data};
            auto& flat = info.FlatBuf();
            flat.resize(record.num_flat);
            std::memcpy(flat.data(), record_in, record.num_flat * sizeof(u32));
            record_in += record.num_flat * sizeof(u32);
            info.PgmBase() = record.pgm_base;
        }
    }
    const auto& regs = *w.regs;
    const bool is_indexed = packet.is_indexed != 0;
    {
        const auto [vertex_offset, instance_offset] = GetDrawOffsets(
            regs, pipeline->GetStage(Shader::SwStage::Vertex), pipeline->GetFetchShader());
        w.draw = {
            // What an indirect draw reads isn't known here: no windows of huge bindings for it.
            .valid = !is_indirect,
            .indexed = is_indexed,
            .index_offset = packet.index_offset,
            .vertex_offset = vertex_offset,
            .instance_offset = instance_offset,
        };
    }

    // What makes a draw no repeat, as TryRepeatDraw tells, and what only stage B may do.
    if (!DrawsWithPipeline(regs)) {
        WORKER_STOP(StopNotDrawable);
    }
    if (Dlss::Enabled()) {
        const VAddr ps = regs.ps_program.Address<VAddr>();
        if (Dlss::IsResolve(ps) ||
            (Dlss::g_user_on.load(std::memory_order_relaxed) &&
             ps == Dlss::g_weights_ps.load(std::memory_order_relaxed))) {
            WORKER_STOP(StopNotDrawable);
        }
    }
    if (!is_indirect && regs.num_indices == 0) {
        Common::Perf::Count(Common::Perf::Counter::EmptyDrawsSkipped);
        return true;
    }
    if (!is_indirect && ReflectionCull() != 0 && IsSmallReflectionDraw(regs)) {
        Common::Perf::Count(Common::Perf::Counter::ReflectionDrawsCulled);
        return true;
    }
    if (const u32 bits = std::bit_cast<u32>(regs.depth_control) & 0x7,
        stretch_bits = stretch.depth_control & 0x7;
        bits != stretch_bits) {
        // Fewer of the stencil, depth and depth write enables than the run's first draw: the
        // run's depth target and its layout serve it as they are (only dynamic state differs),
        // as long as it still has that target and clears nothing. More enables may need
        // another layout or target: stage B's.
        const auto has_target = [&](u32 b) {
            return ((b & 2) && regs.depth_buffer.DepthValid()) ||
                   ((b & 1) && regs.depth_buffer.StencilValid());
        };
        if (!depth_subset || ((bits & ~stretch_bits) != 0 && !stretch.depth_writable) ||
            has_target(bits) != has_target(stretch_bits) ||
            regs.depth_render_control.depth_clear_enable ||
            regs.depth_render_control.stencil_clear_enable) {
            WORKER_STOP(StopDepthBits);
        }
    }
    // Clears of shadow cascades and other targets: stage B keeps count of those.
    if (regs.depth_control.depth_func == AmdGpu::CompareFunc::Always) {
        WORKER_STOP(StopDepthAlways);
    }
    const u64 cpu_now = Render::cpu_modified_generation.load(std::memory_order_acquire);
    const u64 epoch_now = memory_epoch.load(std::memory_order_acquire);
    const bool cpu_moved = !w.keep_on_faults && cpu_now != stretch.cpu_generation;
    const bool epoch_moved = w.keep_on_faults
                                 ? ordered_epoch.load(std::memory_order_acquire) != stretch.ordered_epoch
                                 : epoch_now != stretch.memory_epoch;
    const bool image_moved = texture_cache.ImageGeneration() != stretch.image_generation ||
                             texture_cache.MetaClearGeneration() != stretch.meta_clear_generation;
    if (cpu_moved || epoch_moved || image_moved) {
        WORKER_STOP(StopGeneration);
    }
    // A game thread wrote memory (a fault): that doesn't touch what the run is drawing with, but
    // what this part kept from its last draw may be out of date. This draw binds everything
    // anew, from what memory and the caches say now, as a draw of stage B's would.
    if (w.keep_on_faults &&
        (cpu_now != w.seen_cpu_generation || epoch_now != w.seen_memory_epoch)) {
        w.seen_cpu_generation = cpu_now;
        w.seen_memory_epoch = epoch_now;
        w.have_last = false;
    }
    // Each binds all it uses: stage B binds an indirect draw in full, too.
    if (is_indirect) {
        w.have_last = false;
    }
    if (!is_indirect && ShadowCullLevel() != 0) {
        const ShadowCull cull = CheckShadowDraw(regs, pipeline, false);
        if (cull == ShadowCull::Skip) {
            Common::Perf::Count(Common::Perf::Counter::ShadowCascadeDrawsKept);
            return true;
        }
        if (cull != ShadowCull::Draw) {
            const auto* fragment =
                pipeline->GetStages()[static_cast<u32>(Shader::SwStage::Fragment)];
            if (!fragment || fragment->images.empty()) {
                Common::Perf::Count(cull == ShadowCull::SkipIfOpaque
                                        ? Common::Perf::Counter::ShadowCastersCulled
                                        : Common::Perf::Counter::OcclusionMapDrawsCulled);
                return true;
            }
        }
    }

    // The stages whose registers differ from the draw before in this part.
    u32 changed = ~0u;
    if (w.have_last) {
        changed = 0;
        for (u32 i = 0; i < w.programs.size(); ++i) {
            if (std::memcmp(regs.ProgramForStage(i), &w.programs[i],
                            sizeof(AmdGpu::ShaderProgram)) != 0) {
                changed |= 1u << i;
            }
        }
    }
    const auto stages = pipeline->GetStages();
    if (pipeline != w.pipeline) {
        // Another pipeline: its stages are bound in full, as at the part's first draw.
        w.have_last = false;
        w.pipeline = pipeline;
    }
    // Draws after the first add their infos after the kept ones; when half the room is taken
    // everything is bound anew, as B's full binds do, rather than the part stopping.
    if (w.buffer_infos.size() * 2 > w.buffer_infos.capacity() ||
        w.image_infos.size() * 2 > w.image_infos.capacity()) {
        w.have_last = false;
    }
    if (!w.have_last) {
        // The first draw of the part binds everything.
        w.set_writes.clear();
        w.buffer_infos.clear();
        w.image_infos.clear();
        w.push_data = MakeUserData(regs);
        Shader::Backend::Bindings binding{};
        u32 write_index = 0;
        u32 stage_index = 0;
        for (const auto* stage : stages) {
            if (!stage) {
                ++stage_index;
                continue;
            }
            if (stage->uses_dma) {
                WORKER_STOP(StopDma);
            }
            w.bind_starts[stage_index] = {write_index, binding};
            w.set_writes.resize(w.set_writes.size() + stage->buffers.size() +
                                stage->images.size() + stage->samplers.size());
            for (const auto& desc : stage->buffers) {
                if (!WorkerBindBuffer(w, *stage, desc, write_index++, binding.unified++,
                                      binding.buffer++)) {
                    return false;
                }
            }
            if (!WorkerBindTextures(w, *stage, binding, write_index)) {
                return false;
            }
            StageSignature(*stage, w.sigs[stage_index]);
            ++stage_index;
        }
    } else if (changed != 0) {
        // Changed stages bind again only what came out different, in place.
        boost::container::small_vector<u32, 320> sig;
        boost::container::small_vector<u32, 32> ends;
        u32 stage_index = 0;
        for (const auto* stage : stages) {
            if (!stage || !(changed >> static_cast<u32>(stage->hw_stage) & 1)) {
                ++stage_index;
                continue;
            }
            StageSignature(*stage, sig, &ends);
            auto& old = w.sigs[stage_index];
            if (sig.size() != old.size()) {
                WORKER_STOP(StopSignature);
            }
            if (sig != old) {
                u32 write = w.bind_starts[stage_index].set_write;
                auto binding = w.bind_starts[stage_index].binding;
                u32 begin = 0;
                for (size_t b = 0; b < stage->buffers.size(); ++b) {
                    const u32 end = ends[b];
                    if (!std::equal(sig.begin() + begin, sig.begin() + end, old.begin() + begin) &&
                        !WorkerBindBuffer(w, *stage, stage->buffers[b], write, binding.unified,
                                          binding.buffer)) {
                        return false;
                    }
                    ++write;
                    ++binding.unified;
                    ++binding.buffer;
                    begin = end;
                }
                if (!std::equal(sig.begin() + begin, sig.end(), old.begin() + begin) &&
                    !WorkerBindTextures(w, *stage, binding, write)) {
                    return false;
                }
                old = sig;
            }
            ++stage_index;
        }
    }
    const u32 instances = regs.num_instances.NumInstances();
    if (!w.have_last || changed != 0 || instances != w.num_instances) {
        if (!WorkerBindVertexBuffers(w, pipeline)) {
            return false;
        }
    }
    if (is_indexed && !WorkerBindIndexBuffer(w, packet.index_offset)) {
        return false;
    }

    // The arguments, as DrawIndirectNow gets them: a barrier they would need is stage B's.
    const auto argument_buffer = [&](VAddr address, u32 size) -> std::optional<std::pair<const Render::Buffer*, u64>> {
        const auto obtained = buffer_cache.ObtainBufferForWorker(address, size, false, w.stream);
        if (!obtained) {
            return std::nullopt;
        }
        if (obtained->first != &buffer_cache.GetStreamBuffer()) {
            if (runtime.IsBufferAccessed(obtained->first, obtained->second, size)) {
                return std::nullopt;
            }
            w.accesses.push_back({obtained->first, obtained->second, size, false});
        }
        return obtained;
    };
    std::optional<std::pair<const Render::Buffer*, u64>> arguments;
    std::optional<std::pair<const Render::Buffer*, u64>> draw_count;
    if (is_indirect) {
        arguments = argument_buffer(indirect.arg_address + indirect.offset,
                                    indirect.stride * indirect.max_count);
        if (!arguments) {
            WORKER_STOP(StopIndirectArgs);
        }
        if (indirect.count_address != 0) {
            draw_count = argument_buffer(indirect.count_address, 4);
            if (!draw_count) {
                WORKER_STOP(StopIndirectArgs);
            }
        }
    }

    const auto cmdbuf = scheduler.Cmd();
    if (!w.have_last) {
        w.dynamic_state.BindGraphicsPipeline(cmdbuf, pipeline->Handle());
    }
    if (!w.have_last || packet.state_serial != w.state_serial) {
        WorkerDynamicState(w, pipeline, is_indexed);
    }
    pipeline->BindResources(w.set_writes, w.push_data);
    const auto [vertex_offset, instance_offset] =
        GetDrawOffsets(regs, pipeline->GetStage(Shader::SwStage::Vertex), pipeline->GetFetchShader());
    if (is_indirect) {
        const auto [args, args_offset] = *arguments;
        if (is_indexed && draw_count) {
            cmdbuf.drawIndexedIndirectCount(args->Handle(), args_offset, draw_count->first->Handle(),
                                            draw_count->second, indirect.max_count, indirect.stride);
        } else if (is_indexed) {
            cmdbuf.drawIndexedIndirect(args->Handle(), args_offset, indirect.max_count,
                                       indirect.stride);
        } else if (draw_count) {
            cmdbuf.drawIndirectCount(args->Handle(), args_offset, draw_count->first->Handle(),
                                     draw_count->second, indirect.max_count, indirect.stride);
        } else {
            cmdbuf.drawIndirect(args->Handle(), args_offset, indirect.max_count, indirect.stride);
        }
    } else if (is_indexed) {
        cmdbuf.drawIndexed(regs.num_indices, instances, 0, s32(vertex_offset), instance_offset);
    } else {
        cmdbuf.draw(regs.num_indices, instances, vertex_offset, instance_offset);
    }
    Render::GameMenu::OnDraw(pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash);
    Common::Perf::Count(Common::Perf::Counter::Draws);
    Common::Perf::Count(Common::Perf::Counter::RepeatDraws);
    ++w.draws;
    // A stage without its bit compared equal above.
    for (u32 i = 0; i < w.programs.size(); ++i) {
        if (changed >> i & 1) {
            std::memcpy(&w.programs[i], regs.ProgramForStage(i), sizeof(AmdGpu::ShaderProgram));
        }
    }
    w.num_instances = instances;
    w.state_serial = packet.state_serial;
    w.have_last = true;
    return true;
}

bool Rasterizer::WorkerBindBuffer(DrawWorker& w, const Shader::Info& stage,
                                  const Shader::BufferResource& desc, u32 write_index,
                                  u32 unified_binding, u32 buffer_binding) {
    if (w.buffer_infos.size() == w.buffer_infos.capacity()) {
        WORKER_STOP(StopRoomBufferInfos);
    }
    const u64 alignment = instance.StorageMinAlignment();
    // Into the part's share of the stream buffer.
    const auto put = [&](const void* src, u32 size) -> std::optional<u64> {
        const u64 at = Common::AlignUp(w.stream.used, alignment);
        if (at + size > w.stream.size) {
            return std::nullopt;
        }
        std::memcpy(w.stream.data + at, src, size);
        w.stream.used = at + size;
        return w.stream.base_offset + at;
    };
    const auto& regs = *w.regs;
    if (desc.IsSpecial()) {
        if (desc.buffer_type == Shader::BufferType::Flatbuf) {
            const u32 ubo_size = static_cast<u32>(stage.FlatBuf().size() * sizeof(u32));
            const auto offset = put(stage.FlatBuf().data(), ubo_size);
            if (!offset) {
                WORKER_STOP(StopRoomStream);
            }
            w.buffer_infos.emplace_back(buffer_cache.GetStreamBuffer().Handle(), *offset,
                                        ubo_size);
        } else if (desc.buffer_type == Shader::BufferType::ClipPlanes) {
            if (regs.clipper_control.user_clip_plane_enable == 0) {
                w.buffer_infos.emplace_back(VK_NULL_HANDLE, 0, VK_WHOLE_SIZE);
            } else {
                std::array<float, AmdGpu::NUM_CLIP_PLANES * 4> planes{};
                for (u32 i = 0; i < AmdGpu::NUM_CLIP_PLANES; ++i) {
                    const auto& plane = regs.clip_user_data[i];
                    planes[i * 4 + 0] = std::bit_cast<float>(plane.data_x);
                    planes[i * 4 + 1] = std::bit_cast<float>(plane.data_y);
                    planes[i * 4 + 2] = std::bit_cast<float>(plane.data_z);
                    planes[i * 4 + 3] = std::bit_cast<float>(plane.data_w);
                }
                const auto offset = put(planes.data(), static_cast<u32>(sizeof(planes)));
                if (!offset) {
                    WORKER_STOP(StopRoomStream);
                }
                w.buffer_infos.emplace_back(buffer_cache.GetStreamBuffer().Handle(), *offset,
                                            static_cast<u32>(sizeof(planes)));
            }
        } else if (desc.buffer_type == Shader::BufferType::BdaPagetable) {
            const auto* bda_buffer = buffer_cache.GetBdaPageTableBuffer();
            w.buffer_infos.emplace_back(bda_buffer->Handle(), 0, bda_buffer->SizeBytes());
        } else if (desc.buffer_type == Shader::BufferType::FaultBuffer) {
            const auto* fault_buffer = buffer_cache.GetFaultBuffer();
            w.buffer_infos.emplace_back(fault_buffer->Handle(), 0, fault_buffer->SizeBytes());
        } else {
            // GDS and shared memory: stage B's.
            WORKER_STOP(StopSpecialBuffer);
        }
    } else {
        if (desc.is_written) {
            WORKER_STOP(StopWrittenBuffer);
        }
        const auto vsharp = desc.GetSharp(stage);
        if (vsharp.base_address == 0 || vsharp.GetSize() == 0) {
            w.buffer_infos.emplace_back(VK_NULL_HANDLE, 0, VK_WHOLE_SIZE);
        } else {
            const u64 size = memory->ClampRangeSize(vsharp.base_address, vsharp.GetSize());
            if (size != vsharp.GetSize()) {
                WORKER_STOP(StopHugeBuffer);
            }
            if (size >= HugeBindingBytes) {
                // As stage B binds it: whole, kept current only in the windows the draw reads,
                // here only if those are resident and uploaded already.
                Rasterizer::BufferWindows windows;
                if (!huge_worker_windows ||
                    !BufferWindow(stage, static_cast<u32>(&desc - &stage.buffers[0]), size, w.draw,
                                  w.window_stats, windows)) {
                    WORKER_STOP(StopHugeBuffer);
                }
                const size_t syncs_before = w.syncs.size();
                const auto obtained = buffer_cache.ObtainBufferWindowForWorker(
                    vsharp.base_address, size, windows, worker_syncs ? &w.syncs : nullptr);
                if (!obtained) {
                    w.syncs.resize(syncs_before);
                    WORKER_STOP(StopUploadHugeWindow);
                }
                const auto [buffer, offset] = *obtained;
                const u64 offset_aligned = Common::AlignDown(offset, alignment);
                const u64 adjust = offset - offset_aligned;
                w.push_data.AddOffset(buffer_binding, adjust);
                w.buffer_infos.emplace_back(buffer->Handle(), offset_aligned, size + adjust);
                if (!windows.empty()) {
                    const u64 used_offset = offset + windows.front().first;
                    const u64 used_size = windows.back().second - windows.front().first;
                    if (runtime.IsBufferAccessed(buffer, used_offset, used_size, false)) {
                        WORKER_STOP(StopBufferHazard);
                    }
                    w.accesses.push_back({buffer, used_offset, static_cast<u32>(used_size), false});
                }
            } else {
            auto obtained = buffer_cache.ObtainBufferForWorker(
                vsharp.base_address, static_cast<u32>(size), desc.is_formatted, w.stream);
            if (!obtained && worker_syncs &&
                (!desc.is_formatted ||
                 buffer_cache.WorkerTexelPlain(vsharp.base_address, size))) {
                // Bound in place, made current by stage B before the part is replayed.
                obtained = buffer_cache.DeferBufferForWorker(vsharp.base_address, size);
                if (obtained) {
                    w.syncs.emplace_back(vsharp.base_address, size);
                }
            }
            if (!obtained) {
                if (desc.is_formatted && !buffer_cache.WorkerTexelPlain(vsharp.base_address, size)) {
                    WORKER_STOP(StopUploadTexel);
                }
                if (buffer_cache.WorkerSyncInOrder(vsharp.base_address, size)) {
                    WORKER_STOP(size <= 64_KB ? StopUploadInOrderSmall : StopUploadInOrderBig);
                }
                WORKER_STOP(StopBufferUpload);
            }
            const auto [buffer, offset] = *obtained;
            const u64 offset_aligned = Common::AlignDown(offset, alignment);
            const u64 adjust = offset - offset_aligned;
            w.push_data.AddOffset(buffer_binding, adjust);
            w.buffer_infos.emplace_back(buffer->Handle(), offset_aligned, size + adjust);
            if (buffer != &buffer_cache.GetStreamBuffer()) {
                if (runtime.IsBufferAccessed(buffer, offset, size, false)) {
                    // A barrier would be needed: stage B's.
                    WORKER_STOP(StopBufferHazard);
                }
                w.accesses.push_back({buffer, offset, static_cast<u32>(size), false});
            }
            }
        }
    }
    auto& set_write = w.set_writes[write_index];
    set_write.dstSet = VK_NULL_HANDLE;
    set_write.dstBinding = unified_binding;
    set_write.dstArrayElement = 0;
    set_write.descriptorCount = 1;
    set_write.descriptorType = vk::DescriptorType::eStorageBuffer;
    set_write.pBufferInfo = &w.buffer_infos.back();
    return true;
}

bool Rasterizer::WorkerResolveTextures(DrawWorker& w, const Shader::Info& stage,
                                       boost::container::small_vector<u32, 16>& array_sizes) {
    // A set not remembered as one (stage B remembers few, and draws made here are never
    // remembered, so the next frame missed them again): each texture as BindTextures finds it,
    // read only, as nothing changes the texture cache while parts are made. Whatever would make
    // or change something (a lookup to redo, a view to make, a layout to change) is left to B.
    boost::container::small_vector<std::pair<Render::ImageId, vk::DescriptorImageInfo>, 16>
        resolved;
    for (const auto& image_desc : stage.images) {
        const auto tsharp = image_desc.GetSharp(stage);
        const auto data_fmt = tsharp.GetDataFmt();
        if (tsharp.Address() == 0 || data_fmt == AmdGpu::DataFormat::FormatInvalid) {
            resolved.push_back({{}, {VK_NULL_HANDLE, VK_NULL_HANDLE, vk::ImageLayout::eGeneral}});
            continue;
        }
        if (image_desc.is_written || image_desc.NumBindings(stage) != 1 ||
            image_desc.mip_fallback_mode != Shader::MipStorageFallbackMode::None) {
            WORKER_STOP(StopTextureMemo);
        }
        const u32 flags = u32{image_desc.is_depth} << 1 | u32{image_desc.is_array} << 2;
        const auto key = MakeKey(Render::TextureCache::BindingType::Texture, flags,
                                 std::bit_cast<std::array<u32, sizeof(tsharp) / 4>>(tsharp),
                                 std::array<u32, 1>{0u});
        const auto peeked = texture_cache.PeekBindingLookup(key);
        if (!peeked) {
            g_texture_peek_fails[0].fetch_add(1, std::memory_order_relaxed);
            WORKER_STOP(StopTextureLookup);
        }
        auto [image_id, desc] = *peeked;
        auto* image = &texture_cache.GetImage(image_id);
        if (const auto depth_id = texture_cache.GetAssociatedDepth(*image)) {
            image_id = depth_id;
            image = &texture_cache.GetImage(image_id);
        }
        if (desc.type != Render::TextureCache::BindingType::Texture ||
            image->binding.needs_rebind || image->binding.is_target ||
            image->binding.force_general || True(image->flags & Render::ImageFlagBits::Dirty) ||
            std::ranges::find(stretch.targets, image_id) != stretch.targets.end()) {
            g_texture_peek_fails[1].fetch_add(1, std::memory_order_relaxed);
            WORKER_STOP(StopTextureLookup);
        }
        const auto* view = image->PeekView(desc.view_info);
        const auto layout = !image->info.props.is_depth ? vk::ImageLayout::eShaderReadOnlyOptimal
                            : image->info.props.has_stencil
                                ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                                : vk::ImageLayout::eDepthReadOnlyOptimal;
        if (!view || image->backing->state.layout != layout) {
            g_texture_peek_fails[view ? 3 : 2].fetch_add(1, std::memory_order_relaxed);
            WORKER_STOP(StopTextureLookup);
        }
        resolved.push_back({image_id, {VK_NULL_HANDLE, *view->image_view, layout}});
    }
    if (w.image_infos.size() + resolved.size() + stage.samplers.size() >
        w.image_infos.capacity()) {
        WORKER_STOP(StopRoomImageInfos);
    }
    for (const auto& [image_id, info] : resolved) {
        if (image_id) {
            w.images.push_back(image_id);
        }
        w.image_infos.push_back(info);
        array_sizes.push_back(1);
    }
    ++w.textures_resolved;
    return true;
}

bool Rasterizer::WorkerBindTextures(DrawWorker& w, const Shader::Info& stage,
                                    Shader::Backend::Bindings& binding, u32& write_index) {
    const u32 first_image_idx = static_cast<u32>(w.image_infos.size());
    boost::container::small_vector<u32, 16> array_sizes;
    if (!stage.images.empty()) {
        // Only a texture set stage B remembered, still good: as BindTextures finds a hit.
        const u32 memo_slot = static_cast<u32>(stage.sw_stage);
        if (memo_slot >= texture_memos.size()) {
            WORKER_STOP(StopTextureMemo);
        }
        boost::container::small_vector<u32, 9 * 16> memo_key;
        for (const auto& image_desc : stage.images) {
            if (image_desc.is_written) {
                WORKER_STOP(StopTextureMemo);
            }
            const auto tsharp = image_desc.GetSharp(stage);
            const auto words = std::bit_cast<std::array<u32, sizeof(tsharp) / 4>>(tsharp);
            memo_key.insert(memo_key.end(), words.begin(), words.end());
            memo_key.push_back(u32{image_desc.is_depth} | u32{image_desc.is_array} << 1 |
                               static_cast<u32>(image_desc.mip_fallback_mode) << 2 |
                               u32{image_desc.constant_mip_index} << 8);
        }
        u64 h = stage.pgm_hash * 0x9E3779B97F4A7C15ull;
        for (const u32 word : memo_key) {
            h = (h ^ word) * 0x100000001B3ull;
        }
        const size_t memo_pair = static_cast<size_t>((h ^ (h >> 29)) % (TextureMemosPerStage / 2));
        const auto& stage_memos = texture_memos[memo_slot];
        const u64 generation = texture_cache.ImageGeneration();
        const TextureSetMemo* found = nullptr;
        for (size_t way = 0; way < 2 && !found; ++way) {
            const auto& entry = stage_memos.entries[memo_pair * 2 + way];
            if (!entry.valid || entry.pgm_hash != stage.pgm_hash || entry.key != memo_key ||
                !(entry.image_generation == generation ||
                  texture_cache.ImagesUnchangedSince(entry.image_generation, entry.ranges))) {
                continue;
            }
            bool usable = true;
            for (size_t i = 0; usable && i < entry.ids.size(); ++i) {
                const auto image_id = entry.ids[i];
                if (!image_id) {
                    continue;
                }
                const auto& image = texture_cache.GetImage(image_id);
                usable = !image.binding.needs_rebind && !image.binding.is_target &&
                         !image.binding.force_general &&
                         !True(image.flags & Render::ImageFlagBits::Dirty) &&
                         image.backing->state.layout == entry.infos[i].imageLayout &&
                         std::ranges::find(stretch.targets, image_id) == stretch.targets.end();
            }
            if (usable) {
                found = &entry;
            }
        }
        if (found) {
            if (w.image_infos.size() + found->infos.size() + stage.samplers.size() >
                w.image_infos.capacity()) {
                WORKER_STOP(StopRoomImageInfos);
            }
            for (size_t i = 0; i < found->ids.size(); ++i) {
                if (const auto image_id = found->ids[i]) {
                    w.images.push_back(image_id);
                }
                w.image_infos.push_back(found->infos[i]);
            }
            array_sizes.assign(found->array_sizes.begin(), found->array_sizes.end());
        } else if (!WorkerResolveTextures(w, stage, array_sizes)) {
            return false;
        }
    } else if (w.image_infos.size() + stage.samplers.size() > w.image_infos.capacity()) {
        WORKER_STOP(StopRoomImageInfos);
    }
    u32 image_info_idx = first_image_idx;
    for (const u32 array_size : array_sizes) {
        auto& set_write = w.set_writes[write_index++];
        set_write.dstSet = VK_NULL_HANDLE;
        set_write.dstBinding = binding.unified;
        set_write.dstArrayElement = 0;
        set_write.descriptorCount = array_size;
        set_write.descriptorType = vk::DescriptorType::eSampledImage;
        set_write.pImageInfo = &w.image_infos[image_info_idx];
        image_info_idx += array_size;
        binding.unified += array_size;
    }
    const auto& regs = *w.regs;
    for (const auto& sampler : stage.samplers) {
        auto ssharp = sampler.GetSharp(stage);
        if (!ssharp.Valid() || (ssharp.border_color_type.Value() == AmdGpu::BorderColor::Custom &&
                                regs.ta_bc_base.Address() == 0)) {
            ssharp = AmdGpu::Sampler{};
        }
        const auto vk_sampler = texture_cache.FindSampler(ssharp, sampler.is_depth);
        if (!vk_sampler) {
            WORKER_STOP(StopSampler);
        }
        w.image_infos.emplace_back(*vk_sampler, VK_NULL_HANDLE, vk::ImageLayout::eGeneral);
        auto& set_write = w.set_writes[write_index++];
        set_write.dstSet = VK_NULL_HANDLE;
        set_write.dstBinding = binding.unified++;
        set_write.dstArrayElement = 0;
        set_write.descriptorCount = 1;
        set_write.descriptorType = vk::DescriptorType::eSampler;
        set_write.pImageInfo = &w.image_infos.back();
    }
    return true;
}

bool Rasterizer::WorkerBindVertexBuffers(DrawWorker& w, const GraphicsPipeline* pipeline) {
    const auto& regs = *w.regs;
    VertexInputs<vk::VertexInputAttributeDescription2EXT> attributes;
    VertexInputs<vk::VertexInputBindingDescription2EXT> bindings;
    VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT> divisors;
    VertexInputs<AmdGpu::Buffer> guest_buffers;
    pipeline->GetVertexInputs(attributes, bindings, divisors, guest_buffers,
                              regs.vgt_instance_step_rate_0, regs.vgt_instance_step_rate_1);
    struct Range {
        VAddr base;
        VAddr end;
        const Render::Buffer* buffer;
        u64 offset;
    };
    VertexInputs<Range> ranges;
    for (const auto& buffer : guest_buffers) {
        if (buffer.base_address != 0 && buffer.GetSize() > 0) {
            ranges.push_back({buffer.base_address, buffer.base_address + buffer.GetSize(), nullptr,
                              0});
        }
    }
    VertexInputs<Range> merged;
    if (!ranges.empty()) {
        std::ranges::sort(ranges, [](const Range& a, const Range& b) { return a.base < b.base; });
        merged.push_back(ranges[0]);
        for (const auto& range : ranges) {
            auto& prev = merged.back();
            if (prev.end < range.base) {
                merged.push_back(range);
            } else {
                prev.end = std::max(prev.end, range.end);
            }
        }
    }
    for (auto& range : merged) {
        const u64 size = memory->ClampRangeSize(range.base, range.end - range.base);
        if (size >= HugeBindingBytes) {
            WORKER_STOP(StopVertexBuffer);
        }
        auto obtained =
            buffer_cache.ObtainBufferForWorker(range.base, static_cast<u32>(size), false, w.stream);
        if (!obtained && worker_syncs && w.defer_mesh) {
            // Bound in place, made current by stage B before the part is replayed.
            obtained = buffer_cache.DeferBufferForWorker(range.base, size);
            if (obtained) {
                w.syncs.emplace_back(range.base, size);
            }
        }
        if (!obtained) {
            WORKER_STOP(StopVertexBuffer);
        }
        std::tie(range.buffer, range.offset) = *obtained;
        if (range.buffer != &buffer_cache.GetStreamBuffer()) {
            if (runtime.IsBufferAccessed(range.buffer, range.offset, size)) {
                WORKER_STOP(StopVertexBuffer);
            }
            w.accesses.push_back({range.buffer, range.offset, static_cast<u32>(size), false});
        }
    }
    const auto cmdbuf = scheduler.Cmd();
    if (instance.IsVertexInputDynamicState()) {
        auto& dirty = w.dynamic_state.dirty_state;
        if (dirty.vertex_input || bindings != w.vertex_bindings ||
            attributes != w.vertex_attributes) {
            cmdbuf.setVertexInputEXT(bindings, attributes);
            w.vertex_bindings = bindings;
            w.vertex_attributes = attributes;
            dirty.vertex_input = false;
        }
    }
    if (bindings.empty()) {
        return true;
    }
    VertexInputs<vk::Buffer> host_buffers;
    VertexInputs<vk::DeviceSize> host_offsets;
    VertexInputs<vk::DeviceSize> host_sizes;
    VertexInputs<vk::DeviceSize> host_strides;
    for (const auto& buffer : guest_buffers) {
        if (buffer.base_address != 0 && buffer.GetSize() > 0) {
            const auto it = std::ranges::find_if(merged, [&](const Range& range) {
                return buffer.base_address >= range.base && buffer.base_address < range.end;
            });
            if (it == merged.end()) {
                WORKER_STOP(StopVertexBuffer);
            }
            host_buffers.push_back(it->buffer->Handle());
            host_offsets.push_back(it->offset + buffer.base_address - it->base);
        } else {
            host_buffers.push_back(VK_NULL_HANDLE);
            host_offsets.push_back(0);
        }
        host_sizes.push_back(buffer.GetSize());
        host_strides.push_back(buffer.GetStride());
    }
    if (instance.IsVertexInputDynamicState()) {
        cmdbuf.bindVertexBuffers(0, host_buffers, host_offsets);
    } else {
        cmdbuf.bindVertexBuffers2(0, host_buffers, host_offsets, host_sizes, host_strides);
    }
    return true;
}

bool Rasterizer::WorkerBindIndexBuffer(DrawWorker& w, u32 index_offset) {
    const auto& regs = *w.regs;
    const bool is_index16 = regs.index_buffer_type.index_type == AmdGpu::IndexType::Index16;
    const vk::IndexType index_type = is_index16 ? vk::IndexType::eUint16 : vk::IndexType::eUint32;
    const u32 index_size = is_index16 ? sizeof(u16) : sizeof(u32);
    const VAddr index_address =
        regs.index_base_address.Address<VAddr>() + u64{index_offset} * index_size;
    const u32 index_buffer_size = regs.num_indices * index_size;
    auto obtained =
        buffer_cache.ObtainBufferForWorker(index_address, index_buffer_size, false, w.stream);
    if (!obtained && worker_syncs && w.defer_mesh) {
        // Bound in place, made current by stage B before the part is replayed.
        obtained = buffer_cache.DeferBufferForWorker(index_address, index_buffer_size);
        if (obtained) {
            w.syncs.emplace_back(index_address, index_buffer_size);
        }
    }
    if (!obtained) {
        WORKER_STOP(StopIndexBuffer);
    }
    const auto [buffer, offset] = *obtained;
    if (buffer != &buffer_cache.GetStreamBuffer() && index_buffer_size != 0) {
        if (runtime.IsBufferAccessed(buffer, offset, index_buffer_size)) {
            WORKER_STOP(StopIndexBuffer);
        }
        w.accesses.push_back({buffer, offset, index_buffer_size, false});
    }
    scheduler.Cmd().bindIndexBuffer(buffer->Handle(), offset, index_type);
    return true;
}

void Rasterizer::WorkerDynamicState(DrawWorker& w, const GraphicsPipeline* pipeline,
                                    bool is_indexed) {
    // UpdateDynamicState without its memo, which is stage B's: the registers are this
    // worker's (draw_state) and so is the dynamic state (Scheduler::t_dynamic_state).
    UpdateViewportScissorState();
    UpdateDepthStencilState();
    UpdatePrimitiveState(is_indexed);
    UpdateRasterizationState();
    auto& dynamic_state = w.dynamic_state;
    dynamic_state.SetBlendConstants(w.regs->blend_constants);
    auto masks = pipeline->GetGraphicsKey().write_masks;
    Dlss::ApplyHudLayerMask(masks, w.regs->color_buffers[0].Address());
    dynamic_state.SetColorWriteMasks(masks);
    dynamic_state.SetAttachmentFeedbackLoopEnabled(false);
    dynamic_state.Commit(instance, scheduler.Cmd());
}

} // namespace Render::Vk
