// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <chrono>
#include <memory>
#include <string_view>

#include "shader_translator/profile.h"
#include "shader_translator/runtime_info.h"
#include "render/vulkan/vk_common.h"
#include "render/vulkan/vk_pipeline_compiler.h"

#include <boost/container/small_vector.hpp>

namespace Shader {
struct Info;
struct PushData;
} // namespace Shader

namespace Render::Vk {

static constexpr auto AllGraphicsStageBits =
    vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eTessellationControl |
    vk::ShaderStageFlagBits::eTessellationEvaluation | vk::ShaderStageFlagBits::eGeometry |
    vk::ShaderStageFlagBits::eFragment;

class Instance;
class Scheduler;
class DescriptorHeap;

class Pipeline {
public:
    Pipeline(const Instance& instance, Scheduler& scheduler, DescriptorHeap& desc_heap,
             const Shader::Profile& profile, vk::PipelineCache pipeline_cache,
             bool is_compute = false);
    virtual ~Pipeline();

    /// Returns the pipeline to bind, waiting for it to finish compiling if needed.
    vk::Pipeline Handle() const {
        WaitReady();
        if (optimize_job && optimize_job->IsDone()) {
            SwapInOptimized();
        }
        return *pipeline;
    }

    /// Returns true once the pipeline can be bound without waiting for the compiler.
    /// Builds the pipeline on the calling thread if no compiler thread has begun it; returns
    /// whether it did.
    bool TryCompileHere() const {
        return compile_job && compile_job->TryRun();
    }

    [[nodiscard]] bool IsReady() const noexcept {
        return !compile_job || compile_job->IsDone();
    }

    /// Waits for the pipeline to finish compiling, compiling it on this thread if no compiler
    /// thread has started on it yet.
    void WaitReady() const;

    /// Returns true for pipelines loaded from the pipeline cache rather than met in game.
    [[nodiscard]] bool IsPreloaded() const noexcept {
        return preloaded;
    }

    vk::PipelineLayout GetLayout() const noexcept {
        return pipeline_layout;
    }

    auto GetStages() const {
        static_assert(static_cast<u32>(Shader::SwStage::Compute) == Shader::MaxStageTypes - 1);
        if (is_compute) {
            return std::span{stages.cend() - 1, stages.cend()};
        } else {
            return std::span{stages.cbegin(), stages.cend() - 1};
        }
    }

    const Shader::Info& GetStage(Shader::SwStage stage) const noexcept {
        return *stages[u32(stage)];
    }

    bool IsCompute() const {
        return is_compute;
    }

    using DescriptorWrites = std::vector<vk::WriteDescriptorSet>;
    void BindResources(DescriptorWrites& set_writes, const Shader::PushData& push_data) const;

    [[nodiscard]] bool UsesPushDescriptors() const noexcept {
        return uses_push_descriptors;
    }

    /// A draw worker's own descriptor heap: sets of pipelines without push descriptors come
    /// from it on that thread, as the shared one is only for the draw recording thread.
    static inline thread_local DescriptorHeap* t_desc_heap = nullptr;

protected:
    [[nodiscard]] std::string GetDebugString() const;

    /// Stops any compilation still referring to this pipeline. Called by the destructors, before
    /// the state a compile job reads goes away.
    void CancelCompile() noexcept;

    /// Logs a finished driver compile and accounts for it if it held up the thread.
    void LogPipelineCreation(std::string_view kind, std::string_view debug_str,
                             std::chrono::steady_clock::time_point start) const;

    /// Replaces a pipeline built without optimizations with the optimized one built since.
    void SwapInOptimized() const;

    /// Sets desc_layout and pipeline_layout to the ones for these bindings, shared by all
    /// pipelines with the same and made once. Creating them per pipeline went to the driver for
    /// each new pipeline, and on NVIDIA that waited up to 340 ms on the GPU thread while the
    /// compiler threads were building pipelines after a load.
    void UseLayouts(std::span<const vk::DescriptorSetLayoutBinding> bindings,
                    vk::DescriptorSetLayoutCreateFlags flags, vk::ShaderStageFlags push_stages);

    const Instance& instance;
    Scheduler& scheduler;
    DescriptorHeap& desc_heap;
    const Shader::Profile& profile;
    vk::PipelineCache pipeline_cache;
    /// Written by compile_job, so it may only be used once IsReady() returns true.
    mutable vk::UniquePipeline pipeline;
    std::shared_ptr<PipelineCompileJob> compile_job;
    /// Builds the optimized pipeline into optimized_pipeline, to replace one built without
    /// optimizations to be used at once.
    mutable std::shared_ptr<PipelineCompileJob> optimize_job;
    mutable vk::UniquePipeline optimized_pipeline;
    bool preloaded{};
    /// Shared with other pipelines and kept for the whole run (see UseLayouts).
    vk::PipelineLayout pipeline_layout{};
    vk::DescriptorSetLayout desc_layout{};
    std::array<const Shader::Info*, Shader::MaxStageTypes> stages{};
    bool uses_push_descriptors{};
    bool is_compute;
};

} // namespace Render::Vk
