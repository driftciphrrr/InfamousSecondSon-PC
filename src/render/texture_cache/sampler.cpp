// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <string_view>
#include <utility>
#include "render/vulkan/liverpool_to_vk.h"
#include "render/vulkan/vk_instance.h"
#include "render/texture_cache/sampler.h"

namespace Render {

namespace {
TextureQualityLevel StartingTextureQuality() {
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

/// The level in use, and the one PC settings asked for (applied by the texture cache between
/// submissions, TakeTextureQualityChange). 0xff = not set yet: the starting level.
std::atomic<u8> g_texture_quality{0xff};
std::atomic<u8> g_texture_quality_wanted{0xff};
} // Anonymous namespace

TextureQualityLevel TextureQuality() {
    const u8 level = g_texture_quality.load(std::memory_order_relaxed);
    return level == 0xff ? StartingTextureQuality() : static_cast<TextureQualityLevel>(level);
}

void RequestTextureQuality(TextureQualityLevel level) {
    g_texture_quality_wanted.store(static_cast<u8>(level), std::memory_order_relaxed);
}

bool TakeTextureQualityChange() {
    const u8 wanted = g_texture_quality_wanted.load(std::memory_order_relaxed);
    if (wanted == 0xff || static_cast<TextureQualityLevel>(wanted) == TextureQuality()) {
        return false;
    }
    // The setting is stepped through one level at a time: the textures are made again once it
    // has stayed for a moment, not for each level on the way.
    static u8 seen = 0xff;
    static std::chrono::steady_clock::time_point since;
    const auto now = std::chrono::steady_clock::now();
    if (std::exchange(seen, wanted) != wanted) {
        since = now;
    }
    if (now - since < std::chrono::milliseconds{600}) {
        return false;
    }
    seen = 0xff;
    g_texture_quality.store(wanted, std::memory_order_relaxed);
    return true;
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
    // Low keeps at most 2x of the game's anisotropic filtering, Medium 4x, High is the game's
    // own (up to 16x), Epic 16x on every filtered texture.
    const TextureQualityLevel quality = TextureQuality();
    const bool game_aniso = AmdGpu::IsAnisoFilter(sampler.xy_mag_filter) ||
                            AmdGpu::IsAnisoFilter(sampler.xy_min_filter);
    const bool anisotropy_enable =
        instance.IsAnisotropicFilteringSupported() && (epic_filtering || game_aniso);
    const float game_max_aniso =
        std::clamp(sampler.MaxAniso(), 1.0f, instance.MaxSamplerAnisotropy());
    const float max_anisotropy =
        !anisotropy_enable                       ? 1.0f
        : epic_filtering                         ? std::min(16.0f, instance.MaxSamplerAnisotropy())
        : quality == TextureQualityLevel::Low    ? std::min(game_max_aniso, 2.0f)
        : quality == TextureQualityLevel::Medium ? std::min(game_max_aniso, 4.0f)
                                                 : game_max_aniso;
    // Epic also blends between mip levels (trilinear) where the game steps between them: no
    // visible bands where a surface's texture changes size.
    const vk::SamplerMipmapMode mipmap_mode =
        epic_filtering ? vk::SamplerMipmapMode::eLinear : LiverpoolToVK::MipFilter(sampler.mip_filter);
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
        .mipmapMode = mipmap_mode,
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
