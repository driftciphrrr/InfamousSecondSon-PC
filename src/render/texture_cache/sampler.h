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
