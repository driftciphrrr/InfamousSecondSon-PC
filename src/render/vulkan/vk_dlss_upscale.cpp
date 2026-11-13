// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

// Adapted from axylpup's inFAMOUS Second Son build (GPL-2.0-or-later).

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <string_view>

#include "common/assert.h"
#include "common/logging/log.h"
#include "render/host_shaders/dlss_composite_comp.h"
#include "render/vulkan/vk_dlss_upscale.h"
#include "render/vulkan/vk_instance.h"
#include <vulkan/vulkan_format_traits.hpp>
#include "render/vulkan/vk_platform.h"
#include "render/vulkan/vk_shader_util.h"
#include "render/texture_cache/sampler.h"

namespace Render::Vk::Dlss {

namespace {
constexpr vk::ImageUsageFlags SceneUsage =
    vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled |
    vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eTransferSrc;
constexpr vk::ImageSubresourceRange ColorRange{
    .aspectMask = vk::ImageAspectFlagBits::eColor,
    .levelCount = 1,
    .layerCount = 1,
};
} // Anonymous namespace

Upscaler::Upscaler(const Instance& instance_)
    : instance{instance_}, device{instance_.GetDevice()} {
    sampler = Check<"create dlss composite sampler">(device.createSamplerUnique(vk::SamplerCreateInfo{
        .magFilter = vk::Filter::eLinear,
        .minFilter = vk::Filter::eLinear,
        .mipmapMode = vk::SamplerMipmapMode::eNearest,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge,
        .maxAnisotropy = 1.0f,
        .minLod = 0.0f,
        .maxLod = 0.0f,
    }));
    const std::array<vk::DescriptorSetLayoutBinding, 6> bindings{{
        {.binding = 0,
         .descriptorType = vk::DescriptorType::eSampledImage,
         .descriptorCount = 1,
         .stageFlags = vk::ShaderStageFlagBits::eCompute},
        {.binding = 1,
         .descriptorType = vk::DescriptorType::eSampledImage,
         .descriptorCount = 1,
         .stageFlags = vk::ShaderStageFlagBits::eCompute},
        {.binding = 2,
         .descriptorType = vk::DescriptorType::eStorageImage,
         .descriptorCount = 1,
         .stageFlags = vk::ShaderStageFlagBits::eCompute},
        {.binding = 3,
         .descriptorType = vk::DescriptorType::eSampler,
         .descriptorCount = 1,
         .stageFlags = vk::ShaderStageFlagBits::eCompute,
         .pImmutableSamplers = &sampler.get()},
        {.binding = 4,
         .descriptorType = vk::DescriptorType::eSampledImage,
         .descriptorCount = 1,
         .stageFlags = vk::ShaderStageFlagBits::eCompute},
        {.binding = 5,
         .descriptorType = vk::DescriptorType::eSampledImage,
         .descriptorCount = 1,
         .stageFlags = vk::ShaderStageFlagBits::eCompute},
    }};
    set_layout = Check<"create dlss composite set layout">(device.createDescriptorSetLayoutUnique({
        .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
        .bindingCount = static_cast<u32>(bindings.size()),
        .pBindings = bindings.data(),
    }));
    // Push constants: 1 = the layer started as the scaled down DLSS output (base), 0 = cleared;
    // the sharpening amount (float).
    const vk::PushConstantRange push_range{
        .stageFlags = vk::ShaderStageFlagBits::eCompute,
        .offset = 0,
        .size = 3 * sizeof(u32),
    };
    pipeline_layout = Check<"create dlss composite layout">(device.createPipelineLayoutUnique({
        .setLayoutCount = 1,
        .pSetLayouts = &set_layout.get(),
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &push_range,
    }));
    const auto module = CompileSPV(DLSS_COMPOSITE_COMP, device);
    ASSERT(module);
    pipeline = Check<"create dlss composite pipeline">(device.createComputePipelineUnique(
        {}, vk::ComputePipelineCreateInfo{
                .stage{
                    .stage = vk::ShaderStageFlagBits::eCompute,
                    .module = module,
                    .pName = "main",
                },
                .layout = pipeline_layout.get(),
            }));
    device.destroyShaderModule(module);
}

Upscaler::~Upscaler() = default;

void Upscaler::SetOutputSize(u32 width, u32 height, u32 render_width, u32 render_height) {
    ++flips;
    while (!retired.empty() && retired.front().first + 16 <= flips) {
        retired.pop_front();
    }
    output_size = vk::Extent2D{std::min<u32>(width, 7680), std::min<u32>(height, 4320)};
    // DLSS writes an output at least as large as its input (the same size is DLAA, which now
    // renders the whole screen); until the game's frame is known, or with a window smaller than
    // it, the game's own picture stays. DLAA through here too: its frame and HUD go to the screen
    // 1:1 instead of through the game's 1920x1080 display buffer.
    const bool on = render_width != 0 && width >= render_width && height >= render_height &&
                    g_ready.load(std::memory_order_relaxed);
    if (on != g_hud_layer.load(std::memory_order_relaxed)) {
        LOG_INFO(Render_Vulkan, "DLSS upscale: {} ({}x{} -> {}x{})", on ? "on" : "off",
                 render_width, render_height, output_size.width, output_size.height);
        g_hud_layer.store(on, std::memory_order_relaxed);
    }
    // Textures sampled as sharp as the output (NVIDIA's DLSS guide, 3.5), in 1/16 steps.
    // settings.ini dlss_lod_bias = off (INFAMOUS_DLSS_LOD_BIAS=off) turns it off.
    float bias = 0.0f;
    static const bool lod_bias_on = [] {
        const char* v = std::getenv("INFAMOUS_DLSS_LOD_BIAS");
        return v && std::string_view{v} == "on";
    }();
    if (lod_bias_on && on && g_user_on.load(std::memory_order_relaxed)) {
        bias = std::round(std::log2(static_cast<float>(render_width) / width) * 16.0f) / 16.0f;
    }
    if (bias != g_scene_lod_bias.load(std::memory_order_relaxed)) {
        LOG_INFO(Render_Vulkan, "DLSS upscale: scene texture LOD bias {:.3f}", bias);
        g_scene_lod_bias.store(bias, std::memory_order_relaxed);
    }
}

void Upscaler::Resize(vk::Extent2D size) {
    if (scene) {
        retired.emplace_back(flips, std::move(scene));
    }
    if (out) {
        retired.emplace_back(flips, std::move(out));
    }
    const auto make = [&](vk::Format format, const char* name) {
        auto t = std::make_unique<Target>();
        t->image = Render::UniqueImage(device, instance.GetAllocator());
        t->image.Create(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D,
            .format = format,
            .extent{size.width, size.height, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .usage = SceneUsage,
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        SetObjectName(device, static_cast<vk::Image>(t->image), "{}", name);
        t->view = Check<"create dlss upscale view">(device.createImageViewUnique({
            .image = t->image,
            .viewType = vk::ImageViewType::e2D,
            .format = format,
            .subresourceRange = ColorRange,
        }));
        return t;
    };
    // Transfer usage too: NGX clears its output with vkCmdClearColorImage.
    scene = make(vk::Format::eR8G8B8A8Unorm, "DLSS output");
    out = make(vk::Format::eR16G16B16A16Sfloat, "DLSS composite");
    image_size = size;
    LOG_INFO(Render_Vulkan, "DLSS upscale: output images {}x{}", size.width, size.height);
}

EvalImage Upscaler::SceneTarget(vk::CommandBuffer cmdbuf) {
    if (!scene || image_size != output_size) {
        Resize(output_size);
    }
    const vk::ImageMemoryBarrier2 barrier{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask = vk::AccessFlagBits2::eShaderRead,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .dstAccessMask = vk::AccessFlagBits2::eShaderWrite | vk::AccessFlagBits2::eShaderRead |
                         vk::AccessFlagBits2::eTransferWrite,
        .oldLayout = vk::ImageLayout::eUndefined, // Fully overwritten.
        .newLayout = vk::ImageLayout::eGeneral,
        .image = scene->image,
        .subresourceRange = ColorRange,
    };
    cmdbuf.pipelineBarrier2(vk::DependencyInfo{
        .imageMemoryBarrierCount = 1,
        .pImageMemoryBarriers = &barrier,
    });
    ready = false;
    return EvalImage{
        .image = scene->image,
        .view = scene->view.get(),
        .format = vk::Format::eR8G8B8A8Unorm,
        .layout = vk::ImageLayout::eGeneral,
        .usage = SceneUsage,
        .width = image_size.width,
        .height = image_size.height,
    };
}

void Upscaler::SceneWritten(vk::CommandBuffer cmdbuf) {
    const vk::ImageMemoryBarrier2 barrier{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask = vk::AccessFlagBits2::eShaderWrite | vk::AccessFlagBits2::eTransferWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
        .oldLayout = vk::ImageLayout::eGeneral,
        .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
        .image = scene->image,
        .subresourceRange = ColorRange,
    };
    cmdbuf.pipelineBarrier2(vk::DependencyInfo{
        .imageMemoryBarrierCount = 1,
        .pImageMemoryBarriers = &barrier,
    });
    ready = true;
}

void Upscaler::FillTarget(vk::CommandBuffer cmdbuf, vk::Image target, vk::Extent2D size) {
    const auto scene_barrier = [&](vk::ImageLayout from, vk::ImageLayout to,
                                   vk::AccessFlags2 src, vk::AccessFlags2 dst) {
        const vk::ImageMemoryBarrier2 barrier{
            .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .srcAccessMask = src,
            .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .dstAccessMask = dst,
            .oldLayout = from,
            .newLayout = to,
            .image = scene->image,
            .subresourceRange = ColorRange,
        };
        cmdbuf.pipelineBarrier2(vk::DependencyInfo{
            .imageMemoryBarrierCount = 1,
            .pImageMemoryBarriers = &barrier,
        });
    };
    scene_barrier(vk::ImageLayout::eGeneral, vk::ImageLayout::eTransferSrcOptimal,
                  vk::AccessFlagBits2::eShaderWrite | vk::AccessFlagBits2::eTransferWrite,
                  vk::AccessFlagBits2::eTransferRead);
    const vk::ImageSubresourceLayers layers{
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .layerCount = 1,
    };
    const vk::ImageBlit blit{
        .srcSubresource = layers,
        .srcOffsets = std::array{vk::Offset3D{0, 0, 0},
                                 vk::Offset3D{static_cast<s32>(image_size.width),
                                              static_cast<s32>(image_size.height), 1}},
        .dstSubresource = layers,
        .dstOffsets = std::array{vk::Offset3D{0, 0, 0},
                                 vk::Offset3D{static_cast<s32>(size.width),
                                              static_cast<s32>(size.height), 1}},
    };
    cmdbuf.blitImage(scene->image, vk::ImageLayout::eTransferSrcOptimal, target,
                     vk::ImageLayout::eTransferDstOptimal, blit, vk::Filter::eLinear);
    scene_barrier(vk::ImageLayout::eTransferSrcOptimal, vk::ImageLayout::eGeneral,
                  vk::AccessFlagBits2::eNone, vk::AccessFlagBits2::eShaderRead);
}

void Upscaler::KeepBase(vk::CommandBuffer cmdbuf, vk::Image target, vk::Format format,
                        vk::Extent2D size) {
    if (!base || base_size != size || base_format != format) {
        if (base) {
            retired.emplace_back(flips, std::move(base));
        }
        base = std::make_unique<Target>();
        base->image = Render::UniqueImage(device, instance.GetAllocator());
        base->image.Create(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D,
            .format = format,
            .extent{size.width, size.height, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .usage = vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eSampled,
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        SetObjectName(device, static_cast<vk::Image>(base->image), "DLSS layer base");
        base->view = Check<"create dlss base view">(device.createImageViewUnique({
            .image = base->image,
            .viewType = vk::ImageViewType::e2D,
            .format = format,
            .subresourceRange = ColorRange,
        }));
        base_size = size;
        base_format = format;
    }
    const auto base_barrier = [&](vk::ImageLayout from, vk::ImageLayout to,
                                  vk::AccessFlags2 src, vk::AccessFlags2 dst) {
        const vk::ImageMemoryBarrier2 barrier{
            .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .srcAccessMask = src,
            .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .dstAccessMask = dst,
            .oldLayout = from,
            .newLayout = to,
            .image = base->image,
            .subresourceRange = ColorRange,
        };
        cmdbuf.pipelineBarrier2(vk::DependencyInfo{
            .imageMemoryBarrierCount = 1,
            .pImageMemoryBarriers = &barrier,
        });
    };
    base_barrier(vk::ImageLayout::eUndefined, vk::ImageLayout::eTransferDstOptimal,
                 vk::AccessFlagBits2::eShaderRead, vk::AccessFlagBits2::eTransferWrite);
    const vk::ImageSubresourceLayers layers{
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .layerCount = 1,
    };
    const vk::ImageCopy copy{
        .srcSubresource = layers,
        .dstSubresource = layers,
        .extent{size.width, size.height, 1},
    };
    cmdbuf.copyImage(target, vk::ImageLayout::eTransferSrcOptimal, base->image,
                     vk::ImageLayout::eTransferDstOptimal, copy);
    base_barrier(vk::ImageLayout::eTransferDstOptimal, vk::ImageLayout::eShaderReadOnlyOptimal,
                 vk::AccessFlagBits2::eTransferWrite, vk::AccessFlagBits2::eShaderRead);
    base_valid = true;
}

vk::ImageView Upscaler::HudColorView(vk::Format format) {
    if (!hud_color) {
        return {};
    }
    if (format == hud_color_format) {
        return *hud_color->view;
    }
    for (const auto& [f, view] : hud_color->other_views) {
        if (f == format) {
            return *view;
        }
    }
    if (vk::isCompressed(format) || vk::blockSize(format) != vk::blockSize(hud_color_format) ||
        vk::componentCount(format) == 0) {
        return {};
    }
    auto view = device.createImageViewUnique({
        .image = hud_color->image,
        .viewType = vk::ImageViewType::e2D,
        .format = format,
        .subresourceRange{.aspectMask = vk::ImageAspectFlagBits::eColor,
                          .levelCount = 1,
                          .layerCount = 1},
    });
    if (view.result != vk::Result::eSuccess) {
        return {};
    }
    LOG_INFO(Render_Vulkan, "DLSS upscale: HUD draws in {} drawn at full size too (layer {})",
             vk::to_string(format), vk::to_string(hud_color_format));
    const vk::ImageView result = *view.value;
    hud_color->other_views.emplace_back(format, std::move(view.value));
    return result;
}

Upscaler::HudTargets Upscaler::PrepareHud(vk::CommandBuffer cmdbuf, vk::Format color_format,
                                          vk::Format depth_format) {
    const vk::Extent2D size = image_size;
    const bool has_stencil = depth_format == vk::Format::eD32SfloatS8Uint ||
                             depth_format == vk::Format::eD24UnormS8Uint ||
                             depth_format == vk::Format::eD16UnormS8Uint;
    const vk::ImageAspectFlags depth_aspect =
        has_stencil ? vk::ImageAspectFlagBits::eDepth | vk::ImageAspectFlagBits::eStencil
                    : vk::ImageAspectFlags{vk::ImageAspectFlagBits::eDepth};
    if (!hud_color || hud_size != size || hud_color_format != color_format ||
        hud_depth_format != depth_format) {
        if (hud_color) {
            retired.emplace_back(flips, std::move(hud_color));
        }
        if (hud_depth) {
            retired.emplace_back(flips, std::move(hud_depth));
        }
        const auto make = [&](vk::Format format, vk::ImageUsageFlags usage,
                               vk::ImageAspectFlags aspect, const char* name) {
            auto t = std::make_unique<Target>();
            t->image = Render::UniqueImage(device, instance.GetAllocator());
            t->image.Create(vk::ImageCreateInfo{
                // The colour image is also drawn through views of other formats (HudColorView).
                .flags = aspect == vk::ImageAspectFlagBits::eColor
                             ? vk::ImageCreateFlagBits::eMutableFormat
                             : vk::ImageCreateFlags{},
                .imageType = vk::ImageType::e2D,
                .format = format,
                .extent{size.width, size.height, 1},
                .mipLevels = 1,
                .arrayLayers = 1,
                .samples = vk::SampleCountFlagBits::e1,
                .usage = usage,
                .initialLayout = vk::ImageLayout::eUndefined,
            });
            SetObjectName(device, static_cast<vk::Image>(t->image), "{}", name);
            t->view = Check<"create dlss hud view">(device.createImageViewUnique({
                .image = t->image,
                .viewType = vk::ImageViewType::e2D,
                .format = format,
                .subresourceRange{.aspectMask = aspect, .levelCount = 1, .layerCount = 1},
            }));
            return t;
        };
        hud_color = make(color_format,
                         vk::ImageUsageFlagBits::eColorAttachment |
                             vk::ImageUsageFlagBits::eSampled |
                             vk::ImageUsageFlagBits::eTransferDst,
                         vk::ImageAspectFlagBits::eColor, "DLSS full size HUD");
        hud_depth = make(depth_format,
                         vk::ImageUsageFlagBits::eDepthStencilAttachment |
                             vk::ImageUsageFlagBits::eTransferDst,
                         depth_aspect, "DLSS full size HUD depth");
        hud_size = size;
        hud_color_format = color_format;
        hud_depth_format = depth_format;
        LOG_INFO(Render_Vulkan, "DLSS upscale: HUD drawn at {}x{}", size.width, size.height);
    }
    const vk::ImageSubresourceRange depth_range{.aspectMask = depth_aspect,
                                                .levelCount = 1,
                                                .layerCount = 1};
    const auto barrier = [&](vk::Image image, const vk::ImageSubresourceRange& range,
                             vk::ImageLayout from, vk::ImageLayout to,
                             vk::PipelineStageFlags2 src_stage, vk::AccessFlags2 src,
                             vk::PipelineStageFlags2 dst_stage, vk::AccessFlags2 dst) {
        const vk::ImageMemoryBarrier2 b{
            .srcStageMask = src_stage,
            .srcAccessMask = src,
            .dstStageMask = dst_stage,
            .dstAccessMask = dst,
            .oldLayout = from,
            .newLayout = to,
            .image = image,
            .subresourceRange = range,
        };
        cmdbuf.pipelineBarrier2(vk::DependencyInfo{
            .imageMemoryBarrierCount = 1,
            .pImageMemoryBarriers = &b,
        });
    };
    // Whatever read or wrote them last frame is done before the clear (fully overwritten).
    barrier(hud_color->image, ColorRange, vk::ImageLayout::eUndefined,
            vk::ImageLayout::eTransferDstOptimal, vk::PipelineStageFlagBits2::eAllCommands,
            vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eColorAttachmentWrite,
            vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferWrite);
    barrier(hud_depth->image, depth_range, vk::ImageLayout::eUndefined,
            vk::ImageLayout::eTransferDstOptimal, vk::PipelineStageFlagBits2::eAllCommands,
            vk::AccessFlagBits2::eDepthStencilAttachmentWrite,
            vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferWrite);
    cmdbuf.clearColorImage(hud_color->image, vk::ImageLayout::eTransferDstOptimal,
                           vk::ClearColorValue{std::array{0.0f, 0.0f, 0.0f, 0.0f}}, ColorRange);
    cmdbuf.clearDepthStencilImage(hud_depth->image, vk::ImageLayout::eTransferDstOptimal,
                                  vk::ClearDepthStencilValue{0.0f, 0}, depth_range);
    barrier(hud_color->image, ColorRange, vk::ImageLayout::eTransferDstOptimal,
            vk::ImageLayout::eColorAttachmentOptimal, vk::PipelineStageFlagBits2::eTransfer,
            vk::AccessFlagBits2::eTransferWrite, vk::PipelineStageFlagBits2::eColorAttachmentOutput,
            vk::AccessFlagBits2::eColorAttachmentWrite | vk::AccessFlagBits2::eColorAttachmentRead);
    const vk::ImageLayout depth_layout = has_stencil
                                             ? vk::ImageLayout::eDepthStencilAttachmentOptimal
                                             : vk::ImageLayout::eDepthAttachmentOptimal;
    barrier(hud_depth->image, depth_range, vk::ImageLayout::eTransferDstOptimal, depth_layout,
            vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferWrite,
            vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                vk::PipelineStageFlagBits2::eLateFragmentTests,
            vk::AccessFlagBits2::eDepthStencilAttachmentWrite |
                vk::AccessFlagBits2::eDepthStencilAttachmentRead);
    hud_drawn = false;
    return HudTargets{hud_color->view.get(), hud_depth->view.get(), size, has_stencil};
}

CompositeJob Upscaler::TakeJob(vk::ImageView hud_view) {
    ready = false;
    const bool with_base = std::exchange(base_valid, false);
    const bool with_hud = hud_drawn.exchange(false) && hud_color && hud_size == image_size;
    return CompositeJob{
        .pipeline = pipeline.get(),
        .layout = pipeline_layout.get(),
        .hud_view = hud_view,
        .scene_view = scene->view.get(),
        .base_view = with_base ? base->view.get() : vk::ImageView{},
        .out_image = out->image,
        .out_view = out->view.get(),
        .size = image_size,
        .sharpness = std::clamp(g_sharpness.load(std::memory_order_relaxed), 0.0f, 1.0f),
        .hud_full_image = with_hud ? static_cast<vk::Image>(hud_color->image) : vk::Image{},
        .hud_full_view = with_hud ? hud_color->view.get() : vk::ImageView{},
    };
}

void RecordComposite(vk::CommandBuffer cmdbuf, const CompositeJob& job) {
    const vk::ImageMemoryBarrier2 to_write{
        .srcStageMask = vk::PipelineStageFlagBits2::eFragmentShader,
        .srcAccessMask = vk::AccessFlagBits2::eShaderRead,
        .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .dstAccessMask = vk::AccessFlagBits2::eShaderWrite,
        .oldLayout = vk::ImageLayout::eUndefined, // Fully overwritten.
        .newLayout = vk::ImageLayout::eGeneral,
        .image = job.out_image,
        .subresourceRange = ColorRange,
    };
    cmdbuf.pipelineBarrier2(vk::DependencyInfo{
        .imageMemoryBarrierCount = 1,
        .pImageMemoryBarriers = &to_write,
    });
    const vk::DescriptorImageInfo hud_info{.imageView = job.hud_view,
                                           .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo scene_info{.imageView = job.scene_view,
                                             .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo out_info{.imageView = job.out_view,
                                           .imageLayout = vk::ImageLayout::eGeneral};
    // Without a base the shader doesn't read it: any image in the right layout fills the slot.
    const vk::DescriptorImageInfo base_info{
        .imageView = job.base_view ? job.base_view : job.hud_view,
        .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo hud_full_info{
        .imageView = job.hud_full_view ? job.hud_full_view : job.hud_view,
        .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal};
    if (job.hud_full_image) {
        const vk::ImageMemoryBarrier2 hud_to_read{
            .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
            .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
            .oldLayout = vk::ImageLayout::eColorAttachmentOptimal,
            .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            .image = job.hud_full_image,
            .subresourceRange = ColorRange,
        };
        cmdbuf.pipelineBarrier2(vk::DependencyInfo{
            .imageMemoryBarrierCount = 1,
            .pImageMemoryBarriers = &hud_to_read,
        });
    }
    const std::array<vk::WriteDescriptorSet, 5> writes{{
        {.dstBinding = 0,
         .descriptorCount = 1,
         .descriptorType = vk::DescriptorType::eSampledImage,
         .pImageInfo = &hud_info},
        {.dstBinding = 1,
         .descriptorCount = 1,
         .descriptorType = vk::DescriptorType::eSampledImage,
         .pImageInfo = &scene_info},
        {.dstBinding = 2,
         .descriptorCount = 1,
         .descriptorType = vk::DescriptorType::eStorageImage,
         .pImageInfo = &out_info},
        {.dstBinding = 4,
         .descriptorCount = 1,
         .descriptorType = vk::DescriptorType::eSampledImage,
         .pImageInfo = &base_info},
        {.dstBinding = 5,
         .descriptorCount = 1,
         .descriptorType = vk::DescriptorType::eSampledImage,
         .pImageInfo = &hud_full_info},
    }};
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, job.pipeline);
    cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, job.layout, 0, writes);
    const struct {
        u32 with_base;
        float sharpness;
        u32 with_hud_full;
    } push{job.base_view ? 1u : 0u, job.sharpness, job.hud_full_view ? 1u : 0u};
    cmdbuf.pushConstants(job.layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(push), &push);
    cmdbuf.dispatch((job.size.width + 7) / 8, (job.size.height + 7) / 8, 1);
    const vk::ImageMemoryBarrier2 to_read{
        .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eFragmentShader,
        .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
        .oldLayout = vk::ImageLayout::eGeneral,
        .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
        .image = job.out_image,
        .subresourceRange = ColorRange,
    };
    cmdbuf.pipelineBarrier2(vk::DependencyInfo{
        .imageMemoryBarrierCount = 1,
        .pImageMemoryBarriers = &to_read,
    });
}

Upscaler* GetUpscaler(const Instance& instance) {
    if (!UpscaleWanted()) {
        return nullptr;
    }
    // Never destroyed: a static destructor would run after the device is gone.
    static Upscaler* const upscaler = new Upscaler(instance);
    return upscaler;
}

} // namespace Render::Vk::Dlss
