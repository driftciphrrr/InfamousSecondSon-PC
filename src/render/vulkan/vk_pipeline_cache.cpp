// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <ranges>
#include <utility>

#include "common/hash.h"
#include "common/io_file.h"
#include "common/path_util.h"
#include "common/perf_profiler.h"
#include "common/thread.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "shader_translator/backend/spirv/emit_spirv.h"
#include "shader_translator/frontend/decode.h"
#include "shader_translator/info.h"
#include "shader_translator/recompiler.h"
#include "shader_translator/runtime_info.h"
#include "common/ab_test.h" // DIAG
#include "render/amdgpu/liverpool.h"
#include "render/buffer_cache/buffer.h"
#include "render/host_shaders/debris_light_walk_vert.h"
#include "render/host_shaders/debris_light_walk_v100_vert.h"
#include "render/host_shaders/particle_debris_frag.h"
#include "render/host_shaders/particle_effects_frag.h"
#include "render/host_shaders/particle_heat_frag.h"
#include "render/host_shaders/water_frag.h"
#include "render/host_shaders/wet_surfaces_frag.h"
#include "render/host_shaders/sun_shadow_mask_frag.h"
#include "render/host_shaders/particle_light_walk_vert.h"
#include "render/host_shaders/particle_sort_comp.h"
#include "render/buffer_cache/region_manager.h"
#include "render/cache_storage.h"
#include "render/fast_paths.h"
#include "render/vulkan/epic_textures.h"
#include "render/vulkan/host_passes/game_textures.h"
#include "render/vulkan/host_passes/pass_replace.h"
#include "render/vulkan/liverpool_to_vk.h"
#include "render/vulkan/vk_dlss.h"
#include "render/vulkan/vk_draw_pipe.h"
#include "render/vulkan/vk_instance.h"
#include "render/vulkan/vk_pipeline_serialization.h"
#include "render/vulkan/vk_scheduler.h"
#include "render/vulkan/vk_shader_util.h"

namespace Render::Vk {

/// Diagnostic (INFAMOUS_DIAG_QUAD_TRIS=1): quad lists drawn as triangle lists without the
/// tessellation that emulates them (wrong pictures), to time what that tessellation costs.
static bool DiagQuadTris() {
    static const bool on = [] {
        const char* env = std::getenv("INFAMOUS_DIAG_QUAD_TRIS");
        return env && env[0] == '1';
    }();
    return on;
}

using Shader::HwStage;
using Shader::Output;
using Shader::SwStage;

constexpr static auto SpirvVersion1_6 = 0x00010600U;

constexpr static std::array DescriptorHeapSizes_ = {
    vk::DescriptorPoolSize{vk::DescriptorType::eUniformBuffer, 512},
    vk::DescriptorPoolSize{vk::DescriptorType::eStorageBuffer, 8192},
    vk::DescriptorPoolSize{vk::DescriptorType::eSampledImage, 8192},
    vk::DescriptorPoolSize{vk::DescriptorType::eStorageImage, 1024},
    vk::DescriptorPoolSize{vk::DescriptorType::eSampler, 1024},
};
static constexpr auto& DescriptorHeapSizes = DescriptorHeapSizes_;

std::span<const vk::DescriptorPoolSize> PipelineCache::DescriptorPoolSizes() {
    return DescriptorHeapSizes_;
}

static u32 MapOutputs(std::span<Shader::OutputMap, 3> outputs, const AmdGpu::VsOutputControl& ctl) {
    u32 num_outputs = 0;

    if (ctl.vs_out_misc_enable) {
        auto& misc_vec = outputs[num_outputs++];
        misc_vec[0] = ctl.use_vtx_point_size ? Output::PointSize : Output::None;
        misc_vec[1] = ctl.use_vtx_edge_flag
                          ? Output::EdgeFlag
                          : (ctl.use_vtx_gs_cut_flag ? Output::GsCutFlag : Output::None);
        misc_vec[2] =
            ctl.use_vtx_kill_flag
                ? Output::KillFlag
                : (ctl.use_vtx_render_target_idx ? Output::RenderTargetIndex : Output::None);
        misc_vec[3] = ctl.use_vtx_viewport_idx ? Output::ViewportIndex : Output::None;
    }

    if (ctl.vs_out_ccdist0_enable) {
        auto& ccdist0 = outputs[num_outputs++];
        ccdist0[0] = ctl.IsClipDistEnabled(0)
                         ? Output::ClipDist0
                         : (ctl.IsCullDistEnabled(0) ? Output::CullDist0 : Output::None);
        ccdist0[1] = ctl.IsClipDistEnabled(1)
                         ? Output::ClipDist1
                         : (ctl.IsCullDistEnabled(1) ? Output::CullDist1 : Output::None);
        ccdist0[2] = ctl.IsClipDistEnabled(2)
                         ? Output::ClipDist2
                         : (ctl.IsCullDistEnabled(2) ? Output::CullDist2 : Output::None);
        ccdist0[3] = ctl.IsClipDistEnabled(3)
                         ? Output::ClipDist3
                         : (ctl.IsCullDistEnabled(3) ? Output::CullDist3 : Output::None);
    }

    if (ctl.vs_out_ccdist1_enable) {
        auto& ccdist1 = outputs[num_outputs++];
        ccdist1[0] = ctl.IsClipDistEnabled(4)
                         ? Output::ClipDist4
                         : (ctl.IsCullDistEnabled(4) ? Output::CullDist4 : Output::None);
        ccdist1[1] = ctl.IsClipDistEnabled(5)
                         ? Output::ClipDist5
                         : (ctl.IsCullDistEnabled(5) ? Output::CullDist5 : Output::None);
        ccdist1[2] = ctl.IsClipDistEnabled(6)
                         ? Output::ClipDist6
                         : (ctl.IsCullDistEnabled(6) ? Output::CullDist6 : Output::None);
        ccdist1[3] = ctl.IsClipDistEnabled(7)
                         ? Output::ClipDist7
                         : (ctl.IsCullDistEnabled(7) ? Output::CullDist7 : Output::None);
    }

    return num_outputs;
}

void FillComputeRuntimeInfo(Shader::RuntimeInfo& info, const AmdGpu::ComputeProgram& cs_pgm) {
    info.props.num_user_data = cs_pgm.settings.num_user_regs;
    info.props.num_allocated_vgprs = cs_pgm.settings.num_vgprs * 4;
    info.props.fp_denorm_mode32 = cs_pgm.settings.fp_denorm_mode32;
    info.props.fp_denorm_mode16_64 = cs_pgm.settings.fp_denorm_mode64;
    info.props.fp_round_mode32 = cs_pgm.settings.fp_round_mode32;
    info.props.fp_round_mode16_64 = cs_pgm.settings.fp_round_mode64;
    info.hw.cs.workgroup_size = {cs_pgm.num_thread_x.full, cs_pgm.num_thread_y.full,
                                 cs_pgm.num_thread_z.full};
    info.hw.cs.tgid_enable = {cs_pgm.IsTgidEnabled(0), cs_pgm.IsTgidEnabled(1),
                              cs_pgm.IsTgidEnabled(2)};
    info.hw.cs.shared_memory_size = cs_pgm.SharedMemSize();
}

const Shader::RuntimeInfo& PipelineCache::BuildRuntimeInfo(HwStage stage, SwStage l_stage) {
    auto& info = runtime_infos[u32(l_stage)];

    const auto& regs = liverpool->ActiveRegs();
    const auto BuildCommon = [&](const auto& program) {
        info.props.num_user_data = program.settings.num_user_regs;
        info.props.num_input_vgprs = program.settings.vgpr_comp_cnt;
        info.props.num_allocated_vgprs = program.NumVgprs();
        info.props.fp_denorm_mode32 = program.settings.fp_denorm_mode32;
        info.props.fp_denorm_mode16_64 = program.settings.fp_denorm_mode64;
        info.props.fp_round_mode32 = program.settings.fp_round_mode32;
        info.props.fp_round_mode16_64 = program.settings.fp_round_mode64;
    };
    info.Initialize(stage, l_stage);
    switch (stage) {
    case HwStage::Local: {
        BuildCommon(regs.ls_program);
        Shader::TessellationDataConstantBuffer tess_constants{};
        const auto* hull_info = infos[u32(SwStage::TessellationControl)];
        hull_info->ReadTessConstantBuffer(tess_constants);
        info.hw.ls.ls_stride = tess_constants.ls_stride;
        break;
    }
    case HwStage::Hull:
        BuildCommon(regs.hs_program);
        break;
    case HwStage::Export:
        BuildCommon(regs.es_program);
        info.hw.es.vertex_data_size = regs.vgt_esgs_ring_itemsize;
        break;
    case HwStage::Geometry: {
        BuildCommon(regs.gs_program);
        info.hw.gs.num_outputs = MapOutputs(info.hw.gs.outputs, regs.vs_output_control);
        info.hw.gs.output_vertices = regs.vgt_gs_max_vert_out;
        info.hw.gs.num_invocations =
            regs.vgt_gs_instance_cnt.IsEnabled() ? regs.vgt_gs_instance_cnt.count : 1;
        if (regs.stage_enable.raw == AmdGpu::ShaderStageEnable::LsHsEsGs) {
            info.hw.gs.in_primitive = [&]() {
                switch (regs.tess_config.topology) {
                case AmdGpu::TessellationTopology::Point:
                    return AmdGpu::PrimitiveType::PointList;
                case AmdGpu::TessellationTopology::Line:
                    return AmdGpu::PrimitiveType::LineList;
                case AmdGpu::TessellationTopology::TriangleCw:
                case AmdGpu::TessellationTopology::TriangleCcw:
                    return AmdGpu::PrimitiveType::TriangleList;
                default:
                    UNREACHABLE();
                }
            }();
        } else {
            info.hw.gs.in_primitive = regs.primitive_type;
        }
        for (u32 stream_id = 0; stream_id < Shader::GsMaxOutputStreams; ++stream_id) {
            info.hw.gs.out_primitive[stream_id] =
                regs.vgt_gs_out_prim_type.GetPrimitiveType(stream_id);
        }
        info.hw.gs.in_vertex_data_size = regs.vgt_esgs_ring_itemsize;
        info.hw.gs.out_vertex_data_size = regs.vgt_gs_vert_itemsize[0];
        info.hw.gs.mode = regs.vgt_gs_mode.mode;
        const auto params_vc = AmdGpu::GetParams(regs.vs_program);
        info.hw.gs.vs_copy = params_vc.code;
        info.hw.gs.vs_copy_hash = params_vc.hash;
        DumpShader(info.hw.gs.vs_copy, info.hw.gs.vs_copy_hash, Shader::HwStage::Vertex, 0,
                   "copy.bin");
        break;
    }
    case HwStage::Vertex: {
        BuildCommon(regs.vs_program);
        info.hw.vs.user_clip_plane_mask = regs.clipper_control.user_clip_plane_enable;
        info.hw.vs.num_outputs = MapOutputs(info.hw.vs.outputs, regs.vs_output_control);
        info.hw.vs.emulate_depth_negative_one_to_one =
            !instance.IsDepthClipControlSupported() &&
            regs.clipper_control.clip_space == AmdGpu::ClipSpace::MinusWToW;
        info.hw.vs.clip_disable = regs.IsClipDisabled();
        break;
    }
    case HwStage::Fragment: {
        BuildCommon(regs.ps_program);
        info.hw.fs.en_flags = regs.ps_input_ena;
        info.hw.fs.addr_flags = regs.ps_input_addr;
        info.hw.fs.num_inputs = regs.num_interp;
        info.hw.fs.front_face_all_bits = regs.barycentric_control.front_face_all_bits;
        info.hw.fs.num_samples =
            regs.ps_input_addr.sample_coverage_ena && regs.ps_input_ena.sample_coverage_ena
                ? regs.aa_config.NumSamples()
                : 1;
        info.hw.fs.z_export_format = regs.z_export_format;
        u8 stencil_ref_export_enable = regs.depth_shader_control.stencil_op_val_export_enable |
                                       regs.depth_shader_control.stencil_test_val_export_enable;
        info.hw.fs.mrtz_mask = regs.depth_shader_control.z_export_enable |
                               (stencil_ref_export_enable << 1) |
                               (regs.depth_shader_control.mask_export_enable << 2) |
                               (regs.depth_shader_control.coverage_to_mask_enable << 3);
        const auto& cb0_blend = regs.blend_control[0];
        if (cb0_blend.enable) {
            info.hw.fs.dual_source_blending =
                LiverpoolToVK::IsDualSourceBlendFactor(cb0_blend.color_dst_factor) ||
                LiverpoolToVK::IsDualSourceBlendFactor(cb0_blend.color_src_factor);
            if (cb0_blend.separate_alpha_blend) {
                info.hw.fs.dual_source_blending |=
                    LiverpoolToVK::IsDualSourceBlendFactor(cb0_blend.alpha_dst_factor) ||
                    LiverpoolToVK::IsDualSourceBlendFactor(cb0_blend.alpha_src_factor);
            }
        } else {
            info.hw.fs.dual_source_blending = false;
        }
        const auto& ps_inputs = regs.ps_inputs;
        for (u32 i = 0; i < regs.num_interp; i++) {
            info.hw.fs.inputs[i] = {
                .param_index = u8(ps_inputs[i].input_offset),
                .is_default = bool(ps_inputs[i].use_default),
                .is_flat = bool(ps_inputs[i].flat_shade),
                .default_value = u8(ps_inputs[i].default_value),
            };
        }
        for (u32 i = 0; i < Shader::MaxColorBuffers; i++) {
            info.hw.fs.color_buffers[i] = graphics_key.color_buffers[i];
        }
        // Lowered user clip planes ride the same emulation path as guest-exported distances, so
        // the fragment side arms whenever the hardware vertex stage lowers them, keeping its input
        // locations in sync with the shifted vertex outputs.
        const bool lowers_user_clip_planes =
            regs.clipper_control.user_clip_plane_enable &&
            !regs.stage_enable.IsStageEnabled(static_cast<u32>(HwStage::Geometry));
        info.hw.fs.clip_distance_emulation =
            ((regs.vs_output_control.clip_distance_enable &&
              !regs.stage_enable.IsStageEnabled(static_cast<u32>(HwStage::Local))) ||
             lowers_user_clip_planes) &&
            profile.needs_clip_distance_emulation;
        break;
    }
    case HwStage::Compute: {
        FillComputeRuntimeInfo(info, liverpool->ActiveCsRegs());
        break;
    }
    default:
        break;
    }
    switch (l_stage) {
    case SwStage::Vertex:
        info.sw.vs.step_rate_0 = regs.vgt_instance_step_rate_0;
        info.sw.vs.step_rate_1 = regs.vgt_instance_step_rate_1;
        info.sw.vs.vertex_sgpr_offset = draw_indirect_params.vertex_sgpr_offset;
        info.sw.vs.instance_sgpr_offset = draw_indirect_params.instance_sgpr_offset;
        info.sw.vs.tess_emulated_primitive =
            regs.primitive_type == AmdGpu::PrimitiveType::RectList ||
            (regs.primitive_type == AmdGpu::PrimitiveType::QuadList && !DiagQuadTris());
        break;
    case SwStage::TessellationControl: {
        info.sw.tcs.num_input_control_points = regs.ls_hs_config.hs_input_control_points;
        info.sw.tcs.num_threads = regs.ls_hs_config.hs_output_control_points;
        info.sw.tcs.tess_type = regs.tess_config.type;
        info.sw.tcs.offchip_lds_enable = regs.hs_program.settings.oc_lds_en;
        break;
    }
    case SwStage::TessellationEval: {
        info.sw.tes.tess_type = regs.tess_config.type;
        info.sw.tes.tess_topology = regs.tess_config.topology;
        info.sw.tes.tess_partitioning = regs.tess_config.partitioning;
        break;
    }
    default:
        break;
    }
    return info;
}

PipelineCache::PipelineCache(const Instance& instance_, Scheduler& scheduler_,
                             AmdGpu::Liverpool* liverpool_, u32 sparse_page_shift)
    : instance{instance_}, scheduler{scheduler_}, liverpool{liverpool_},
      desc_heap{instance, scheduler.GetWorkSemaphore(), DescriptorHeapSizes} {
    const auto& vk12_props = instance.GetVk12Properties();
    profile = Shader::Profile{
        .max_viewport_width = instance.GetMaxViewportWidth(),
        .max_viewport_height = instance.GetMaxViewportHeight(),
        .max_shared_memory_size = instance.MaxComputeSharedMemorySize(),
        .supported_spirv = SpirvVersion1_6,
        .subgroup_size = instance.SubgroupSize(),
        .sparse_page_shift = sparse_page_shift,
        .support_int8 = instance.IsShaderInt8Supported(),
        .support_int16 = instance.IsShaderInt16Supported(),
        .support_int64 = instance.IsShaderInt64Supported(),
        .support_float16 = instance.IsShaderFloat16Supported(),
        .support_float64 = instance.IsShaderFloat64Supported(),
        .supports_denorm_behavior_independence =
            vk12_props.denormBehaviorIndependence != vk::ShaderFloatControlsIndependence::eNone,
        .supports_rounding_mode_independence =
            vk12_props.roundingModeIndependence != vk::ShaderFloatControlsIndependence::eNone,
        .support_fp16_denorm_preserve = bool(vk12_props.shaderDenormPreserveFloat16),
        .support_fp16_denorm_flush = bool(vk12_props.shaderDenormFlushToZeroFloat16),
        .support_fp16_round_to_zero = bool(vk12_props.shaderRoundingModeRTZFloat16),
        .support_fp32_denorm_preserve = bool(vk12_props.shaderDenormPreserveFloat32),
        .support_fp32_denorm_flush = bool(vk12_props.shaderDenormFlushToZeroFloat32),
        .support_fp32_round_to_zero = bool(vk12_props.shaderRoundingModeRTZFloat32),
        .support_fp64_denorm_preserve = bool(vk12_props.shaderDenormPreserveFloat64),
        .support_fp64_denorm_flush = bool(vk12_props.shaderDenormFlushToZeroFloat64),
        .support_fp64_round_to_zero = bool(vk12_props.shaderRoundingModeRTZFloat64),
        .support_fp16_signed_zero_inf_nan_preserve =
            bool(vk12_props.shaderSignedZeroInfNanPreserveFloat16),
        .support_fp32_signed_zero_inf_nan_preserve =
            bool(vk12_props.shaderSignedZeroInfNanPreserveFloat32),
        .support_fp64_signed_zero_inf_nan_preserve =
            bool(vk12_props.shaderSignedZeroInfNanPreserveFloat64),
        .supports_image_load_store_lod = instance_.IsImageLoadStoreLodSupported(),
        .supports_min_lod = instance_.IsShaderMinLodSupported(),
        .supports_native_cube_calc = instance_.IsAmdGcnShaderSupported(),
        .supports_trinary_minmax = instance_.IsAmdShaderTrinaryMinMaxSupported(),
        .supports_buffer_fp32_atomic_min_max =
            instance_.IsShaderAtomicFloatBuffer32MinMaxSupported(),
        .supports_image_fp32_atomic_min_max = instance_.IsShaderAtomicFloatImage32MinMaxSupported(),
        .supports_buffer_int64_atomics = instance_.IsBufferInt64AtomicsSupported(),
        .supports_shared_int64_atomics = instance_.IsSharedInt64AtomicsSupported(),
        .supports_workgroup_explicit_memory_layout =
            instance_.IsWorkgroupMemoryExplicitLayoutSupported(),
        .supports_amd_shader_explicit_vertex_parameter =
            instance_.IsAmdShaderExplicitVertexParameterSupported(),
        .supports_fragment_shader_barycentric = instance_.IsFragmentShaderBarycentricSupported(),
        .supports_shader_subgroup_clock = instance_.IsShaderSubgroupClockSupported(),
        .needs_manual_interpolation = instance.IsFragmentShaderBarycentricSupported() &&
                                      instance.GetDriverID() == vk::DriverId::eNvidiaProprietary,
        .needs_lds_barriers = instance.GetDriverID() == vk::DriverId::eNvidiaProprietary ||
                              instance.GetDriverID() == vk::DriverId::eMesaKosmickrisp,
        .needs_buffer_offsets = instance.StorageMinAlignment() > 4,
        .needs_unorm_fixup = instance.GetDriverID() == vk::DriverId::eMesaKosmickrisp,
        .needs_clip_distance_emulation = instance.GetDriverID() == vk::DriverId::eNvidiaProprietary,
        .supports_shader_stencil_export = instance_.IsShaderStencilExportSupported(),
    };

    LoadDriverCache();

    async_shader_compile = EmulatorSettings.IsAsyncShaderCompile();
    compiler = std::make_unique<PipelineCompiler>(PipelineCompiler::DefaultNumWorkers());
    // INFAMOUS_SYNC_TRANSLATE=1 translates shaders met for the first time on the GPU thread, as
    // before. Dumping and collecting shaders for the debug tools need that too.
    const char* sync_translate = std::getenv("INFAMOUS_SYNC_TRANSLATE");
    async_translate = !(sync_translate && sync_translate[0] == '1') &&
                      compiler->NumWorkers() > 0 && !EmulatorSettings.IsShaderCollect() &&
                      !EmulatorSettings.IsDumpShaders();
    const char* skip_writing = std::getenv("INFAMOUS_SKIP_WRITING_SHADERS");
    skip_must_run = skip_writing && skip_writing[0] == '1';
    const char* prefetch = std::getenv("INFAMOUS_PREFETCH_SHADERS");
    prefetch_shaders = !(prefetch && prefetch[0] == '0');
    LOG_INFO(Render_Vulkan,
             "Compiling pipelines on {} threads, async shader compile: {}, translating new "
             "shaders on them: {}, dispatches and memory-writing draws waited for: {}",
             compiler->NumWorkers(), async_shader_compile, async_translate, !skip_must_run);

    {
        const auto patch_dir = Common::FS::GetUserPath(Common::FS::PathType::ShaderDir) / "patch";
        std::error_code ec;
        std::filesystem::create_directories(patch_dir, ec);
        for (const auto& entry : std::filesystem::directory_iterator{patch_dir, ec}) {
            shader_patches.insert(entry.path().filename().string());
        }
    }

    WarmUp();
    instance.LogVramAt("pipelines warmed");
    PrepareGenericCompute();
    instance.LogVramAt("generic compute made");

    driver_cache_saver =
        std::jthread([this](std::stop_token token) { DriverCacheSaver(token); });
    // The app ends with quick_exit, which runs no destructors, so the last save is made there.
    static PipelineCache* exiting_cache = nullptr;
    if (!std::exchange(exiting_cache, this)) {
        std::at_quick_exit([] {
            if (exiting_cache) {
                exiting_cache->SaveDriverCache();
            }
        });
    }
}

PipelineCache::~PipelineCache() = default;

namespace {
constexpr std::string_view DriverCacheFileName = "driver_pipelines.bin";
} // Anonymous namespace

void PipelineCache::LoadDriverCache() {
    // The driver compiles each pipeline from SPIR-V to the GPU's code. Its own disk cache is keyed
    // to the executable's path and size limited, so each new build or a full cache made it all
    // compile again in game; this cache is the app's own and kept with the shader cache.
    driver_cache_path =
        Common::FS::GetUserPath(Common::FS::PathType::ShaderDir) / DriverCacheFileName;
    std::vector<u8> data;
    if (std::ifstream file{driver_cache_path, std::ios::binary}) {
        data.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    }
    if (!data.empty()) {
        // Data from another GPU or driver version is dropped here rather than left to the driver.
        const auto props = instance.GetPhysicalDevice().getProperties();
        VkPipelineCacheHeaderVersionOne header{};
        bool valid = data.size() >= sizeof(header);
        if (valid) {
            std::memcpy(&header, data.data(), sizeof(header));
            valid = header.headerVersion == VK_PIPELINE_CACHE_HEADER_VERSION_ONE &&
                    header.vendorID == props.vendorID && header.deviceID == props.deviceID &&
                    std::memcmp(header.pipelineCacheUUID, props.pipelineCacheUUID.data(),
                                VK_UUID_SIZE) == 0;
        }
        if (!valid) {
            LOG_INFO(Render_Vulkan, "Driver pipeline cache is from another GPU or driver, "
                                    "starting a new one");
            data.clear();
        }
    }
    const vk::PipelineCacheCreateInfo cache_info = {
        .initialDataSize = data.size(),
        .pInitialData = data.data(),
    };
    auto [cache_result, cache] = instance.GetDevice().createPipelineCacheUnique(cache_info);
    if (cache_result != vk::Result::eSuccess && !data.empty()) {
        LOG_WARNING(Render_Vulkan, "Driver pipeline cache could not be loaded: {}",
                    vk::to_string(cache_result));
        data.clear();
        auto empty_cache = instance.GetDevice().createPipelineCacheUnique({});
        cache_result = empty_cache.result;
        cache = std::move(empty_cache.value);
    }
    ASSERT_MSG(cache_result == vk::Result::eSuccess, "Failed to create pipeline cache: {}",
               vk::to_string(cache_result));
    pipeline_cache = std::move(cache);
    driver_cache_saved_size = data.size();
    LOG_INFO(Render_Vulkan, "Driver pipeline cache: {} KiB loaded", data.size() / 1024);
    instance.LogVramAt("driver pipeline cache read");
}

void PipelineCache::SaveDriverCache() {
    std::scoped_lock lock{driver_cache_mutex};
    auto [result, data] = instance.GetDevice().getPipelineCacheData(*pipeline_cache);
    // The cache only grows, so the same size means nothing new.
    if (result != vk::Result::eSuccess || data.size() <= driver_cache_saved_size) {
        return;
    }
    // Written aside and then put in place, so quitting halfway never leaves a broken file.
    auto temp_path = driver_cache_path;
    temp_path += ".tmp";
    {
        std::ofstream file{temp_path, std::ios::binary | std::ios::trunc};
        if (!file.write(reinterpret_cast<const char*>(data.data()),
                        static_cast<std::streamsize>(data.size()))) {
            return;
        }
    }
    std::error_code ec;
    std::filesystem::rename(temp_path, driver_cache_path, ec);
    if (ec) {
        LOG_WARNING(Render_Vulkan, "Couldn't save the driver pipeline cache: {}", ec.message());
        return;
    }
    driver_cache_saved_size = data.size();
    LOG_INFO(Render_Vulkan, "Driver pipeline cache: {} KiB saved", data.size() / 1024);
}

void PipelineCache::DriverCacheSaver(std::stop_token token) {
    Common::SetCurrentThreadName("InfamousSecondSon:PipelineCacheSaver");
    Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
    std::mutex mutex;
    std::condition_variable_any cv;
    std::unique_lock lock{mutex};
    while (!token.stop_requested()) {
        // Often enough that a crash or a kill loses little; the file is 100+ MB with the game's
        // pipelines, so not more often. Quitting saves it too.
        cv.wait_for(lock, token, std::chrono::seconds{60}, [] { return false; });
        SaveDriverCache();
    }
}

const GraphicsPipeline* PipelineCache::GetGraphicsPipeline(const DrawIndirectParams params) {
    lookup_pipeline = FindGraphicsPipeline(params);
    return lookup_pipeline;
}

bool PipelineCache::RepeatLookup(const GraphicsPipeline* pipeline, u32 changed_hw_stages) {
    if (!pipeline || pipeline != lookup_pipeline || draw_indirect_params.vertex_sgpr_offset != 0 ||
        draw_indirect_params.instance_sgpr_offset != 0 || DrawPipe::OnStageB() ||
        !instance.IsVertexInputDynamicState()) {
        return false;
    }
    const auto& regs = liverpool->ActiveRegs();
    const auto& key = pipeline->GetGraphicsKey();
    for (u32 hw = 0; hw < stage_records.size(); ++hw) {
        if ((changed_hw_stages >> hw & 1) == 0) {
            continue;
        }
        const auto& record = stage_records[hw];
        const auto* pgm = regs.ProgramForStage(hw);
        if (!record.valid || !pgm || !pgm->Address<u32*>()) {
            return false;
        }
        const auto params = AmdGpu::GetParams(*pgm);
        if (params.hash != record.params_hash) {
            return false;
        }
        auto binding = record.binding_in;
        const auto sw = static_cast<u32>(record.sw_stage);
        const auto result = GetProgram(static_cast<HwStage>(hw), record.sw_stage, params, binding);
        if (program_pending || std::get<0>(result) == nullptr ||
            std::get<2>(result) != key.stage_hashes[sw] || binding != record.binding_out) {
            // The full lookup puts everything right again.
            lookup_pipeline = nullptr;
            return false;
        }
        infos[sw] = std::get<0>(result);
        modules[sw] = std::get<1>(result);
    }
    return true;
}

const GraphicsPipeline* PipelineCache::FindGraphicsPipeline(const DrawIndirectParams params) {
    draw_indirect_params = params;
    if (!RefreshGraphicsKey()) {
        return nullptr;
    }
    // Draws mostly use the pipeline the draw before did, found without hashing the key again.
    if (last_graphics_pipeline && graphics_key == last_graphics_key) {
        return ReadyGraphicsPipeline(last_graphics_pipeline);
    }
    // The last one moves to the recent ones whichever way the new one is found.
    const auto remember_last = [&](GraphicsPipeline* pipeline) {
        if (last_graphics_pipeline) {
            recent_graphics[next_recent_graphics++ % NumRecentGraphics] = {
                last_graphics_key, last_graphics_pipeline};
        }
        last_graphics_key = graphics_key;
        last_graphics_pipeline = pipeline;
    };
    if (Render::FastPaths::Enabled()) {
        for (auto& [key, pipeline] : recent_graphics) {
            if (pipeline && key == graphics_key) {
                // Swapped with the last one, so two alternating stay found here.
                GraphicsPipeline* const found = pipeline;
                key = last_graphics_key;
                pipeline = last_graphics_pipeline;
                last_graphics_key = graphics_key;
                last_graphics_pipeline = found;
                return ReadyGraphicsPipeline(found);
            }
        }
    }
    const auto [it, is_new] = graphics_pipelines.try_emplace(graphics_key);
    if (is_new) {
        const auto pipeline_hash = std::hash<GraphicsPipelineKey>{}(graphics_key);
        LOG_INFO(Render_Vulkan, "Compiling graphics pipeline {:#x}", pipeline_hash);

        GraphicsPipeline::SerializationSupport sdata{};
        it.value() = std::make_unique<GraphicsPipeline>(
            instance, scheduler, desc_heap, profile, graphics_key, *pipeline_cache, infos,
            runtime_infos, fetch_shader, modules, sdata, false,
            async_shader_compile ? compiler.get() : nullptr);

        RegisterPipelineData(graphics_key, pipeline_hash, sdata);
        ++num_new_pipelines;

        if (EmulatorSettings.IsShaderCollect()) {
            for (auto stage = 0; stage < MaxShaderStages; ++stage) {
                if (infos[stage]) {
                    auto& m = modules[stage];
                    module_related_pipelines[m].emplace_back(graphics_key);
                }
            }
        }
    }
    GraphicsPipeline* pipeline = it->second.get();
    remember_last(pipeline);
    return ReadyGraphicsPipeline(pipeline);
}

/// Waits for a pipeline being built on a compiler thread, serving commands of other threads
/// meanwhile: game threads that need memory the GPU wrote copied back wait on this thread, and
/// a new effect's pipelines take 50-270 ms to build. Built here if no compiler thread took it
/// up within a moment.
static void WaitServing(const Pipeline& pipeline, AmdGpu::Liverpool* liverpool) {
    if (pipeline.IsReady()) {
        return;
    }
    const auto start = std::chrono::steady_clock::now();
    while (!pipeline.IsReady()) {
        if (std::chrono::steady_clock::now() - start >= std::chrono::milliseconds{2} &&
            pipeline.TryCompileHere()) {
            return;
        }
        liverpool->ServeCommands();
        std::this_thread::yield();
    }
}

/// Whether a stage of the pipeline writes memory through a buffer or an image.
static bool WritesMemory(const Pipeline& pipeline) {
    for (const auto* info : pipeline.GetStages()) {
        if (!info) {
            continue;
        }
        if (std::ranges::any_of(info->buffers, [](const auto& desc) { return desc.is_written; }) ||
            std::ranges::any_of(info->images, [](const auto& desc) { return desc.is_written; })) {
            return true;
        }
    }
    return false;
}

const GraphicsPipeline* PipelineCache::ReadyGraphicsPipeline(GraphicsPipeline* pipeline) {
    if (!pipeline->IsReady()) {
        // A pipeline met in game is still compiling: skip its draws for these few frames instead
        // of stalling the GPU thread. Pipelines from the pipeline cache are waited for, since
        // they are usually done or about to be, and so are ones whose draws write memory, as
        // skipping those can lose what the game keeps there (see MustRun).
        if (async_shader_compile && !pipeline->IsPreloaded() &&
            (skip_must_run || !WritesMemory(*pipeline))) {
            return nullptr;
        }
        const auto start = std::chrono::steady_clock::now();
        WaitServing(*pipeline, liverpool);
        const auto waited = std::chrono::steady_clock::now() - start;
        if (waited >= std::chrono::milliseconds{5}) {
            LOG_INFO(Render_Vulkan, "Waited {:.1f} ms for a graphics pipeline to build",
                     std::chrono::duration<double, std::milli>(waited).count());
        }
    }
    return pipeline;
}

const ComputePipeline* PipelineCache::GetComputePipeline() {
    if (!RefreshComputeKey()) {
        return nullptr;
    }
    const auto [it, is_new] = compute_pipelines.try_emplace(compute_key);
    if (is_new) {
        const auto pipeline_hash = std::hash<ComputePipelineKey>{}(compute_key);
        LOG_INFO(Render_Vulkan, "Compiling compute pipeline {:#x}", pipeline_hash);

        ComputePipeline::SerializationSupport sdata{};
        it.value() = std::make_unique<ComputePipeline>(instance, scheduler, desc_heap, profile,
                                                       *pipeline_cache, compute_key, *infos[0],
                                                       modules[0], sdata, false, compiler.get());
        // Generic shaders are kept in their own store, not in the pipeline cache.
        if (generic_hit) {
            ++generic_stats.not_built;
        } else {
            RegisterPipelineData(compute_key, sdata);
        }
        ++num_new_pipelines;

        if (EmulatorSettings.IsShaderCollect()) {
            auto& m = modules[0];
            module_related_pipelines[m].emplace_back(compute_key);
        }
    }
    const ComputePipeline* pipeline = it->second.get();
    // Dispatches are waited for: skipping one can lose state the game keeps on the GPU for good,
    // like particles emitted once (see MustRun). Draws skip a still compiling pipeline instead.
    if (!pipeline->IsReady()) {
        if (skip_must_run && !pipeline->IsPreloaded()) {
            return nullptr;
        }
        const auto start = std::chrono::steady_clock::now();
        WaitServing(*pipeline, liverpool);
        const auto waited = std::chrono::steady_clock::now() - start;
        if (waited >= std::chrono::milliseconds{5}) {
            LOG_INFO(Render_Vulkan, "Waited {:.1f} ms for compute pipeline {:#x} to build",
                     std::chrono::duration<double, std::milli>(waited).count(),
                     pipeline->GetStage(Shader::SwStage::Compute).pgm_hash);
        }
    }
    return pipeline;
}

const std::vector<Shader::BufferBounds>* PipelineCache::GetBufferBounds(const Shader::Info& stage) {
    if (stage.hw_stage != HwStage::Vertex || stage.sw_stage != SwStage::Vertex) {
        return nullptr;
    }
    // Results are never removed or moved (the map owns them by pointer), so each thread keeps
    // the ones it found without the lock, which the draw recording thread took for every draw.
    struct Memo {
        u64 hash;
        const std::vector<Shader::BufferBounds>* bounds;
    };
    thread_local std::array<Memo, 256> memo{};
    auto& remembered = memo[(stage.pgm_hash ^ (stage.pgm_hash >> 16)) & 255];
    if (remembered.bounds && remembered.hash == stage.pgm_hash) {
        return remembered.bounds;
    }
    std::unique_lock bounds_lock{buffer_bounds_mutex, std::defer_lock};
    if (look_up_ahead) {
        bounds_lock.lock();
    }
    if (const auto it = buffer_bounds.find(stage.pgm_hash); it != buffer_bounds.end()) {
        if (it->second) {
            remembered = {stage.pgm_hash, it->second.get()};
        }
        return it->second.get();
    }
    if (look_up_ahead && DrawPipe::OnStageB()) {
        // Found by the GPU command thread right after its lookup; translating here would use
        // its runtime info and pools, which are for a later draw by now.
        return nullptr;
    }
    const auto& regs = liverpool->ActiveRegs();
    const auto* pgm = regs.ProgramForStage(static_cast<u32>(HwStage::Vertex));
    if (!pgm || !pgm->Address<u32*>()) {
        return nullptr;
    }
    const auto params = AmdGpu::GetParams(*pgm);
    if (params.hash != stage.pgm_hash) {
        return nullptr;
    }
    // Translated again only to look at its IR: the IR isn't kept, and what is cached of a
    // shader on disk is only its translation's result.
    const auto start = std::chrono::steady_clock::now();
    auto runtime_info = runtime_infos[static_cast<u32>(SwStage::Vertex)];
    Shader::Info info(HwStage::Vertex, SwStage::Vertex, params);
    const auto program = Shader::TranslateProgram(params.code, pools, info, runtime_info, profile);
    std::string failure;
    auto result = Shader::AnalyzeBufferBounds(program, info, &failure);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                                start)
                          .count();
    auto& slot = buffer_bounds[stage.pgm_hash];
    // The translation the draw uses was made the same way, so its buffers come in the same
    // order; anything else and nothing is told.
    if (info.buffers.size() != stage.buffers.size()) {
        LOG_WARNING(Render_Vulkan,
                    "Buffer bounds of vertex shader {:#x}: translated again with {} buffers "
                    "instead of {}, not used",
                    stage.pgm_hash, info.buffers.size(), stage.buffers.size());
        return nullptr;
    }
    LOG_INFO(Render_Vulkan,
             "Buffer bounds of vertex shader {:#x}: {} of {} buffers can be bounded, found in "
             "{:.1f} ms{}{}",
             stage.pgm_hash, result.size(), info.buffers.size(), ms,
             failure.empty() ? "" : "; not ", failure);
    slot = std::make_unique<std::vector<Shader::BufferBounds>>(std::move(result));
    return slot.get();
}

bool PipelineCache::RefreshGraphicsKey() {
    const auto& regs = liverpool->ActiveRegs();
    auto& key = graphics_key;
    const bool db_enabled = regs.depth_buffer.DepthValid() || regs.depth_buffer.StencilValid();
    const bool skip_cb_binding =
        regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable;

    // The part of the key made from registers alone, before the stages, is the same while no
    // register but shader user data and per-draw counts changed (Liverpool's state serial),
    // and is copied instead of made again. Not with the draw pipeline, whose registers are a
    // copy.
    const u64 serial = liverpool->pipe_dirty.state_serial;
    if (!DrawPipe::OnStageB() && reg_key_valid && serial == reg_key_serial &&
        Render::FastPaths::Enabled()) {
        key = reg_key;
    } else {
        BuildRegisterKey(db_enabled, skip_cb_binding);
        reg_key = key;
        reg_key_serial = serial;
        reg_key_valid = !DrawPipe::OnStageB();
    }

    // Compile and bind shader stages
    if (!RefreshGraphicsStages()) {
        return false;
    }
    return FinishGraphicsKey(db_enabled, skip_cb_binding);
}

void PipelineCache::BuildRegisterKey(bool db_enabled, bool skip_cb_binding) {
    std::memset(&graphics_key, 0, sizeof(GraphicsPipelineKey));
    const auto& regs = liverpool->ActiveRegs();
    auto& key = graphics_key;

    key.z_format = regs.depth_buffer.DepthValid() ? regs.depth_buffer.z_info.format
                                                  : AmdGpu::DepthBuffer::ZFormat::Invalid;
    key.stencil_format = regs.depth_buffer.StencilValid()
                             ? regs.depth_buffer.stencil_info.format
                             : AmdGpu::DepthBuffer::StencilFormat::Invalid;
    key.depth_clamp_enable = !regs.depth_render_override.disable_viewport_clamp;
    // Only the far clip off (an infinite far plane) turns clipping off for both: the shadow maps
    // (~3.9k draws a frame) need it, keeping near on cut their casters (11-13, reverted).
    key.depth_clip_enable = regs.clipper_control.ZclipEnable();
    key.clip_space = regs.clipper_control.clip_space;
    key.provoking_vtx_last = regs.polygon_control.provoking_vtx_last;
    key.prim_type = DiagQuadTris() && regs.primitive_type == AmdGpu::PrimitiveType::QuadList
                        ? AmdGpu::PrimitiveType::TriangleList
                        : regs.primitive_type;
    key.polygon_mode = regs.polygon_control.PolyMode();
    key.patch_control_points =
        regs.stage_enable.hs_en ? regs.ls_hs_config.hs_input_control_points : 0;
    key.logic_op = regs.color_control.rop3;
    key.depth_samples = db_enabled ? regs.depth_buffer.NumSamples() : 1;
    key.num_samples = key.depth_samples;
    key.cb_shader_mask = regs.color_shader_mask;

    // First pass to fill render target information needed by shader recompiler
    for (s32 cb = 0; cb < AmdGpu::NUM_COLOR_BUFFERS && !skip_cb_binding; ++cb) {
        const auto& col_buf = regs.color_buffers[cb];
        if (!col_buf || !regs.color_target_mask.GetMask(cb)) {
            // No attachment bound or writing to it is disabled.
            continue;
        }

        // Fill color target information
        auto& color_buffer = key.color_buffers[cb];
        color_buffer.data_format = col_buf.GetDataFmt();
        color_buffer.num_format = col_buf.GetNumberFmt();
        color_buffer.num_conversion = col_buf.GetNumberConversion();
        color_buffer.export_format = regs.color_export_format.GetFormat(cb);
        color_buffer.swizzle = col_buf.Swizzle();

        const auto& bc = regs.blend_control[cb];
        color_buffer.blend_self_scale =
            bc.enable && !col_buf.info.blend_bypass &&
            (bc.color_func == AmdGpu::BlendControl::BlendFunc::Min ||
             bc.color_func == AmdGpu::BlendControl::BlendFunc::Max) &&
            bc.color_src_factor == AmdGpu::BlendControl::BlendFactor::SrcColor &&
            bc.color_dst_factor == AmdGpu::BlendControl::BlendFactor::DstColor;
    }
}

bool PipelineCache::FinishGraphicsKey(bool db_enabled, bool skip_cb_binding) {
    const auto& regs = liverpool->ActiveRegs();
    auto& key = graphics_key;

    // Second pass to mask out render targets not written by shader and fill remaining info
    u8 color_samples = 0;
    bool all_color_samples_same = true;
    for (s32 cb = 0; cb < key.num_color_attachments && !skip_cb_binding; ++cb) {
        const auto& col_buf = regs.color_buffers[cb];
        const u32 target_mask = regs.color_target_mask.GetMask(cb);
        if (!col_buf || !target_mask) {
            continue;
        }
        if ((key.mrt_mask & (1u << cb)) == 0) {
            std::memset(&key.color_buffers[cb], 0, sizeof(Shader::PsColorBuffer));
            continue;
        }

        // Fill color blending information
        if (regs.blend_control[cb].enable && !col_buf.info.blend_bypass) {
            key.blend_controls[cb] = regs.blend_control[cb];
        }

        // Apply swizzle to target mask
        key.write_masks[cb] =
            vk::ColorComponentFlags{key.color_buffers[cb].swizzle.ApplyMask(target_mask)};

        // DLSS upscaling: HUD draws into the HUD layer also write alpha (ApplyHudLayerMask), but
        // their alpha blend is whatever the game set for a channel it never wrote. The layer's
        // alpha must be coverage, consistent with the colour equation: ONE_MINUS_SRC_ALPHA ->
        // A = As + Ad (1 - As); ONE (additive) -> A unchanged; ZERO -> A = As. Draws that read the
        // destination colour stay as they were. From axylpup's inFAMOUS Second Son build.
        if (cb == 0 && key.blend_controls[0].enable && Dlss::UpscaleWanted() &&
            col_buf.Address() == Dlss::g_hud_layer_addr.load(std::memory_order_relaxed) &&
            !(key.write_masks[0] & vk::ColorComponentFlagBits::eA)) {
            using Factor = AmdGpu::BlendControl::BlendFactor;
            auto& bc = key.blend_controls[0];
            const Factor src = bc.color_src_factor;
            const Factor dst = bc.color_dst_factor;
            // A dark brush darkening what is below (DST_COLOR / ONE_MINUS_SRC_ALPHA) counts as
            // "over" with coverage As.
            const bool darken_over = src == Factor::DstColor && dst == Factor::OneMinusSrcAlpha;
            const bool reads_dst = !darken_over && (src == Factor::DstColor ||
                                                    src == Factor::OneMinusDstColor ||
                                                    src == Factor::DstAlpha ||
                                                    src == Factor::OneMinusDstAlpha);
            if (!reads_dst && (dst == Factor::OneMinusSrcAlpha || dst == Factor::One ||
                               dst == Factor::Zero)) {
                bc.separate_alpha_blend = 1;
                bc.alpha_src_factor = dst == Factor::One ? Factor::Zero : Factor::One;
                bc.alpha_dst_factor = dst == Factor::Zero  ? Factor::Zero
                                      : dst == Factor::One ? Factor::One
                                                           : Factor::OneMinusSrcAlpha;
                bc.alpha_func = AmdGpu::BlendControl::BlendFunc::Add;
            }
        }
        // Fill color samples
        const u8 prev_color_samples = std::exchange(color_samples, col_buf.NumSamples());
        all_color_samples_same &= color_samples == prev_color_samples || prev_color_samples == 0;
        key.color_samples[cb] = color_samples;
        key.num_samples = std::max(key.num_samples, color_samples);
    }

    // Force all color samples to match depth samples to avoid unsupported MSAA configuration
    if (color_samples != 0) {
        const bool depth_mismatch = db_enabled && color_samples != key.depth_samples;
        if (!all_color_samples_same && !instance.IsMixedAnySamplesSupported() ||
            all_color_samples_same && depth_mismatch && !instance.IsMixedDepthSamplesSupported()) {
            key.color_samples.fill(key.depth_samples);
            key.num_samples = key.depth_samples;
        }
    }

    return true;
}

bool PipelineCache::RefreshGraphicsStages() {
    const auto& regs = liverpool->ActiveRegs();
    auto& key = graphics_key;
    fetch_shader = nullptr;
    stage_records = {};

    Shader::Backend::Bindings binding{};
    const auto bind_stage = [&](HwStage stage_in, SwStage stage_out) -> bool {
        const auto stage_in_idx = static_cast<u32>(stage_in);
        const auto stage_out_idx = static_cast<u32>(stage_out);
        if (!regs.stage_enable.IsStageEnabled(stage_in_idx)) {
            key.stage_hashes[stage_out_idx] = 0;
            infos[stage_out_idx] = nullptr;
            return false;
        }

        const auto* pgm = regs.ProgramForStage(stage_in_idx);
        if (!pgm || !pgm->Address<u32*>()) {
            key.stage_hashes[stage_out_idx] = 0;
            infos[stage_out_idx] = nullptr;
            return false;
        }

        const auto params = AmdGpu::GetParams(*pgm);
        const auto binding_in = binding;
        std::tie(infos[stage_out_idx], modules[stage_out_idx], key.stage_hashes[stage_out_idx]) =
            GetProgram(stage_in, stage_out, params, binding);
        stage_records[stage_in_idx] = {!program_pending, stage_out, params.hash, binding_in,
                                       binding};
        // The stages after one still being translated would be bound from the wrong binding
        // numbers, so the draw stops here and is skipped.
        return !program_pending;
    };

    infos.fill(nullptr);
    modules.fill(nullptr);
    program_pending = false;

    bind_stage(HwStage::Fragment, SwStage::Fragment);
    if (program_pending) {
        return false;
    }

    const auto* fs_info = infos[static_cast<u32>(SwStage::Fragment)];
    key.mrt_mask = fs_info ? fs_info->mrt_mask : 0u;
    key.num_color_attachments = std::bit_width(key.mrt_mask);

    switch (regs.stage_enable.raw) {
    case AmdGpu::ShaderStageEnable::VgtStages::EsGs:
        if (!instance.IsGeometryStageSupported()) {
            LOG_WARNING(Render_Vulkan, "Geometry shader stage unsupported, skipping");
            return false;
        }
        if (regs.vgt_gs_mode.onchip || regs.vgt_strmout_config.raw) {
            LOG_WARNING(Render_Vulkan, "Geometry shader features unsupported, skipping");
            return false;
        }
        if (!bind_stage(HwStage::Export, SwStage::Vertex)) {
            return false;
        }
        if (!bind_stage(HwStage::Geometry, SwStage::Geometry)) {
            return false;
        }
        break;
    case AmdGpu::ShaderStageEnable::VgtStages::LsHs:
        if (!instance.IsTessellationSupported()) {
            return false;
        }
        if (!bind_stage(HwStage::Hull, SwStage::TessellationControl)) {
            return false;
        }
        if (!bind_stage(HwStage::Vertex, SwStage::TessellationEval)) {
            return false;
        }
        if (!bind_stage(HwStage::Local, SwStage::Vertex)) {
            return false;
        }
        break;
    case AmdGpu::ShaderStageEnable::VgtStages::LsHsEsGs:
        if (!instance.IsTessellationSupported()) {
            return false;
        }
        if (!instance.IsGeometryStageSupported()) {
            LOG_WARNING(Render_Vulkan, "Geometry shader stage unsupported, skipping");
            return false;
        }
        if (regs.vgt_gs_mode.onchip || regs.vgt_strmout_config.raw) {
            LOG_WARNING(Render_Vulkan, "Geometry shader features unsupported, skipping");
            return false;
        }
        if (!bind_stage(HwStage::Hull, SwStage::TessellationControl)) {
            return false;
        }
        if (!bind_stage(HwStage::Export, SwStage::TessellationEval)) {
            return false;
        }
        if (!bind_stage(HwStage::Local, SwStage::Vertex)) {
            return false;
        }
        if (!bind_stage(HwStage::Geometry, SwStage::Geometry)) {
            return false;
        }
        break;
    case AmdGpu::ShaderStageEnable::VgtStages::Vs:
        bind_stage(HwStage::Vertex, SwStage::Vertex);
        break;
    default:
        LOG_WARNING(Render_Vulkan, "unimplemented shader stage {}", (u32)regs.stage_enable.raw);
        return false;
    }
    if (program_pending) {
        return false;
    }

    const auto* vs_info = infos[static_cast<u32>(SwStage::Vertex)];
    if (vs_info && fetch_shader && !instance.IsVertexInputDynamicState()) {
        // Without vertex input dynamic state, the pipeline needs to specialize on format.
        // Stride will still be handled outside the pipeline using dynamic state.
        u32 vertex_binding = 0;
        for (const auto& attrib : fetch_shader->attributes) {
            const auto& buffer = attrib.GetSharp(*vs_info);
            ASSERT_MSG(vertex_binding < MaxVertexBufferCount,
                       "Vertex attribute binding count exceeded limit: {} >= {}", vertex_binding,
                       MaxVertexBufferCount);
            key.vertex_buffer_formats[vertex_binding++] =
                Render::Vk::LiverpoolToVK::SurfaceFormat(buffer.GetDataFmt(), buffer.GetNumberFmt());
        }
    }

    return true;
}

bool PipelineCache::RefreshComputeKey() {
    Shader::Backend::Bindings binding{};
    const auto& cs_pgm = liverpool->ActiveCsRegs();
    const auto cs_params = AmdGpu::GetParams(cs_pgm);
    program_pending = false;
    std::tie(infos[0], modules[0], compute_key.value) =
        GetProgram(HwStage::Compute, SwStage::Compute, cs_params, binding);
    return !program_pending;
}

vk::ShaderModule PipelineCache::CompileModule(Shader::Info& info, Shader::RuntimeInfo& runtime_info,
                                              const std::span<const u32>& code, size_t perm_idx,
                                              Shader::Backend::Bindings& binding) {
    LOG_INFO(Render_Vulkan, "Compiling {} shader {:#x} {}", info.hw_stage, info.pgm_hash,
             perm_idx != 0 ? "(permutation)" : "");
    DumpShader(code, info.pgm_hash, info.hw_stage, perm_idx, "bin");

    const auto start = std::chrono::steady_clock::now();
    const auto ir_program = Shader::TranslateProgram(code, pools, info, runtime_info, profile);
    auto spv = Shader::Backend::SPIRV::EmitSPIRV(profile, runtime_info, ir_program, binding);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    Common::Perf::Record(Common::Perf::Stall::ShaderTranslate,
                         std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count());
    if (elapsed >= std::chrono::milliseconds{3}) {
        LOG_INFO(Render_Vulkan, "Translated {} shader {:#x} in {:.1f} ms", info.hw_stage,
                 info.pgm_hash, std::chrono::duration<double, std::milli>(elapsed).count());
    }
    if ((info.uses_buffer_atomic_float_min_max && !profile.supports_buffer_fp32_atomic_min_max) ||
        (info.uses_image_atomic_float_min_max && !profile.supports_image_fp32_atomic_min_max)) {
        LOG_INFO(Render_Vulkan, "{} shader {:#x} does float atomic min/max with integer atomics",
                 info.hw_stage, info.pgm_hash);
    }
    DumpShader(spv, info.pgm_hash, info.hw_stage, perm_idx, "spv");

    vk::ShaderModule module;

    auto patch = EmulatorSettings.IsPatchShaders()
                     ? GetShaderPatch(info.pgm_hash, info.hw_stage, perm_idx, "spv")
                     : std::nullopt;
    if (!patch) {
        patch = GetGameShader(info.pgm_hash, info.hw_stage, spv);
    }
    const bool is_patched = patch.has_value();
    if (is_patched) {
        LOG_INFO(Loader, "Loaded patch for {} shader {:#x}", info.hw_stage, info.pgm_hash);
        module = CompileSPV(*patch, instance.GetDevice());
    } else {
        module = CompileSPV(spv, instance.GetDevice());
    }

    RegisterShaderBinary(std::move(spv), info.pgm_hash, perm_idx);

    const auto name = GetShaderName(info.hw_stage, info.pgm_hash, perm_idx);
    Render::Vk::SetObjectName(instance.GetDevice(), module, name);
    if (EmulatorSettings.IsShaderCollect()) {
        DebugState.CollectShader(name, info.sw_stage, module, spv, code,
                                 patch ? *patch : std::span<const u32>{}, is_patched);
    }
    return module;
}

PipelineCache::Result PipelineCache::GetProgram(HwStage hw_stage, SwStage sw_stage,
                                                const Shader::ShaderParams& params,
                                                Shader::Backend::Bindings& binding) {
    // Looked at in place on the fast path, which ~90% of lookups take: copying the struct for
    // each stage of each draw was a good part of this function's time. Copied before anything
    // that may wait and serve other commands, or change it.
    const Shader::RuntimeInfo* runtime = &BuildRuntimeInfo(hw_stage, sw_stage);
    std::optional<Shader::RuntimeInfo> runtime_copy;
    const auto own_runtime_info = [&]() -> Shader::RuntimeInfo& {
        if (!runtime_copy) {
            runtime_copy.emplace(*runtime);
            runtime = &*runtime_copy;
        }
        return *runtime_copy;
    };
    generic_hit = false;
    if (hw_stage == HwStage::Compute && !generic_compute.empty()) {
        if (auto result = GetGenericCompute(params, *runtime, binding)) {
            generic_hit = true;
            return *result;
        }
    }
    // A stage mostly runs the program it ran for the draw before, found without the hash map.
    // Programs are never removed, and live behind stable pointers.
    auto& last_program = last_programs[static_cast<size_t>(hw_stage)];
    Program* found_program = last_program.first == params.hash ? last_program.second : nullptr;
    auto it_pgm = found_program ? program_cache.end() : program_cache.find(params.hash);
    if (!found_program && it_pgm == program_cache.end()) {
        auto& runtime_info = own_runtime_info();
        if (!async_translate) {
            return CompileProgram(hw_stage, sw_stage, params, runtime_info, binding);
        }
        // Met for the first time: translated on a compiler thread while its draws are skipped.
        auto [it_pending, is_new] = pending_programs.try_emplace(params.hash);
        if (is_new) {
            it_pending.value() =
                StartTranslation(hw_stage, sw_stage, params, runtime_info, binding, 0, nullptr);
        }
        if (it_pending.value()->prebuild_compute &&
            it_pending.value()->runtime_info != runtime_info) {
            // Started ahead with registers that turned out other than this dispatch's: its
            // translation would become the program's info, so it is made again with these.
            it_pending.value()->job->Cancel();
            it_pending.value() =
                StartTranslation(hw_stage, sw_stage, params, runtime_info, binding, 0, nullptr);
        }
        PendingShader& pending = *it_pending.value();
        if (!pending.job->IsDone()) {
            if (!MustRun(hw_stage, params)) {
                program_pending = true;
                return {nullptr, vk::ShaderModule{}, 0};
            }
            WaitForMustRun(*pending.job, params.hash, "shader translation");
        }
        auto new_program = std::make_unique<Program>();
        new_program->info = std::move(*pending.info);
        new_program->info.UserData() = params.user_data;
        pending.spec.info = &new_program->info;
        RegisterShaderMeta(new_program->info, pending.spec.fetch_shader_data, pending.spec,
                           HashCombine(params.hash, 0), 0);
        // Other threads' per-draw fields are left as a program translated here leaves them
        // (empty): translation copied its own into every one, and their user data then pointed
        // into the pending shader's copy, freed just below.
        for (auto& fields : new_program->info.draw_fields) {
            if (&fields != &new_program->info.draw_fields[Shader::t_draw_fields]) {
                fields = {};
            }
        }
        RegisterShaderBinary(std::move(pending.spv), params.hash, 0);
        new_program->AddPermut(pending.module, std::move(pending.spec));
        pending_programs.erase(it_pending);
        // From here it is looked up like any other, for this draw's permutation.
        it_pgm = program_cache.emplace(params.hash, std::move(new_program)).first;
    }
    if (!found_program) {
        found_program = it_pgm.value().get();
        last_program = {params.hash, found_program};
    }

    Program* const program = found_program;
    if (sw_stage == SwStage::Fragment && Dlss::Enabled()) [[unlikely]] {
        // DLSS finds the game's anti-aliasing resolve and its jitter source by these.
        Dlss::NoteProgram(program->info, params.hash, params.Base());
        Dlss::NoteWeightsInfo(program->info, params.Base());
    }
    if (!program->pending_permuts.empty()) {
        FinishPermutations(*program, params.hash);
    }
    auto& info = program->info;
    info.PgmBase() = params.Base(); // Needs to be actualized for inline cbuffer address fixup
    info.UserData() = params.user_data;
    info.RefreshFlatBuf();


    Common::Perf::Count(Common::Perf::Counter::ShaderLookups);
    if (!program->sharp_dwords_found) {
        program->FindSharpDwords();
    }
    const auto* lookup_dwords = program->LookupDwords();
    // Newest first, as the lookups made last are the likeliest to come again.
    for (size_t i = 1; i <= Program::NumLastLookups; ++i) {
        const auto& last =
            program->last_lookups[(program->next_last_lookup + Program::NumLastLookups - i) %
                                  Program::NumLastLookups];
        if (!last.valid || last.perm_idx >= program->modules.size()) {
            continue;
        }
        auto& last_module = program->modules[last.perm_idx];
        if (last.Matches(info, *runtime, binding, last_module.spec.fetch_shader_data,
                         lookup_dwords)) {
            Common::Perf::Count(Common::Perf::Counter::ShaderLookupsRemembered);
            info.AddBindings(binding);
            if (auto& fetch = last_module.spec.fetch_shader_data; !fetch.Empty()) {
                fetch_shader = &fetch;
            }
            return std::make_tuple(&program->info, last_module.module,
                                   HashCombine(params.hash, last.perm_idx));
        }
    }

    if (!lookup_dwords) {
        Common::Perf::Count(Common::Perf::Counter::ShaderLookupMissesAllDwords);
    }
    auto& runtime_info = own_runtime_info();
    const auto start = binding;
    auto spec = Shader::StageSpecialization(info, runtime_info, profile, binding);

    size_t perm_idx = program->modules.size();
    u64 perm_hash = HashCombine(params.hash, perm_idx);

    vk::ShaderModule module{};

    auto it = std::ranges::find(program->modules, spec, &Program::Module::spec);
    if (it == program->modules.end() && async_translate &&
        std::ranges::find(program->sync_specs, spec) == program->sync_specs.end()) {
        // A new permutation: translated on a compiler thread like a new program.
        auto started = std::ranges::find_if(
            program->pending_permuts, [&](const auto& pending) { return spec == pending->spec; });
        if (started == program->pending_permuts.end()) {
            const size_t perm_idx_hint = program->modules.size() + program->pending_permuts.size();
            program->pending_permuts.push_back(StartTranslation(
                hw_stage, sw_stage, params, runtime_info, start, perm_idx_hint, &spec));
            started = std::prev(program->pending_permuts.end());
        }
        if (!MustRun(hw_stage, params)) {
            program_pending = true;
            return {nullptr, vk::ShaderModule{}, 0};
        }
        WaitForMustRun(*(*started)->job, params.hash, "shader permutation");
        FinishPermutations(*program, params.hash);
        // Not there when its translation came out stale: made below, on this thread.
        it = std::ranges::find(program->modules, spec, &Program::Module::spec);
    }
    if (it == program->modules.end()) {
        auto new_info = Shader::Info(hw_stage, sw_stage, params);
        module = CompileModule(new_info, runtime_info, params.code, perm_idx, binding);

        RegisterShaderMeta(info, spec.fetch_shader_data, spec, perm_hash, perm_idx);
        program->AddPermut(module, std::move(spec));
    } else {
        info.AddBindings(binding);
        module = it->module;
        perm_idx = std::distance(program->modules.begin(), it);
        perm_hash = HashCombine(params.hash, perm_idx);
    }
    if (auto& fetch = program->modules[perm_idx].spec.fetch_shader_data; !fetch.Empty()) {
        fetch_shader = &fetch;
    }
    // The oldest lookup makes way, as the ones made since are more likely to come again.
    auto& last = program->last_lookups[program->next_last_lookup];
    program->next_last_lookup = (program->next_last_lookup + 1) % Program::NumLastLookups;
    last.Remember(info, runtime_info, start, perm_idx,
                  program->modules[perm_idx].spec.fetch_shader_data, lookup_dwords);
    return std::make_tuple(&program->info, module, perm_hash);
}

PipelineCache::Result PipelineCache::CompileProgram(HwStage hw_stage, SwStage sw_stage,
                                                    const Shader::ShaderParams& params,
                                                    Shader::RuntimeInfo& runtime_info,
                                                    Shader::Backend::Bindings& binding) {
    auto& program = program_cache[params.hash];
    program = std::make_unique<Program>(hw_stage, sw_stage, params);
    auto start = binding;
    const auto module = CompileModule(program->info, runtime_info, params.code, 0, binding);
    auto spec = Shader::StageSpecialization(program->info, runtime_info, profile, start);
    const auto perm_hash = HashCombine(params.hash, 0);

    RegisterShaderMeta(program->info, spec.fetch_shader_data, spec, perm_hash, 0);
    program->AddPermut(module, std::move(spec));
    if (auto& fetch = program->modules[0].spec.fetch_shader_data; !fetch.Empty()) {
        fetch_shader = &fetch;
    }
    return std::make_tuple(&program->info, module, perm_hash);
}

std::unique_ptr<PendingShader> PipelineCache::StartTranslation(
    HwStage hw_stage, SwStage sw_stage, const Shader::ShaderParams& params,
    const Shader::RuntimeInfo& runtime_info, const Shader::Backend::Bindings& start,
    size_t perm_idx_hint, Shader::StageSpecialization* spec, bool prebuild) {
    auto pending = std::make_unique<PendingShader>();
    pending->new_program = spec == nullptr;
    pending->prebuild_compute = prebuild && hw_stage == HwStage::Compute;
    std::ranges::copy(params.user_data, pending->user_data.begin());
    const Shader::ShaderParams snapshot = {
        .user_data = std::span<const u32, Shader::ShaderParams::NumShaderUserData>{
            pending->user_data},
        .code = params.code,
        .hash = params.hash,
    };
    pending->info = std::make_unique<Shader::Info>(hw_stage, sw_stage, snapshot);
    // The per-draw fields were set in this thread's copy (Shader::t_draw_fields); the compiler
    // thread reads its own, which stayed empty when the GPU command thread looked ahead (front
    // lookup), and a vertex shader's fetch shader was then read from address 0.
    for (auto& fields : pending->info->draw_fields) {
        if (&fields != &pending->info->draw_fields[Shader::t_draw_fields]) {
            fields = pending->info->draw_fields[Shader::t_draw_fields];
        }
    }
    pending->runtime_info = runtime_info;
    pending->start = start;
    pending->code = params.code;
    pending->perm_idx_hint = perm_idx_hint;
    if (spec) {
        // Copied, not moved: the caller looks its permutation up with it once translated, and a
        // moved-from specialization matched nothing in the PGO build ("Permutation not added").
        pending->spec = *spec;
    }
    PendingShader* const job_pending = pending.get();
    // Work met ahead of time queues behind work the GPU thread is skipping or waiting on.
    pending->job =
        compiler->Submit([this, job_pending] { TranslateShader(*job_pending); }, !prebuild);
    return pending;
}

void PipelineCache::TranslateShader(PendingShader& pending) {
    // INFAMOUS_STALE_CHECK=0: permutations are used whatever memory their translation read.
    static const bool stale_check = [] {
        const char* env = std::getenv("INFAMOUS_STALE_CHECK");
        return !(env && env[0] == '0');
    }();
    // Each compiler thread keeps its own pools; the ones of the cache belong to the GPU thread.
    thread_local Shader::Pools thread_pools;
    auto& info = *pending.info;
    LOG_INFO(Render_Vulkan, "Compiling {} shader {:#x} {}on a compiler thread", info.hw_stage,
             info.pgm_hash, pending.new_program ? "" : "(permutation) ");

    auto runtime_info = pending.runtime_info;
    auto binding = pending.start;
    const auto start_time = std::chrono::steady_clock::now();
    const auto ir_program =
        Shader::TranslateProgram(pending.code, thread_pools, info, runtime_info, profile);
    pending.spv = Shader::Backend::SPIRV::EmitSPIRV(profile, runtime_info, ir_program, binding);
    // Translation filled this thread's copy of the per-draw fields (the walked user data): every
    // thread that uses or saves the program reads its own.
    for (auto& fields : info.draw_fields) {
        if (&fields != &info.draw_fields[Shader::t_draw_fields]) {
            fields = info.draw_fields[Shader::t_draw_fields];
        }
    }
    const auto elapsed = std::chrono::steady_clock::now() - start_time;
    if (elapsed >= std::chrono::milliseconds{3}) {
        LOG_INFO(Render_Vulkan, "Translated {} shader {:#x} in {:.1f} ms, off the GPU thread",
                 info.hw_stage, info.pgm_hash,
                 std::chrono::duration<double, std::milli>(elapsed).count());
    }
    if ((info.uses_buffer_atomic_float_min_max && !profile.supports_buffer_fp32_atomic_min_max) ||
        (info.uses_image_atomic_float_min_max && !profile.supports_image_fp32_atomic_min_max)) {
        LOG_INFO(Render_Vulkan, "{} shader {:#x} does float atomic min/max with integer atomics",
                 info.hw_stage, info.pgm_hash);
    }
    if (pending.new_program) {
        // As on the GPU thread: the specialization of a new program is made after translation,
        // from what translation found.
        pending.spec = Shader::StageSpecialization(info, runtime_info, profile, pending.start);
    } else if (stale_check) {
        // A permutation's specialization was made from the draw's sharps; translation read them
        // again from game memory, frames later. Told apart when they no longer agree.
        const Shader::StageSpecialization made{info, pending.runtime_info, profile,
                                               pending.start};
        if (!(made == pending.spec)) {
            pending.stale = true;
            return;
        }
    }

    auto patch = EmulatorSettings.IsPatchShaders()
                     ? GetShaderPatch(info.pgm_hash, info.hw_stage, pending.perm_idx_hint, "spv")
                     : std::nullopt;
    if (!patch) {
        patch = GetGameShader(info.pgm_hash, info.hw_stage, pending.spv);
    }
    if (patch) {
        LOG_INFO(Loader, "Loaded patch for {} shader {:#x}", info.hw_stage, info.pgm_hash);
        pending.module = CompileSPV(*patch, instance.GetDevice());
    } else {
        pending.module = CompileSPV(pending.spv, instance.GetDevice());
    }
    Render::Vk::SetObjectName(instance.GetDevice(), pending.module,
                          GetShaderName(info.hw_stage, info.pgm_hash, pending.perm_idx_hint));

    if (pending.prebuild_compute) {
        // Built once here and dropped: the driver keeps it in its pipeline cache, so building
        // it again for the dispatch takes a few ms on the GPU thread instead of 50-270 ms.
        ComputePipeline::SerializationSupport sdata{};
        const ComputePipeline warm{instance,
                                   scheduler,
                                   desc_heap,
                                   profile,
                                   *pipeline_cache,
                                   ComputePipelineKey{HashCombine(info.pgm_hash,
                                                                  pending.perm_idx_hint)},
                                   info,
                                   pending.module,
                                   sdata,
                                   false,
                                   nullptr};
    }
}

void PipelineCache::PrefetchCompute(const AmdGpu::ComputeProgram& cs,
                                    const Shader::ShaderParams& params) {
    if (!prefetch_shaders || !async_translate || skip_must_run) {
        return;
    }
    if (const auto it = generic_compute.find(params.hash); it != generic_compute.end()) {
        if (it->second->spv_words != 0) {
            StartGenericBuild(*it->second, true);
        }
        return;
    }
    static auto log_time = std::chrono::steady_clock::now();
    if (const auto now = std::chrono::steady_clock::now();
        now - log_time >= std::chrono::seconds{10}) {
        if (prefetch_stats.programs || prefetch_stats.permutations || prefetch_stats.pipelines) {
            LOG_INFO(Render_Vulkan,
                     "Shader prefetch over 10 s: {} new compute shaders, {} permutations and {} "
                     "pipelines started ahead of their dispatches",
                     prefetch_stats.programs, prefetch_stats.permutations,
                     prefetch_stats.pipelines);
        }
        prefetch_stats = {};
        log_time = now;
    }
    Shader::RuntimeInfo runtime_info{};
    runtime_info.Initialize(HwStage::Compute, SwStage::Compute);
    FillComputeRuntimeInfo(runtime_info, cs);
    Shader::Backend::Bindings binding{};

    const auto it_pgm = program_cache.find(params.hash);
    if (it_pgm == program_cache.end()) {
        if (!pending_programs.contains(params.hash)) {
            pending_programs.emplace(params.hash,
                                     StartTranslation(HwStage::Compute, SwStage::Compute, params,
                                                      runtime_info, binding, 0, nullptr, true));
            ++prefetch_stats.programs;
        }
        return;
    }

    // A known program: its permutation for this dispatch, looked up with the user data the
    // dispatch will have, which is put back after, as GetProgram sets it for each use anyway.
    Program& program = *it_pgm->second;
    if (!program.pending_permuts.empty()) {
        FinishPermutations(program, params.hash);
    }
    auto& info = program.info;
    const auto saved_user_data = info.UserData();
    const auto saved_base = info.PgmBase();
    // The flattened user data too: refreshed here for the prefetched dispatch, it was left so for
    // whatever this thread's copy was set up for.
    auto saved_flat = info.FlatBuf();
    info.PgmBase() = params.Base();
    info.UserData() = params.user_data;
    info.RefreshFlatBuf();

    const auto restore = [&] {
        info.UserData() = saved_user_data;
        info.PgmBase() = saved_base;
        info.FlatBuf() = std::move(saved_flat);
    };

    const auto start = binding;
    auto spec = Shader::StageSpecialization(info, runtime_info, profile, binding);
    const auto it = std::ranges::find(program.modules, spec, &Program::Module::spec);
    if (it == program.modules.end()) {
        const bool started = std::ranges::any_of(
            program.pending_permuts, [&](const auto& pending) { return spec == pending->spec; });
        if (!started) {
            const size_t perm_idx_hint = program.modules.size() + program.pending_permuts.size();
            program.pending_permuts.push_back(StartTranslation(HwStage::Compute, SwStage::Compute,
                                                               params, runtime_info, start,
                                                               perm_idx_hint, &spec, true));
            ++prefetch_stats.permutations;
        }
        restore();
        return;
    }

    // A known permutation whose pipeline is not built yet: started now, as GetComputePipeline
    // would when the dispatch comes.
    const size_t perm_idx = std::distance(program.modules.begin(), it);
    const ComputePipelineKey key{HashCombine(params.hash, perm_idx)};
    if (!compute_pipelines.contains(key)) {
        ComputePipeline::SerializationSupport sdata{};
        compute_pipelines.emplace(
            key, std::make_unique<ComputePipeline>(instance, scheduler, desc_heap, profile,
                                                   *pipeline_cache, key, info, it->module, sdata,
                                                   false, compiler.get()));
        RegisterPipelineData(key, sdata);
        ++num_new_pipelines;
        ++prefetch_stats.pipelines;
    }
    restore();
}

/// Whether GCN code writes memory: buffer and image stores and atomics, and GDS operations
/// (append/consume counters of GPU particle and culling lists).
static bool CodeWritesMemory(std::span<const u32> code) {
    using namespace Shader::Gcn;
    constexpr auto Mubuf = static_cast<u32>(OpcodeMap::OP_MAP_MUBUF);
    constexpr auto Mtbuf = static_cast<u32>(OpcodeMap::OP_MAP_MTBUF);
    constexpr auto Mimg = static_cast<u32>(OpcodeMap::OP_MAP_MIMG);
    constexpr auto Ds = static_cast<u32>(OpcodeMap::OP_MAP_DS);
    GcnCodeSlice slice(code.data(), code.data() + code.size());
    GcnDecodeContext decoder;
    // Bounded, as the slice only ends at its exact end and the code at S_ENDPGM.
    for (u32 count = 0; count < 0x40000 && !slice.atEnd(); ++count) {
        const GcnInst inst = decoder.decodeInstruction(slice);
        const auto op = static_cast<u32>(inst.opcode);
        if (inst.opcode == Opcode::S_ENDPGM) {
            break;
        }
        const bool buffer_store = (op >= Mubuf + 4 && op <= Mubuf + 7) ||
                                  (op >= Mubuf + 24 && op <= Mubuf + 31);
        const bool buffer_atomic = op >= Mubuf + 48 && op <= Mubuf + 96;
        const bool tbuffer_store = op >= Mtbuf + 4 && op <= Mtbuf + 7;
        const bool image_write = op >= Mimg + 8 && op <= Mimg + 31 && op != Mimg + 14;
        const bool gds = op >= Ds && op < Mubuf && inst.control.ds.gds;
        if (buffer_store || buffer_atomic || tbuffer_store || image_write || gds) {
            return true;
        }
    }
    return false;
}

bool PipelineCache::MustRun(HwStage hw_stage, const Shader::ShaderParams& params) {
    if (skip_must_run) {
        return false;
    }
    if (hw_stage == HwStage::Compute) {
        return true;
    }
    const auto [it, is_new] = must_run_programs.try_emplace(params.hash, false);
    if (is_new) {
        it.value() = CodeWritesMemory(params.code);
        if (it->second) {
            LOG_INFO(Render_Vulkan, "{} shader {:#x} writes memory: its draws wait for it",
                     hw_stage, params.hash);
        }
    }
    return it->second;
}

void PipelineCache::WaitForMustRun(PipelineCompileJob& job, u64 hash, std::string_view what) {
    const auto start = std::chrono::steady_clock::now();
    // Translation reads guest memory, and a compiler thread faulting on memory the GPU wrote
    // waits for this thread to copy it back, so commands are served while waiting.
    if (!job.TryRun()) {
        while (!job.IsDone()) {
            liverpool->ServeCommands();
            std::this_thread::yield();
        }
    }
    const auto waited = std::chrono::steady_clock::now() - start;
    if (waited >= std::chrono::milliseconds{5}) {
        LOG_INFO(Render_Vulkan, "Waited {:.1f} ms for {} of shader {:#x} instead of skipping its "
                 "work", std::chrono::duration<double, std::milli>(waited).count(), what, hash);
    }
}

void PipelineCache::FinishPermutations(Program& program, u64 hash) {
    std::erase_if(program.pending_permuts, [&](const std::unique_ptr<PendingShader>& pending) {
        if (!pending->job->IsDone()) {
            return false;
        }
        if (pending->stale) {
            LOG_WARNING(Render_Vulkan,
                        "Permutation of shader {:#x}: translated from game memory that changed "
                        "since its draw, made again on the GPU thread",
                        hash);
            program.sync_specs.push_back(pending->spec);
            return true;
        }
        // The module was made from its own translation, while its draws bind by the program's
        // info: told when the two lay their buffers out differently.
        if (pending->info) {
            const auto& own = pending->info->buffers;
            const auto& shared = program.info.buffers;
            bool same = own.size() == shared.size();
            for (size_t i = 0; same && i < own.size(); ++i) {
                same = own[i].buffer_type == shared[i].buffer_type;
            }
            if (!same) {
                LOG_WARNING(Render_Vulkan,
                            "Permutation of shader {:#x} lays out {} buffers, its program {}: "
                            "bound by the program's",
                            hash, own.size(), shared.size());
            }
        }
        const size_t perm_idx = program.modules.size();
        RegisterShaderMeta(program.info, pending->spec.fetch_shader_data, pending->spec,
                           HashCombine(hash, perm_idx), perm_idx);
        RegisterShaderBinary(std::move(pending->spv), hash, perm_idx);
        program.AddPermut(pending->module, std::move(pending->spec));
        return true;
    });
}

namespace {

/// The bits of each sharp dword a specialization is built from, see StageSpecialization.
struct SharpDwordUse {
    u32 mask;
    bool nonzero;
};

constexpr SharpDwordUse Exact{~0u, false};
constexpr SharpDwordUse Unused{0u, false};

/// V#: only the stride and swizzle bits of dword 1 (the rest is the top of the address),
/// whether num_records in dword 2 is set, and the formats, swizzles and type in dword 3.
constexpr std::array<SharpDwordUse, 4> BufferSharpUse = {
    Unused,
    SharpDwordUse{0xFFFF0000u, false},
    SharpDwordUse{0u, true},
    Exact,
};

/// T#: whether the address in dword 0 is set (with its top bits in dword 1), the formats in
/// dword 1, and the swizzles and type in dword 3, with the mip levels when a binding is made for
/// each of them. Min lod, tiling, sizes, pitch and layers aren't read.
constexpr SharpDwordUse ImageSharpUse(u32 dword, bool binds_levels) {
    switch (dword) {
    case 0:
        return SharpDwordUse{0u, true};
    case 1:
        return SharpDwordUse{0x3FF0003Fu, false};
    case 3:
        return SharpDwordUse{binds_levels ? 0xF00FFFFFu : 0xF0000FFFu, false};
    default:
        return Unused;
    }
}

/// S#: force_unnormalized and force_degamma, and whether it is set at all.
constexpr std::array<SharpDwordUse, 4> SamplerSharpUse = {
    SharpDwordUse{(1u << 15) | (1u << 20), true},
    SharpDwordUse{0u, true},
    SharpDwordUse{0u, true},
    SharpDwordUse{0u, true},
};

/// Vertex buffer sharps of a fetch shader: specializations only take the number class and
/// component swizzle of each attribute from them, out of the swizzle and formats in dword 3, and
/// whether it is set at all. Strides and the other bits vary between meshes drawn with the same
/// permutation, and comparing them made lookups of vertex shaders miss.
constexpr std::array<Program::SharpDword, 4> VertexSharpDwords = {
    Program::SharpDword{0, false, 0u},
    Program::SharpDword{1, false, 0u},
    Program::SharpDword{2, true, 0u},
    Program::SharpDword{3, false, 0x7FFFFu},
};

} // Anonymous namespace

void Program::FindSharpDwords() {
    // Specializations are built from the sharps of the resources found when the program was
    // first compiled, read where these say, and from nothing else in the flattened user data.
    sharp_dwords_found = true;
    const size_t num_dwords = info.FlatBuf().size();
    std::vector<SharpDwordUse> uses(num_dwords, Unused);
    std::vector<bool> is_read(num_dwords);
    const auto add = [&](u32 dword, SharpDwordUse use) {
        if (dword < num_dwords) {
            is_read[dword] = true;
            uses[dword].mask |= use.mask;
            uses[dword].nonzero |= use.nonzero;
        } else {
            compare_all_dwords = true;
        }
    };
    const auto add_fetch = [&]<typename T>(const Shader::SharpFetch<T>& fetch, u32 count,
                                           auto&& use_of) {
        using Summary = typename Shader::SharpFetch<T>::Summary;
        if (fetch.summary == Summary::SingleLoad) {
            for (u32 i = 0; i < count; ++i) {
                add(fetch.offsets[0] + i, use_of(i));
            }
        } else if (fetch.summary == Summary::MultiLoad) {
            for (u32 i = 0; i < count; ++i) {
                if ((fetch.load_mask >> i) & 1) {
                    add(fetch.offsets[i], use_of(i));
                }
            }
        }
    };
    for (const auto& desc : info.buffers) {
        add_fetch(desc.sharp_fetch, Shader::SharpFetch<AmdGpu::Buffer>::N,
                  [](u32 i) { return BufferSharpUse[i]; });
    }
    for (const auto& desc : info.images) {
        // With a binding made for each mip level, their count is part of the specialization.
        const bool binds_levels =
            desc.mip_fallback_mode == Shader::MipStorageFallbackMode::DynamicIndex;
        add_fetch(desc.sharp_fetch, desc.is_r128 ? 4 : Shader::SharpFetch<AmdGpu::Image>::N,
                  [binds_levels](u32 i) { return ImageSharpUse(i, binds_levels); });
    }
    for (const auto& desc : info.samplers) {
        // Post operations change bits of the sharp before it is checked to be set, so with
        // one all of it counts.
        const bool exact = desc.post_op != Shader::SharpFetchPostOp::None;
        add_fetch(desc.sharp_fetch, Shader::SharpFetch<AmdGpu::Sampler>::N,
                  [exact](u32 i) { return exact ? Exact : SamplerSharpUse[i]; });
        if (desc.post_op == Shader::SharpFetchPostOp::DisableAnisoIfSingleLod) {
            add(desc.post_op_tsharp_dw3_off, Exact);
        }
    }
    for (const auto& desc : info.fmasks) {
        for (u32 i = 0; i < sizeof(AmdGpu::Image) / sizeof(u32); ++i) {
            add(desc.sharp_idx + i, Exact);
        }
    }
    sharp_dwords.clear();
    for (u32 dword = 0; dword < num_dwords; ++dword) {
        const auto& use = uses[dword];
        if (is_read[dword] && (use.mask != 0 || use.nonzero)) {
            sharp_dwords.push_back(SharpDword{
                .index = static_cast<u16>(dword),
                .nonzero = use.nonzero,
                .mask = use.mask,
            });
        }
    }
}

bool Program::LastLookup::Matches(const Shader::Info& info,
                                  const Shader::RuntimeInfo& runtime_info_,
                                  const Shader::Backend::Bindings& start_,
                                  const Shader::Gcn::FetchShaderData& fetch,
                                  const std::vector<SharpDword>* sharp_dwords) const {
    // These are everything a specialization is built from, so with all of them the same it
    // would come out the same and match the same permutation. Like specializations, programs
    // binding no resources don't compare where their bindings start, which depends on the
    // stages they are drawn with.
    const bool binds_resources =
        !info.buffers.empty() || !info.images.empty() || !info.samplers.empty();
    if (pgm_base != info.PgmBase() || (binds_resources && start != start_)) {
        return false;
    }
    if (sharp_dwords) {
        for (size_t i = 0; i < sharp_dwords->size(); ++i) {
            const SharpDword& dword = (*sharp_dwords)[i];
            if (!dword.Same(info.FlatBuf()[dword.index], user_data[i])) {
                return false;
            }
        }
    } else if (!std::ranges::equal(user_data, info.FlatBuf())) {
        return false;
    }
    if (!(runtime_info == runtime_info_)) {
        return false;
    }
    if (fetch.Empty()) {
        return true;
    }
    const u32* code = Shader::Gcn::GetFetchShaderCode(info, info.fetch_shader_sgpr_base);
    if (std::memcmp(code, fetch_code.data(), fetch_code.size() * sizeof(u32)) != 0) {
        return false;
    }
    const u32* sharp = vertex_sharps.data();
    for (const auto& attrib : fetch.attributes) {
        const auto current =
            info.ReadUdReg<std::array<u32, 4>>(attrib.sgpr_base, attrib.dword_offset);
        for (const SharpDword& dword : VertexSharpDwords) {
            if (!dword.Same(current[dword.index], sharp[dword.index])) {
                return false;
            }
        }
        sharp += current.size();
    }
    return true;
}

void Program::LastLookup::Remember(const Shader::Info& info,
                                   const Shader::RuntimeInfo& runtime_info_,
                                   const Shader::Backend::Bindings& start_, size_t perm_idx_,
                                   const Shader::Gcn::FetchShaderData& fetch,
                                   const std::vector<SharpDword>* sharp_dwords) {
    // Tessellation stages are also specialized on constants read from a buffer in memory.
    valid = info.sw_stage != Shader::SwStage::TessellationControl &&
            info.sw_stage != Shader::SwStage::TessellationEval;
    if (!valid) {
        return;
    }
    perm_idx = perm_idx_;
    pgm_base = info.PgmBase();
    start = start_;
    runtime_info = runtime_info_;
    if (sharp_dwords) {
        user_data.clear();
        for (const SharpDword& dword : *sharp_dwords) {
            user_data.push_back(info.FlatBuf()[dword.index]);
        }
    } else {
        user_data.assign(info.FlatBuf().begin(), info.FlatBuf().end());
    }
    fetch_code.clear();
    vertex_sharps.clear();
    if (fetch.Empty()) {
        return;
    }
    const u32* code = Shader::Gcn::GetFetchShaderCode(info, info.fetch_shader_sgpr_base);
    fetch_code.assign(code, code + fetch.size / sizeof(u32));
    for (const auto& attrib : fetch.attributes) {
        const auto sharp =
            info.ReadUdReg<std::array<u32, 4>>(attrib.sgpr_base, attrib.dword_offset);
        vertex_sharps.insert(vertex_sharps.end(), sharp.begin(), sharp.end());
    }
}

std::optional<vk::ShaderModule> PipelineCache::ReplaceShader(vk::ShaderModule module,
                                                             std::span<const u32> spv_code) {
    std::optional<vk::ShaderModule> new_module{};
    for (const auto& [_, program] : program_cache) {
        for (auto& m : program->modules) {
            if (m.module == module) {
                const auto& d = instance.GetDevice();
                d.destroyShaderModule(m.module);
                m.module = CompileSPV(spv_code, d);
                new_module = m.module;
            }
        }
    }
    if (module_related_pipelines.contains(module)) {
        last_graphics_pipeline = nullptr;
        recent_graphics = {};
        auto& pipeline_keys = module_related_pipelines[module];
        for (auto& key : pipeline_keys) {
            if (std::holds_alternative<GraphicsPipelineKey>(key)) {
                auto& graphics_key = std::get<GraphicsPipelineKey>(key);
                graphics_pipelines.erase(graphics_key);
            } else if (std::holds_alternative<ComputePipelineKey>(key)) {
                auto& compute_key = std::get<ComputePipelineKey>(key);
                compute_pipelines.erase(compute_key);
            }
        }
    }
    return new_module;
}

std::string PipelineCache::GetShaderName(Shader::HwStage stage, u64 hash,
                                         std::optional<size_t> perm) {
    if (perm) {
        return fmt::format("{}_{:#018x}_{}", stage, hash, *perm);
    }
    return fmt::format("{}_{:#018x}", stage, hash);
}

void PipelineCache::DumpShader(std::span<const u32> code, u64 hash, Shader::HwStage stage,
                               size_t perm_idx, std::string_view ext) {
    if (!EmulatorSettings.IsDumpShaders()) {
        return;
    }

    using namespace Common::FS;
    const auto dump_dir = GetUserPath(PathType::ShaderDir) / "dumps";
    if (!std::filesystem::exists(dump_dir)) {
        std::filesystem::create_directories(dump_dir);
    }
    const auto filename = fmt::format("{}.{}", GetShaderName(stage, hash, perm_idx), ext);
    const auto file = IOFile{dump_dir / filename, FileAccessMode::Create};
    file.WriteSpan(code);
}

std::optional<std::vector<u32>> PipelineCache::GetShaderPatch(u64 hash, Shader::HwStage stage,
                                                              size_t perm_idx,
                                                              std::string_view ext) {

    using namespace Common::FS;
    // Looked up in the names read at start rather than asking the file system for every shader
    // met, which it did on the GPU thread.
    const auto filename = fmt::format("{}.{}", GetShaderName(stage, hash, perm_idx), ext);
    if (!shader_patches.contains(filename)) {
        return {};
    }
    const auto patch_dir = GetUserPath(PathType::ShaderDir) / "patch";
    const auto file = IOFile{patch_dir / filename, FileAccessMode::Read};
    std::vector<u32> code(file.GetSize() / sizeof(u32));
    file.Read(code);
    BindPatchScratch(code);
    return code;
}
} // namespace Render::Vk

namespace Render::Vk {
// A replacement shader can keep data from one frame to the next (the particle light walk keeps
// the tetrahedron it ended in) in a scratch buffer it reaches by address: the 64-bit constant
// 0x5CA7C4EDC0DE0001 in its SPIR-V is replaced here with that buffer's device address.
void PipelineCache::BindPatchScratch(std::vector<u32>& code) {
    constexpr u32 placeholder_lo = 0xC0DE0001u;
    constexpr u32 placeholder_hi = 0x5CA7C4EDu;
    constexpr u64 scratch_size = 16_MB;
    for (size_t i = 0; i + 1 < code.size(); ++i) {
        if (code[i] != placeholder_lo || code[i + 1] != placeholder_hi) {
            continue;
        }
        static std::mutex mutex;
        static std::unique_ptr<Render::Buffer> scratch;
        std::scoped_lock lk{mutex};
        if (!scratch) {
            const char* env = std::getenv("INFAMOUS_PATCH_COUNTERS");
            const bool counters = env && env[0] == '1';
            scratch = std::make_unique<Render::Buffer>(instance, 0, scratch_size,
                                                       counters ? Render::MemoryType::Stream
                                                                : Render::MemoryType::DeviceLocal,
                                                       "Shader patch scratch");
            // Left as it comes: entries are taken only when their tag matches.
            if (counters) {
                std::memset(scratch->mapped_data.data(), 0, scratch_size);
            }
            LOG_INFO(Render_Vulkan, "Shader patch scratch: {} MB at {:#x}", scratch_size >> 20,
                     scratch->BufferDeviceAddress());
            // INFAMOUS_PATCH_COUNTERS=1: a patch counting into the 8 dwords at 8 MB gets them logged
            // and cleared every 10 s.
            if (counters) {
                std::thread([data = scratch->mapped_data.data() + 8_MB] {
                    auto* c = reinterpret_cast<std::atomic<u32>*>(data);
                    c[9] = 1; // DIAG: counting on
                    for (;;) {
                        for (int t = 0; t < 100; ++t) { // DIAG: walk cap in A/B phase B
                            c[8] = Common::AbTest::Tests("walk") && Common::AbTest::PhaseB() ? 2 : 0;
                            std::this_thread::sleep_for(std::chrono::milliseconds(100));
                        }
                        u32 v[8];
                        for (int k = 0; k < 8; ++k) {
                            v[k] = c[k].exchange(0);
                        }
                        LOG_INFO(Render_Vulkan, "Patch counters: {} {} {} {} {} {} {} {}", v[0], v[1],
                                 v[2], v[3], v[4], v[5], v[6], v[7]);
                    }
                }).detach();
            }
        }
        const u64 addr = scratch->BufferDeviceAddress();
        code[i] = static_cast<u32>(addr);
        code[i + 1] = static_cast<u32>(addr >> 32);
    }
}
} // namespace Render::Vk

namespace Render::Vk {
// Game shaders we rewrote by hand (src/render/host_shaders/game), used in place of the translated
// ones when the translation is byte for byte the one they were written from.
// INFAMOUS_GAME_SHADERS=0 turns them off.
std::optional<std::vector<u32>> PipelineCache::GetGameShader(u64 hash, Shader::HwStage stage,
                                                             std::span<const u32> translated) {
    // Our own first: the debris fills the G-buffer too, which the Epic textures rewrite.
    if (auto ours = GetOwnGameShader(hash, stage, translated)) {
        return ours;
    }
    return stage == Shader::HwStage::Fragment ? EpicTextureShader(translated) : std::nullopt;
}

std::optional<std::vector<u32>> PipelineCache::GetOwnGameShader(u64 hash, Shader::HwStage stage,
                                                                std::span<const u32> translated) {
    static const bool enabled = [] {
        const char* env = std::getenv("INFAMOUS_GAME_SHADERS");
        return !(env && env[0] == '0');
    }();
    struct GameShader {
        u64 hash;
        Shader::HwStage stage;
        u64 translated_fnv;
        std::span<const u32> code;
    };
    static const std::array shaders{
        GameShader{0xbbd2d927, Shader::HwStage::Vertex, 0xf10abf464edb4b75ull,
                   std::span<const u32>{PARTICLE_LIGHT_WALK_VERT}},
        GameShader{0x24dad4be, Shader::HwStage::Fragment, 0x2a96dc02dddc95f7ull,
                   std::span<const u32>{PARTICLE_EFFECTS_FRAG}},
        GameShader{0x0f123a9f, Shader::HwStage::Fragment, 0x50d4014ffad74be0ull,
                   std::span<const u32>{PARTICLE_DEBRIS_FRAG}},
        GameShader{0x57c0c46b, Shader::HwStage::Fragment, 0xb81062a313fc5690ull,
                   std::span<const u32>{PARTICLE_HEAT_FRAG}},
        GameShader{0x49724ebb, Shader::HwStage::Fragment, 0xe085540a59665a7aull,
                   std::span<const u32>{PARTICLE_HEAT_FRAG}},
        GameShader{0x29c851e0, Shader::HwStage::Fragment, 0x070dd93c50112141ull,
                   std::span<const u32>{WATER_FRAG}},
        // The same with its large waves from a signed texture, which ours doesn't read.
        GameShader{0x29c851e0, Shader::HwStage::Fragment, 0xa6a18c84e70e9db8ull,
                   std::span<const u32>{WATER_FRAG}},
        GameShader{0x9215a6e8, Shader::HwStage::Fragment, 0xeee009b8dfec75b7ull,
                   std::span<const u32>{WET_SURFACES_FRAG}},
        // The near and middle cascades' sun shadow mask, soft away from what casts it (PCSS).
        GameShader{0x9dc08a71, Shader::HwStage::Fragment, 0xefc2c92f0432f1f5ull,
                   std::span<const u32>{SUN_SHADOW_MASK_FRAG}},
        // The far cascade's: the same interface and constants, a 3x3 tent of 4 compares.
        GameShader{0x624af48a, Shader::HwStage::Fragment, 0x5bcb66e02ad3c8c0ull,
                   std::span<const u32>{SUN_SHADOW_MASK_FRAG}},
        GameShader{0x3ab1ca58, Shader::HwStage::Vertex, 0x1ceba1f3fa112a9dull,
                   std::span<const u32>{DEBRIS_LIGHT_WALK_VERT}},
        // The sort of the particle sprites: its passes wait for each other (they raced, sprites
        // missing at random each frame). Translated generically (PrepareGenericCompute).
        GameShader{0xa16fa93a, Shader::HwStage::Compute, 0x49d4e671b265abc8ull,
                   std::span<const u32>{PARTICLE_SORT_COMP}},
        // The variant the 1.00 release (CUSA00004) draws with.
        GameShader{0x3ab1ca58, Shader::HwStage::Vertex, 0xd4013609a3c0d17full,
                   std::span<const u32>{DEBRIS_LIGHT_WALK_V100_VERT}},
    };
    if (!enabled ||
        (stage != Shader::HwStage::Compute && !instance.SupportsVertexPatchScratch())) {
        return std::nullopt;
    }
    // A shader may have several entries, one for each translation it was written from.
    std::optional<u64> fnv;
    for (const auto& shader : shaders) {
        if (shader.hash != hash || shader.stage != stage) {
            continue;
        }
        if (!fnv) {
            fnv = 0xcbf29ce484222325ull;
            for (const std::byte byte : std::as_bytes(translated)) {
                *fnv = (*fnv ^ static_cast<u8>(byte)) * 0x100000001b3ull;
            }
        }
        if (*fnv != shader.translated_fnv) {
            continue;
        }
        // Compare the smoke lighting in a fixed scene without changing debris, DLSS or readbacks.
        if (hash == 0xbbd2d927) {
            const char* value = std::getenv("INFAMOUS_PARTICLE_LIGHT_WALK");
            if (value && value[0] == '0') {
                LOG_INFO(Render_Vulkan, "Smoke lighting: original translated vertex shader");
                return std::nullopt;
            }
            LOG_INFO(Render_Vulkan, "Smoke lighting: native vertex shader with validated probe hints");
        }
        std::vector<u32> code{shader.code.begin(), shader.code.end()};
        // The sprites of the powers: settings.ini effects_quality (INFAMOUS_EFFECTS).
        if (stage == Shader::HwStage::Fragment) {
            const int level = PassReplace::EffectsQuality();
            if (level < 0) {
                return std::nullopt;
            }
            if (hash == 0x9dc08a71 || hash == 0x624af48a) {
                // Enhanced only; INFAMOUS_SOFT_SHADOWS=0 keeps the game's for comparing.
                const char* soft = std::getenv("INFAMOUS_SOFT_SHADOWS");
                if (level != 1 || (soft && soft[0] == '0')) {
                    return std::nullopt;
                }
            }
            if (hash == GameTextures::WaterShader) {
                // Reads our waves, bound in place of the game's once ready (ReadyWater).
                if (level != 1 || !PassReplace::Covers(hash)) {
                    return std::nullopt;
                }
                GameTextures::StartWaves();
            }
            for (u32& word : code) {
                if (word == 0xEFFEC7A1u) {
                    // INFAMOUS_EFFECTS_TINT=1 colours the sprites by what they are taken for.
                    static const bool tint = std::getenv("INFAMOUS_EFFECTS_TINT") != nullptr;
                    word = tint && level == 1 && hash == 0x24dad4be ? 2u : static_cast<u32>(level);
                } else if (word == 0xEFFEC7A2u) {
                    word = hash == 0x49724ebb ? 1u : 0u;
                }
            }
        }
        BindPatchScratch(code);
        LOG_INFO(Render_Vulkan, "Game shader {:#x} used in place of the translated one ({:#x})",
                 hash, *fnv);
        return code;
    }
    if (fnv) {
        LOG_WARNING(Render_Vulkan, "Game shader {:#x}: translation changed ({:#x}), not used",
                    hash, *fnv);
    }
    return std::nullopt;
}
} // namespace Render::Vk
