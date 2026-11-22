// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

// DLSS upscaling (settings.ini dlss = quality ... ultra_performance; vk_dlss.h). Adapted from
// axylpup's inFAMOUS Second Son build (GPL-2.0-or-later).
//
// The game renders smaller than the window (a render resolution patch made at start,
// common/memory_patcher.cpp); DLSS writes the window size into an image of ours instead of the
// resolve's target. That target is cleared and the HUD drawn into it afterwards also writes alpha,
// so it ends as a premultiplied HUD layer. At the flip the presenter lays it over the DLSS output
// and its post pass draws that 1:1; the game's own copy to its display buffer still runs.

#pragma once

#include <atomic>
#include <deque>
#include <memory>

#include "common/types.h"
#include "render/vulkan/vk_common.h"
#include "render/vulkan/vk_dlss.h"
#include "render/texture_cache/image.h"

namespace Render::Vk {
class Instance;
}

namespace Render::Vk::Dlss {

/// What the presenter records at the flip.
struct CompositeJob {
    vk::Pipeline pipeline;
    vk::PipelineLayout layout;
    vk::ImageView hud_view;   ///< The HUD layer (render resolution), shader-read layout.
    vk::ImageView scene_view; ///< DLSS output, shader-read layout.
    /// The HUD layer as it started (the DLSS output scaled down), shader-read layout; null when
    /// the layer started cleared (then its alpha is the HUD's coverage).
    vk::ImageView base_view;
    vk::Image out_image;
    vk::ImageView out_view;
    vk::Extent2D size;
    float sharpness; ///< RCAS on the DLSS output, 0 = off (g_sharpness).
    /// The HUD drawn at the output size this frame (color attachment layout), or null.
    vk::Image hud_full_image;
    vk::ImageView hud_full_view;
};
/// Records the composite (barriers and dispatch) into `cmdbuf`.
void RecordComposite(vk::CommandBuffer cmdbuf, const CompositeJob& job);

class Upscaler {
public:
    explicit Upscaler(const Instance& instance);
    ~Upscaler();

    /// Presenter, each flip: the window size; turns the HUD layer on or off.
    void SetOutputSize(u32 width, u32 height, u32 render_width, u32 render_height);
    vk::Extent2D OutputSize() const {
        return output_size;
    }

    /// Resolve: the DLSS output image at the output size, moved to GENERAL for the evaluate.
    EvalImage SceneTarget(vk::CommandBuffer cmdbuf);
    /// Resolve, after the evaluate: write -> read barrier; the next flip may composite.
    void SceneWritten(vk::CommandBuffer cmdbuf);

    /// Resolve, after the evaluate and before SceneWritten: the DLSS output scaled down into the
    /// game's target (TRANSFER_DST layout) instead of clearing it, so what the game draws onto
    /// the frame after its resolve (the HUD, but also wet ground and other effects blending
    /// with the frame) sees the scene. Then call KeepBase with the target in TRANSFER_SRC.
    void FillTarget(vk::CommandBuffer cmdbuf, vk::Image target, vk::Extent2D size);
    /// Keeps a copy of the filled target, which the composite compares the layer with: pixels
    /// the game changed come from the layer, the rest from the full size DLSS output.
    void KeepBase(vk::CommandBuffer cmdbuf, vk::Image target, vk::Format format, vk::Extent2D size);

    /// The HUD at the output size: the draws after the game resets depth at the end of its frame
    /// (the HUD, menus, text) go into these instead of its render-size target, so text is drawn
    /// at the window's resolution, not scaled up. Resolve: made if needed and cleared, left in
    /// the attachment layouts. Depth has the format of the game's depth target.
    struct HudTargets {
        vk::ImageView color;
        vk::ImageView depth;
        vk::Extent2D size;
        bool has_stencil;
    };
    HudTargets PrepareHud(vk::CommandBuffer cmdbuf, vk::Format color_format,
                          vk::Format depth_format);
    /// The full size HUD's colour image seen in another format of the same texel size, for HUD
    /// draws that write the game's layer in that format (sRGB, say). Null if it can't be.
    vk::ImageView HudColorView(vk::Format format);
    /// Rasterizer: a draw went into the HUD targets this frame.
    void HudDrawn() {
        hud_drawn = true;
    }
    /// Presenter, before TakeJob: the full size HUD was drawn into for this frame.
    bool HudPending() const {
        return hud_drawn && hud_color && hud_size == image_size;
    }
    vk::Image HudImage() const {
        return hud_color ? static_cast<vk::Image>(hud_color->image) : vk::Image{};
    }
    vk::Extent2D HudSize() const {
        return hud_size;
    }

    /// Flip: this frame's DLSS output is waiting.
    bool Ready() const {
        return ready;
    }
    /// Flip: the job for this frame (ready cleared).
    CompositeJob TakeJob(vk::ImageView hud_view);

private:
    struct Target {
        Render::UniqueImage image;
        vk::UniqueImageView view;
        /// Views in other formats of the same texel size (the full size HUD only).
        std::vector<std::pair<vk::Format, vk::UniqueImageView>> other_views;
    };
    void Resize(vk::Extent2D size);

    const Instance& instance;
    vk::Device device;
    vk::UniqueSampler sampler;
    vk::UniqueDescriptorSetLayout set_layout;
    vk::UniquePipelineLayout pipeline_layout;
    vk::UniquePipeline pipeline;
    std::unique_ptr<Target> scene; ///< DLSS output, RGBA8 UNORM (storage).
    std::unique_ptr<Target> out;   ///< Composite, RGBA16F linear.
    std::unique_ptr<Target> base;  ///< FillTarget's result (render size, the target's format).
    vk::Extent2D base_size{};
    vk::Format base_format{};
    bool base_valid{}; ///< This frame's target was filled (else it was cleared).
    std::unique_ptr<Target> hud_color;
    std::unique_ptr<Target> hud_depth;
    vk::Format hud_color_format{};
    vk::Format hud_depth_format{};
    vk::Extent2D hud_size{};
    std::atomic<bool> hud_drawn{}; ///< Draw thread sets, presenter reads.
    vk::Extent2D output_size{};
    vk::Extent2D image_size{};
    bool ready{};
    u64 flips{};
    u32 refit_width{};  ///< The output width the game's render size was last fitted to...
    u32 refit_flips{};  ///< ...and the flips it has held for.
    std::deque<std::pair<u64, std::unique_ptr<Target>>> retired; ///< Freed some flips later.
};

/// The one upscaler (made on first use; null when DLSS doesn't upscale).
Upscaler* GetUpscaler(const Instance& instance);

} // namespace Render::Vk::Dlss
