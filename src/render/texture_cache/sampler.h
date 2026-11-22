// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>

#include "common/lru_cache.h"
#include "render/amdgpu/regs_texture.h"
#include "render/amdgpu/resource.h"
#include "render/vulkan/vk_common.h"

namespace Render::Vk {
class Instance;
}

namespace Render {

/// settings.ini texture_detail (INFAMOUS_TEXTURE_QUALITY): Low samples the game's large textures
/// two mip levels down, Medium one (ImageViewInfo), High as the game does, Epic adds 16x
/// anisotropic filtering (Sampler). Read once: samplers and views are cached.
enum class TextureQualityLevel : u8 { Low, Medium, High, Epic };
TextureQualityLevel TextureQuality();
/// PC settings while playing: the texture cache switches to it between two submissions.
void RequestTextureQuality(TextureQualityLevel level);
/// Switches to the requested level if it differs; true when it did (the texture cache then
/// drops the textures whose size depends on it). Called between submissions only.
bool TakeTextureQualityChange();

class Sampler : public Common::LRUNode<> {
public:
    explicit Sampler(const Render::Vk::Instance& instance, const AmdGpu::Sampler& sampler,
                     const AmdGpu::BorderColorBuffer border_color_base, bool is_depth);
    ~Sampler();

    Sampler(const Sampler&) = delete;
    Sampler& operator=(const Sampler&) = delete;

    Sampler(Sampler&&) = default;
    Sampler& operator=(Sampler&&) = default;

    vk::Sampler Handle() const noexcept {
        return *handle;
    }

    u64 hash;

private:
    vk::UniqueSampler handle;
};

} // namespace Render
