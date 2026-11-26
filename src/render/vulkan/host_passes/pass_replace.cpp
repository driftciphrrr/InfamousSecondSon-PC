// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <span>
#include <unordered_map>
#include <utility>
#include <atomic>
#include <bit>
#include <cstdlib>
#include <string>
#include <vector>

#include "common/ab_test.h"
#include "common/logging/log.h"
#include "common/perf_profiler.h"
#include "render/frame_trace.h"
#include "render/vulkan/host_passes/pass_replace.h"
#include "render/host_shaders/exposure_meter_comp.h"
#include "render/host_shaders/tiled_lighting_comp.h"
#include "render/vulkan/vk_instance.h"
#include "render/vulkan/vk_platform.h"
#include "render/vulkan/vk_runtime.h"
#include "render/vulkan/vk_shader_util.h"
#include "shader_translator/info.h"

namespace Render::Vk::PassReplace {

namespace {

/// INFAMOUS_HOST_PASS_PROBE: the pass's target 0 filled with magenta.
bool RunProbe(Host& host, const Draw&) {
    Render::Image* target = host.color_target(host, 0);
    if (!target) {
        return false;
    }
    host.runtime.ClearImage(target, Render::SubresourceRange{},
                            vk::ClearValue{.color = vk::ClearColorValue{
                                               std::array{1.0f, 0.0f, 1.0f, 1.0f}}});
    return true;
}

/// The game's passes made natively so far, back of the frame first (docs/native/frame_passes.md).
constexpr std::array Known{
    // The post chain's half-size blur, across then down (P521/P522).
    Replacement{.name = "post_blur", .ps_hash = 0x6ad2f056, .run = RunPostBlur},
    // The bloom chain's blur, at every size of the chain (P492-P499 and on).
    Replacement{.name = "bloom_blur", .ps_hash = 0x6d29fb0f, .run = RunBloomBlur},
    // The distance blur laid over the frame by depth (P483).
    Replacement{.name = "depth_haze", .ps_hash = 0xf47f183e, .run = RunDepthHaze},
    // Motion blur (P485-P490): velocity prep, tile max, the gather (twice), the composite. The
    // half-size depth (ps 0x9f350c18) is still the game's.
    Replacement{.name = "motion_prep", .ps_hash = 0xa0b195ed, .run = RunMotionPrep},
    Replacement{.name = "motion_tile_max", .ps_hash = 0x57128c6d, .run = RunMotionTileMax},
    Replacement{.name = "motion_gather", .ps_hash = 0xae9a2520, .run = RunMotionGather},
    Replacement{.name = "motion_composite", .ps_hash = 0x5acb9dad, .run = RunMotionComposite},
    // The bloom chain's halving and the frame copies (P494-P507, P517, P518).
    Replacement{.name = "copy_scaled", .ps_hash = 0xbb06bcb3, .run = RunCopyScaled},
    // Bloom times lens dirt, added to the frame (P510).
    Replacement{.name = "bloom_add", .ps_hash = 0xa291d5b2, .run = RunBloomAdd},
    // Tone mapping and grading to 8 bits (P513).
    Replacement{.name = "tonemap", .ps_hash = 0x46335d73, .run = RunTonemap},
    // Bloom's bright pass (P491) and combine of the chain's levels (P506).
    Replacement{.name = "bloom_bright", .ps_hash = 0x87ad72dc, .run = RunBloomBright},
    Replacement{.name = "bloom_combine", .ps_hash = 0xeadaa935, .run = RunBloomCombine},
    // The half-size depth the motion blur reads (P486).
    Replacement{.name = "depth_copy", .ps_hash = 0x9f350c18, .run = RunDepthCopy},
    Replacement{.name = "linear_depth", .ps_hash = 0xc5589edb, .run = RunLinearDepth},
    Replacement{.name = "ao_blur", .ps_hash = 0x4b2aa69c, .run = RunAoBlur},
    Replacement{.name = "ambient_occlusion", .ps_hash = 0xa43fe5bd, .run = RunAmbientOcclusion},
    // Screen-space reflections: half and quarter frames (P444, P445), hole fill (P448), blur
    // (P449, P450). docs/native/reflections.md.
    Replacement{.name = "ssr_half", .ps_hash = 0xc0edcaf3, .run = RunSsrHalf},
    Replacement{.name = "ssr_quarter", .ps_hash = 0x1bb30935, .run = RunSsrQuarter},
    Replacement{.name = "ssr_fill", .ps_hash = 0xdac9874d, .run = RunSsrFill},
    Replacement{.name = "ssr_blur", .ps_hash = 0xd5da1f3b, .run = RunSsrBlur},
    // The reflections' trace with history (P446).
    Replacement{.name = "ssr_trace", .ps_hash = 0x204f45fe, .run = RunSsrTrace},
    // The sun shafts' occlusion, marched through the depth toward the sun (P454).
    // docs/native/sun_shafts.md.
    Replacement{.name = "sun_shafts", .ps_hash = 0x4aa7c29f, .run = RunSunShafts},
    // The fog over the quarter-size transparents, toward the sky cube (P462).
    // docs/native/fog.md.
    Replacement{.name = "quarter_fog", .ps_hash = 0x2b2522ff, .run = RunQuarterFog},
    // The fog over the full-size scene, with the light scattered toward the sun let through by
    // the shafts (P468). docs/native/fog.md.
    Replacement{.name = "scene_fog", .ps_hash = 0xf3ce73fa, .run = RunSceneFog},
    // The anti-aliasing's blend with the neighbours by P514's edge weights, the motion
    // vectors blended along (P515). docs/native/anti_aliasing.md.
    Replacement{.name = "aa_blend", .ps_hash = 0x947b9a11, .run = RunAaBlend},
    // The anti-aliasing's edge detection on the picture's colour (P514, first draw).
    // docs/native/anti_aliasing.md.
    Replacement{.name = "aa_edges", .ps_hash = 0xabc3c768, .run = RunAaEdges},
    // The anti-aliasing's blend weights from walking the edges (P514, second draw).
    // docs/native/anti_aliasing.md.
    Replacement{.name = "aa_weights", .ps_hash = 0x961c93ba, .run = RunAaWeights},
    // The picture's bilinear scale to the output target (P525).
    Replacement{.name = "final_copy", .ps_hash = 0x529286b5, .run = RunFinalCopy},
    // The camera's motion vectors from the depth (P478).
    Replacement{.name = "camera_motion", .ps_hash = 0x2bb2320e, .run = RunCameraMotion},
    // The half-size scene weighted by distance, for the depth of field (P480).
    Replacement{.name = "half_far", .ps_hash = 0x3bc5b0b1, .run = RunHalfFar},
    // Full-screen fills with one colour (the depth and stencil ones stay the game's).
    Replacement{.name = "fill", .ps_hash = 0xfa2ea78e, .run = RunFill},
    // The first mesh pass: P465's result copied back into the scene over its mesh (P466).
    Replacement{.name = "scene_copy", .ps_hash = 0xa310f0fe, .run = RunSceneCopy},
    // Our waves for the water's shader, made ready before its draws bind their textures.
    Replacement{.name = "water", .ps_hash = 0x29c851e0, .run = ReadyWater},
    // Full-size reflections on glossy surfaces, bound in place of the quarter-size result for the
    // game's composite (P451's first draw). docs/native/reflections.md.
    Replacement{.name = "ssr_mirror", .ps_hash = 0xd08aae1, .run = ReadySsrMirror},
    // Our array of the particles' sprites, with a table of what each shows.
    Replacement{.name = "sprites", .ps_hash = 0x24dad4be, .run = ReadySprites},
    // The far sun shadow map and its matrix, for the volumetric fog (scene_fog).
    Replacement{.name = "volumetric", .ps_hash = 0x624af48a, .run = NoteSunShadow},
    // Rain over the scene, on no pass of the game's: after the ones above, which draw it
    // themselves where they share a shader. docs/native/effects.md.
    Replacement{.name = "rain", .ps_hash = 0x9215a6e8, .run = NoteRainMap},
    Replacement{.name = "rain", .ps_hash = 0xf3ce73fa, .run = NoteRainScene},
    Replacement{.name = "rain", .ps_hash = 0x2bb2320e, .run = RunRain},
};

struct Registry {
    std::vector<Replacement> on;
    std::vector<std::atomic<u64>> runs;
};

bool InList(std::string_view list, std::string_view name) {
    if (list == "all") {
        return true;
    }
    while (!list.empty()) {
        const auto comma = list.find(',');
        if (list.substr(0, comma) == name) {
            return true;
        }
        if (comma == std::string_view::npos) {
            break;
        }
        list.remove_prefix(comma + 1);
    }
    return false;
}

Registry MakeRegistry() {
    Registry registry;
    if (const char* env = std::getenv("INFAMOUS_HOST_PASSES"); env && *env) {
        for (const auto& replacement : Known) {
            if (!replacement.name.empty() && replacement.run && InList(env, replacement.name)) {
                registry.on.push_back(replacement);
            }
        }
    }
    if (const char* env = std::getenv("INFAMOUS_HOST_PASS_PROBE"); env && *env) {
        char* end = nullptr;
        const u64 hash = std::strtoull(env, &end, 16);
        VAddr rt0 = 0;
        if (end && *end == '@') {
            rt0 = std::strtoull(end + 1, nullptr, 16);
        }
        if (hash != 0) {
            registry.on.push_back({.name = "probe", .ps_hash = hash, .rt0 = rt0, .run = RunProbe});
        }
    }
    // Keep registration priority for passes sharing a shader (including a target-specific probe).
    std::stable_sort(registry.on.begin(), registry.on.end(),
                     [](const auto& a, const auto& b) { return a.ps_hash < b.ps_hash; });
    registry.runs = std::vector<std::atomic<u64>>(registry.on.size());
    for (const auto& r : registry.on) {
        LOG_WARNING(Render_Vulkan, "Host pass '{}': ps {:#x}{} made natively", r.name, r.ps_hash,
                    r.rt0 ? fmt::format(" into {:#x}", r.rt0) : std::string{});
    }
    return registry;
}

Registry& Get() {
    static Registry registry = MakeRegistry();
    return registry;
}

auto FirstCandidate(u64 ps_hash) {
    return std::ranges::lower_bound(Get().on, ps_hash, {}, &Replacement::ps_hash);
}

} // Anonymous namespace

int EffectsQuality() {
    static const int level = [] {
        const char* env = std::getenv("INFAMOUS_EFFECTS");
        const std::string_view value = env ? env : "";
        return value == "enhanced" ? 1 : value == "native" ? 0 : -1;
    }();
    return level;
}

bool Covers(u64 ps_hash) {
    const auto candidate = FirstCandidate(ps_hash);
    return candidate != Get().on.end() && candidate->ps_hash == ps_hash;
}

const Replacement* Find(const Draw& draw) {
    if (draw.ps_hash == 0) {
        return nullptr;
    }
    static const bool ab = Common::AbTest::Tests("host_passes");
    if (ab && Common::AbTest::PhaseB()) {
        return nullptr;
    }
    for (auto it = FirstCandidate(draw.ps_hash); it != Get().on.end() && it->ps_hash == draw.ps_hash;
         ++it) {
        const auto& r = *it;
        if ((r.rt0 && r.rt0 != draw.rt0) ||
            (r.rt0_width && r.rt0_width != draw.rt0_width) ||
            (r.rt0_height && r.rt0_height != draw.rt0_height)) {
            continue;
        }
        return &r;
    }
    return nullptr;
}

namespace {

/// A game compute shader made natively (ComputePipeline).
struct ComputeReplacement {
    std::string_view name;
    u64 cs_hash;
    std::span<const u32> spirv;
    std::array<u32, 3> local_size;
    /// The interface the native shader declares: the game's must have the same counts.
    u32 buffers;
    u32 images;
    u32 samplers;
};

constexpr std::array KnownCompute{
    // The auto-exposure meter (P512).
    ComputeReplacement{.name = "exposure_meter",
                       .cs_hash = 0xa8b68717,
                       .spirv = EXPOSURE_METER_COMP,
                       .local_size = {32, 18, 1},
                       .buffers = 3,
                       .images = 2,
                       .samplers = 1},
    // The frame's tiled deferred lighting (P443): culling, the tile lists, every light,
    // ambient, reflections (docs/native/lighting.md).
    ComputeReplacement{.name = "tiled_lighting",
                       .cs_hash = 0xce1675e0,
                       .spirv = TILED_LIGHTING_COMP,
                       .local_size = {16, 16, 1},
                       .buffers = 8,
                       .images = 18,
                       .samplers = 3},
};

struct ComputeState {
    const ComputeReplacement* replacement;
    bool on;
    std::unordered_map<VkPipelineLayout, vk::UniquePipeline> pipelines;
    std::atomic<u64> runs{};
    u32 refused{};
};

std::vector<ComputeState>& ComputeStates() {
    static std::vector<ComputeState> states = [] {
        std::vector<ComputeState> list(KnownCompute.size());
        const char* env = std::getenv("INFAMOUS_HOST_PASSES");
        for (size_t i = 0; i < KnownCompute.size(); ++i) {
            list[i].replacement = &KnownCompute[i];
            list[i].on = env && *env && InList(env, KnownCompute[i].name);
            if (list[i].on) {
                LOG_WARNING(Render_Vulkan, "Host pass '{}': cs {:#x} made natively",
                            KnownCompute[i].name, KnownCompute[i].cs_hash);
            }
        }
        return list;
    }();
    return states;
}

} // Anonymous namespace

vk::Pipeline ComputePipeline(const Instance& instance, const Shader::Info& cs,
                             vk::PipelineLayout layout, const std::array<u32, 3>& local_size) {
    static const bool ab = Common::AbTest::Tests("host_passes");
    if (ab && Common::AbTest::PhaseB()) {
        return {};
    }
    for (auto& state : ComputeStates()) {
        const ComputeReplacement& r = *state.replacement;
        if (!state.on || r.cs_hash != cs.pgm_hash) {
            continue;
        }
        if (local_size != r.local_size || cs.buffers.size() != r.buffers ||
            cs.images.size() != r.images || cs.samplers.size() != r.samplers) {
            if (++state.refused <= 4) {
                LOG_WARNING(Render_Vulkan,
                            "Host pass {}: left to the game, interface differs (threads {}x{}x{}, "
                            "{} buffers, {} images, {} samplers)",
                            r.name, local_size[0], local_size[1], local_size[2],
                            cs.buffers.size(), cs.images.size(), cs.samplers.size());
            }
            return {};
        }
        auto& pipeline = state.pipelines[static_cast<VkPipelineLayout>(layout)];
        if (!pipeline) {
            const vk::Device device = instance.GetDevice();
            const vk::ShaderModule module = CompileSPV(r.spirv, device);
            ASSERT(module);
            SetObjectName(device, module, r.name);
            // Specialization constant 0: the enhanced look (shaders without it ignore it).
            // INFAMOUS_CONTACT_SHADOWS=0 leaves it off for comparing.
            const char* contact = std::getenv("INFAMOUS_CONTACT_SHADOWS");
            const u32 enhanced =
                EffectsQuality() == 1 && !(contact && std::string_view{contact} == "0") ? 1u : 0u;
            const vk::SpecializationMapEntry entry{
                .constantID = 0, .offset = 0, .size = sizeof(u32)};
            const vk::SpecializationInfo spec{.mapEntryCount = 1,
                                              .pMapEntries = &entry,
                                              .dataSize = sizeof(u32),
                                              .pData = &enhanced};
            pipeline = Check<"create host compute pipeline">(device.createComputePipelineUnique(
                {}, vk::ComputePipelineCreateInfo{
                        .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                                  .module = module,
                                  .pName = "main",
                                  .pSpecializationInfo = &spec},
                        .layout = layout,
                    }));
            device.destroyShaderModule(module);
            LOG_INFO(Render_Vulkan, "Host pass {}: compute pipeline made", r.name);
        }
        if (const u64 n = ++state.runs; n <= 2 || std::has_single_bit(n)) {
            LOG_INFO(Render_Vulkan, "Host pass '{}' made {} times", r.name, n);
        }
        Common::Perf::Count(Common::Perf::Counter::HostPassRuns);
        return *pipeline;
    }
    return {};
}

bool ComputeEnabled() {
    static const bool any = [] {
        for (const auto& state : ComputeStates()) {
            if (state.on) {
                return true;
            }
        }
        return false;
    }();
    return any;
}

void NoteRun(const Replacement& replacement) {
    auto& registry = Get();
    const auto index = static_cast<size_t>(&replacement - registry.on.data());
    if (index >= registry.runs.size()) {
        return;
    }
    const u64 n = ++registry.runs[index];
    if (n <= 2 || std::has_single_bit(n)) {
        LOG_INFO(Render_Vulkan, "Host pass '{}' made {} times", replacement.name, n);
    }
}

} // namespace Render::Vk::PassReplace

// The rasterizer's side, here to keep vk_rasterizer.cpp to its hooks.
#include "render/amdgpu/liverpool.h"
#include "render/texture_cache/texture_cache.h"
#include "render/vulkan/vk_pipeline_cache.h"
#include "render/vulkan/vk_rasterizer.h"

namespace Render::Vk {

bool Rasterizer::RunHostPass(const GraphicsPipeline* pipeline, const AmdGpu::Regs& regs,
                             const AmdGpu::CbDbExtent* cb_extents, AmdGpu::CbDbExtent db_extent,
                             bool is_indexed, u32 index_offset, VAddr indirect_args) {
    // The registers and extents are the caller's: Liverpool::ActiveRegs() reads a thread_local
    // set in vk_rasterizer.cpp, which read here gave the live registers (no colour targets,
    // 11-16), not the draw thread's copy.
    if (static bool checked = false; !std::exchange(checked, true) &&
                                     &liverpool->ActiveRegs() != &regs) {
        LOG_WARNING(Render_Vulkan, "Host passes: ActiveRegs() differs here from the draw's");
    }
    const auto* fs = pipeline->GetStages()[static_cast<u32>(Shader::SwStage::Fragment)];
    const bool has_rt0 = static_cast<bool>(regs.color_buffers[0]);
    const AmdGpu::CbDbExtent extent = cb_extents[0];
    const PassReplace::Draw draw{
        .regs = regs,
        .ps_hash = fs ? fs->pgm_hash : 0,
        .vs_hash = pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash,
        .rt0 = has_rt0 ? regs.color_buffers[0].Address() : 0,
        .rt0_width = has_rt0 ? u32{extent.width} : 0u,
        .rt0_height = has_rt0 ? u32{extent.height} : 0u,
    };
    if (static bool seen = false; !seen) {
        seen = true;
        LOG_INFO(Render_Vulkan, "Host passes: first draw of ps {:#x} reached ({}x{} into {:#x})",
                 draw.ps_hash, draw.rt0_width, draw.rt0_height, draw.rt0);
    }
    const PassReplace::Replacement* replacement = PassReplace::Find(draw);
    if (!replacement || !fs) {
        return false;
    }
    PassReplace::Host host{
        .rasterizer = *this,
        .instance = instance,
        .scheduler = scheduler,
        .runtime = runtime,
        .texture_cache = texture_cache,
        .ps = *fs,
        .vs = pipeline->GetStage(Shader::SwStage::Vertex),
        .regs = regs,
        .cb_extents = cb_extents,
        .db_extent = db_extent,
        .color_target = [](const PassReplace::Host& h, u32 slot) -> Render::Image* {
            if (slot >= std::size(h.regs.color_buffers) || !h.regs.color_buffers[slot]) {
                return nullptr;
            }
            Render::TextureCache::ImageDesc desc{h.regs.color_buffers[slot], h.cb_extents[slot]};
            const Render::ImageId id = h.texture_cache.FindImage(desc, true);
            return id ? &h.texture_cache.GetImage(id) : nullptr;
        },
        .pipeline = *pipeline,
        .is_indexed = is_indexed,
        .index_offset = index_offset,
        .vertex_offset = DrawVertexOffset(regs, pipeline),
        .indirect_args = indirect_args,
    };
    if (!replacement->run(host, draw)) {
        return false;
    }
    PassReplace::NoteRun(*replacement);
    Common::Perf::Count(Common::Perf::Counter::HostPassRuns);
    if (Render::FrameTrace::Active()) {
        TraceSkip("D", fmt::format("host pass {}", replacement->name), draw.ps_hash);
    }
    return true;
}

} // namespace Render::Vk
