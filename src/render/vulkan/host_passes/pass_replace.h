// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <cstdlib>
#include <string_view>

#include "common/types.h"
#include "render/amdgpu/cb_db_extent.h"
#include "render/vulkan/vk_common.h"

namespace AmdGpu {
union Regs;
union CbDbExtent;
} // namespace AmdGpu

namespace Render {
struct Image;
class TextureCache;
} // namespace Render

namespace Shader {
struct Info;
}

namespace Render::Vk {
class Instance;
class GraphicsPipeline;
class Rasterizer;
class Runtime;
class Scheduler;
} // namespace Render::Vk

/// Moving the renderer to native one pass at a time: draws of the game's passes, picked by pixel
/// shader (and, where one shader serves several passes, by render target), are made by the
/// emulator's own Vulkan work instead. The game still runs as before; each replaced pass reads
/// and writes the same images the game's would, so passes are swapped back to front, each
/// compared with the game's own (INFAMOUS_AB=host_passes: the game's passes every other 10 s).
///
/// INFAMOUS_HOST_PASSES=<name>,<name> or all: the replacements made.
/// INFAMOUS_HOST_PASS_PROBE=<ps hash>[@<rt0 address>]: that pass's target is filled with
///   magenta instead of drawn, to see on screen which pass a shader from a trace is.
/// tools/trace_passes.py makes the list of a frame's passes from a frame trace (Ctrl+F12).
namespace Render::Vk::PassReplace {

/// settings.ini ssr_quality: the screen-space reflections' trace (RunSsrTrace). 0 off, 1 low,
/// 2 medium (the game's own: 100 steps of 2.5 / 540 of the screen), 3 high, 4 epic (finer and
/// more steps, reaching further, each hit refined). PC settings change it while playing.
/// -1 = not read yet (INFAMOUS_SSR_QUALITY).
inline std::atomic<int> g_ssr_quality{-1};

/// Seconds, the same for a whole frame, in 0..1024: what the effects' shaders move by.
inline std::atomic<float> g_effects_time{0.0f};
/// How hard it rains, 0..1, eased over about a second (from the wet surfaces' ripple strength):
/// the fog's mist and the tone mapping's grade follow the weather.
inline std::atomic<float> g_rain{0.0f};
/// INFAMOUS_WEATHER=0 leaves the weather's grade and rain mist out, for comparing.
inline bool WeatherOn() {
    static const bool on = [] {
        const char* env = std::getenv("INFAMOUS_WEATHER");
        return !(env && env[0] == '0');
    }();
    return on;
}

/// settings.ini effects_quality (INFAMOUS_EFFECTS), read at the start: 1 enhanced (the powers'
/// sprites and glow, docs/native/effects.md), -1 original: the game's own, 0 (native, for
/// testing) the native sprite shader with the game's look.
int EffectsQuality();
inline int SsrQualityFromName(std::string_view name) {
    return name == "off"      ? 0
           : name == "low"    ? 1
           : name == "high"   ? 3
           : name == "epic"   ? 4
                              : 2;
}

/// The draw a replacement is offered.
struct Draw {
    const AmdGpu::Regs& regs;
    u64 ps_hash;     ///< 0: no pixel shader.
    u64 vs_hash;
    VAddr rt0;       ///< 0: no colour target 0.
    u32 rt0_width;
    u32 rt0_height;
};

/// What a replacement can reach of the rasterizer.
struct Host {
    Rasterizer& rasterizer;
    const Instance& instance;
    Scheduler& scheduler;
    Runtime& runtime;
    Render::TextureCache& texture_cache;
    const Shader::Info& ps; ///< The game's pixel shader of the draw (its resources, user data).
    const Shader::Info& vs; ///< And its vertex shader.
    const AmdGpu::Regs& regs;              ///< The draw's registers (the draw thread's copy).
    const AmdGpu::CbDbExtent* cb_extents; ///< The draw's colour target extents, by slot.
    AmdGpu::CbDbExtent db_extent;          ///< And its depth target's.
    /// The image of colour target `slot` of the draw (null: none, or not found).
    Render::Image* (*color_target)(const Host& host, u32 slot);
    const GraphicsPipeline& pipeline; ///< The game's pipeline (its vertex fetch).
    bool is_indexed;
    u32 index_offset;  ///< The draw's first index.
    u32 vertex_offset; ///< And its base vertex.
    VAddr indirect_args = 0; ///< An indirect draw's arguments (0: none).
};

/// True: the pass's draw was made, the game's is left out. False: the game's draw runs.
using Handler = bool (*)(Host& host, const Draw& draw);

struct Replacement {
    std::string_view name;
    u64 ps_hash;
    VAddr rt0 = 0;   ///< 0: any target.
    u32 rt0_width = 0;  ///< 0: any size.
    u32 rt0_height = 0;
    Handler run = nullptr;
};

/// Whether any replacement is on this run (read once).
bool ComputeEnabled();

/// Whether some replacement on this run is keyed on this pixel shader, whatever the A/B phase:
/// such draws are never taken as repeat draws, which would go past the replacement.
bool Covers(u64 ps_hash);

/// The replacement for this draw now, if any (off in the A/B test's phase B).
const Replacement* Find(const Draw& draw);

/// The replacements (game_passes.cpp).
bool ReadyWater(Host& host, const Draw& draw);
/// Full-size reflections for the game's composite (ps 0xd08aae1), made before it binds.
bool ReadySsrMirror(Host& host, const Draw& draw);
/// That image, once, for the composite's image 2 (null: the game's own).
vk::ImageView TakeSsrMirror();
bool ReadySprites(Host& host, const Draw& draw);
/// Notes the frame's G-buffer as the lighting dispatch (cs 0xce1675e0) reads it, for the powers'
/// lights.
void NoteGBuffer(const Shader::Info& cs, Render::TextureCache& texture_cache);
bool NoteSunShadow(Host& host, const Draw& draw);
bool RunPostBlur(Host& host, const Draw& draw);
bool RunBloomBlur(Host& host, const Draw& draw);
bool RunDepthHaze(Host& host, const Draw& draw);
bool RunMotionPrep(Host& host, const Draw& draw);
bool RunMotionTileMax(Host& host, const Draw& draw);
bool RunMotionGather(Host& host, const Draw& draw);
bool RunMotionComposite(Host& host, const Draw& draw);
bool RunCopyScaled(Host& host, const Draw& draw);
bool RunBloomAdd(Host& host, const Draw& draw);
bool RunTonemap(Host& host, const Draw& draw);
bool RunBloomBright(Host& host, const Draw& draw);
bool RunBloomCombine(Host& host, const Draw& draw);
bool RunDepthCopy(Host& host, const Draw& draw);
bool RunLinearDepth(Host& host, const Draw& draw);
bool RunAoBlur(Host& host, const Draw& draw);
bool RunAmbientOcclusion(Host& host, const Draw& draw);
bool RunSsrHalf(Host& host, const Draw& draw);
bool RunSsrQuarter(Host& host, const Draw& draw);
bool RunSsrFill(Host& host, const Draw& draw);
bool RunSsrBlur(Host& host, const Draw& draw);
bool RunSsrTrace(Host& host, const Draw& draw);
bool RunSunShafts(Host& host, const Draw& draw);
bool RunQuarterFog(Host& host, const Draw& draw);
bool RunSceneFog(Host& host, const Draw& draw);
/// Rain over the scene (rain.frag): the first two note what it needs from the game's wetness pass
/// and its fog, the third draws it. All leave the game's draw to run.
bool NoteRainMap(Host& host, const Draw& draw);
bool NoteRainScene(Host& host, const Draw& draw);
bool RunRain(Host& host, const Draw& draw);
bool RunAaBlend(Host& host, const Draw& draw);
bool RunAaEdges(Host& host, const Draw& draw);
bool RunAaWeights(Host& host, const Draw& draw);
bool RunFinalCopy(Host& host, const Draw& draw);
bool RunCameraMotion(Host& host, const Draw& draw);
bool RunHalfFar(Host& host, const Draw& draw);
bool RunFill(Host& host, const Draw& draw);
bool RunSceneCopy(Host& host, const Draw& draw);

/// Compute: the game's dispatch with a native shader written against the same interface
/// (bindings and push block as the emulator translates the game's shader), so the game's
/// pipeline layout and the resources the emulator binds for it are kept and only the code is
/// ours. Null: none on (or the A/B test's phase B); the game's pipeline runs.
/// `local_size`: the game's threads per group, which the native shader must have.
vk::Pipeline ComputePipeline(const Instance& instance, const Shader::Info& cs,
                             vk::PipelineLayout layout, const std::array<u32, 3>& local_size);

/// Counts a replacement made, logged now and then.
void NoteRun(const Replacement& replacement);

} // namespace Render::Vk::PassReplace
