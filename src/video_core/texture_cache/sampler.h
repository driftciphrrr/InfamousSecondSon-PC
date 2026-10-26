// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>

#include "common/lru_cache.h"
#include "video_core/amdgpu/regs_texture.h"
#include "video_core/amdgpu/resource.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan {
class Instance;
}

namespace VideoCore {

/// Added to every sampler's LOD bias: negative while DLSS upscales (log2 of render / output
/// width, as NVIDIA asks), so textures keep the sharpness of the output resolution instead of
/// the smaller render's mip levels. Set by Vulkan::Dlss::Upscaler at each flip.
inline std::atomic<float> g_extra_lod_bias{0.0f};

class Sampler : public Common::LRUNode<> {
public:
    explicit Sampler(const Vulkan::Instance& instance, const AmdGpu::Sampler& sampler,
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

} // namespace VideoCore
