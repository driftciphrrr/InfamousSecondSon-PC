// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

// DLSS (DLAA) in place of inFAMOUS Second Son's own temporal anti-aliasing, through NVIDIA
// Streamline. Adapted from axylpup's inFAMOUS Second Son build
// (v1.0.2, GPL-2.0-or-later).
//
// The game's SMAA T2x temporal resolve (pixel shader 0xa6d23116) reads what DLSS needs: the
// tonemapped frame before anti-aliasing, motion vectors and depth, all at fixed guest addresses,
// and writes the frame the HUD is drawn onto. That one draw a frame is replaced by a DLSS evaluate
// into the same target (Rasterizer::DlssResolve). Without the DLLs, on a GPU without DLSS, or if
// anything fails, the game's own draw runs.
//
// The DLLs are NVIDIA's (sl.interposer, sl.common, sl.dlss, nvngx_dlss) from the Streamline SDK
// 2.14.16 bin\x64, in a dlss\ folder next to the exe; only the MIT-licensed headers are built in.
// settings.ini [Graphics] dlss = false (INFAMOUS_DLSS=0) turns it off; Page Up switches between
// DLSS and the game's own anti-aliasing while playing.

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/types.h"
#include "shader_translator/info.h"
#include "render/amdgpu/regs.h"
#include "render/vulkan/vk_common.h"

namespace Render::Vk::Dlss {

constexpr u64 ResolvePsHash = 0xa6d23116; ///< T2x temporal resolve (writes the frame the HUD is on)
/// D32S8, reversed Z. The same address at every render resolution seen (1080p, 1440p).
constexpr VAddr DepthAddr = 0x26b200000;
/// The resolve's textures (frame trace at 1440p): 0 = RG16F motion vectors (UV, current minus
/// previous), 2 = the tonemapped frame before anti-aliasing (RGBA8); 1 / 3 R16F and 4 its history.
constexpr u32 MotionSlot = 0;
constexpr u32 ColorSlot = 2;

/// settings.ini dlss: off, dlaa (the game's resolution, anti-aliasing only), or quality,
/// balanced, performance, ultra_performance (the game renders smaller, DLSS upscales to the
/// window). INFAMOUS_DLSS carries it: 0 = off, 1 = dlaa, else the mode's name.
enum class Mode : u8 { Off, Dlaa, Quality, Balanced, Performance, UltraPerformance };

inline Mode GetMode() {
    static const Mode mode = [] {
        const char* v = std::getenv("INFAMOUS_DLSS");
        if (!v || !*v || std::strcmp(v, "1") == 0 || std::strcmp(v, "dlaa") == 0) {
            return Mode::Dlaa;
        }
        if (std::strcmp(v, "0") == 0) {
            return Mode::Off;
        }
        if (std::strcmp(v, "quality") == 0) {
            return Mode::Quality;
        }
        if (std::strcmp(v, "balanced") == 0) {
            return Mode::Balanced;
        }
        // Ultra Performance runs as Performance: its size is under the game's 854x480 floor.
        if (std::strcmp(v, "performance") == 0 || std::strcmp(v, "ultra_performance") == 0) {
            return Mode::Performance;
        }
        return Mode::Dlaa;
    }();
    return mode;
}

/// The resolve hook and render size paths are in place: always, as DLSS and FSR 3 both load at
/// start and PC settings switches between them and off while playing (INFAMOUS_DLSS = 0 only means
/// off at start). INFAMOUS_UPSCALERS = 0 leaves all of it out, for telling a problem from them.
inline bool Enabled() {
    static const bool enabled = [] {
        const char* v = std::getenv("INFAMOUS_UPSCALERS");
        return !(v && v[0] == '0');
    }();
    return enabled;
}

/// The upscaling mode picked while playing (PC settings), among those GetMode()'s path takes:
/// Quality to Ultra Performance when the game started upscaling. 0xff = GetMode().
inline std::atomic<u8> g_live_mode{0xff};
inline Mode LiveMode() {
    const u8 v = g_live_mode.load(std::memory_order_relaxed);
    return v == 0xff ? GetMode() : static_cast<Mode>(v);
}
inline Mode ModeFromName(std::string_view name) {
    return name == "quality"             ? Mode::Quality
           : name == "balanced"          ? Mode::Balanced
           : name == "performance"       ? Mode::Performance
           : name == "ultra_performance" ? Mode::Performance
           : name == "false"             ? Mode::Off
                                         : Mode::Dlaa;
}

/// DLSS writes the window size and the game may render smaller (vk_dlss_upscale.h). DLAA runs on
/// the same path: the game at its own 1920x1080, DLSS at the same size into a 1080p window (or
/// upscaling into a larger one), so every mode switches while playing (PC settings).
inline bool UpscaleWanted() {
    return Enabled();
}

/// Streamline is up and DLSS runs on this device.
inline std::atomic<bool> g_ready{false};
/// Page Up: the player's on / off (the game's own anti-aliasing runs while off).
inline std::atomic<bool> g_user_on{true};

/// Page Up.
void ToggleByUser();
/// Streamline runs DLSS on this device (FSR 3 may run without it; g_ready is either).
bool StreamlineReady();
/// The next upscale starts a new history: the upscaler just changed.
inline std::atomic<bool> g_history_reset{false};

/// Where the resolve shader lives, once a pipeline lookup met it (0 = not yet / off).
inline std::atomic<u64> g_resolve_ps{0};
/// The resolve program's info, for its textures (programs live as long as the pipeline cache).
inline std::atomic<const Shader::Info*> g_resolve_info{nullptr};

/// PipelineCache::GetProgram: remembers where the resolve shader lives.
inline void NoteProgram(const Shader::Info& info, u64 hash, VAddr base) {
    if (hash == ResolvePsHash && Enabled()) [[unlikely]] {
        g_resolve_info.store(&info, std::memory_order_relaxed);
        g_resolve_ps.store(base, std::memory_order_release);
    }
}

/// The guest addresses of the resolve's textures `slots`, read from the draw's user data as
/// binding does; 0 where unknown.
template <size_t N>
inline std::array<VAddr, N> ResolveTextures(const AmdGpu::Regs& regs,
                                            const std::array<u32, N>& slots) {
    std::array<VAddr, N> out{};
    const Shader::Info* info = g_resolve_info.load(std::memory_order_acquire);
    if (!info) {
        return out;
    }
    const u32 flat_dw = static_cast<u32>(info->srt_info.flattened_bufsize_dw);
    if (flat_dw < 16 || flat_dw > 1024) {
        return out;
    }
    thread_local std::vector<u32> flat;
    flat.assign(flat_dw, 0u);
    std::memcpy(flat.data(), regs.ps_program.user_data.data(), 16 * sizeof(u32));
    if (info->srt_info.walker_func) {
        info->srt_info.walker_func(regs.ps_program.user_data.data(), flat.data());
    }
    for (size_t i = 0; i < N; ++i) {
        if (slots[i] >= info->images.size()) {
            continue;
        }
        AmdGpu::Image tsharp{};
        if (info->images[slots[i]].Fetch(flat.data(), &tsharp)) {
            out[i] = tsharp.Address();
        }
    }
    return out;
}

// HUD layer (upscaling): the resolve's target is cleared after DLSS writes its own image, and
// the HUD drawn into it afterwards also writes alpha (coverage); the presenter lays it over the
// DLSS output at the window size.
/// The resolve's target, once met (0 = not yet).
inline std::atomic<VAddr> g_hud_layer_addr{0};
/// Its size: the game's render resolution.
inline std::atomic<u32> g_render_width{0};
inline std::atomic<u32> g_render_height{0};
/// The HUD layer is on for this frame's draws (the presenter decides it each flip).
inline std::atomic<bool> g_hud_layer{false};

inline bool HudLayerActive() {
    return g_hud_layer.load(std::memory_order_relaxed) &&
           g_user_on.load(std::memory_order_relaxed);
}

/// Draws into the HUD layer that write RGB write RGBA (coverage in alpha).
template <typename Masks>
inline void ApplyHudLayerMask(Masks& masks, VAddr cb0_address) {
    constexpr vk::ColorComponentFlags rgb = vk::ColorComponentFlagBits::eR |
                                            vk::ColorComponentFlagBits::eG |
                                            vk::ColorComponentFlagBits::eB;
    const VAddr hud = g_hud_layer_addr.load(std::memory_order_relaxed);
    if (hud != 0 && cb0_address == hud && masks[0] == rgb && HudLayerActive()) {
        masks[0] = rgb | vk::ColorComponentFlagBits::eA;
    }
}

/// FilterDraw: whether this draw is the resolve and DLSS is to replace it now.
inline bool IsResolve(VAddr ps_address) {
    const u64 a = g_resolve_ps.load(std::memory_order_relaxed);
    return a != 0 && a == ps_address && g_ready.load(std::memory_order_relaxed) &&
           g_user_on.load(std::memory_order_relaxed);
}

// The frame's jitter phase: the game alternates two quarter-pixel offsets and writes the matching
// T2x subsample index (1 or 2; 0 = T2x off) into float 12 of the SMAA blend-weights draw's
// constant buffer. That draw comes two draws before the resolve, on the same thread, which keeps
// the value for it.
constexpr u64 WeightsPsHash = 0x961c93ba; ///< SMAA blend weights
inline std::atomic<u64> g_weights_ps{0};
/// The weights program's info (programs live as long as the pipeline cache).
inline std::atomic<const Shader::Info*> g_weights_info{nullptr};
/// The thread making draws: 1 / 2 = subsample index, 3 = T2x off, 0 = unknown.
inline thread_local u8 t_phase = 0;

/// PipelineCache::GetProgram: remembers the weights program.
inline void NoteWeightsInfo(const Shader::Info& info, VAddr base) {
    if (info.pgm_hash != WeightsPsHash || info.sw_stage != Shader::SwStage::Fragment || !Enabled())
        [[likely]] {
        return;
    }
    if (g_weights_ps.load(std::memory_order_relaxed) == base) {
        return;
    }
    g_weights_info.store(&info, std::memory_order_relaxed);
    g_weights_ps.store(base, std::memory_order_release);
}

/// FilterDraw, for every draw: reads the phase from the weights draw.
inline void NoteDraw(const AmdGpu::Regs& regs) {
    const u64 w = g_weights_ps.load(std::memory_order_acquire);
    if (w == 0 || regs.ps_program.Address<VAddr>() != w) [[likely]] {
        return;
    }
    const Shader::Info* info = g_weights_info.load(std::memory_order_relaxed);
    t_phase = 0;
    if (!info) {
        return;
    }
    // The pointer tables the shader reads its V#s through, walked as binding does.
    const u32 flat_dw = info->srt_info.flattened_bufsize_dw;
    if (flat_dw < 16 || flat_dw > 1024) {
        return;
    }
    thread_local std::vector<u32> flat;
    flat.assign(flat_dw, 0u);
    std::memcpy(flat.data(), regs.ps_program.user_data.data(), 16 * sizeof(u32));
    if (info->srt_info.walker_func) {
        info->srt_info.walker_func(regs.ps_program.user_data.data(), flat.data());
    }
    for (const auto& b : info->buffers) {
        if (b.IsSpecial()) {
            continue;
        }
        AmdGpu::Buffer vsharp;
        if (!b.sharp_fetch.Fetch(flat.data(), &vsharp) || vsharp.base_address == 0 ||
            vsharp.GetSize() < 52) {
            continue;
        }
        float f;
        std::memcpy(&f, reinterpret_cast<const void*>(vsharp.base_address + 48), sizeof(f));
        t_phase = (f > 0.5f && f < 1.5f)    ? 1
                  : (f > 1.5f && f < 2.5f)  ? 2
                  : (f > -0.5f && f < 0.5f) ? 3
                                            : 0;
        return;
    }
}

// ---- Jitter (NVIDIA's DLSS guide, 3.7) ----
// The game jitters its projection between only two positions (SMAA T2x, +-0.25 px), too few for
// DLSS to rebuild detail when it upscales: the guide asks for a Halton sequence of 8 * (output /
// render)^2 positions (18 at Quality). The scene's vertex shaders add an offset of ours to their
// clip-space position (Shader::PushData::jitter_x/y) that turns the game's position into the
// Halton one. Each frame's phase is only read at its resolve, after the scene is drawn: the
// next one is predicted (the game alternates), and DLSS is told what was actually applied.

/// PC settings dlss_jitter: 0 = the game's own two positions, 1 = Halton, 2 = Halton with both
/// axes' directions flipped, 3 = x flipped, 4 = y flipped. Which one the game's clip space needs
/// is a guess from SMAA's T2x table; the wrong ones shimmer or look soft.
inline std::atomic<u8> g_jitter_mode{0};
/// Draws given our offset (a count for the log: thousands a frame when it works).
inline std::atomic<u32> g_jittered_draws{0};
/// Draws given the offset since the last resolve: none, and DLSS is told only the game's jitter.
inline std::atomic<u32> g_jittered_frame{0};
/// Why draws on the scene's depth got no offset (log): depth test off or Always, rect list,
/// depth pitch unlike the render width (and the last such pitch).
inline std::atomic<u32> g_jitter_miss_test{0}, g_jitter_miss_rect{0}, g_jitter_miss_pitch{0},
    g_jitter_miss_last_pitch{0}, g_jitter_miss_addr{0};
inline std::atomic<u64> g_jitter_miss_last_addr{0};
/// The picture shift the scene's draws get this frame, in pixels (SceneJitter makes it clip space).
inline std::atomic<float> g_jitter_clip_x{0.0f};
inline std::atomic<float> g_jitter_clip_y{0.0f};
/// The same offset in DLSS's pixel convention, added to the game's at the resolve.
inline std::atomic<float> g_jitter_px_x{0.0f};
inline std::atomic<float> g_jitter_px_y{0.0f};
/// A resolve ran since the last flip (else the offset stops: no DLSS, no jitter of ours).
inline std::atomic<bool> g_jitter_resolved{false};
inline std::atomic<u32> g_jitter_index{0};
/// The phase the last offset was made for, and how often the frame turned out another.
inline std::atomic<u8> g_jitter_predicted{0};
inline std::atomic<u32> g_jitter_mispredicted{0};

inline float Halton(u32 index, u32 base) {
    float f = 1.0f;
    float r = 0.0f;
    while (index > 0) {
        f /= static_cast<float>(base);
        r += f * static_cast<float>(index % base);
        index /= base;
    }
    return r;
}

/// The game's jitter of a T2x phase in DLSS's convention (as measured for its resolve).
inline float GameJitter(u8 phase) {
    return phase == 1 ? -0.25f : phase == 2 ? 0.25f : 0.0f;
}

/// The resolve, before DLSS evaluates: the jitter this frame was drawn with (DLSS's
/// convention), and this frame's phase predicts the next one's offset.
inline std::pair<float, float> ResolveJitter(u8 phase, u32 render_width, u32 render_height,
                                             u32 output_width) {
    const float game = GameJitter(phase);
    if (const u8 predicted = g_jitter_predicted.load(std::memory_order_relaxed);
        predicted != 0 && predicted != phase && g_jitter_px_x.load(std::memory_order_relaxed) != 0.0f) {
        g_jitter_mispredicted.fetch_add(1, std::memory_order_relaxed);
    }
    // Only what the scene was drawn with: no draw took the offset, none is added.
    const bool applied = g_jittered_frame.exchange(0, std::memory_order_relaxed) != 0;
    const float jx = std::clamp(
        game + (applied ? g_jitter_px_x.load(std::memory_order_relaxed) : 0.0f), -0.5f, 0.5f);
    const float jy = std::clamp(
        game + (applied ? g_jitter_px_y.load(std::memory_order_relaxed) : 0.0f), -0.5f, 0.5f);
    g_jitter_resolved.store(true, std::memory_order_relaxed);
    const u8 mode = g_jitter_mode.load(std::memory_order_relaxed);
    float px_x = 0.0f, px_y = 0.0f, clip_x = 0.0f, clip_y = 0.0f;
    if (mode != 0 && render_width != 0 && render_height != 0) {
        const u8 next_phase = phase == 1 ? 2 : phase == 2 ? 1 : phase;
        g_jitter_predicted.store(next_phase, std::memory_order_relaxed);
        const float next_game = GameJitter(next_phase);
        const float ratio =
            output_width > render_width ? static_cast<float>(output_width) / render_width : 1.0f;
        const u32 phases = std::clamp(static_cast<u32>(std::ceil(8.0f * ratio * ratio)), 8u, 72u);
        const u32 i = g_jitter_index.fetch_add(1, std::memory_order_relaxed) % phases + 1;
        px_x = Halton(i, 2) - 0.5f - next_game;
        px_y = Halton(i, 3) - 0.5f - next_game;
        // DLSS's jitter is the shift of the picture in pixels (x right, y down), as UE and
        // NVIDIA's samples apply it. Kept in pixels here; each draw divides by its viewport's
        // scale (SceneJitter), which also gives the direction of the game's clip space. The
        // flip modes are kept to compare.
        clip_x = (mode == 2 || mode == 3 ? -1.0f : 1.0f) * px_x;
        clip_y = (mode == 2 || mode == 4 ? -1.0f : 1.0f) * px_y;
    }
    g_jitter_px_x.store(px_x, std::memory_order_relaxed);
    g_jitter_px_y.store(px_y, std::memory_order_relaxed);
    g_jitter_clip_x.store(clip_x, std::memory_order_relaxed);
    g_jitter_clip_y.store(clip_y, std::memory_order_relaxed);
    return {jx, jy};
}

/// Each flip: a frame without a resolve (DLSS off, menus) stops the offset.
inline void JitterFlipped() {
    if (!g_jitter_resolved.exchange(false, std::memory_order_relaxed)) {
        g_jitter_px_x.store(0.0f, std::memory_order_relaxed);
        g_jitter_px_y.store(0.0f, std::memory_order_relaxed);
        g_jitter_clip_x.store(0.0f, std::memory_order_relaxed);
        g_jitter_clip_y.store(0.0f, std::memory_order_relaxed);
    }
}

/// How much sharper than the render size the scene's textures are sampled: log2(render / output)
/// while upscaling, 0 otherwise. Without NVIDIA's further -1, which assumes many jitter positions:
/// the game has two.
inline std::atomic<float> g_scene_lod_bias{0.0f};

/// The bias for a draw: those the upscaler rebuilds, on the scene's depth buffer at the render
/// size (not the minimap's, at the same address), not fullscreen passes, and not what is drawn
/// after the resolve into its target (the HUD and effects, which nothing rebuilds: they'd alias).
/// Doesn't look at depth enables, so that draws toggling them keep making repeats.
inline float SceneLodBias(const AmdGpu::Regs& regs) {
    const float bias = g_scene_lod_bias.load(std::memory_order_relaxed);
    if (bias == 0.0f || regs.depth_buffer.DepthAddress() != DepthAddr ||
        regs.primitive_type == AmdGpu::PrimitiveType::RectList ||
        regs.color_buffers[0].Address() == g_hud_layer_addr.load(std::memory_order_relaxed)) {
        return 0.0f;
    }
    const u32 width = g_render_width.load(std::memory_order_relaxed);
    const u32 pitch = regs.depth_buffer.Pitch();
    return pitch >= width && pitch < width + 64 ? bias : 0.0f;
}

/// The offset for a draw: the scene's draws only, those testing against its depth buffer at
/// the render size (the minimap's 768x768 depth shares the address later in the frame).
inline std::pair<float, float> SceneJitter(const AmdGpu::Regs& regs) {
    const float x = g_jitter_clip_x.load(std::memory_order_relaxed);
    const float y = g_jitter_clip_y.load(std::memory_order_relaxed);
    if (x == 0.0f && y == 0.0f) [[likely]] {
        return {0.0f, 0.0f};
    }
    const bool tested = regs.depth_control.depth_enable &&
                        regs.depth_control.depth_func != AmdGpu::CompareFunc::Always;
    if (regs.depth_buffer.DepthAddress() != DepthAddr) {
        if (tested) {
            // The depth buffer 3D draws test against, if not the one expected (log).
            g_jitter_miss_last_addr.store(regs.depth_buffer.DepthAddress(),
                                          std::memory_order_relaxed);
            g_jitter_miss_addr.fetch_add(1, std::memory_order_relaxed);
        }
        return {0.0f, 0.0f};
    }
    if (!tested) {
        g_jitter_miss_test.fetch_add(1, std::memory_order_relaxed);
        return {0.0f, 0.0f};
    }
    // Rect lists are the game's fullscreen passes, drawn in screen space without its projection.
    if (regs.primitive_type == AmdGpu::PrimitiveType::RectList) {
        g_jitter_miss_rect.fetch_add(1, std::memory_order_relaxed);
        return {0.0f, 0.0f};
    }
    const u32 width = g_render_width.load(std::memory_order_relaxed);
    const u32 pitch = regs.depth_buffer.Pitch();
    if (pitch < width || pitch >= width + 64) {
        g_jitter_miss_pitch.fetch_add(1, std::memory_order_relaxed);
        g_jitter_miss_last_pitch.store(pitch, std::memory_order_relaxed);
        return {0.0f, 0.0f};
    }
    // Pixels to clip space by the draw's own viewport: window = offset + scale * ndc.
    const auto& vp = regs.viewports[0];
    const float scale_x = regs.viewport_control.xscale_enable ? vp.xscale : 0.0f;
    const float scale_y = regs.viewport_control.yscale_enable ? vp.yscale : 0.0f;
    if (std::abs(scale_x) < 1.0f || std::abs(scale_y) < 1.0f) {
        return {0.0f, 0.0f};
    }
    g_jittered_draws.fetch_add(1, std::memory_order_relaxed);
    g_jittered_frame.fetch_add(1, std::memory_order_relaxed);
    return {x / scale_x, y / scale_y};
}

// ---- Streamline (vk_dlss.cpp; Windows only, stubs elsewhere) ----

/// vk_platform GetInstanceExtensions: loads and verifies the interposer, slInit, and adds the
/// instance extensions DLSS needs. Before vkCreateInstance (Streamline's order).
void AddInstanceExtensions(std::vector<const char*>& extensions);
/// Instance::CreateDevice: whether DLSS runs on this GPU.
bool DeviceSupported(vk::PhysicalDevice physical_device);
/// The device extensions DLSS asked for.
const std::vector<const char*>& DeviceExtensions();
/// Queues Streamline's features ask the device to have besides ours: graphics and compute ones in
/// the graphics family, after ours, and an optical flow one (DLSS Frame Generation).
struct ExtraQueues {
    u32 graphics = 0;
    u32 compute = 0;
    u32 optical_flow = 0;
};
ExtraQueues RequiredQueues();
/// Where those queues were made, for slSetVulkanInfo.
struct QueuePlacement {
    u32 family = 0;
    u32 own_index = 0;   ///< Our graphics queue.
    u32 extra_first = 0; ///< First of the extra graphics queues; compute ones follow them.
    u32 optical_flow_family = 0;
    u32 optical_flow_index = 0;
    bool optical_flow = false; ///< An optical flow queue was made (native optical flow).
    u32 fsr3_first = 0; ///< First of FSR 3 frame generation's graphics queues; 0 = they didn't fit.
};
/// After the device and its queues exist: slSetVulkanInfo, the present proxy, the DLSS functions;
/// sets g_ready on success.
void DeviceCreated(vk::Instance instance, vk::PhysicalDevice physical_device, vk::Device device,
                   const QueuePlacement& queues);

// ---- DLSS Frame Generation and Reflex ----
//
// settings.ini dlss_fg = off | 2x | 3x | 4x (INFAMOUS_DLSS_FG) and reflex = on | off | boost
// (INFAMOUS_REFLEX). Frame generation makes 1-3 frames between each two the game renders, from
// the frame before its HUD, motion vectors and depth, at Streamline's present; it needs Reflex.
// Both switch while playing once loaded (frame generation loads when dlss_fg isn't off at start).
// Frames are counted in GPU order: the DLSS resolve tags frame N's inputs, the flip that follows
// closes N, and the present of that flip is N's.

/// The presented frame's size, width << 32 | height (the presenter, each game frame).
inline std::atomic<u64> g_window_extent{0};
/// 0 = off, else frames generated per rendered frame (1 = 2x ... 3 = 4x); what the player asked.
inline std::atomic<u32> g_fg_frames{0};
/// 0 off, 1 on, 2 on with boost.
inline std::atomic<u32> g_reflex_mode{1};
/// Frames shown per game frame right now: 1, or 2-4 while frame generation runs (FPS counter).
inline std::atomic<u32> g_frames_shown_per_frame{1};
/// The DLSS model (sl::DLSSPreset): 0 = NVIDIA's pick per mode (transformer K for DLAA, Quality
/// and Balanced, M for Performance with current DLLs), 10 J, 11 K, 12 L, 13 M. settings.ini
/// dlss_preset (INFAMOUS_DLSS_PRESET), live in PC settings.
inline std::atomic<u32> g_preset{0};
/// RCAS sharpening of the DLSS output in the composite, 0 = off ... 1 = the most. settings.ini
/// dlss_sharpness = off (default) | low | medium | high (INFAMOUS_DLSS_SHARPNESS), live in PC
/// settings.
inline std::atomic<float> g_sharpness{0.0f};
/// What draws into the HUD layer after the resolve (render passes begun on it): how many have a
/// depth target and how many have clipping off. Logged with the DLSS line, for drawing the HUD at
/// the output size later (a pass with depth can't simply be drawn bigger).
inline std::atomic<u32> g_hud_passes{0}, g_hud_passes_depth{0}, g_hud_passes_noclip{0};
/// The names settings.ini and PC settings use for both.
u32 PresetFromName(std::string_view name);
float SharpnessFromName(std::string_view name);
/// Frame generation is loaded and runs on this GPU (with how many frames at most).
bool FrameGenAvailable();
u32 FrameGenMaxFrames();
/// Reflex is loaded and runs on this GPU.
bool ReflexAvailable();

/// Streamline's swapchain functions while frame generation is loaded (it presents the generated
/// frames from the swapchain it made); null = the driver's.
struct SwapchainFunctions {
    PFN_vkCreateSwapchainKHR create{};
    PFN_vkDestroySwapchainKHR destroy{};
    PFN_vkGetSwapchainImagesKHR get_images{};
    PFN_vkAcquireNextImageKHR acquire{};
    /// vkCreateWin32SurfaceKHR / vkDestroySurfaceKHR: frame generation finds the swapchain's
    /// window from the surface made through it.
    PFN_vkVoidFunction create_win32_surface{};
    PFN_vkDestroySurfaceKHR destroy_surface{};
};
/// Streamline's: its surface functions are used whatever makes the swapchain.
const SwapchainFunctions& Swapchain();
/// Who makes the swapchain. Streamline's and FFX's frame generation each present from their own,
/// so turning FSR frame generation on or off while playing makes a new one (Swapchain::Create).
enum class SwapchainOwner : u8 { Driver, Streamline, Fsr3 };
SwapchainOwner WantedSwapchainOwner();
const SwapchainFunctions& SwapchainFor(SwapchainOwner owner);
/// The owner couldn't make the swapchain: its frame generation off for the session.
void FrameGenFailed(SwapchainOwner owner, const std::string& why);
/// PC settings' V-Sync row changed: the presenter makes the swapchain again with it.
inline std::atomic<bool> g_present_mode_changed{false};

/// The GPU-order frame being made (the next flip's).
u64 CurrentFrame();
/// Presenter::PrepareFrame, for a game frame: closes the current frame (its render submit ends)
/// and starts the next (Reflex sleeps it, simulation starts). Returns the frame closed.
u64 FrameFlipped();
/// The game thread, right after it submitted a frame with its flip: Reflex's sleep and the
/// simulation markers, so Reflex paces the game itself.
void GameFrameSubmitted();
/// The present thread, around Streamline's present of `frame`.
void PresentMarker(u64 frame, bool start);
/// Swapchain::Present: Streamline's present (its per-frame bookkeeping, then the driver's) or FFX's
/// for a swapchain of FFX's; null = present as usual.
PFN_vkQueuePresentKHR PresentFunction(SwapchainOwner owner);
/// Instance destruction, with the GPU idle: before the device goes.
void Shutdown();

struct EvalImage {
    vk::Image image;
    vk::ImageView view;
    vk::Format format;
    vk::ImageLayout layout;
    vk::ImageUsageFlags usage;
    u32 width;
    u32 height;
};
/// One DLAA evaluate into `cmdbuf` (outside rendering, the images already in `layout`), for the
/// current frame (CurrentFrame). Jitter in pixels. False = not run (the caller falls back).
bool Evaluate(vk::CommandBuffer cmdbuf, const EvalImage& color, const EvalImage& motion,
              const EvalImage& depth, const EvalImage& output, float jitter_x, float jitter_y,
              bool reset);
/// The DLSS resolve, after the evaluate into `cmdbuf`: frame generation's inputs for the current
/// frame (copied by Streamline now). `hudless` = the frame before the HUD, at the window size, or
/// null when there is none at that size.
void TagFrameGenInputs(vk::CommandBuffer cmdbuf, const EvalImage& depth, const EvalImage& motion,
                       const EvalImage* hudless);

} // namespace Render::Vk::Dlss
