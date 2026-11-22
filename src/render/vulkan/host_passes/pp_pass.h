//  SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
//  SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include "common/types.h"
#include "render/vulkan/vk_common.h"

namespace Render::Vk {
class Frame;
}

namespace Render::Vk::HostPasses {

/// settings.ini color_grading (0 original, 1 vivid, 2 cinematic) and image_sharpening (0 off,
/// 1 low, 2 medium, 3 high), applied to the displayed frame by the post processing pass. PC
/// settings change them while playing. -1 = not read yet (INFAMOUS_COLOR_GRADING,
/// INFAMOUS_SHARPENING).
inline std::atomic<int> g_color_grading{-1};
inline std::atomic<int> g_image_sharpening{-1};

class PostProcessingPass {
public:
    struct Settings {
        float gamma = 1.0f;
        u32 hdr = 0;
        u32 srgb_input = 0;
        // The look (filled in by Render from g_color_grading / g_image_sharpening): saturation
        // (1 = the game's), vibrance (0 = none), S-curve contrast (0 = none), split toning
        // (0 = none: cool shadows, warm highlights) and sharpening (0 = none).
        float saturation = 1.0f;
        float vibrance = 0.0f;
        float contrast = 0.0f;
        float split_tone = 0.0f;
        float sharpen = 0.0f;
    };

    void Create(vk::Device device, vk::Format surface_format);

    void Render(vk::CommandBuffer cmdbuf, vk::ImageView input, vk::Extent2D input_size,
                Frame& output, Settings settings);

private:
    vk::UniquePipeline pipeline{};
    vk::UniquePipelineLayout pipeline_layout{};
    vk::UniqueDescriptorSetLayout desc_set_layout{};
    vk::UniqueSampler sampler{};
};

} // namespace Render::Vk::HostPasses
