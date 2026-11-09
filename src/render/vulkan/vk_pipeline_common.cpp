// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdlib>
#include <mutex>
#include <string>
#include <unordered_map>

#include <boost/container/static_vector.hpp>

#include "common/perf_profiler.h"
#include "shader_translator/resource.h"
#include "render/vulkan/vk_instance.h"
#include "render/vulkan/vk_pipeline_cache.h"
#include "render/vulkan/vk_pipeline_common.h"
#include "render/vulkan/vk_scheduler.h"

namespace Render::Vk {

Pipeline::Pipeline(const Instance& instance_, Scheduler& scheduler_, DescriptorHeap& desc_heap_,
                   const Shader::Profile& profile_, vk::PipelineCache pipeline_cache_,
                   bool is_compute_ /*= false*/)
    : instance{instance_}, scheduler{scheduler_}, desc_heap{desc_heap_}, profile{profile_},
      pipeline_cache{pipeline_cache_}, is_compute{is_compute_} {}

Pipeline::~Pipeline() {
    CancelCompile();
}

void Pipeline::CancelCompile() noexcept {
    if (compile_job) {
        compile_job->Cancel();
    }
    if (optimize_job) {
        optimize_job->Cancel();
    }
}

void Pipeline::SwapInOptimized() const {
    optimize_job.reset();
    if (!optimized_pipeline) {
        return;
    }
    // Commands recorded so far may still use the old one.
    scheduler.DeferOperation([old = std::move(pipeline)]() mutable { old.reset(); });
    pipeline = std::move(optimized_pipeline);
}

void Pipeline::UseLayouts(std::span<const vk::DescriptorSetLayoutBinding> bindings,
                          vk::DescriptorSetLayoutCreateFlags flags,
                          vk::ShaderStageFlags push_stages) {
    static std::mutex mutex;
    static std::unordered_map<std::string, std::pair<vk::DescriptorSetLayout, vk::PipelineLayout>>
        layouts;

    std::string key;
    const auto append = [&key](const auto& value) {
        key.append(reinterpret_cast<const char*>(&value), sizeof(value));
    };
    append(static_cast<VkDescriptorSetLayoutCreateFlags>(flags));
    append(static_cast<VkShaderStageFlags>(push_stages));
    for (const auto& binding : bindings) {
        append(binding.binding);
        append(binding.descriptorType);
        append(binding.descriptorCount);
        append(static_cast<VkShaderStageFlags>(binding.stageFlags));
    }

    std::scoped_lock lock{mutex};
    auto it = layouts.find(key);
    if (it == layouts.end()) {
        const auto device = instance.GetDevice();
        const vk::DescriptorSetLayoutCreateInfo desc_layout_ci = {
            .flags = flags,
            .bindingCount = static_cast<u32>(bindings.size()),
            .pBindings = bindings.data(),
        };
        auto [set_result, set_layout] = device.createDescriptorSetLayout(desc_layout_ci);
        ASSERT_MSG(set_result == vk::Result::eSuccess,
                   "Failed to create descriptor set layout: {}", vk::to_string(set_result));
        const vk::PushConstantRange push_constants = {
            .stageFlags = push_stages,
            .offset = 0,
            .size = sizeof(Shader::PushData),
        };
        const vk::PipelineLayoutCreateInfo layout_info = {
            .setLayoutCount = 1U,
            .pSetLayouts = &set_layout,
            .pushConstantRangeCount = 1U,
            .pPushConstantRanges = &push_constants,
        };
        auto [layout_result, layout] = device.createPipelineLayout(layout_info);
        ASSERT_MSG(layout_result == vk::Result::eSuccess, "Failed to create pipeline layout: {}",
                   vk::to_string(layout_result));
        it = layouts.emplace(std::move(key), std::pair{set_layout, layout}).first;
    }
    desc_layout = it->second.first;
    pipeline_layout = it->second.second;
}

void Pipeline::WaitReady() const {
    if (!compile_job || compile_job->IsDone()) {
        return;
    }
    Common::Perf::ScopedStall stall{Common::Perf::Stall::PipelineWait};
    compile_job->Wait();
}

void Pipeline::LogPipelineCreation(std::string_view kind, std::string_view debug_str,
                                   std::chrono::steady_clock::time_point start) const {
    // Creation this slow is worth seeing in the log, the rest only clutters it.
    constexpr auto SlowCreation = std::chrono::milliseconds{5};

    const auto elapsed = std::chrono::steady_clock::now() - start;
    if (!PipelineCompiler::IsCompilerThread()) {
        Common::Perf::Record(Common::Perf::Stall::PipelineCreate,
                             std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count());
    }
    const double elapsed_ms = std::chrono::duration<double, std::milli>(elapsed).count();
    if (elapsed >= SlowCreation && !preloaded) {
        LOG_INFO(Render_Vulkan, "Created {} pipeline {} in {:.1f} ms", kind, debug_str, elapsed_ms);
    } else {
        LOG_DEBUG(Render_Vulkan, "Created {} pipeline {} in {:.1f} ms", kind, debug_str,
                  elapsed_ms);
    }
}

void Pipeline::BindResources(DescriptorWrites& set_writes,
                             const Shader::PushData& push_data) const {
    const auto cmdbuf = scheduler.Cmd();
    const auto bind_point =
        IsCompute() ? vk::PipelineBindPoint::eCompute : vk::PipelineBindPoint::eGraphics;

    const auto stage_flags = IsCompute() ? vk::ShaderStageFlagBits::eCompute : AllGraphicsStageBits;
    scheduler.GetDynamicState().PushConstants(cmdbuf, pipeline_layout, IsCompute(), stage_flags,
                                              &push_data, sizeof(push_data));

    // Bind descriptor set.
    if (set_writes.empty()) {
        return;
    }

    if (uses_push_descriptors) {
        if (IsCompute()) {
            cmdbuf.pushDescriptorSetKHR(bind_point, pipeline_layout, 0, set_writes);
            return;
        }
        Common::Perf::Count(Common::Perf::Counter::DescriptorSets);
        // INFAMOUS_DESCRIPTOR_SKIP=0 (settings.ini [Advanced] descriptor_skip = false) pushes
        // every set again, to tell whether a rendering problem comes from skipping them.
        static const bool skip_unchanged = [] {
            const char* setting = std::getenv("INFAMOUS_DESCRIPTOR_SKIP");
            return !(setting && setting[0] == '0');
        }();
        if (!skip_unchanged ||
            scheduler.GetDynamicState().NeedsGraphicsDescriptorPush(pipeline_layout, set_writes)) {
            cmdbuf.pushDescriptorSetKHR(bind_point, pipeline_layout, 0, set_writes);
        } else {
            Common::Perf::Count(Common::Perf::Counter::DescriptorSetsSkipped);
        }
        return;
    }

    const auto desc_set = (t_desc_heap ? *t_desc_heap : desc_heap).Commit(desc_layout);
    if (!IsCompute()) {
        scheduler.GetDynamicState().ForgetGraphicsDescriptors();
    }
    cmdbuf.updateAndBindDescriptorSet(instance.GetDevice(), bind_point, pipeline_layout, desc_set,
                                      std::span{set_writes.data(), set_writes.size()});
}

std::string Pipeline::GetDebugString() const {
    std::string stage_desc;
    for (const auto& stage : stages) {
        if (stage) {
            const auto shader_name = PipelineCache::GetShaderName(stage->hw_stage, stage->pgm_hash);
            if (stage_desc.empty()) {
                stage_desc = shader_name;
            } else {
                stage_desc = fmt::format("{},{}", stage_desc, shader_name);
            }
        }
    }
    return stage_desc;
}

} // namespace Render::Vk
