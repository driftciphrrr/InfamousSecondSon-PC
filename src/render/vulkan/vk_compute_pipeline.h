// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "render/vulkan/vk_common.h"
#include "render/vulkan/vk_pipeline_common.h"

namespace Render {
class BufferCache;
class TextureCache;
} // namespace Render

namespace Serialization {
struct Archive;
}

namespace Render::Vk {

class Instance;
class Scheduler;
class DescriptorHeap;

struct ComputePipelineKey {
    size_t value;

    friend bool operator==(const ComputePipelineKey& lhs, const ComputePipelineKey& rhs) {
        return lhs.value == rhs.value;
    }
    friend bool operator!=(const ComputePipelineKey& lhs, const ComputePipelineKey& rhs) {
        return !(lhs == rhs);
    }

    void Serialize(Serialization::Archive& ar) const;
    bool Deserialize(Serialization::Archive& ar);
};

/// Whether compute pipelines met in game are built on a compiler thread, their dispatches skipped
/// meanwhile, rather than on the GPU thread.
bool AsyncComputeCompile();

class ComputePipeline : public Pipeline {
public:
    struct SerializationSupport {
        u32 dummy{};

        void Serialize(Serialization::Archive& ar) const;
        bool Deserialize(Serialization::Archive& ar);
    };

    ComputePipeline(const Instance& instance, Scheduler& scheduler, DescriptorHeap& desc_heap,
                    const Shader::Profile& profile, vk::PipelineCache pipeline_cache,
                    ComputePipelineKey compute_key, const Shader::Info& info,
                    vk::ShaderModule module, SerializationSupport& sdata, bool preloading,
                    PipelineCompiler* compiler);
    ~ComputePipeline();

private:
    ComputePipelineKey compute_key;
};

} // namespace Render::Vk

template <>
struct std::hash<Render::Vk::ComputePipelineKey> {
    std::size_t operator()(const Render::Vk::ComputePipelineKey& key) const noexcept {
        return std::hash<size_t>{}(key.value);
    }
};
