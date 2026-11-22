// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstdlib>
#include <string_view>
#include "render/vulkan/liverpool_to_vk.h"
#include "render/vulkan/vk_instance.h"
#include "render/texture_cache/sampler.h"

namespace Render {

TextureQualityLevel TextureQuality() {
    static const TextureQualityLevel level = [] {
        const char* env = std::getenv("INFAMOUS_TEXTURE_QUALITY");
        const std::string_view value = env ? env : "";
        if (value == "low") {
            return TextureQualityLevel::Low;
        }
        // INFAMOUS_LOW_TEXTURES=1: texture_detail = low as builds before 11-22 wrote it.
        const char* old_low = std::getenv("INFAMOUS_LOW_TEXTURES");
        if (value == "medium" || (value.empty() && old_low && old_low[0] == '1')) {
            return TextureQualityLevel::Medium;
        }
        return value == "epic" ? TextureQualityLevel::Epic : TextureQualityLevel::High;
    }();
    return level;
}

Sampler::Sampler(const Render::Vk::Instance& instance, const AmdGpu::Sampler& sampler,
                 const AmdGpu::BorderColorBuffer border_color_base, const bool is_depth) {
    using namespace Render::Vk;
    // settings.ini texture_detail = epic: 16x anisotropic filtering on every filtered, mipmapped
    // texture (surfaces at grazing angles stay sharp), over the game's own 1x-4x. Not on compare
    // samplers (shadows), point or min/max samplers, or samplers with mip filtering off (most
    // render target and UI reads). A sampler can't see its image's mips: single-mip images read
    // through mipmapped samplers get it too, which changes nothing at one level.
    const bool epic_filtering = TextureQuality() == TextureQualityLevel::Epic && !is_depth &&
                                sampler.filter_mode == AmdGpu::FilterMode::Blend &&
                                sampler.mip_filter != AmdGpu::MipFilter::None &&
                                (sampler.xy_min_filter == AmdGpu::Filter::Bilinear ||
                                 sampler.xy_min_filter == AmdGpu::Filter::AnisoLinear) &&
                                sampler.xy_mag_filter != AmdGpu::Filter::Point &&
                                sampler.xy_mag_filter != AmdGpu::Filter::AnisoPoint;
    const bool anisotropy_enable = instance.IsAnisotropicFilteringSupported() &&
                                   (epic_filtering ||
                                    AmdGpu::IsAnisoFilter(sampler.xy_mag_filter) ||
                                    AmdGpu::IsAnisoFilter(sampler.xy_min_filter));
    const float max_anisotropy =
        !anisotropy_enable ? 1.0f
        : epic_filtering   ? std::min(16.0f, instance.MaxSamplerAnisotropy())
                           : std::clamp(sampler.MaxAniso(), 1.0f, instance.MaxSamplerAnisotropy());
    auto border_color = LiverpoolToVK::BorderColor(sampler.border_color_type);
    if (border_color == vk::BorderColor::eFloatCustomEXT &&
        !instance.IsCustomBorderColorSupported()) {
        LOG_WARNING(Render_Vulkan, "Custom border color is not supported, falling back to black");
        border_color = vk::BorderColor::eFloatOpaqueBlack;
    }

    const auto custom_color = [&]() -> std::optional<vk::SamplerCustomBorderColorCreateInfoEXT> {
        if (border_color == vk::BorderColor::eFloatCustomEXT) {
            const auto border_color_index = sampler.border_color_ptr.Value();
            const auto border_color_buffer = border_color_base.Address<std::array<float, 4>*>();
            const auto custom_border_color_array = border_color_buffer[border_color_index];

            const vk::SamplerCustomBorderColorCreateInfoEXT ret{
                .customBorderColor =
                    vk::ClearColorValue{
                        .float32 = custom_border_color_array,
                    },
                .format = vk::Format::eR32G32B32A32Sfloat,
            };
            return ret;
        } else {
            return std::nullopt;
        }
    }();

    const vk::SamplerCreateInfo sampler_ci = {
        .pNext = custom_color ? &*custom_color : nullptr,
        .magFilter = LiverpoolToVK::Filter(sampler.xy_mag_filter),
        .minFilter = LiverpoolToVK::Filter(sampler.xy_min_filter),
        .mipmapMode = LiverpoolToVK::MipFilter(sampler.mip_filter),
        .addressModeU = LiverpoolToVK::ClampMode(sampler.clamp_x),
        .addressModeV = LiverpoolToVK::ClampMode(sampler.clamp_y),
        .addressModeW = LiverpoolToVK::ClampMode(sampler.clamp_z),
        .mipLodBias = std::clamp(sampler.LodBias(), -instance.MaxSamplerLodBias(),
                                 instance.MaxSamplerLodBias()),
        .anisotropyEnable = anisotropy_enable,
        .maxAnisotropy = max_anisotropy,
        // GCN compares per instruction; a plain read of a compare sampler is undefined in Vulkan.
        .compareEnable = is_depth,
        .compareOp = LiverpoolToVK::DepthCompare(sampler.depth_compare_func),
        .minLod = sampler.MinLod(),
        .maxLod = sampler.MaxLod(),
        .borderColor = border_color,
        .unnormalizedCoordinates = false, // Handled in shader due to Vulkan limitations.
    };
    auto [sampler_result, smplr] = instance.GetDevice().createSamplerUnique(sampler_ci);
    ASSERT_MSG(sampler_result == vk::Result::eSuccess, "Failed to create sampler: {}",
               vk::to_string(sampler_result));
    handle = std::move(smplr);
}

Sampler::~Sampler() = default;

} // namespace Render
