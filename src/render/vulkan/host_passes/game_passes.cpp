// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

// The game's passes made natively (pass_replace.h), each reading and writing the images the
// game's own draw would.

#include <bit>
#include <cmath>
#include <memory>
#include <cstring>
#include <utility>
#include <initializer_list>
#include <span>
#include <vector>
#include <string_view>
#include <unordered_map>

#include "common/assert.h"
#include "common/logging/log.h"
#include "render/amdgpu/liverpool.h"
#include "render/host_shaders/fs_tri_vert.h"
#include "render/host_shaders/bloom_blur7_frag.h"
#include "render/host_shaders/depth_haze_frag.h"
#include "render/host_shaders/motion_composite_frag.h"
#include "render/host_shaders/motion_gather_frag.h"
#include "render/host_shaders/motion_prep_frag.h"
#include "render/host_shaders/motion_tile_max_frag.h"
#include "render/host_shaders/bloom_add_frag.h"
#include "render/host_shaders/copy_scaled_frag.h"
#include "render/host_shaders/bloom_bright_frag.h"
#include "render/host_shaders/bloom_combine_frag.h"
#include "render/host_shaders/depth_copy_frag.h"
#include "render/host_shaders/linear_depth_frag.h"
#include "render/host_shaders/ao_blur_frag.h"
#include "render/host_shaders/ambient_occlusion_frag.h"
#include "render/host_shaders/ssr_half_frag.h"
#include "render/host_shaders/ssr_quarter_frag.h"
#include "render/host_shaders/ssr_fill_frag.h"
#include "render/host_shaders/ssr_blur_frag.h"
#include "render/host_shaders/ssr_trace_frag.h"
#include "render/host_shaders/sun_shafts_frag.h"
#include "render/host_shaders/quarter_fog_frag.h"
#include "render/host_shaders/power_lights_comp.h"
#include "render/host_shaders/power_lights_frag.h"
#include "render/host_shaders/opaque_depth_frag.h"
#include "render/host_shaders/ssr_mirror_frag.h"
#include "render/host_shaders/rain_frag.h"
#include "render/host_shaders/sparks_comp.h"
#include "render/host_shaders/sparks_frag.h"
#include "render/host_shaders/sparks_vert.h"
#include "render/host_shaders/volumetric_frag.h"
#include "render/host_shaders/scene_fog_frag.h"
#include "render/host_shaders/aa_blend_frag.h"
#include "render/host_shaders/aa_edges_frag.h"
#include "render/host_shaders/aa_weights_frag.h"
#include "render/host_shaders/final_copy_frag.h"
#include "render/host_shaders/camera_motion_frag.h"
#include "render/host_shaders/half_far_frag.h"
#include "render/host_shaders/fill_frag.h"
#include "render/host_shaders/mesh_u16x4_vert.h"
#include "render/host_shaders/scene_copy_frag.h"
#include "render/host_shaders/tonemap_frag.h"
#include "render/vulkan/liverpool_to_vk.h"
#include "render/vulkan/vk_graphics_pipeline.h"
#include "render/vulkan/vk_rasterizer.h"
#include "render/host_shaders/post_blur7_frag.h"
#include "render/texture_cache/image_view.h"
#include "render/texture_cache/texture_cache.h"
#include "render/vulkan/host_passes/game_textures.h"
#include "render/vulkan/host_passes/pass_replace.h"
#include "render/vulkan/vk_dlss.h"
#include "render/vulkan/vk_instance.h"
#include "render/vulkan/vk_platform.h"
#include "render/vulkan/vk_runtime.h"
#include "render/vulkan/vk_scheduler.h"
#include "render/vulkan/vk_shader_util.h"
#include "shader_translator/info.h"

namespace Render::Vk::PassReplace {

namespace {

/// An image a full-screen pass samples, as the game's draw binds it. A null image: one of the
/// pass's own, already in eShaderReadOnlyOptimal.
struct Input {
    Render::Image* image;
    vk::ImageView view;

    bool IsDepth() const {
        return image && static_cast<bool>(image->info.props.is_depth);
    }
    vk::ImageLayout Layout() const {
        return IsDepth() ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                         : vk::ImageLayout::eShaderReadOnlyOptimal;
    }
};

/// How a full-screen pass writes its target.
enum class Blend {
    Off,
    /// colour SrcAlpha * src + (1 - SrcAlpha) * dst, alpha 0 (as the game's composites).
    AlphaOverZeroAlpha,
    /// colour src + dst, alpha 0 (as the game's bloom add).
    AddZeroAlpha,
    /// colour src + dst * SrcAlpha, alpha 0 (as the game's bloom combine).
    AddScaledDstZeroAlpha,
};

/// A full-screen pass: fs_tri.vert, one fragment shader reading combined image samplers at
/// bindings 0.. (push descriptors) with push constants, writing one colour target.
struct FullscreenPass {
    vk::UniqueDescriptorSetLayout set_layout;
    vk::UniquePipelineLayout layout;
    std::vector<vk::UniqueSampler> samplers;
    Blend blend_mode = Blend::Off;
    /// By the targets' formats: target 0's in the upper half, target 1's (or undefined) below.
    std::unordered_map<u64, vk::UniquePipeline> pipelines;

    /// One sampler (filter) per input, clamped to the edge.
    void Create(vk::Device device, u32 push_size, std::initializer_list<vk::Filter> filters,
                Blend blend = Blend::Off) {
        std::vector<Sampling> sampling;
        for (const vk::Filter filter : filters) {
            sampling.push_back({filter, vk::SamplerAddressMode::eClampToEdge});
        }
        Create(device, push_size, sampling, blend);
    }

    struct Sampling {
        vk::Filter filter;
        vk::SamplerAddressMode address;
        /// With eClampToBorder: transparent black outside.
        /// A comparison sampler (sampler2DShadow) when not eNever.
        vk::CompareOp compare = vk::CompareOp::eNever;
    };

    /// Writes a depth target (gl_FragDepth, test always) instead of a colour one.
    bool depth_target = false;

    void Create(vk::Device device, u32 push_size, std::span<const Sampling> sampling,
                Blend blend = Blend::Off) {
        blend_mode = blend;
        std::vector<vk::DescriptorSetLayoutBinding> bindings;
        for (const auto [filter, address, compare] : sampling) {
            bindings.push_back({
                .binding = static_cast<u32>(bindings.size()),
                .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                .descriptorCount = 1,
                .stageFlags = vk::ShaderStageFlagBits::eFragment,
            });
            samplers.push_back(Check<"create host pass sampler">(device.createSamplerUnique({
                .magFilter = filter,
                .minFilter = filter,
                .mipmapMode = vk::SamplerMipmapMode::eNearest,
                .addressModeU = address,
                .addressModeV = address,
                .addressModeW = address,
                .compareEnable = compare != vk::CompareOp::eNever,
                .compareOp = compare,
                .maxLod = 0.0f,
                .borderColor = vk::BorderColor::eFloatTransparentBlack,
            })));
        }
        set_layout = Check<"create host pass set layout">(device.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = static_cast<u32>(bindings.size()),
            .pBindings = bindings.data(),
        }));
        const vk::PushConstantRange push{
            .stageFlags = vk::ShaderStageFlagBits::eFragment,
            .offset = 0,
            .size = push_size,
        };
        layout = Check<"create host pass layout">(device.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &*set_layout,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &push,
        }));
    }

    /// The game's stencil test and writes, for a pass drawn with its depth-stencil target bound
    /// (the depth neither tested nor written).
    struct Stencil {
        vk::Format format;
        vk::StencilOpState face;
    };

    /// `format1`: a second colour target's format, for passes that write two. `stencil`: the
    /// stencil state, for passes that test or mark it as the game's draw does.
    vk::Pipeline Get(vk::Device device, vk::Format format, std::span<const u32> fragment_spv,
                     const char* name, const vk::SpecializationInfo* specialization = nullptr,
                     vk::Format format1 = vk::Format::eUndefined,
                     const Stencil* stencil = nullptr, u32 write_mask = 0xf) {
        u64 key = u64{static_cast<u32>(format)} << 32 | static_cast<u32>(format1);
        if (write_mask != 0xf) {
            // Masked fills have a single colour attachment. Reserve a non-format key for them.
            ASSERT(format1 == vk::Format::eUndefined && !stencil);
            key |= 0x80000000u | write_mask;
        }
        if (stencil) {
            // Mixed in FNV-1a style: few enough states that a clash isn't a concern.
            const auto mix = [&key](u32 v) { key = (key ^ v) * 0x100000001b3ULL; };
            mix(static_cast<u32>(stencil->format));
            mix(static_cast<u32>(stencil->face.failOp));
            mix(static_cast<u32>(stencil->face.passOp));
            mix(static_cast<u32>(stencil->face.depthFailOp));
            mix(static_cast<u32>(stencil->face.compareOp));
            mix(stencil->face.compareMask);
            mix(stencil->face.writeMask);
            mix(stencil->face.reference);
        }
        if (const auto it = pipelines.find(key); it != pipelines.end()) {
            return *it->second;
        }
        const bool two_targets = format1 != vk::Format::eUndefined;
        const std::array formats{format, format1};
        const vk::ShaderModule vs = CompileSPV(FS_TRI_VERT, device);
        const vk::ShaderModule fs = CompileSPV(fragment_spv, device);
        ASSERT(vs && fs);
        SetObjectName(device, fs, name);
        const std::array stages{
            vk::PipelineShaderStageCreateInfo{
                .stage = vk::ShaderStageFlagBits::eVertex, .module = vs, .pName = "main"},
            vk::PipelineShaderStageCreateInfo{.stage = vk::ShaderStageFlagBits::eFragment,
                                              .module = fs,
                                              .pName = "main",
                                              .pSpecializationInfo = specialization},
        };
        const vk::PipelineRenderingCreateInfo rendering{
            .colorAttachmentCount = depth_target ? 0u : (two_targets ? 2u : 1u),
            .pColorAttachmentFormats = depth_target ? nullptr : formats.data(),
            .depthAttachmentFormat = depth_target ? format
                                     : stencil   ? stencil->format
                                                 : vk::Format::eUndefined,
            .stencilAttachmentFormat = stencil ? stencil->format : vk::Format::eUndefined,
        };
        const vk::PipelineDepthStencilStateCreateInfo depth_state{
            .depthTestEnable = depth_target,
            .depthWriteEnable = depth_target,
            .depthCompareOp = vk::CompareOp::eAlways,
            .stencilTestEnable = stencil != nullptr,
            .front = stencil ? stencil->face : vk::StencilOpState{},
            .back = stencil ? stencil->face : vk::StencilOpState{},
        };
        const vk::PipelineVertexInputStateCreateInfo vertex_input{};
        const vk::PipelineInputAssemblyStateCreateInfo input_assembly{
            .topology = vk::PrimitiveTopology::eTriangleList,
        };
        const vk::PipelineViewportStateCreateInfo viewport{.viewportCount = 1, .scissorCount = 1};
        const vk::PipelineRasterizationStateCreateInfo raster{
            .polygonMode = vk::PolygonMode::eFill,
            .cullMode = vk::CullModeFlagBits::eNone,
            .lineWidth = 1.0f,
        };
        const vk::PipelineMultisampleStateCreateInfo multisample{
            .rasterizationSamples = vk::SampleCountFlagBits::e1,
        };
        const bool blended = blend_mode != Blend::Off;
        const auto [src_factor, dst_factor] = [&] {
            switch (blend_mode) {
            case Blend::AddZeroAlpha:
                return std::pair{vk::BlendFactor::eOne, vk::BlendFactor::eOne};
            case Blend::AddScaledDstZeroAlpha:
                return std::pair{vk::BlendFactor::eOne, vk::BlendFactor::eSrcAlpha};
            default:
                return std::pair{vk::BlendFactor::eSrcAlpha, vk::BlendFactor::eOneMinusSrcAlpha};
            }
        }();
        const vk::PipelineColorBlendAttachmentState attachment{
            .blendEnable = blended,
            .srcColorBlendFactor = src_factor,
            .dstColorBlendFactor = dst_factor,
            .colorBlendOp = vk::BlendOp::eAdd,
            .srcAlphaBlendFactor = vk::BlendFactor::eZero,
            .dstAlphaBlendFactor = vk::BlendFactor::eZero,
            .alphaBlendOp = vk::BlendOp::eAdd,
            .colorWriteMask = vk::ColorComponentFlags{write_mask},
        };
        const std::array attachments{attachment, attachment};
        const vk::PipelineColorBlendStateCreateInfo blend{
            .attachmentCount = depth_target ? 0u : (two_targets ? 2u : 1u),
            .pAttachments = attachments.data(),
        };
        const std::array dynamic_states{vk::DynamicState::eViewport, vk::DynamicState::eScissor};
        const vk::PipelineDynamicStateCreateInfo dynamic{
            .dynamicStateCount = static_cast<u32>(dynamic_states.size()),
            .pDynamicStates = dynamic_states.data(),
        };
        auto pipeline = Check<"create host pass pipeline">(device.createGraphicsPipelineUnique(
            {}, vk::GraphicsPipelineCreateInfo{
                    .pNext = &rendering,
                    .stageCount = static_cast<u32>(stages.size()),
                    .pStages = stages.data(),
                    .pVertexInputState = &vertex_input,
                    .pInputAssemblyState = &input_assembly,
                    .pViewportState = &viewport,
                    .pRasterizationState = &raster,
                    .pMultisampleState = &multisample,
                    .pDepthStencilState = &depth_state,
                    .pColorBlendState = &blend,
                    .pDynamicState = &dynamic,
                    .layout = *layout,
                }));
        device.destroyShaderModule(vs);
        device.destroyShaderModule(fs);
        LOG_INFO(Render_Vulkan, "Host pass pipeline {} for {}{}", name, vk::to_string(format),
                 two_targets ? fmt::format(" and {}", vk::to_string(format1)) : std::string{});
        return *pipelines.emplace(key, std::move(pipeline)).first->second;
    }

    /// Draws it: `inputs` sampled at bindings 0.., into `dst`'s view as the game's target (and
    /// `dst1`'s as its target 1, for a pipeline made for two). All are put in their layouts
    /// here; the targets are marked written by the GPU.
    void Draw(Host& host, std::span<const Input> inputs, Render::Image& dst,
              const Render::ImageViewInfo& dst_view_info, vk::Pipeline pipeline,
              const void* push, u32 push_size, Render::Image* dst1 = nullptr,
              const Render::ImageViewInfo* dst1_view_info = nullptr,
              Render::Image* stencil = nullptr,
              const Render::ImageViewInfo* stencil_view_info = nullptr,
              const Rasterizer::HostDrawArea* area = nullptr) {
        ASSERT(!dst1 || (dst1_view_info && !depth_target));
        ASSERT(!stencil || (stencil_view_info && !depth_target));
        ASSERT(inputs.size() == samplers.size());
        host.scheduler.EndRendering();
        for (const Input& input : inputs) {
            if (!input.image) {
                continue;
            }
            host.runtime.Transit(input.image, input.Layout(),
                                 vk::PipelineStageFlagBits2::eFragmentShader,
                                 vk::AccessFlagBits2::eShaderRead);
        }
        const vk::ImageLayout dst_layout = depth_target
                                               ? vk::ImageLayout::eDepthStencilAttachmentOptimal
                                               : vk::ImageLayout::eColorAttachmentOptimal;
        if (depth_target) {
            host.runtime.Transit(&dst, dst_layout,
                                 vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                                     vk::PipelineStageFlagBits2::eLateFragmentTests,
                                 vk::AccessFlagBits2::eDepthStencilAttachmentWrite |
                                     vk::AccessFlagBits2::eDepthStencilAttachmentRead);
        } else {
            if (stencil) {
                host.runtime.Transit(stencil, vk::ImageLayout::eDepthStencilAttachmentOptimal,
                                     vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                                         vk::PipelineStageFlagBits2::eLateFragmentTests,
                                     vk::AccessFlagBits2::eDepthStencilAttachmentWrite |
                                         vk::AccessFlagBits2::eDepthStencilAttachmentRead);
            }
            for (Render::Image* target : {&dst, dst1}) {
                if (target) {
                    host.runtime.Transit(target, dst_layout,
                                         vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                         vk::AccessFlagBits2::eColorAttachmentWrite |
                                             vk::AccessFlagBits2::eColorAttachmentRead);
                }
            }
        }
        host.runtime.FlushBarriers();
        const vk::ImageView dst_view = *dst.FindView(dst_view_info).image_view;
        const u32 width = dst.info.size.width;
        const u32 height = dst.info.size.height;

        std::array<vk::RenderingAttachmentInfo, 2> attachments{};
        attachments[0] = {
            .imageView = dst_view,
            .imageLayout = dst_layout,
            .loadOp = vk::AttachmentLoadOp::eLoad,
            .storeOp = vk::AttachmentStoreOp::eStore,
        };
        if (dst1) {
            attachments[1] = attachments[0];
            attachments[1].imageView = *dst1->FindView(*dst1_view_info).image_view;
        }
        const vk::RenderingAttachmentInfo& attachment = attachments[0];
        vk::RenderingAttachmentInfo stencil_attachment{};
        if (stencil) {
            stencil_attachment = {
                .imageView = *stencil->FindView(*stencil_view_info).image_view,
                .imageLayout = vk::ImageLayout::eDepthStencilAttachmentOptimal,
                .loadOp = vk::AttachmentLoadOp::eLoad,
                .storeOp = vk::AttachmentStoreOp::eStore,
            };
        }
        std::array<vk::DescriptorImageInfo, 8> image_infos{};
        std::array<vk::WriteDescriptorSet, 8> writes{};
        ASSERT(inputs.size() <= image_infos.size());
        for (u32 i = 0; i < inputs.size(); ++i) {
            image_infos[i] = {
                .sampler = *samplers[i],
                .imageView = inputs[i].view,
                .imageLayout = inputs[i].Layout(),
            };
            writes[i] = {
                .dstBinding = i,
                .descriptorCount = 1,
                .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                .pImageInfo = &image_infos[i],
            };
        }
        const auto cmdbuf = host.scheduler.CommandBuffer();
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, pipeline);
        const vk::Viewport full_viewport{.width = static_cast<float>(width),
                                         .height = static_cast<float>(height), .maxDepth = 1.0f};
        cmdbuf.setViewport(0, area ? area->viewport : full_viewport);
        cmdbuf.setScissor(0, area ? area->scissor : vk::Rect2D{.extent = {width, height}});
        if (!inputs.empty()) {
            cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, *layout, 0,
                                        std::span{writes.data(), inputs.size()});
        }
        cmdbuf.pushConstants(*layout, vk::ShaderStageFlagBits::eFragment, 0, push_size, push);
        cmdbuf.beginRendering(vk::RenderingInfo{
            .renderArea = {.extent = {width, height}},
            .layerCount = 1,
            .colorAttachmentCount = depth_target ? 0u : (dst1 ? 2u : 1u),
            .pColorAttachments = depth_target ? nullptr : attachments.data(),
            .pDepthAttachment = depth_target ? &attachment
                                : stencil    ? &stencil_attachment
                                             : nullptr,
            .pStencilAttachment = stencil ? &stencil_attachment : nullptr,
        });
        cmdbuf.draw(3, 1, 0, 0);
        cmdbuf.endRendering();
        // The game's draws bind their own state: nothing may be taken as still bound.
        host.scheduler.GetDynamicState().Invalidate();
        for (Render::Image* target : {&dst, dst1, stencil}) {
            if (target) {
                target->flags |= Render::ImageFlagBits::GpuModified;
                target->flags &= ~Render::ImageFlagBits::Dirty;
            }
        }
    }
};

/// Texture `index` of the game's pixel shader as its draw would bind it: the image and the view
/// with the T#'s swizzle. Null: not found.
Render::Image* SampledImage(Host& host, u32 index, vk::ImageView& view) {
    const auto& ps = host.ps;
    if (index >= ps.images.size()) {
        return nullptr;
    }
    const auto& image_desc = ps.images[index];
    const auto tsharp = image_desc.GetSharp(ps);
    if (tsharp.Address() == 0 || image_desc.is_written) {
        return nullptr;
    }
    Render::TextureCache::ImageDesc desc{tsharp, image_desc};
    const Render::ImageId id = host.texture_cache.FindImage(desc);
    if (!id) {
        return nullptr;
    }
    view = *host.texture_cache.FindTexture(id, desc).image_view;
    return &host.texture_cache.GetImage(id);
}

/// Floats of constant buffer `index` of a game shader, from dword `dword` on.
bool ReadConstants(const Shader::Info& stage, u32 index, u32 dword, std::span<float> out) {
    if (index >= stage.buffers.size()) {
        return false;
    }
    const auto vsharp = stage.buffers[index].GetSharp(stage);
    const u64 bytes = u64{dword + static_cast<u32>(out.size())} * 4;
    if (vsharp.base_address == 0 || bytes > vsharp.GetSize()) {
        return false;
    }
    std::memcpy(out.data(), reinterpret_cast<const void*>(vsharp.base_address + dword * 4),
                out.size() * 4);
    return true;
}

bool ReadConstant(const Host& host, u32 index, u32 dword, float& out) {
    return ReadConstants(host.ps, index, dword, std::span{&out, 1});
}

/// Whether the game's vertex shader draws the full-screen triangle the post passes draw with,
/// from a 9-vec4 table in one of its buffers: positions (3,-1) (-1,3) (-1,-1), texcoords
/// (2,1) (0,-1) (0,1). With it a pixel's texcoord is its position over the target's size, as
/// the native passes take it.
bool IsFullscreenTriangle(const Host& host) {
    static constexpr std::array<float, 32> Expected{
        3, -1, 0, 1, -1, 3, 0, 1, -1, -1, 0, 1, -1, -1, 0, 1,
        2, 1,  0, 0, 0,  -1, 0, 0, 0, 1, 0, 0, 0,  1,  0, 0};
    for (u32 index = 0; index < host.vs.buffers.size(); ++index) {
        std::array<float, 32> table{};
        if (!ReadConstants(host.vs, index, 0, table)) {
            continue;
        }
        bool same = true;
        for (u32 v = 0; v < 3 && same; ++v) {
            for (u32 c = 0; c < 2; ++c) {
                same &= table[v * 4 + c] == Expected[v * 4 + c] &&
                        table[16 + v * 4 + c] == Expected[16 + v * 4 + c];
            }
        }
        if (same) {
            return true;
        }
    }
    return false;
}

/// The colour buffer's export swizzle, a byte per component (CompMapping::Map).
u32 PackedExportMap(const Draw& draw) {
    const AmdGpu::CompMapping swizzle = draw.regs.color_buffers[0].Swizzle();
    u32 packed = 0;
    for (u32 i = 0; i < 4; ++i) {
        packed |= swizzle.Map(i) << (i * 8);
    }
    return packed;
}

/// Logs why a pass was left to the game, the first few times.
template <typename... Args>
void LeftToGame(u32& count, std::string_view pass, fmt::format_string<Args...> format,
                Args&&... args) {
    if (++count <= 8) {
        LOG_WARNING(Render_Vulkan, "Host pass {}: left to the game, {}", pass,
                    fmt::format(format, std::forward<Args>(args)...));
    }
}

} // Anonymous namespace

bool RunPostBlur(Host& host, const Draw& draw) {
    struct Push {
        float step[2];
        float inv_size[2];
        u32 export_map[4];
    };
    // Kept for the run and never destroyed: static destructors run after the device is gone.
    static FullscreenPass& pass = *[&] {
        auto* p = new FullscreenPass;
        p->Create(host.instance.GetDevice(), sizeof(Push), {vk::Filter::eNearest});
        return p;
    }();

    vk::ImageView src_view{};
    Render::Image* src = SampledImage(host, 0, src_view);
    Render::Image* dst = host.color_target(host, 0);
    Push push{};
    const u32 width = draw.rt0_width;
    const u32 height = draw.rt0_height;
    const char* why = !src                       ? "input image not found"
                      : !dst                     ? "target image not found"
                      : src == dst               ? "input is the target"
                      : width == 0 || height == 0 ? "no target extent"
                      : dst->info.size.width != width || dst->info.size.height != height
                          ? "target size differs from the draw's"
                      : src->info.size.width != width || src->info.size.height != height
                          ? "input size differs from the target's"
                      : !ReadConstant(host, 0, 6, push.step[0]) ||
                              !ReadConstant(host, 0, 7, push.step[1])
                          ? "constants not read"
                          : nullptr;
    if (why) {
        static u32 missed = 0;
        if (++missed <= 8) {
            LOG_WARNING(Render_Vulkan,
                        "Host pass post_blur: left to the game, {} (draw {}x{}, target {}, input "
                        "{}, {} buffers, {} images)",
                        why, width, height,
                        dst ? fmt::format("{}x{}", dst->info.size.width, dst->info.size.height)
                            : std::string{"-"},
                        src ? fmt::format("{}x{}", src->info.size.width, src->info.size.height)
                            : std::string{"-"},
                        host.ps.buffers.size(), host.ps.images.size());
        }
        return false;
    }
    // One texel along one axis, as the game sets it (across, then down); anything else is not
    // the pass this was made from, and the game's draw runs.
    const auto close_to = [](float a, float b) { return std::abs(a - b) <= b * 1e-3f; };
    const bool across = push.step[1] == 0.0f && close_to(push.step[0], 1.0f / width);
    const bool down = push.step[0] == 0.0f && close_to(push.step[1], 1.0f / height);
    // The game's shader as translated writes B, G, R, A of its sums: what this pass makes with
    // the export swizzle 2 1 0 3. Under another swizzle the game's own code swaps, and this
    // pass would differ, so it is left to the game.
    const auto& cb = draw.regs.color_buffers[0];
    const AmdGpu::CompMapping swizzle = cb.Swizzle();
    for (u32 i = 0; i < 4; ++i) {
        push.export_map[i] = swizzle.Map(i);
    }
    const bool swizzle_ok = push.export_map[0] == 2 && push.export_map[1] == 1 &&
                            push.export_map[2] == 0 && push.export_map[3] == 3;
    if (!(across || down) || !swizzle_ok) {
        static u32 refused = 0;
        if (++refused <= 4) {
            LOG_WARNING(Render_Vulkan,
                        "Host pass post_blur: left to the game (step {} {} at {}x{}, export map "
                        "{} {} {} {})",
                        push.step[0], push.step[1], width, height, push.export_map[0],
                        push.export_map[1], push.export_map[2], push.export_map[3]);
        }
        return false;
    }
    push.inv_size[0] = 1.0f / static_cast<float>(width);
    push.inv_size[1] = 1.0f / static_cast<float>(height);

    const Render::ImageViewInfo dst_view_info{cb};
    const vk::Pipeline pipeline =
        pass.Get(host.instance.GetDevice(), dst_view_info.format, POST_BLUR7_FRAG, "post_blur7.frag");
    static bool logged = false;
    if (!std::exchange(logged, true)) {
        LOG_INFO(Render_Vulkan,
                 "Host pass post_blur: {}x{} {}, step {} {}, export map {} {} {} {}",
                 width, height, vk::to_string(dst_view_info.format),
                 push.step[0], push.step[1], push.export_map[0], push.export_map[1],
                 push.export_map[2], push.export_map[3]);
    }
    pass.Draw(host, std::array{Input{src, src_view}}, *dst, dst_view_info, pipeline, &push,
              sizeof(push));
    return true;
}

bool RunBloomBlur(Host& host, const Draw& draw) {
    struct Push {
        float f[28];
    };
    static_assert(sizeof(Push) <= 128);
    static FullscreenPass& pass = *[&] {
        auto* p = new FullscreenPass;
        p->Create(host.instance.GetDevice(), sizeof(Push), {vk::Filter::eLinear});
        return p;
    }();
    static u32 refused = 0;

    vk::ImageView src_view{};
    Render::Image* src = SampledImage(host, 0, src_view);
    Render::Image* dst = host.color_target(host, 0);
    const u32 width = draw.rt0_width;
    const u32 height = draw.rt0_height;
    if (!src || !dst || src == dst) {
        LeftToGame(refused, "bloom_blur", "{} not found", !src ? "input" : "target");
        return false;
    }
    if (width == 0 || height == 0 || dst->info.size.width != width ||
        dst->info.size.height != height || src->info.size.width != width ||
        src->info.size.height != height) {
        LeftToGame(refused, "bloom_blur", "sizes: draw {}x{}, target {}x{}, input {}x{}", width,
                   height, dst->info.size.width, dst->info.size.height, src->info.size.width,
                   src->info.size.height);
        return false;
    }
    if (!IsFullscreenTriangle(host)) {
        LeftToGame(refused, "bloom_blur", "not the full-screen triangle");
        return false;
    }
    // The vertex shader's taps: offset x, offset y and weight at dwords 4i, 4i+1, 4i+2.
    std::array<float, 28> taps{};
    if (!ReadConstants(host.vs, 1, 0, taps)) {
        LeftToGame(refused, "bloom_blur", "tap constants not read");
        return false;
    }
    Push push{};
    push.f[0] = 1.0f / static_cast<float>(width);
    push.f[1] = 1.0f / static_cast<float>(height);
    const u32 map = PackedExportMap(draw);
    std::memcpy(&push.f[2], &map, 4);
    for (u32 i = 0; i < 7; ++i) {
        push.f[4 + 3 * i] = taps[4 * i];
        push.f[5 + 3 * i] = taps[4 * i + 1];
        push.f[6 + 3 * i] = taps[4 * i + 2];
    }

    const Render::ImageViewInfo dst_view_info{draw.regs.color_buffers[0]};
    const vk::Pipeline pipeline = pass.Get(host.instance.GetDevice(), dst_view_info.format,
                                           BLOOM_BLUR7_FRAG, "bloom_blur7.frag");
    static u32 logged = 0;
    if (logged < 4 && ++logged) {
        LOG_INFO(Render_Vulkan,
                 "Host pass bloom_blur: {}x{} {}, export map {:#010x}, taps ({} {} {}) ({} {} {}) "
                 "... ({} {} {})",
                 width, height, vk::to_string(dst_view_info.format), map, push.f[4], push.f[5],
                 push.f[6], push.f[7], push.f[8], push.f[9], push.f[22], push.f[23], push.f[24]);
    }
    pass.Draw(host, std::array{Input{src, src_view}}, *dst, dst_view_info, pipeline, &push,
              sizeof(push));
    return true;
}

bool RunDepthHaze(Host& host, const Draw& draw) {
    struct Push {
        float f[8];
    };
    static FullscreenPass& pass = *[&] {
        auto* p = new FullscreenPass;
        p->Create(host.instance.GetDevice(), sizeof(Push),
                  {vk::Filter::eNearest, vk::Filter::eLinear}, Blend::AlphaOverZeroAlpha);
        return p;
    }();
    static u32 refused = 0;

    vk::ImageView depth_view{}, blurred_view{};
    Render::Image* depth = SampledImage(host, 0, depth_view);
    Render::Image* blurred = SampledImage(host, 1, blurred_view);
    Render::Image* dst = host.color_target(host, 0);
    const u32 width = draw.rt0_width;
    const u32 height = draw.rt0_height;
    if (!depth || !blurred || !dst || dst == blurred) {
        LeftToGame(refused, "depth_haze", "{} not found",
                   !depth ? "depth" : !blurred ? "blurred frame" : "target");
        return false;
    }
    if (!depth->info.props.is_depth || width == 0 || dst->info.size.width != width ||
        dst->info.size.height != height || depth->info.size.width != width ||
        depth->info.size.height != height) {
        LeftToGame(refused, "depth_haze", "images: draw {}x{}, target {}x{}, depth {}x{}{}", width,
                   height, dst->info.size.width, dst->info.size.height, depth->info.size.width,
                   depth->info.size.height, depth->info.props.is_depth ? "" : " (not depth)");
        return false;
    }
    if (!IsFullscreenTriangle(host)) {
        LeftToGame(refused, "depth_haze", "not the full-screen triangle");
        return false;
    }
    std::array<float, 6> c{};
    if (!ReadConstants(host.ps, 0, 0, c)) {
        LeftToGame(refused, "depth_haze", "constants not read");
        return false;
    }
    Push push{};
    push.f[0] = 1.0f / static_cast<float>(width);
    push.f[1] = 1.0f / static_cast<float>(height);
    const u32 map = PackedExportMap(draw);
    std::memcpy(&push.f[2], &map, 4);
    push.f[3] = c[0];
    push.f[4] = c[1];
    push.f[5] = c[2];
    push.f[6] = c[4];
    push.f[7] = c[5];

    const Render::ImageViewInfo dst_view_info{draw.regs.color_buffers[0]};
    const vk::Pipeline pipeline = pass.Get(host.instance.GetDevice(), dst_view_info.format,
                                           DEPTH_HAZE_FRAG, "depth_haze.frag");
    static u32 logged = 0;
    if (logged < 2 && ++logged) {
        LOG_INFO(Render_Vulkan,
                 "Host pass depth_haze: {}x{} {}, blurred {}x{}, export map {:#010x}, constants "
                 "{} {} {} {} {}",
                 width, height, vk::to_string(dst_view_info.format), blurred->info.size.width,
                 blurred->info.size.height, map, c[0], c[1], c[2], c[4], c[5]);
    }
    pass.Draw(host, std::array{Input{depth, depth_view}, Input{blurred, blurred_view}}, *dst,
              dst_view_info, pipeline, &push, sizeof(push));
    return true;
}

namespace {

/// The pass's target 0, its view as the game's, and its size as the draw's; null target if any
/// differs.
Render::Image* Target(Host& host, const Draw& draw, std::string_view name, u32& refused) {
    Render::Image* dst = host.color_target(host, 0);
    if (!dst || draw.rt0_width == 0 || dst->info.size.width != draw.rt0_width ||
        dst->info.size.height != draw.rt0_height) {
        LeftToGame(refused, name, "target {} (draw {}x{})",
                   dst ? fmt::format("{}x{}", dst->info.size.width, dst->info.size.height)
                       : std::string{"not found"},
                   draw.rt0_width, draw.rt0_height);
        return nullptr;
    }
    if (!IsFullscreenTriangle(host)) {
        LeftToGame(refused, name, "not the full-screen triangle");
        return nullptr;
    }
    return dst;
}

/// The game's sampled images 0..N-1, all found and none the target; logs the first missing.
template <size_t N>
bool Inputs(Host& host, const Render::Image* dst, std::array<Input, N>& inputs,
            std::string_view name, u32& refused) {
    for (u32 i = 0; i < N; ++i) {
        inputs[i].image = SampledImage(host, i, inputs[i].view);
        if (!inputs[i].image || inputs[i].image == dst) {
            LeftToGame(refused, name, "input {} {}", i,
                       inputs[i].image ? "is the target" : "not found");
            return false;
        }
    }
    return true;
}

bool SameSize(const Render::Image& a, const Render::Image& b) {
    return a.info.size.width == b.info.size.width && a.info.size.height == b.info.size.height;
}

void LogOnce(u32& logged, std::string_view name, const Draw& draw, const Render::Image& dst,
             u32 map, std::string_view extra) {
    if (logged < 2 && ++logged) {
        LOG_INFO(Render_Vulkan, "Host pass {}: {}x{} {}, export map {:#010x}{}", name,
                 draw.rt0_width, draw.rt0_height, vk::to_string(dst.info.pixel_format), map,
                 extra);
    }
}

} // Anonymous namespace

bool RunMotionPrep(Host& host, const Draw& draw) {
    struct Push {
        float f[4];
    };
    static FullscreenPass& pass = *[&] {
        auto* p = new FullscreenPass;
        p->Create(host.instance.GetDevice(), sizeof(Push), {vk::Filter::eLinear});
        return p;
    }();
    static u32 refused = 0, logged = 0;
    Render::Image* dst = Target(host, draw, "motion_prep", refused);
    std::array<Input, 1> in{};
    if (!dst || !Inputs(host, dst, in, "motion_prep", refused)) {
        return false;
    }
    float strength = 0;
    if (!ReadConstant(host, 0, 12, strength)) {
        LeftToGame(refused, "motion_prep", "constants not read");
        return false;
    }
    Push push{};
    push.f[0] = 1.0f / draw.rt0_width;
    push.f[1] = 1.0f / draw.rt0_height;
    const u32 map = PackedExportMap(draw);
    std::memcpy(&push.f[2], &map, 4);
    push.f[3] = strength;
    const Render::ImageViewInfo view{draw.regs.color_buffers[0]};
    LogOnce(logged, "motion_prep", draw, *dst, map, fmt::format(", strength {}", strength));
    pass.Draw(host, in, *dst, view,
              pass.Get(host.instance.GetDevice(), view.format, MOTION_PREP_FRAG, "motion_prep.frag"),
              &push, sizeof(push));
    return true;
}

bool RunMotionTileMax(Host& host, const Draw& draw) {
    struct Push {
        u32 u[2];
    };
    static FullscreenPass& pass = *[&] {
        auto* p = new FullscreenPass;
        p->Create(host.instance.GetDevice(), sizeof(Push), {vk::Filter::eNearest});
        return p;
    }();
    static u32 refused = 0, logged = 0;
    Render::Image* dst = Target(host, draw, "motion_tile_max", refused);
    std::array<Input, 1> in{};
    if (!dst || !Inputs(host, dst, in, "motion_tile_max", refused)) {
        return false;
    }
    // Blocks of whole texels, the same across and down, as the game's steps make them.
    const u32 src_w = in[0].image->info.size.width;
    const u32 src_h = in[0].image->info.size.height;
    const u32 block = src_w / draw.rt0_width;
    std::array<float, 4> c{};
    const bool read = ReadConstants(host.ps, 0, 16, c);
    const auto close_to = [](float a, float b) { return std::abs(a - b) <= std::abs(b) * 1e-3f; };
    if (block == 0 || src_w != block * draw.rt0_width || src_h != block * draw.rt0_height ||
        !read || !close_to(c[0], 2.0f / src_w) || !close_to(c[1], 2.0f / src_h) ||
        block != 20) {
        LeftToGame(refused, "motion_tile_max", "blocks: {}x{} into {}x{}, steps {} {}", src_w,
                   src_h, draw.rt0_width, draw.rt0_height, c[0], c[1]);
        return false;
    }
    Push push{{block, PackedExportMap(draw)}};
    const Render::ImageViewInfo view{draw.regs.color_buffers[0]};
    LogOnce(logged, "motion_tile_max", draw, *dst, push.u[1], fmt::format(", block {}", block));
    pass.Draw(host, in, *dst, view,
              pass.Get(host.instance.GetDevice(), view.format, MOTION_TILE_MAX_FRAG,
                       "motion_tile_max.frag"),
              &push, sizeof(push));
    return true;
}

bool RunMotionGather(Host& host, const Draw& draw) {
    struct Push {
        float f[7];
    };
    using S = FullscreenPass::Sampling;
    static FullscreenPass& pass = *[&] {
        auto* p = new FullscreenPass;
        constexpr auto clamp = vk::SamplerAddressMode::eClampToEdge;
        const std::array sampling{
            S{vk::Filter::eNearest, clamp},                           // Tile max.
            S{vk::Filter::eLinear, clamp},                            // Colour.
            S{vk::Filter::eNearest, clamp},                           // Velocity.
            S{vk::Filter::eNearest, vk::SamplerAddressMode::eRepeat}, // Noise.
            S{vk::Filter::eNearest, clamp},                           // Depth.
            S{vk::Filter::eNearest, clamp},                           // Colour, point.
        };
        p->Create(host.instance.GetDevice(), sizeof(Push), sampling);
        return p;
    }();
    static u32 refused = 0, logged = 0;
    Render::Image* dst = Target(host, draw, "motion_gather", refused);
    std::array<Input, 5> in{};
    if (!dst || !Inputs(host, dst, in, "motion_gather", refused)) {
        return false;
    }
    const auto& [tile, colour, velocity, noise, depth] = in;
    if (!SameSize(*colour.image, *dst) || !SameSize(*velocity.image, *dst) ||
        !SameSize(*depth.image, *dst) || !depth.IsDepth()) {
        LeftToGame(refused, "motion_gather", "inputs not at the target's size, or no depth");
        return false;
    }
    std::array<float, 2> noise_scale{}, depth_scale{};
    if (!ReadConstants(host.ps, 0, 46, noise_scale) || !ReadConstants(host.ps, 1, 20, depth_scale)) {
        LeftToGame(refused, "motion_gather", "constants not read");
        return false;
    }
    Push push{};
    push.f[0] = 1.0f / draw.rt0_width;
    push.f[1] = 1.0f / draw.rt0_height;
    const u32 map = PackedExportMap(draw);
    std::memcpy(&push.f[2], &map, 4);
    push.f[3] = noise_scale[0];
    push.f[4] = noise_scale[1];
    push.f[5] = depth_scale[0];
    push.f[6] = depth_scale[1];
    const Render::ImageViewInfo view{draw.regs.color_buffers[0]};
    LogOnce(logged, "motion_gather", draw, *dst, map,
            fmt::format(", noise scale {} {}, depth {} {}", noise_scale[0], noise_scale[1],
                        depth_scale[0], depth_scale[1]));
    const std::array inputs{tile, colour, velocity, noise, depth, colour};
    pass.Draw(host, inputs, *dst, view,
              pass.Get(host.instance.GetDevice(), view.format, MOTION_GATHER_FRAG,
                       "motion_gather.frag"),
              &push, sizeof(push));
    return true;
}

bool RunMotionComposite(Host& host, const Draw& draw) {
    struct Push {
        float f[4];
    };
    static FullscreenPass& pass = *[&] {
        auto* p = new FullscreenPass;
        p->Create(host.instance.GetDevice(), sizeof(Push),
                  {vk::Filter::eNearest, vk::Filter::eLinear}, Blend::AlphaOverZeroAlpha);
        return p;
    }();
    static u32 refused = 0, logged = 0;
    Render::Image* dst = Target(host, draw, "motion_composite", refused);
    std::array<Input, 2> in{};
    if (!dst || !Inputs(host, dst, in, "motion_composite", refused)) {
        return false;
    }
    float strength = 0;
    if (!SameSize(*in[0].image, *dst) || !ReadConstant(host, 0, 0, strength)) {
        LeftToGame(refused, "motion_composite", "velocity not at the target's size, or no constants");
        return false;
    }
    Push push{};
    push.f[0] = 1.0f / draw.rt0_width;
    push.f[1] = 1.0f / draw.rt0_height;
    const u32 map = PackedExportMap(draw);
    std::memcpy(&push.f[2], &map, 4);
    push.f[3] = strength;
    const Render::ImageViewInfo view{draw.regs.color_buffers[0]};
    LogOnce(logged, "motion_composite", draw, *dst, map, fmt::format(", strength {}", strength));
    pass.Draw(host, in, *dst, view,
              pass.Get(host.instance.GetDevice(), view.format, MOTION_COMPOSITE_FRAG,
                       "motion_composite.frag"),
              &push, sizeof(push));
    return true;
}

bool RunCopyScaled(Host& host, const Draw& draw) {
    struct Push {
        float f[3];
    };
    // Point or bilinear, as the game's sampler for the draw is.
    static std::array<FullscreenPass*, 2>& passes = *[&] {
        auto* p = new std::array<FullscreenPass*, 2>{new FullscreenPass, new FullscreenPass};
        (*p)[0]->Create(host.instance.GetDevice(), sizeof(Push), {vk::Filter::eNearest});
        (*p)[1]->Create(host.instance.GetDevice(), sizeof(Push), {vk::Filter::eLinear});
        return p;
    }();
    static u32 refused = 0, logged = 0;
    Render::Image* dst = Target(host, draw, "copy_scaled", refused);
    std::array<Input, 1> in{};
    if (!dst || !Inputs(host, dst, in, "copy_scaled", refused)) {
        return false;
    }
    if (host.ps.samplers.empty()) {
        LeftToGame(refused, "copy_scaled", "no sampler");
        return false;
    }
    const AmdGpu::Sampler ssharp = host.ps.samplers[0].GetSharp(host.ps);
    const bool bilinear = ssharp.xy_min_filter != AmdGpu::Filter::Point ||
                          ssharp.xy_mag_filter != AmdGpu::Filter::Point;
    if (ssharp.clamp_x != AmdGpu::ClampMode::ClampLastTexel ||
        ssharp.clamp_y != AmdGpu::ClampMode::ClampLastTexel) {
        LeftToGame(refused, "copy_scaled", "sampler not clamped to the edge");
        return false;
    }
    Push push{};
    push.f[0] = 1.0f / draw.rt0_width;
    push.f[1] = 1.0f / draw.rt0_height;
    const u32 map = PackedExportMap(draw);
    std::memcpy(&push.f[2], &map, 4);
    const Render::ImageViewInfo view{draw.regs.color_buffers[0]};
    LogOnce(logged, "copy_scaled", draw, *dst, map,
            fmt::format(", from {}x{}, {}", in[0].image->info.size.width,
                        in[0].image->info.size.height, bilinear ? "bilinear" : "point"));
    FullscreenPass& pass = *passes[bilinear ? 1 : 0];
    pass.Draw(host, in, *dst, view,
              pass.Get(host.instance.GetDevice(), view.format, COPY_SCALED_FRAG, "copy_scaled.frag"),
              &push, sizeof(push));
    return true;
}

bool RunBloomAdd(Host& host, const Draw& draw) {
    struct Push {
        float f[8];
    };
    using S = FullscreenPass::Sampling;
    static FullscreenPass& pass = *[&] {
        auto* p = new FullscreenPass;
        const std::array sampling{
            S{vk::Filter::eLinear, vk::SamplerAddressMode::eClampToEdge},   // Lens dirt.
            S{vk::Filter::eLinear, vk::SamplerAddressMode::eClampToBorder}, // Bloom.
        };
        p->Create(host.instance.GetDevice(), sizeof(Push), sampling, Blend::AddZeroAlpha);
        return p;
    }();
    static u32 refused = 0, logged = 0;
    Render::Image* dst = Target(host, draw, "bloom_add", refused);
    std::array<Input, 2> in{};
    if (!dst || !Inputs(host, dst, in, "bloom_add", refused)) {
        return false;
    }
    std::array<float, 8> c{};
    if (!ReadConstants(host.ps, 0, 0, c)) {
        LeftToGame(refused, "bloom_add", "constants not read");
        return false;
    }
    Push push{};
    push.f[0] = 1.0f / draw.rt0_width;
    push.f[1] = 1.0f / draw.rt0_height;
    const u32 map = PackedExportMap(draw);
    std::memcpy(&push.f[2], &map, 4);
    push.f[3] = c[0];
    push.f[4] = c[4];
    push.f[5] = c[5];
    push.f[6] = c[6];
    push.f[7] = c[7];
    const Render::ImageViewInfo view{draw.regs.color_buffers[0]};
    LogOnce(logged, "bloom_add", draw, *dst, map,
            fmt::format(", strength {}, mask {} {} {} {}", c[0], c[4], c[5], c[6], c[7]));
    pass.Draw(host, in, *dst, view,
              pass.Get(host.instance.GetDevice(), view.format, BLOOM_ADD_FRAG, "bloom_add.frag"),
              &push, sizeof(push));
    return true;
}

bool RunTonemap(Host& host, const Draw& draw) {
    struct Push {
        float f[27];
    };
    static_assert(sizeof(Push) <= 128);
    using S = FullscreenPass::Sampling;
    static FullscreenPass& pass = *[&] {
        auto* p = new FullscreenPass;
        constexpr auto clamp = vk::SamplerAddressMode::eClampToEdge;
        const std::array sampling{
            S{vk::Filter::eLinear, clamp},                            // Distortion.
            S{vk::Filter::eLinear, clamp},                            // HDR frame.
            S{vk::Filter::eLinear, clamp},                            // Bloom.
            S{vk::Filter::eLinear, clamp},                            // LUT.
            S{vk::Filter::eLinear, clamp},                            // Second LUT.
            S{vk::Filter::eNearest, vk::SamplerAddressMode::eRepeat}, // Noise.
        };
        p->Create(host.instance.GetDevice(), sizeof(Push), sampling);
        return p;
    }();
    static u32 refused = 0, logged = 0;
    Render::Image* dst = Target(host, draw, "tonemap", refused);
    std::array<Input, 6> in{};
    if (!dst || !Inputs(host, dst, in, "tonemap", refused)) {
        return false;
    }
    if (!SameSize(*in[1].image, *dst) || in[3].image->info.type != AmdGpu::ImageType::Color3D ||
        in[4].image->info.type != AmdGpu::ImageType::Color3D) {
        LeftToGame(refused, "tonemap", "frame not at the target's size, or LUTs not 3D");
        return false;
    }
    std::array<float, 20> c{};
    std::array<float, 2> noise_scale{};
    if (!ReadConstants(host.ps, 0, 0, c) || !ReadConstants(host.ps, 1, 46, noise_scale)) {
        LeftToGame(refused, "tonemap", "constants not read");
        return false;
    }
    Push push{};
    push.f[0] = 1.0f / draw.rt0_width;
    push.f[1] = 1.0f / draw.rt0_height;
    const u32 map = PackedExportMap(draw);
    std::memcpy(&push.f[2], &map, 4);
    push.f[3] = noise_scale[0];
    push.f[4] = noise_scale[1];
    std::memcpy(&push.f[5], c.data(), sizeof(c));
    push.f[25] = EffectsQuality() == 1 ? 1.0f : 0.0f;
    push.f[26] = WeatherOn() ? g_rain.load(std::memory_order_relaxed) : -1.0f;
    const Render::ImageViewInfo view{draw.regs.color_buffers[0]};
    LogOnce(logged, "tonemap", draw, *dst, map,
            fmt::format(", exposure {}, threshold {}, toe {} {}, shoulder {} {}, LUT {}x{}x{}",
                        c[0], c[1], c[2], c[3], c[4], c[5], in[3].image->info.size.width,
                        in[3].image->info.size.height, in[3].image->info.size.depth));
    pass.Draw(host, in, *dst, view,
              pass.Get(host.instance.GetDevice(), view.format, TONEMAP_FRAG, "tonemap.frag"),
              &push, sizeof(push));
    return true;
}

bool RunBloomBright(Host& host, const Draw& draw) {
    struct Push {
        float f[27];
    };
    static_assert(sizeof(Push) <= 128);
    using S = FullscreenPass::Sampling;
    static u32 refused = 0, logged = 0;
    if (host.ps.samplers.empty()) {
        LeftToGame(refused, "bloom_bright", "no samplers");
        return false;
    }
    // The depth comparison as the game's sampler has it (equal: how much is sky, at depth 0).
    const AmdGpu::Sampler depth_sampler = host.ps.samplers[0].GetSharp(host.ps);
    const vk::CompareOp compare = LiverpoolToVK::DepthCompare(depth_sampler.depth_compare_func);
    static const vk::CompareOp built_with = compare;
    static FullscreenPass& pass = *[&] {
        auto* p = new FullscreenPass;
        const std::array sampling{
            S{vk::Filter::eLinear, vk::SamplerAddressMode::eClampToEdge, compare}, // Depth.
            S{vk::Filter::eLinear, vk::SamplerAddressMode::eClampToEdge},          // HDR frame.
        };
        p->Create(host.instance.GetDevice(), sizeof(Push), sampling);
        return p;
    }();
    if (compare != built_with || compare == vk::CompareOp::eNever) {
        LeftToGame(refused, "bloom_bright", "depth comparison {}", vk::to_string(compare));
        return false;
    }
    Render::Image* dst = Target(host, draw, "bloom_bright", refused);
    std::array<Input, 2> in{};
    if (!dst || !Inputs(host, dst, in, "bloom_bright", refused)) {
        return false;
    }
    if (!in[0].IsDepth() || !SameSize(*in[0].image, *in[1].image)) {
        LeftToGame(refused, "bloom_bright", "no depth, or depth and frame of other sizes");
        return false;
    }
    // Rows: the taps' offsets (x, y at dwords 0-1, 4-5, 8-9, 12-13), then five of
    // (scale, threshold, knee) from dword 16.
    std::array<float, 36> c{};
    if (!ReadConstants(host.ps, 0, 0, c)) {
        LeftToGame(refused, "bloom_bright", "constants not read");
        return false;
    }
    Push push{};
    push.f[0] = 1.0f / draw.rt0_width;
    push.f[1] = 1.0f / draw.rt0_height;
    const u32 map = PackedExportMap(draw);
    std::memcpy(&push.f[2], &map, 4);
    for (u32 i = 0; i < 4; ++i) {
        push.f[3 + 2 * i] = c[4 * i];
        push.f[4 + 2 * i] = c[4 * i + 1];
    }
    for (u32 row = 0; row < 5; ++row) {
        push.f[11 + 3 * row] = c[16 + 4 * row];
        push.f[12 + 3 * row] = c[17 + 4 * row];
        push.f[13 + 3 * row] = c[18 + 4 * row];
    }
    push.f[26] = EffectsQuality() == 1 ? 1.0f : 0.0f;
    const Render::ImageViewInfo view{draw.regs.color_buffers[0]};
    LogOnce(logged, "bloom_bright", draw, *dst, map,
            fmt::format(", taps ({} {}) .., rows ({} {} {}) .. ({} {} {}), compare {}", c[0], c[1],
                        c[16], c[17], c[18], c[32], c[33], c[34], vk::to_string(compare)));
    pass.Draw(host, in, *dst, view,
              pass.Get(host.instance.GetDevice(), view.format, BLOOM_BRIGHT_FRAG,
                       "bloom_bright.frag"),
              &push, sizeof(push));
    return true;
}

bool RunBloomCombine(Host& host, const Draw& draw) {
    struct Push {
        float f[9];
    };
    static FullscreenPass& pass = *[&] {
        auto* p = new FullscreenPass;
        p->Create(host.instance.GetDevice(), sizeof(Push),
                  {vk::Filter::eNearest, vk::Filter::eLinear, vk::Filter::eLinear,
                   vk::Filter::eNearest},
                  Blend::AddScaledDstZeroAlpha);
        return p;
    }();
    static u32 refused = 0, logged = 0;
    Render::Image* dst = Target(host, draw, "bloom_combine", refused);
    std::array<Input, 4> in{};
    if (!dst || !Inputs(host, dst, in, "bloom_combine", refused)) {
        return false;
    }
    // The game's sizes for the bicubic levels (dwords 8-9, 12-13) must be the images' own, as
    // the native pass takes them from the images.
    std::array<float, 30> c{};
    if (!ReadConstants(host.ps, 0, 0, c)) {
        LeftToGame(refused, "bloom_combine", "constants not read");
        return false;
    }
    const auto size_is = [](const Render::Image& image, float w, float h) {
        return image.info.size.width == static_cast<u32>(w) &&
               image.info.size.height == static_cast<u32>(h) && w == std::floor(w) &&
               h == std::floor(h);
    };
    if (!size_is(*in[0].image, c[8], c[9]) || !size_is(*in[3].image, c[12], c[13])) {
        LeftToGame(refused, "bloom_combine", "level sizes {}x{} / {}x{} vs constants {} {} / {} {}",
                   in[0].image->info.size.width, in[0].image->info.size.height,
                   in[3].image->info.size.width, in[3].image->info.size.height, c[8], c[9], c[12],
                   c[13]);
        return false;
    }
    Push push{};
    push.f[0] = 1.0f / draw.rt0_width;
    push.f[1] = 1.0f / draw.rt0_height;
    const u32 map = PackedExportMap(draw);
    std::memcpy(&push.f[2], &map, 4);
    push.f[3] = c[16];
    push.f[4] = c[20];
    push.f[5] = c[24];
    push.f[6] = c[28];
    push.f[7] = c[29];
    push.f[8] = EffectsQuality() == 1 ? 1.0f : 0.0f;
    const Render::ImageViewInfo view{draw.regs.color_buffers[0]};
    LogOnce(logged, "bloom_combine", draw, *dst, map,
            fmt::format(", weights {} {} {} {}, alpha {}", c[16], c[20], c[24], c[28], c[29]));
    pass.Draw(host, in, *dst, view,
              pass.Get(host.instance.GetDevice(), view.format, BLOOM_COMBINE_FRAG,
                       "bloom_combine.frag"),
              &push, sizeof(push));
    return true;
}

bool RunDepthCopy(Host& host, const Draw& draw) {
    struct Push {
        float f[2];
    };
    static FullscreenPass& pass = *[&] {
        auto* p = new FullscreenPass;
        p->depth_target = true;
        p->Create(host.instance.GetDevice(), sizeof(Push), {vk::Filter::eNearest});
        return p;
    }();
    static u32 refused = 0, logged = 0;
    const auto& regs = draw.regs;
    // Depth only: no colour target, depth written, compared always.
    if (draw.rt0 != 0 || !regs.depth_buffer.DepthValid() || !regs.depth_control.depth_enable ||
        !regs.depth_control.depth_write_enable ||
        regs.depth_control.depth_func != AmdGpu::CompareFunc::Always ||
        (regs.depth_control.stencil_enable && regs.depth_buffer.StencilValid())) {
        LeftToGame(refused, "depth_copy", "not a depth-only, always-pass, depth-write draw");
        return false;
    }
    const auto htile = regs.depth_htile_data_base.GetAddress();
    Render::TextureCache::ImageDesc desc{regs.depth_buffer, regs.depth_view, regs.depth_control,
                                         htile, host.db_extent};
    const Render::ImageId id = host.texture_cache.FindImage(desc);
    if (!id) {
        LeftToGame(refused, "depth_copy", "depth target not found");
        return false;
    }
    Render::Image& dst = host.texture_cache.GetImage(id);
    if (!IsFullscreenTriangle(host)) {
        LeftToGame(refused, "depth_copy", "not the full-screen triangle");
        return false;
    }
    std::array<Input, 1> in{};
    if (!Inputs(host, &dst, in, "depth_copy", refused)) {
        return false;
    }
    if (!in[0].IsDepth() || dst.info.size.width == 0) {
        LeftToGame(refused, "depth_copy", "source not depth");
        return false;
    }
    Push push{};
    push.f[0] = 1.0f / dst.info.size.width;
    push.f[1] = 1.0f / dst.info.size.height;
    const Render::ImageViewInfo view{regs.depth_buffer, regs.depth_view, regs.depth_control};
    if (logged < 2 && ++logged) {
        LOG_INFO(Render_Vulkan, "Host pass depth_copy: {}x{} {} from {}x{} {}",
                 dst.info.size.width, dst.info.size.height, vk::to_string(view.format),
                 in[0].image->info.size.width, in[0].image->info.size.height,
                 vk::to_string(in[0].image->info.pixel_format));
    }
    pass.Draw(host, in, dst, view,
              pass.Get(host.instance.GetDevice(), view.format, DEPTH_COPY_FRAG, "depth_copy.frag"),
              &push, sizeof(push));
    return true;
}

bool RunLinearDepth(Host& host, const Draw& draw) {
    struct Push {
        float f[6];
    };
    static FullscreenPass& pass = *[&] {
        auto* p = new FullscreenPass;
        p->Create(host.instance.GetDevice(), sizeof(Push), {vk::Filter::eNearest});
        return p;
    }();
    static u32 refused = 0, logged = 0;
    Render::Image* dst = Target(host, draw, "linear_depth", refused);
    std::array<Input, 1> in{};
    if (!dst || !Inputs(host, dst, in, "linear_depth", refused)) {
        return false;
    }
    if (!in[0].IsDepth()) {
        LeftToGame(refused, "linear_depth", "source not depth");
        return false;
    }
    if (host.ps.samplers.empty()) {
        LeftToGame(refused, "linear_depth", "no sampler");
        return false;
    }
    const AmdGpu::Sampler ssharp = host.ps.samplers[0].GetSharp(host.ps);
    if (ssharp.xy_min_filter != AmdGpu::Filter::Point ||
        ssharp.xy_mag_filter != AmdGpu::Filter::Point ||
        ssharp.clamp_x != AmdGpu::ClampMode::ClampLastTexel ||
        ssharp.clamp_y != AmdGpu::ClampMode::ClampLastTexel) {
        LeftToGame(refused, "linear_depth", "sampler not point, clamped to the edge");
        return false;
    }
    // Pixel shader constants 0-1 (bias, scale). The vertex shader (0xe7376f3c) takes its
    // texcoord offset from the same buffer (the traces show one address for both), dwords 2-3.
    std::array<float, 4> c{};
    if (draw.vs_hash != 0xe7376f3c) {
        LeftToGame(refused, "linear_depth", "vertex shader {:#x}", draw.vs_hash);
        return false;
    }
    if (!ReadConstants(host.ps, 0, 0, c)) {
        LeftToGame(refused, "linear_depth", "constants not read");
        return false;
    }
    Push push{};
    push.f[0] = 1.0f / draw.rt0_width;
    push.f[1] = 1.0f / draw.rt0_height;
    push.f[2] = c[2];
    push.f[3] = c[3];
    push.f[4] = c[0];
    push.f[5] = c[1];
    const Render::ImageViewInfo view{draw.regs.color_buffers[0]};
    LogOnce(logged, "linear_depth", draw, *dst, PackedExportMap(draw),
            fmt::format(", from {}x{}, bias {} scale {}, offset {} {}",
                        in[0].image->info.size.width, in[0].image->info.size.height, c[0], c[1],
                        c[2], c[3]));
    pass.Draw(host, in, *dst, view,
              pass.Get(host.instance.GetDevice(), view.format, LINEAR_DEPTH_FRAG,
                       "linear_depth.frag"),
              &push, sizeof(push));
    return true;
}

bool RunAoBlur(Host& host, const Draw& draw) {
    struct Push {
        float f[7];
    };
    // Point or bilinear, as the game's sampler for the draw is (one for both images).
    static std::array<FullscreenPass*, 2>& passes = *[&] {
        auto* p = new std::array<FullscreenPass*, 2>{new FullscreenPass, new FullscreenPass};
        (*p)[0]->Create(host.instance.GetDevice(), sizeof(Push),
                        {vk::Filter::eNearest, vk::Filter::eNearest});
        (*p)[1]->Create(host.instance.GetDevice(), sizeof(Push),
                        {vk::Filter::eLinear, vk::Filter::eLinear});
        return p;
    }();
    static u32 refused = 0, logged = 0;
    Render::Image* dst = Target(host, draw, "ao_blur", refused);
    std::array<Input, 2> in{};
    if (!dst || !Inputs(host, dst, in, "ao_blur", refused)) {
        return false;
    }
    if (host.ps.samplers.empty()) {
        LeftToGame(refused, "ao_blur", "no sampler");
        return false;
    }
    const AmdGpu::Sampler ssharp = host.ps.samplers[0].GetSharp(host.ps);
    const bool bilinear = ssharp.xy_min_filter != AmdGpu::Filter::Point ||
                          ssharp.xy_mag_filter != AmdGpu::Filter::Point;
    if (ssharp.clamp_x != AmdGpu::ClampMode::ClampLastTexel ||
        ssharp.clamp_y != AmdGpu::ClampMode::ClampLastTexel) {
        LeftToGame(refused, "ao_blur", "sampler not clamped to the edge");
        return false;
    }
    std::array<float, 5> c{};
    if (!ReadConstants(host.ps, 0, 16, c)) {
        LeftToGame(refused, "ao_blur", "constants not read");
        return false;
    }
    Push push{};
    push.f[0] = 1.0f / draw.rt0_width;
    push.f[1] = 1.0f / draw.rt0_height;
    std::memcpy(&push.f[2], c.data(), sizeof(c));
    const Render::ImageViewInfo view{draw.regs.color_buffers[0]};
    LogOnce(logged, "ao_blur", draw, *dst, PackedExportMap(draw),
            fmt::format(", {}, offsets {} {} / {} {}, depth scale {}",
                        bilinear ? "bilinear" : "point", c[0], c[1], c[2], c[3], c[4]));
    FullscreenPass& pass = *passes[bilinear ? 1 : 0];
    pass.Draw(host, in, *dst, view,
              pass.Get(host.instance.GetDevice(), view.format, AO_BLUR_FRAG, "ao_blur.frag"),
              &push, sizeof(push));
    return true;
}

namespace {
/// The camera's rays (right, up, forward; one unit of linear depth long) from the last frame's
/// fog, for the enhanced ambient occlusion, which comes before the fog in a frame.
struct ViewRays {
    bool valid = false;
    std::array<float, 9> r{};
} view_rays;
} // Anonymous namespace

bool RunAmbientOcclusion(Host& host, const Draw& draw) {
    struct Push {
        float f[32];
    };
    static_assert(sizeof(Push) <= 128);
    // The kernel (constants 24-215) as specialization constants, one pass per kernel seen (the
    // game's is fixed; a few kept in case a scene has its own).
    struct Variant {
        std::array<float, 192> kernel;
        FullscreenPass pass;
    };
    // Never freed, as the other passes: not destroyed after the device at exit.
    static auto& variants = *new std::vector<std::unique_ptr<Variant>>;
    static u32 refused = 0, logged = 0;
    Render::Image* dst = Target(host, draw, "ambient_occlusion", refused);
    std::array<Input, 2> in{};
    if (!dst || !Inputs(host, dst, in, "ambient_occlusion", refused)) {
        return false;
    }
    if (draw.vs_hash != 0x3f94c5dc) {
        LeftToGame(refused, "ambient_occlusion", "vertex shader {:#x}", draw.vs_hash);
        return false;
    }
    if (host.ps.samplers.empty()) {
        LeftToGame(refused, "ambient_occlusion", "no sampler");
        return false;
    }
    const AmdGpu::Sampler ssharp = host.ps.samplers[0].GetSharp(host.ps);
    if (ssharp.xy_min_filter != AmdGpu::Filter::Point ||
        ssharp.xy_mag_filter != AmdGpu::Filter::Point ||
        ssharp.clamp_x != AmdGpu::ClampMode::ClampLastTexel ||
        ssharp.clamp_y != AmdGpu::ClampMode::ClampLastTexel) {
        LeftToGame(refused, "ambient_occlusion", "sampler not point, clamped to the edge");
        return false;
    }
    // The vertex shader's normal texcoord offset is dwords 2-3 of this same buffer.
    std::array<float, 227> c{};
    if (!ReadConstants(host.ps, 0, 0, c)) {
        LeftToGame(refused, "ambient_occlusion", "constants not read");
        return false;
    }
    std::array<float, 192> kernel;
    std::memcpy(kernel.data(), &c[24], sizeof(kernel));
    Variant* variant = nullptr;
    for (const auto& v : variants) {
        if (std::memcmp(v->kernel.data(), kernel.data(), sizeof(kernel)) == 0) {
            variant = v.get();
            break;
        }
    }
    bool new_kernel = false;
    if (!variant) {
        if (variants.size() >= 4) {
            LeftToGame(refused, "ambient_occlusion", "a fifth kernel");
            return false;
        }
        auto v = std::make_unique<Variant>();
        v->kernel = kernel;
        v->pass.Create(host.instance.GetDevice(), sizeof(Push),
                       {vk::Filter::eNearest, vk::Filter::eNearest});
        variant = v.get();
        variants.push_back(std::move(v));
        new_kernel = true;
    }
    std::array<vk::SpecializationMapEntry, 192> entries;
    for (u32 i = 0; i < 192; ++i) {
        entries[i] = {.constantID = i, .offset = i * 4, .size = 4};
    }
    const vk::SpecializationInfo specialization{
        .mapEntryCount = static_cast<u32>(entries.size()),
        .pMapEntries = entries.data(),
        .dataSize = sizeof(kernel),
        .pData = variant->kernel.data(),
    };
    Push push{};
    push.f[0] = 1.0f / draw.rt0_width;
    push.f[1] = 1.0f / draw.rt0_height;
    push.f[2] = c[2];
    push.f[3] = c[3];
    std::memcpy(&push.f[4], &c[4], 10 * 4);
    std::memcpy(&push.f[14], &c[216], 3 * 4);
    std::memcpy(&push.f[17], &c[220], 3 * 4);
    std::memcpy(&push.f[20], &c[224], 3 * 4);
    static const bool gtao_off = [] {
        const char* env = std::getenv("INFAMOUS_GTAO");
        return env && env[0] == '0';
    }();
    if (EffectsQuality() == 1 && !gtao_off && view_rays.valid) {
        std::memcpy(&push.f[23], view_rays.r.data(), sizeof(view_rays.r));
    }
    if (new_kernel) {
        LOG_INFO(Render_Vulkan, "Host pass ambient_occlusion: kernel {} of 4", variants.size());
    }
    LogOnce(logged, "ambient_occlusion", draw, *dst, PackedExportMap(draw),
            fmt::format(", normals {}x{}, depth {}x{}, scale {} {}, depth range {} {}, "
                        "height {}, out {} / ({} dd) + {}, fade {} {}",
                        in[0].image->info.size.width, in[0].image->info.size.height,
                        in[1].image->info.size.width, in[1].image->info.size.height, c[4], c[5],
                        c[8], c[9], c[6], c[12], c[7], c[13], c[10], c[11]));
    const Render::ImageViewInfo view{draw.regs.color_buffers[0]};
    FullscreenPass& pass = variant->pass;
    pass.Draw(host, in, *dst, view,
              pass.Get(host.instance.GetDevice(), view.format, AMBIENT_OCCLUSION_FRAG,
                       "ambient_occlusion.frag", &specialization),
              &push, sizeof(push));
    return true;
}

namespace {

/// The four reflection passes' sampler-less inputs (texel loads) need no filtering.
FullscreenPass& PointPass(Host& host, u32 push_size, u32 inputs) {
    auto* p = new FullscreenPass;
    std::vector<vk::Filter> filters(inputs, vk::Filter::eNearest);
    std::vector<FullscreenPass::Sampling> sampling;
    for (const vk::Filter filter : filters) {
        sampling.push_back({filter, vk::SamplerAddressMode::eClampToEdge});
    }
    p->Create(host.instance.GetDevice(), push_size, sampling);
    return *p;
}

bool HalfOf(const Render::Image& big, const Render::Image& small) {
    return big.info.size.width == small.info.size.width * 2 &&
           big.info.size.height == small.info.size.height * 2;
}

} // Anonymous namespace

namespace {
/// What the full-size reflections (ssr_mirror.frag) need from the reflection passes this frame.
struct SsrFrame {
    bool view_noted = false;
    std::array<float, 35> view{}; ///< Screen to view, view to screen, the camera.
    u32 width = 0, height = 0;
    Render::UniqueImage image;
    vk::UniqueImageView image_view;
    bool ready = false;
} ssr_frame;
} // Anonymous namespace

bool RunSsrHalf(Host& host, const Draw& draw) {
    struct Push {
        float f[3];
    };
    static FullscreenPass& pass = PointPass(host, sizeof(Push), 3);
    static u32 refused = 0, logged = 0;
    Render::Image* dst = Target(host, draw, "ssr_half", refused);
    std::array<Input, 3> in{};
    if (!dst || !Inputs(host, dst, in, "ssr_half", refused)) {
        return false;
    }
    // Depth, its stencil (as the game's draw binds it: an R8Uint image at the stencil surface's
    // own address), the lit frame; each twice the target's size.
    if (!in[0].IsDepth() || in[1].IsDepth() ||
        in[1].image->info.pixel_format != vk::Format::eR8Uint || in[2].IsDepth() ||
        !HalfOf(*in[0].image, *dst) || !HalfOf(*in[1].image, *dst) ||
        !HalfOf(*in[2].image, *dst)) {
        const auto describe = [](const Input& i) {
            return fmt::format("{:#x} {}x{} {}{}", i.image->info.guest_address,
                               i.image->info.size.width, i.image->info.size.height,
                               vk::to_string(i.image->info.pixel_format),
                               i.IsDepth() ? " depth" : "");
        };
        LeftToGame(refused, "ssr_half",
                   "inputs not depth, stencil, frame at twice the size: {} / {} / {} for {}x{}",
                   describe(in[0]), describe(in[1]), describe(in[2]), dst->info.size.width,
                   dst->info.size.height);
        return false;
    }
    std::array<float, 2> c{};
    if (!ReadConstants(host.ps, 0, 0, c)) {
        LeftToGame(refused, "ssr_half", "constants not read");
        return false;
    }
    Push push{};
    const u32 map = PackedExportMap(draw);
    std::memcpy(&push.f[0], &map, 4);
    push.f[1] = c[0];
    push.f[2] = c[1];
    const Render::ImageViewInfo view{draw.regs.color_buffers[0]};
    LogOnce(logged, "ssr_half", draw, *dst, map,
            fmt::format(", from {}x{}, depth bias {} scale {}", in[2].image->info.size.width,
                        in[2].image->info.size.height, c[0], c[1]));
    pass.Draw(host, in, *dst, view,
              pass.Get(host.instance.GetDevice(), view.format, SSR_HALF_FRAG, "ssr_half.frag"),
              &push, sizeof(push));
    return true;
}

bool RunSsrQuarter(Host& host, const Draw& draw) {
    struct Push {
        float f[4];
    };
    static FullscreenPass& pass = PointPass(host, sizeof(Push), 1);
    static u32 refused = 0, logged = 0;
    Render::Image* dst = Target(host, draw, "ssr_quarter", refused);
    std::array<Input, 1> in{};
    if (!dst || !Inputs(host, dst, in, "ssr_quarter", refused)) {
        return false;
    }
    std::array<float, 5> c{};
    if (!ReadConstants(host.ps, 0, 0, c)) {
        LeftToGame(refused, "ssr_quarter", "constants not read");
        return false;
    }
    Push push{};
    const u32 map = PackedExportMap(draw);
    std::memcpy(&push.f[0], &map, 4);
    push.f[1] = c[0];
    push.f[2] = c[1];
    push.f[3] = c[4];
    const Render::ImageViewInfo view{draw.regs.color_buffers[0]};
    LogOnce(logged, "ssr_quarter", draw, *dst, map,
            fmt::format(", from {}x{}, ratio {}", in[0].image->info.size.width,
                        in[0].image->info.size.height, c[4]));
    pass.Draw(host, in, *dst, view,
              pass.Get(host.instance.GetDevice(), view.format, SSR_QUARTER_FRAG,
                       "ssr_quarter.frag"),
              &push, sizeof(push));
    return true;
}

bool RunSsrFill(Host& host, const Draw& draw) {
    struct Push {
        float f[3];
    };
    static FullscreenPass& pass = PointPass(host, sizeof(Push), 2);
    static u32 refused = 0, logged = 0;
    Render::Image* dst = Target(host, draw, "ssr_fill", refused);
    std::array<Input, 2> in{};
    if (!dst || !Inputs(host, dst, in, "ssr_fill", refused)) {
        return false;
    }
    if (!SameSize(*in[0].image, *dst) || !SameSize(*in[1].image, *dst)) {
        LeftToGame(refused, "ssr_fill", "inputs not the target's size");
        return false;
    }
    std::array<float, 15> c{};
    if (!ReadConstants(host.ps, 0, 0, c)) {
        LeftToGame(refused, "ssr_fill", "constants not read");
        return false;
    }
    Push push{};
    const u32 map = PackedExportMap(draw);
    std::memcpy(&push.f[0], &map, 4);
    push.f[1] = c[13];
    push.f[2] = c[14];
    const Render::ImageViewInfo view{draw.regs.color_buffers[0]};
    LogOnce(logged, "ssr_fill", draw, *dst, map,
            fmt::format(", depth bias {} scale {}", c[13], c[14]));
    pass.Draw(host, in, *dst, view,
              pass.Get(host.instance.GetDevice(), view.format, SSR_FILL_FRAG, "ssr_fill.frag"),
              &push, sizeof(push));
    return true;
}

bool RunSsrBlur(Host& host, const Draw& draw) {
    struct Push {
        float f[5];
    };
    static FullscreenPass& pass = PointPass(host, sizeof(Push), 1);
    static u32 refused = 0, logged = 0;
    Render::Image* dst = Target(host, draw, "ssr_blur", refused);
    std::array<Input, 1> in{};
    if (!dst || !Inputs(host, dst, in, "ssr_blur", refused)) {
        return false;
    }
    if (host.ps.samplers.empty()) {
        LeftToGame(refused, "ssr_blur", "no sampler");
        return false;
    }
    const AmdGpu::Sampler ssharp = host.ps.samplers[0].GetSharp(host.ps);
    if (ssharp.xy_min_filter != AmdGpu::Filter::Point ||
        ssharp.xy_mag_filter != AmdGpu::Filter::Point ||
        ssharp.clamp_x != AmdGpu::ClampMode::ClampLastTexel ||
        ssharp.clamp_y != AmdGpu::ClampMode::ClampLastTexel) {
        LeftToGame(refused, "ssr_blur", "sampler not point, clamped to the edge");
        return false;
    }
    std::array<float, 20> c{};
    if (!ReadConstants(host.ps, 0, 0, c)) {
        LeftToGame(refused, "ssr_blur", "constants not read");
        return false;
    }
    Push push{};
    const u32 map = PackedExportMap(draw);
    std::memcpy(&push.f[0], &map, 4);
    push.f[1] = 1.0f / draw.rt0_width;
    push.f[2] = 1.0f / draw.rt0_height;
    push.f[3] = c[18];
    push.f[4] = c[19];
    const Render::ImageViewInfo view{draw.regs.color_buffers[0]};
    LogOnce(logged, "ssr_blur", draw, *dst, map, fmt::format(", step {} {}", c[18], c[19]));
    pass.Draw(host, in, *dst, view,
              pass.Get(host.instance.GetDevice(), view.format, SSR_BLUR_FRAG, "ssr_blur.frag"),
              &push, sizeof(push));
    return true;
}

bool RunSsrTrace(Host& host, const Draw& draw) {
    struct Push {
        float f[59];
    };
    static u32 refused = 0, logged = 0;
    // Checked before the pass is made: its layout needs them.
    if (host.instance.MaxPushConstantsSize() < sizeof(Push)) {
        LeftToGame(refused, "ssr_trace", "push constants {} bytes, {} needed",
                   host.instance.MaxPushConstantsSize(), sizeof(Push));
        return false;
    }
    // The quarter frame point (0) and bilinear (2), the normals (texel loads), the history.
    static FullscreenPass& pass = *[&] {
        auto* p = new FullscreenPass;
        p->Create(host.instance.GetDevice(), sizeof(Push),
                  {vk::Filter::eNearest, vk::Filter::eNearest, vk::Filter::eLinear,
                   vk::Filter::eNearest});
        return p;
    }();
    Render::Image* dst = Target(host, draw, "ssr_trace", refused);
    std::array<Input, 3> in{};
    if (!dst || !Inputs(host, dst, in, "ssr_trace", refused)) {
        return false;
    }
    if (!SameSize(*in[0].image, *dst) || !SameSize(*in[2].image, *dst) || in[1].IsDepth()) {
        LeftToGame(refused, "ssr_trace", "inputs: quarter frame and history not the target's size");
        return false;
    }
    if (host.ps.samplers.size() < 2) {
        LeftToGame(refused, "ssr_trace", "{} samplers", host.ps.samplers.size());
        return false;
    }
    const AmdGpu::Sampler point = host.ps.samplers[0].GetSharp(host.ps);
    const AmdGpu::Sampler linear = host.ps.samplers[1].GetSharp(host.ps);
    const auto clamped = [](const AmdGpu::Sampler& ss) {
        return ss.clamp_x == AmdGpu::ClampMode::ClampLastTexel &&
               ss.clamp_y == AmdGpu::ClampMode::ClampLastTexel;
    };
    if (point.xy_min_filter != AmdGpu::Filter::Point ||
        point.xy_mag_filter != AmdGpu::Filter::Point ||
        linear.xy_min_filter != AmdGpu::Filter::Bilinear ||
        linear.xy_mag_filter != AmdGpu::Filter::Bilinear || !clamped(point) || !clamped(linear)) {
        LeftToGame(refused, "ssr_trace", "samplers not point and bilinear, clamped to the edge");
        return false;
    }
    std::array<float, 22> c{};
    std::array<float, 16> to_view{};
    std::array<float, 16> to_screen{};
    std::array<float, 3> camera{};
    if (!ReadConstants(host.ps, 0, 0, c) || !ReadConstants(host.ps, 1, 16, to_view) ||
        !ReadConstants(host.ps, 2, 0, to_screen) || !ReadConstants(host.ps, 2, 32, camera)) {
        LeftToGame(refused, "ssr_trace", "constants not read");
        return false;
    }
    Push push{};
    const u32 map = PackedExportMap(draw);
    std::memcpy(&push.f[0], &map, 4);
    push.f[1] = c[20];
    push.f[2] = c[21];
    push.f[3] = c[12];
    push.f[4] = c[13];
    push.f[5] = c[14];
    std::memcpy(&push.f[6], c.data(), 12 * 4);
    std::memcpy(&push.f[18], to_view.data(), sizeof(to_view));
    std::memcpy(&push.f[34], to_screen.data(), sizeof(to_screen));
    std::memcpy(&push.f[50], camera.data(), sizeof(camera));
    std::memcpy(&ssr_frame.view[0], &push.f[18], 35 * 4);
    ssr_frame.view_noted = true;
    push.f[53] = 1.0f / draw.rt0_width;
    push.f[54] = 1.0f / draw.rt0_height;
    // ssr_quality: the march's step (of the screen), most steps, and refinement halvings of the
    // hit. Medium is the game's own; the march reaches steps x step of the screen.
    int quality = g_ssr_quality.load(std::memory_order_relaxed);
    if (quality < 0) {
        const char* env = std::getenv("INFAMOUS_SSR_QUALITY");
        quality = SsrQualityFromName(env ? std::string_view{env} : std::string_view{"medium"});
        g_ssr_quality.store(quality, std::memory_order_relaxed);
    }
    struct Level {
        float step;
        float steps;
        float refine;
    };
    static constexpr std::array<Level, 5> Levels{{
        {2.5f / 540.0f, 0.0f, 0.0f},   // off: nothing traced, the history fades out
        {4.0f / 540.0f, 40.0f, 0.0f},  // low: coarse and short (0.30 of the screen)
        {2.5f / 540.0f, 100.0f, 0.0f}, // medium: the game's (0.46)
        {1.5f / 540.0f, 220.0f, 4.0f}, // high: finer, further (0.61), hits refined
        {1.0f / 540.0f, 450.0f, 6.0f}, // epic: finest, furthest (0.83)
    }};
    const Level& level = Levels[std::clamp(quality, 0, 4)];
    push.f[55] = level.step;
    push.f[56] = level.steps;
    push.f[57] = level.refine;
    push.f[58] = 0.0f;
    const Render::ImageViewInfo view{draw.regs.color_buffers[0]};
    LogOnce(logged, "ssr_trace", draw, *dst, map,
            fmt::format(", normals {}x{} (scale {} {}), fade {}, depth bias {} scale {}",
                        in[1].image->info.size.width, in[1].image->info.size.height, c[20], c[21],
                        c[12], c[13], c[14]));
    pass.Draw(host, std::array{in[0], in[1], in[0], in[2]}, *dst, view,
              pass.Get(host.instance.GetDevice(), view.format, SSR_TRACE_FRAG, "ssr_trace.frag"),
              &push, sizeof(push));
    return true;
}

bool RunSunShafts(Host& host, const Draw& draw) {
    struct Push {
        float f[12];
    };
    // Point or bilinear, as the game's sampler for the depth is.
    static std::array<FullscreenPass*, 2>& passes = *[&] {
        auto* p = new std::array<FullscreenPass*, 2>{new FullscreenPass, new FullscreenPass};
        (*p)[0]->Create(host.instance.GetDevice(), sizeof(Push), {vk::Filter::eNearest});
        (*p)[1]->Create(host.instance.GetDevice(), sizeof(Push), {vk::Filter::eLinear});
        return p;
    }();
    static u32 refused = 0, logged = 0;
    Render::Image* dst = Target(host, draw, "sun_shafts", refused);
    std::array<Input, 1> in{};
    if (!dst || !Inputs(host, dst, in, "sun_shafts", refused)) {
        return false;
    }
    if (!in[0].IsDepth()) {
        LeftToGame(refused, "sun_shafts", "input not depth");
        return false;
    }
    if (host.ps.samplers.empty()) {
        LeftToGame(refused, "sun_shafts", "no sampler");
        return false;
    }
    const AmdGpu::Sampler ssharp = host.ps.samplers[0].GetSharp(host.ps);
    const bool bilinear = ssharp.xy_min_filter != AmdGpu::Filter::Point ||
                          ssharp.xy_mag_filter != AmdGpu::Filter::Point;
    if (ssharp.clamp_x != AmdGpu::ClampMode::ClampLastTexel ||
        ssharp.clamp_y != AmdGpu::ClampMode::ClampLastTexel) {
        LeftToGame(refused, "sun_shafts", "sampler not clamped to the edge");
        return false;
    }
    std::array<float, 8> c{};
    if (!ReadConstants(host.ps, 0, 0, c)) {
        LeftToGame(refused, "sun_shafts", "constants not read");
        return false;
    }
    Push push{};
    push.f[0] = 1.0f / draw.rt0_width;
    push.f[1] = 1.0f / draw.rt0_height;
    const u32 map = PackedExportMap(draw);
    std::memcpy(&push.f[2], &map, 4);
    std::memcpy(&push.f[3], c.data(), sizeof(c));
    push.f[11] = EffectsQuality() == 1 ? 1.0f : 0.0f;
    const Render::ImageViewInfo view{draw.regs.color_buffers[0]};
    LogOnce(logged, "sun_shafts", draw, *dst, map,
            fmt::format(", depth {}x{} {}, sun {} {}, depth bias {} scale {}",
                        in[0].image->info.size.width, in[0].image->info.size.height,
                        bilinear ? "bilinear" : "point", c[2], c[3], c[0], c[1]));
    FullscreenPass& pass = *passes[bilinear ? 1 : 0];
    pass.Draw(host, in, *dst, view,
              pass.Get(host.instance.GetDevice(), view.format, SUN_SHAFTS_FRAG, "sun_shafts.frag"),
              &push, sizeof(push));
    return true;
}


namespace {

/// A host copy of a pass's target as it was before the pass, for a pass that reads its own
/// target: one per size, format and view swizzle, kept for the run (frames in flight read it).
struct TargetCopy {
    u32 width, height;
    vk::Format format;
    AmdGpu::CompMapping mapping;
    Render::UniqueImage image;
    vk::UniqueImageView view;
};

/// Copies `dst` into its host copy, left in eShaderReadOnlyOptimal for the fragment shader.
vk::ImageView CopyTarget(Host& host, Render::Image& dst, AmdGpu::CompMapping mapping) {
    static std::vector<std::unique_ptr<TargetCopy>>& copies =
        *new std::vector<std::unique_ptr<TargetCopy>>;
    const u32 width = dst.info.size.width;
    const u32 height = dst.info.size.height;
    const vk::Format format = dst.info.pixel_format;
    TargetCopy* copy = nullptr;
    for (const auto& c : copies) {
        if (c->width == width && c->height == height && c->format == format &&
            c->mapping == mapping) {
            copy = c.get();
        }
    }
    const vk::Device device = host.instance.GetDevice();
    if (!copy) {
        auto c = std::make_unique<TargetCopy>(TargetCopy{
            width, height, format, mapping,
            Render::UniqueImage{device, host.instance.GetAllocator()}, {}});
        c->image.Create(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D,
            .format = format,
            .extent = {width, height, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .usage = vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eSampled,
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        c->view = Check<"create host pass target copy view">(device.createImageViewUnique({
            .image = c->image,
            .viewType = vk::ImageViewType::e2D,
            .format = format,
            .components = Render::Vk::LiverpoolToVK::ComponentMapping(mapping),
            .subresourceRange = {.aspectMask = vk::ImageAspectFlagBits::eColor,
                                 .levelCount = 1,
                                 .layerCount = 1},
        }));
        copy = copies.emplace_back(std::move(c)).get();
    }
    host.scheduler.EndRendering();
    host.runtime.Transit(&dst, vk::ImageLayout::eTransferSrcOptimal,
                         vk::PipelineStageFlagBits2::eTransfer,
                         vk::AccessFlagBits2::eTransferRead);
    host.runtime.FlushBarriers();
    const auto cmdbuf = host.scheduler.CommandBuffer();
    const vk::ImageSubresourceRange range{
        .aspectMask = vk::ImageAspectFlagBits::eColor, .levelCount = 1, .layerCount = 1};
    // After the last frame's reads of it; its contents are replaced whole.
    const vk::ImageMemoryBarrier2 to_write{
        .srcStageMask = vk::PipelineStageFlagBits2::eFragmentShader,
        .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
        .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .oldLayout = vk::ImageLayout::eUndefined,
        .newLayout = vk::ImageLayout::eTransferDstOptimal,
        .image = copy->image,
        .subresourceRange = range,
    };
    cmdbuf.pipelineBarrier2(vk::DependencyInfo{.imageMemoryBarrierCount = 1,
                                               .pImageMemoryBarriers = &to_write});
    const vk::ImageSubresourceLayers layers{
        .aspectMask = vk::ImageAspectFlagBits::eColor, .layerCount = 1};
    cmdbuf.copyImage(dst.GetImage(), vk::ImageLayout::eTransferSrcOptimal, copy->image,
                     vk::ImageLayout::eTransferDstOptimal,
                     vk::ImageCopy{.srcSubresource = layers,
                                   .dstSubresource = layers,
                                   .extent = {width, height, 1}});
    const vk::ImageMemoryBarrier2 to_read{
        .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
        .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eFragmentShader,
        .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
        .oldLayout = vk::ImageLayout::eTransferDstOptimal,
        .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
        .image = copy->image,
        .subresourceRange = range,
    };
    cmdbuf.pipelineBarrier2(vk::DependencyInfo{.imageMemoryBarrierCount = 1,
                                               .pImageMemoryBarriers = &to_read});
    return *copy->view;
}

/// The game's vertex shader buffer holding the view ray from the clip position (dwords 32-42),
/// the one buffer of 44 dwords or more; -1: none, or more than one.
s32 RayBuffer(const Host& host) {
    s32 found = -1;
    for (u32 i = 0; i < host.vs.buffers.size(); ++i) {
        const auto vsharp = host.vs.buffers[i].GetSharp(host.vs);
        if (vsharp.base_address != 0 && vsharp.GetSize() >= 44 * 4) {
            if (found >= 0) {
                return -1;
            }
            found = static_cast<s32>(i);
        }
    }
    return found;
}

} // Anonymous namespace

bool RunQuarterFog(Host& host, const Draw& draw) {
    struct Push {
        float f[34];
    };
    static u32 refused = 0, logged = 0;
    // Checked before the pass is made: its layout needs them.
    if (host.instance.MaxPushConstantsSize() < sizeof(Push)) {
        LeftToGame(refused, "quarter_fog", "push constants {} bytes, {} needed",
                   host.instance.MaxPushConstantsSize(), sizeof(Push));
        return false;
    }
    // By the game's samplers: sampler 0 (depth, the target) and 1 (the sky cube), each point or
    // bilinear.
    static std::array<FullscreenPass*, 4>& passes = *[&] {
        auto* p = new std::array<FullscreenPass*, 4>{};
        for (u32 i = 0; i < 4; ++i) {
            const vk::Filter f0 = (i & 1) ? vk::Filter::eLinear : vk::Filter::eNearest;
            const vk::Filter f1 = (i & 2) ? vk::Filter::eLinear : vk::Filter::eNearest;
            (*p)[i] = new FullscreenPass;
            (*p)[i]->Create(host.instance.GetDevice(), sizeof(Push), {f0, f1, f0});
        }
        return p;
    }();
    // The ray's layout is that vertex shader's.
    if (host.vs.pgm_hash != 0xa743d220) {
        LeftToGame(refused, "quarter_fog", "vertex shader {:#x}", host.vs.pgm_hash);
        return false;
    }
    Render::Image* dst = Target(host, draw, "quarter_fog", refused);
    std::array<Input, 2> in{};
    if (!dst || !Inputs(host, dst, in, "quarter_fog", refused)) {
        return false;
    }
    vk::ImageView before_view{};
    if (SampledImage(host, 2, before_view) != dst || dst->info.resources.levels != 1 ||
        dst->info.resources.layers != 1 || dst->info.num_samples != 1 || dst->info.props.is_depth) {
        LeftToGame(refused, "quarter_fog", "input 2 not the target (one mip, one layer)");
        return false;
    }
    // The sky cube as the shader takes it: a 2D array view of its 6 faces (a cube view is made
    // as one, ConvertImageViewType).
    const auto& cube_desc = host.ps.images[1];
    const Render::ImageViewInfo cube_view{cube_desc.GetSharp(host.ps), cube_desc};
    const bool cube_array = cube_view.type == AmdGpu::ImageType::Color2DArray ||
                            cube_view.type == AmdGpu::ImageType::Cube;
    if (!in[0].IsDepth() || !SameSize(*in[0].image, *dst) || in[1].IsDepth() || !cube_array ||
        cube_view.range.extent.layers < 6) {
        LeftToGame(refused, "quarter_fog",
                   "inputs: depth {} {}x{}, sky {}{} view {} of {} layers ({} in the image, "
                   "array {}, cube {})",
                   in[0].IsDepth(), in[0].image->info.size.width, in[0].image->info.size.height,
                   vk::to_string(in[1].image->info.pixel_format), in[1].IsDepth() ? " depth" : "",
                   u32(cube_view.type), cube_view.range.extent.layers,
                   in[1].image->info.resources.layers, cube_desc.is_array,
                   cube_desc.post_op == Shader::SharpFetchPostOp::ConvertCubeTo2DArray);
        return false;
    }
    if (host.ps.samplers.size() != 2) {
        LeftToGame(refused, "quarter_fog", "{} samplers", host.ps.samplers.size());
        return false;
    }
    const AmdGpu::Sampler s0 = host.ps.samplers[0].GetSharp(host.ps);
    const AmdGpu::Sampler s1 = host.ps.samplers[1].GetSharp(host.ps);
    const auto clamped = [](const AmdGpu::Sampler& ss) {
        return ss.clamp_x == AmdGpu::ClampMode::ClampLastTexel &&
               ss.clamp_y == AmdGpu::ClampMode::ClampLastTexel;
    };
    const auto linear = [](const AmdGpu::Sampler& ss) {
        return ss.xy_min_filter != AmdGpu::Filter::Point ||
               ss.xy_mag_filter != AmdGpu::Filter::Point;
    };
    if (!clamped(s0) || !clamped(s1)) {
        LeftToGame(refused, "quarter_fog", "samplers not clamped to the edge");
        return false;
    }
    const s32 ray_buffer = RayBuffer(host);
    std::array<float, 20> c0{};
    std::array<float, 8> c1{};
    std::array<float, 11> ray{};
    if (ray_buffer < 0 || !ReadConstants(host.ps, 0, 0, c0) || !ReadConstants(host.ps, 1, 0, c1) ||
        !ReadConstants(host.vs, static_cast<u32>(ray_buffer), 32, ray)) {
        LeftToGame(refused, "quarter_fog", "constants not read (ray buffer {})", ray_buffer);
        return false;
    }
    Push push{};
    push.f[0] = 1.0f / draw.rt0_width;
    push.f[1] = 1.0f / draw.rt0_height;
    const u32 map = PackedExportMap(draw);
    std::memcpy(&push.f[2], &map, 4);
    std::memcpy(&push.f[3], c0.data(), 13 * 4);
    std::memcpy(&push.f[16], &c0[17], 3 * 4);
    for (const u32 i : {0u, 1u, 4u, 5u, 6u, 7u}) {
        push.f[19 + (i < 4 ? i : i - 2)] = c1[i];
    }
    for (u32 i = 0; i < 9; ++i) {
        push.f[25 + i] = ray[(i / 3) * 4 + i % 3];
    }
    const auto& before_desc = host.ps.images[2];
    const Render::ImageViewInfo before_info{before_desc.GetSharp(host.ps), before_desc};
    if (before_info.format != dst->info.pixel_format) {
        LeftToGame(refused, "quarter_fog", "target read as {}", vk::to_string(before_info.format));
        return false;
    }
    const AmdGpu::CompMapping before_mapping = before_info.mapping;
    const vk::ImageView copy_view = CopyTarget(host, *dst, before_mapping);
    const u32 variant = (linear(s0) ? 1u : 0u) | (linear(s1) ? 2u : 0u);
    const Render::ImageViewInfo view{draw.regs.color_buffers[0]};
    LogOnce(logged, "quarter_fog", draw, *dst, map,
            fmt::format(", sky {}x{}, samplers {} {}, target read as {}{}{}{}, ray buffer {}",
                        in[1].image->info.size.width, in[1].image->info.size.height,
                        linear(s0) ? "bilinear" : "point", linear(s1) ? "bilinear" : "point",
                        u32(before_mapping.r), u32(before_mapping.g), u32(before_mapping.b),
                        u32(before_mapping.a), ray_buffer));
    FullscreenPass& pass = *passes[variant];
    pass.Draw(host, std::array{in[0], in[1], Input{nullptr, copy_view}}, *dst, view,
              pass.Get(host.instance.GetDevice(), view.format, QUARTER_FOG_FRAG, "quarter_fog.frag"),
              &push, sizeof(push));
    return true;
}

namespace {

/// What the rain is drawn with, noted as the game's frame goes by; taken once a frame.
struct RainFrame {
    bool map = false;
    bool scene = false;
    Input depth{};
    Input rain_map{};
    Input sky{};
    Render::Image* target = nullptr;
    Render::ImageViewInfo target_view{};
    u32 export_map = 0;
    std::array<float, 24> f{}; ///< Push constants 0-23 (rain.frag).
} rain_frame;

bool RainOn() {
    static const bool on = [] {
        const char* env = std::getenv("INFAMOUS_HOST_PASSES");
        const std::string_view list{env ? env : ""};
        return EffectsQuality() == 1 &&
               (list == "all" || list.find("rain") != std::string_view::npos);
    }();
    return on;
}

} // Anonymous namespace

static bool GameViewport(const Host& host, vk::Viewport& out);

namespace {

/// The frame's albedo and normals, from the lighting dispatch on to the powers' lights.
struct GBuffer {
    bool noted = false;
    std::array<Render::ImageId, 2> ids{};
    std::array<vk::ImageView, 2> views{};
    /// The third target (w: gloss), for the full-size reflections.
    bool gloss_noted = false;
    Render::ImageId gloss_id{};
    vk::ImageView gloss_view{};
    /// And its depth (image 0).
    Render::ImageId depth_id{};
    vk::ImageView depth_view{};
} gbuffer;

/// The depth before the water writes its own (opaque_depth.frag), for the powers' lights.
struct OpaqueDepth {
    bool noted = false;
    u32 width = 0, height = 0;
    Render::UniqueImage image;
    vk::UniqueImageView view;
} opaque_depth;

constexpr u32 LightBins = 1024, MostLights = 64, LitSprites = 8192; // power_lights.comp.
constexpr u64 LightBinsBytes = u64{LightBins} * 56;
constexpr u64 LightsBytes = 32 + u64{MostLights} * 32;

} // Anonymous namespace

void NoteGBuffer(const Shader::Info& cs, Render::TextureCache& texture_cache) {
    gbuffer.noted = false;
    static u32 told = 0;
    const auto tell = [&](const char* why) {
        if (told++ < 3) {
            LOG_INFO(Render_Vulkan, "Power lights: no G-buffer ({}, {} images)", why, cs.images.size());
        }
    };
    if (EffectsQuality() != 1 || cs.images.size() < 3) {
        tell("quality or images");
        return;
    }
    for (u32 i = 0; i < 2; ++i) {
        const auto& image_desc = cs.images[1 + i];
        const auto tsharp = image_desc.GetSharp(cs);
        if (tsharp.Address() == 0 || image_desc.is_written) {
            tell(tsharp.Address() == 0 ? "no address" : "written");
            return;
        }
        Render::TextureCache::ImageDesc desc{tsharp, image_desc};
        gbuffer.ids[i] = texture_cache.FindImage(desc);
        if (!gbuffer.ids[i]) {
            tell("not found");
            return;
        }
        gbuffer.views[i] = *texture_cache.FindTexture(gbuffer.ids[i], desc).image_view;
    }
    gbuffer.noted = true;
    gbuffer.gloss_noted = false;
    const auto find = [&](u32 index, Render::ImageId& id, vk::ImageView& view) {
        if (cs.images.size() <= index || cs.images[index].is_written) {
            return false;
        }
        const auto tsharp = cs.images[index].GetSharp(cs);
        if (tsharp.Address() == 0) {
            return false;
        }
        Render::TextureCache::ImageDesc desc{tsharp, cs.images[index]};
        id = texture_cache.FindImage(desc);
        if (!id) {
            return false;
        }
        view = *texture_cache.FindTexture(id, desc).image_view;
        return true;
    };
    gbuffer.gloss_noted = find(4, gbuffer.gloss_id, gbuffer.gloss_view) &&
                          find(0, gbuffer.depth_id, gbuffer.depth_view);
}

namespace {

/// Sparks of our own off the game's particles (sparks.comp), moved, made and drawn before the
/// game's particle draw, and before them the sprites' light on the scene (power_lights.comp).
/// INFAMOUS_SPARKS=0: no sparks. INFAMOUS_POWER_LIGHTS: how strong the lights are (1), 0: none.
void DrawSparks(Host& host, const Draw& draw) {
    static const bool off = [] {
        const char* env = std::getenv("INFAMOUS_SPARKS");
        return env && env[0] == '0';
    }();
    static const float lights_gain = [] {
        const char* env = std::getenv("INFAMOUS_POWER_LIGHTS");
        return env ? static_cast<float>(std::atof(env)) : 1.0f;
    }();
    const vk::ImageView sprites = GameTextures::Sprites();
    // Once a frame.
    const bool want_lights = std::exchange(gbuffer.noted, false) && lights_gain > 0.0f;
    if ((off && !want_lights) || !sprites || !host.indirect_args || host.vs.pgm_hash != 0xbbd2d927) {
        return;
    }
    constexpr u32 Count = 16384, Made = 1024; // sparks.comp: kCount.
    constexpr u64 StateBytes = u64{Count} * 48;
    struct Push {
        float time, dt;
        u32 mode, base, view_at, particles_at, list_at, materials_at, args_at, per_particle, seed,
            export_map;
        float depth_bias, depth_scale, target[2], sun[4];
    };
    static_assert(sizeof(Push) <= 128);
    static u32 refused = 0, logged = 0;
    const auto& regs = draw.regs;
    Render::Image* dst = host.color_target(host, 0);
    Input depth{};
    depth.image = SampledImage(host, 0, depth.view);
    vk::Viewport vp{};
    std::array<float, 2> depths{};
    std::array<float, 3> sun{};
    float per_particle_bits = 0.0f;
    if (!dst || !depth.image || !depth.IsDepth() || !SameSize(*dst, *depth.image) ||
        dst->info.num_samples != 1 || !GameViewport(host, vp) || host.vs.buffers.size() < 15 ||
        !ReadConstants(host.ps, 1, 8, depths) || !ReadConstants(host.ps, 2, 24, sun) ||
        !ReadConstants(host.vs, 0, 11, std::span{&per_particle_bits, 1})) {
        LeftToGame(refused, "sparks", "draw not as expected");
        return;
    }
    const u32 per_particle = std::bit_cast<u32>(per_particle_bits);
    // The game's buffers, as its vertex shader binds them: the view, the sprites, their order and
    // their materials, and the draw's arguments. Aligned down, the rest passed on as an offset.
    struct Source {
        u32 index;
        u64 least;
    };
    static constexpr std::array Sources{Source{14, 160}, Source{3, 96}, Source{1, 8}, Source{5, 52}};
    struct Bound {
        const Render::Buffer* buffer = nullptr;
        u64 offset = 0;
        u64 size = 0;
        u32 at = 0;
    };
    auto& cache = host.rasterizer.GetBufferCache();
    const u64 align = std::max<u64>(host.instance.StorageMinAlignment(), 4);
    const auto bind = [&](VAddr address, u64 size) {
        const auto [buffer, offset] = cache.ObtainBuffer(address, static_cast<u32>(size), false);
        const u64 start = offset / align * align;
        return Bound{buffer, start, size + (offset - start), static_cast<u32>(offset - start) / 4};
    };
    std::array<Bound, 5> bound{};
    for (u32 i = 0; i < Sources.size(); ++i) {
        const auto sharp = host.vs.buffers[Sources[i].index].GetSharp(host.vs);
        if (sharp.base_address == 0 || sharp.GetSize() < Sources[i].least || per_particle == 0 ||
            per_particle > 64) {
            LeftToGame(refused, "sparks", "buffer {} of {} bytes, {} vertices a sprite",
                       Sources[i].index, sharp.GetSize(), per_particle);
            return;
        }
        bound[i] = bind(sharp.base_address, sharp.GetSize());
    }
    bound[4] = bind(host.indirect_args, 16);

    static auto& state = *[&] {
        struct State {
            std::unique_ptr<Render::Buffer> sparks;
            vk::UniqueDescriptorSetLayout set_layout;
            vk::UniquePipelineLayout layout;
            vk::UniqueSampler sampler;
            vk::UniquePipeline compute;
            std::unordered_map<u32, vk::UniquePipeline> draws;
            std::unique_ptr<Render::Buffer> bins;
            std::unique_ptr<Render::Buffer> lights;
            vk::UniqueDescriptorSetLayout lights_set_layout;
            vk::UniquePipelineLayout lights_layout;
            vk::UniquePipeline lights_compute;
            std::unordered_map<u32, vk::UniquePipeline> lights_draws;
            float last = -1.0f;
            u32 base = 0, seed = 1;
            bool cleared = false;
        };
        auto* s = new State;
        const vk::Device device = host.instance.GetDevice();
        s->sparks = std::make_unique<Render::Buffer>(host.instance, 0, StateBytes,
                                                     Render::MemoryType::DeviceLocal);
        constexpr auto stages = vk::ShaderStageFlagBits::eCompute |
                                vk::ShaderStageFlagBits::eVertex |
                                vk::ShaderStageFlagBits::eFragment;
        s->bins = std::make_unique<Render::Buffer>(host.instance, 0, LightBinsBytes,
                                                   Render::MemoryType::DeviceLocal);
        s->lights = std::make_unique<Render::Buffer>(host.instance, 0, LightsBytes,
                                                     Render::MemoryType::DeviceLocal);
        // Sparks: bindings 0-7. Lights: 0 the bins, 1-7 the same, 8 the lights, 9-10 the G-buffer,
        // 11 the depth before the water.
        std::array<vk::DescriptorSetLayoutBinding, 12> bindings{};
        for (u32 i = 0; i < bindings.size(); ++i) {
            bindings[i] = {.binding = i,
                           .descriptorType = i < 6 || i == 8
                                                   ? vk::DescriptorType::eStorageBuffer
                                                   : vk::DescriptorType::eCombinedImageSampler,
                           .descriptorCount = 1,
                           .stageFlags = stages};
        }
        s->set_layout =
            Check<"create sparks set layout">(device.createDescriptorSetLayoutUnique({
                .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
                .bindingCount = 8,
                .pBindings = bindings.data(),
            }));
        s->lights_set_layout =
            Check<"create power lights set layout">(device.createDescriptorSetLayoutUnique({
                .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
                .bindingCount = static_cast<u32>(bindings.size()),
                .pBindings = bindings.data(),
            }));
        const vk::PushConstantRange range{.stageFlags = stages, .offset = 0, .size = sizeof(Push)};
        s->layout = Check<"create sparks layout">(device.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &*s->set_layout,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &range,
        }));
        s->lights_layout =
            Check<"create power lights layout">(device.createPipelineLayoutUnique({
                .setLayoutCount = 1,
                .pSetLayouts = &*s->lights_set_layout,
                .pushConstantRangeCount = 1,
                .pPushConstantRanges = &range,
            }));
        s->sampler = Check<"create sparks sampler">(device.createSamplerUnique({
            .magFilter = vk::Filter::eNearest,
            .minFilter = vk::Filter::eNearest,
            .mipmapMode = vk::SamplerMipmapMode::eNearest,
            .addressModeU = vk::SamplerAddressMode::eClampToEdge,
            .addressModeV = vk::SamplerAddressMode::eClampToEdge,
            .addressModeW = vk::SamplerAddressMode::eClampToEdge,
            .maxLod = 0.0f,
        }));
        const auto make = [&](std::span<const u32> spv, vk::PipelineLayout layout) {
            const vk::ShaderModule cs = CompileSPV(spv, device);
            ASSERT(cs);
            auto made = Check<"create sparks pipeline">(device.createComputePipelineUnique(
                {}, vk::ComputePipelineCreateInfo{
                        .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                                  .module = cs,
                                  .pName = "main"},
                        .layout = layout,
                    }));
            device.destroyShaderModule(cs);
            return made;
        };
        s->compute = make(SPARKS_COMP, *s->layout);
        s->lights_compute = make(POWER_LIGHTS_COMP, *s->lights_layout);
        return s;
    }();
    const Render::ImageViewInfo view{regs.color_buffers[0]};
    const auto make_draw = [&](vk::UniquePipeline& pipeline, std::span<const u32> vert,
                               std::span<const u32> frag, vk::PipelineLayout layout) {
        if (pipeline) {
            return;
        }
        const vk::Device device = host.instance.GetDevice();
        const vk::ShaderModule vs = CompileSPV(vert, device);
        const vk::ShaderModule fs = CompileSPV(frag, device);
        ASSERT(vs && fs);
        const std::array stages{
            vk::PipelineShaderStageCreateInfo{
                .stage = vk::ShaderStageFlagBits::eVertex, .module = vs, .pName = "main"},
            vk::PipelineShaderStageCreateInfo{
                .stage = vk::ShaderStageFlagBits::eFragment, .module = fs, .pName = "main"},
        };
        const vk::PipelineRenderingCreateInfo rendering{
            .colorAttachmentCount = 1,
            .pColorAttachmentFormats = &view.format,
        };
        const vk::PipelineVertexInputStateCreateInfo vertex_input{};
        const vk::PipelineInputAssemblyStateCreateInfo input_assembly{
            .topology = vk::PrimitiveTopology::eTriangleList,
        };
        const vk::PipelineViewportStateCreateInfo viewport{.viewportCount = 1, .scissorCount = 1};
        const vk::PipelineRasterizationStateCreateInfo raster{
            .polygonMode = vk::PolygonMode::eFill,
            .cullMode = vk::CullModeFlagBits::eNone,
            .lineWidth = 1.0f,
        };
        const vk::PipelineMultisampleStateCreateInfo multisample{
            .rasterizationSamples = vk::SampleCountFlagBits::e1,
        };
        const vk::PipelineDepthStencilStateCreateInfo depth_state{};
        // As the sprites, what they cover kept: only light is added.
        const vk::PipelineColorBlendAttachmentState attachment{
            .blendEnable = true,
            .srcColorBlendFactor = vk::BlendFactor::eOne,
            .dstColorBlendFactor = vk::BlendFactor::eOne,
            .colorBlendOp = vk::BlendOp::eAdd,
            .srcAlphaBlendFactor = vk::BlendFactor::eZero,
            .dstAlphaBlendFactor = vk::BlendFactor::eOne,
            .alphaBlendOp = vk::BlendOp::eAdd,
            .colorWriteMask = vk::ColorComponentFlags{0xfu},
        };
        const vk::PipelineColorBlendStateCreateInfo blend{
            .attachmentCount = 1,
            .pAttachments = &attachment,
        };
        const std::array dynamic_states{vk::DynamicState::eViewport, vk::DynamicState::eScissor};
        const vk::PipelineDynamicStateCreateInfo dynamic{
            .dynamicStateCount = static_cast<u32>(dynamic_states.size()),
            .pDynamicStates = dynamic_states.data(),
        };
        pipeline = Check<"create sparks draw pipeline">(device.createGraphicsPipelineUnique(
            {}, vk::GraphicsPipelineCreateInfo{
                    .pNext = &rendering,
                    .stageCount = static_cast<u32>(stages.size()),
                    .pStages = stages.data(),
                    .pVertexInputState = &vertex_input,
                    .pInputAssemblyState = &input_assembly,
                    .pViewportState = &viewport,
                    .pRasterizationState = &raster,
                    .pMultisampleState = &multisample,
                    .pDepthStencilState = &depth_state,
                    .pColorBlendState = &blend,
                    .pDynamicState = &dynamic,
                    .layout = layout,
                }));
        device.destroyShaderModule(vs);
        device.destroyShaderModule(fs);
    };
    auto& pipeline = state.draws[static_cast<u32>(view.format)];
    auto& lights_pipeline = state.lights_draws[static_cast<u32>(view.format)];
    make_draw(pipeline, SPARKS_VERT, SPARKS_FRAG, *state.layout);
    make_draw(lights_pipeline, FS_TRI_VERT, POWER_LIGHTS_FRAG, *state.lights_layout);
    std::array<Input, 2> lit{};
    bool lights = want_lights;
    for (u32 i = 0; lights && i < 2; ++i) {
        lit[i] = {&host.texture_cache.GetImage(gbuffer.ids[i]), gbuffer.views[i]};
        lights = !lit[i].IsDepth() &&
                 lit[i].image->info.size.width * dst->info.size.height ==
                     lit[i].image->info.size.height * dst->info.size.width;
    }


    const float now = g_effects_time.load(std::memory_order_relaxed);
    const bool step = now != state.last;
    Push push{
        .time = now,
        .dt = state.last < 0.0f || now < state.last ? 0.0f : std::min(now - state.last, 0.05f),
        .base = state.base,
        .view_at = bound[0].at,
        .particles_at = bound[1].at,
        .list_at = bound[2].at,
        .materials_at = bound[3].at,
        .args_at = bound[4].at,
        .per_particle = per_particle,
        .seed = state.seed,
        .export_map = PackedExportMap(draw),
        .depth_bias = depths[0],
        .depth_scale = depths[1],
        .target = {static_cast<float>(dst->info.size.width),
                   static_cast<float>(dst->info.size.height)},
        .sun = {sun[0], sun[1], sun[2], lights_gain},
    };
    state.last = now;
    state.base = (state.base + Made) % Count;
    state.seed = state.seed * 1664525u + 1013904223u;
    LogOnce(logged, "sparks", draw, *dst, push.export_map,
            fmt::format(", {} vertices a sprite, depth {} {}, viewport {} {} {}x{}", per_particle,
                        depths[0], depths[1], vp.x, vp.y, vp.width, vp.height));

    using PS = vk::PipelineStageFlagBits2;
    using AF = vk::AccessFlagBits2;
    host.scheduler.EndRendering();
    host.runtime.Transit(depth.image, depth.Layout(), PS::eFragmentShader | PS::eComputeShader,
                         AF::eShaderRead);
    if (lights) {
        for (const Input& input : lit) {
            host.runtime.Transit(input.image, input.Layout(), PS::eFragmentShader,
                                 AF::eShaderRead);
        }
    }
    host.runtime.Transit(dst, vk::ImageLayout::eColorAttachmentOptimal,
                         PS::eColorAttachmentOutput,
                         AF::eColorAttachmentWrite | AF::eColorAttachmentRead);
    // With it the game's writes to the sprites so far.
    host.runtime.FlushBarriers();
    const auto cmdbuf = host.scheduler.CommandBuffer();
    const auto barrier = [&](vk::PipelineStageFlags2 src, vk::AccessFlags2 src_access,
                             vk::PipelineStageFlags2 to, vk::AccessFlags2 to_access) {
        const vk::MemoryBarrier2 memory{.srcStageMask = src,
                                        .srcAccessMask = src_access,
                                        .dstStageMask = to,
                                        .dstAccessMask = to_access};
        cmdbuf.pipelineBarrier2(
            vk::DependencyInfo{.memoryBarrierCount = 1, .pMemoryBarriers = &memory});
    };
    if (!std::exchange(state.cleared, true)) {
        cmdbuf.fillBuffer(state.sparks->Handle(), 0, StateBytes, 0);
        cmdbuf.fillBuffer(state.bins->Handle(), 0, LightBinsBytes, 0);
        barrier(PS::eAllTransfer, AF::eTransferWrite, PS::eComputeShader | PS::eVertexShader,
                AF::eShaderRead | AF::eShaderWrite);
    }
    std::array<vk::DescriptorBufferInfo, 6> buffers{};
    buffers[0] = {.buffer = state.sparks->Handle(), .offset = 0, .range = StateBytes};
    for (u32 i = 0; i < bound.size(); ++i) {
        buffers[i + 1] = {.buffer = bound[i].buffer->Handle(),
                          .offset = bound[i].offset,
                          .range = bound[i].size};
    }
    const std::array images{
        vk::DescriptorImageInfo{.sampler = *state.sampler,
                                .imageView = depth.view,
                                .imageLayout = depth.Layout()},
        vk::DescriptorImageInfo{.sampler = *state.sampler,
                                .imageView = sprites,
                                .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal},
    };
    std::array<vk::WriteDescriptorSet, 8> writes{};
    for (u32 i = 0; i < writes.size(); ++i) {
        writes[i] = {.dstBinding = i, .descriptorCount = 1};
        if (i < 6) {
            writes[i].descriptorType = vk::DescriptorType::eStorageBuffer;
            writes[i].pBufferInfo = &buffers[i];
        } else {
            writes[i].descriptorType = vk::DescriptorType::eCombinedImageSampler;
            writes[i].pImageInfo = &images[i - 6];
        }
    }
    constexpr auto all_stages = vk::ShaderStageFlagBits::eCompute |
                                vk::ShaderStageFlagBits::eVertex |
                                vk::ShaderStageFlagBits::eFragment;
    const vk::RenderingAttachmentInfo attachment{
        .imageView = *dst->FindView(view).image_view,
        .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .loadOp = vk::AttachmentLoadOp::eLoad,
        .storeOp = vk::AttachmentStoreOp::eStore,
    };
    const vk::Rect2D whole{.extent = {dst->info.size.width, dst->info.size.height}};
    const vk::RenderingInfo rendering{
        .renderArea = whole,
        .layerCount = 1,
        .colorAttachmentCount = 1,
        .pColorAttachments = &attachment,
    };
    if (lights) {
        const vk::DescriptorBufferInfo bins{
            .buffer = state.bins->Handle(), .offset = 0, .range = LightBinsBytes};
        const vk::DescriptorBufferInfo made{
            .buffer = state.lights->Handle(), .offset = 0, .range = LightsBytes};
        std::array<vk::DescriptorImageInfo, 3> lit_images{};
        std::array<vk::WriteDescriptorSet, 12> lit_writes{};
        std::copy(writes.begin(), writes.end(), lit_writes.begin());
        lit_writes[0].pBufferInfo = &bins;
        lit_writes[8] = {.dstBinding = 8,
                         .descriptorCount = 1,
                         .descriptorType = vk::DescriptorType::eStorageBuffer,
                         .pBufferInfo = &made};
        for (u32 i = 0; i < 2; ++i) {
            lit_images[i] = {.sampler = *state.sampler,
                             .imageView = lit[i].view,
                             .imageLayout = lit[i].Layout()};
            lit_writes[9 + i] = {.dstBinding = 9 + i,
                                 .descriptorCount = 1,
                                 .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                                 .pImageInfo = &lit_images[i]};
        }
        // Without water this frame the depth itself: nothing has changed.
        const bool opaque = std::exchange(opaque_depth.noted, false) &&
                            opaque_depth.width == depth.image->info.size.width &&
                            opaque_depth.height == depth.image->info.size.height;
        lit_images[2] = {.sampler = *state.sampler,
                         .imageView = opaque ? *opaque_depth.view : depth.view,
                         .imageLayout = opaque ? vk::ImageLayout::eShaderReadOnlyOptimal
                                               : depth.Layout()};
        lit_writes[11] = {.dstBinding = 11,
                          .descriptorCount = 1,
                          .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                          .pImageInfo = &lit_images[2]};
        // The draw's arguments and how many lights there are.
        constexpr std::array<u32, 8> none{0, 1, 0, 0, 0, 0, 0, 0};
        barrier(PS::eComputeShader | PS::eFragmentShader | PS::eDrawIndirect, AF::eShaderWrite,
                PS::eAllTransfer | PS::eComputeShader,
                AF::eTransferWrite | AF::eShaderRead | AF::eShaderWrite);
        cmdbuf.updateBuffer(state.lights->Handle(), 0, sizeof(none), none.data());
        barrier(PS::eAllTransfer, AF::eTransferWrite, PS::eComputeShader,
                AF::eShaderRead | AF::eShaderWrite);
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *state.lights_compute);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *state.lights_layout, 0,
                                    lit_writes);
        for (const u32 mode : {0u, 1u}) {
            push.mode = mode;
            cmdbuf.pushConstants(*state.lights_layout, all_stages, 0, sizeof(push), &push);
            cmdbuf.dispatch((mode == 0 ? LitSprites : LightBins) / 64, 1, 1);
            barrier(PS::eComputeShader, AF::eShaderWrite,
                    PS::eComputeShader | PS::eFragmentShader | PS::eDrawIndirect,
                    AF::eShaderRead | AF::eShaderWrite | AF::eIndirectCommandRead);
        }
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, *lights_pipeline);
        cmdbuf.setViewport(0, vk::Viewport{.width = static_cast<float>(whole.extent.width),
                                           .height = static_cast<float>(whole.extent.height),
                                           .maxDepth = 1.0f});
        cmdbuf.setScissor(0, whole);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, *state.lights_layout, 0,
                                    lit_writes);
        cmdbuf.pushConstants(*state.lights_layout, all_stages, 0, sizeof(push), &push);
        cmdbuf.beginRendering(rendering);
        cmdbuf.drawIndirect(state.lights->Handle(), 0, 1, 16);
        cmdbuf.endRendering();
        barrier(PS::eColorAttachmentOutput, AF::eColorAttachmentWrite, PS::eColorAttachmentOutput,
                AF::eColorAttachmentWrite | AF::eColorAttachmentRead);
    }
    if (step && !off) {
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *state.compute);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *state.layout, 0, writes);
        for (const u32 mode : {0u, 1u}) {
            // After the draw of the frame before, and the move before the making.
            barrier(PS::eComputeShader | PS::eVertexShader, AF::eShaderWrite, PS::eComputeShader,
                    AF::eShaderRead | AF::eShaderWrite);
            push.mode = mode;
            cmdbuf.pushConstants(*state.layout, all_stages, 0, sizeof(push), &push);
            cmdbuf.dispatch((mode == 0 ? Count : Made) / 64, 1, 1);
        }
        barrier(PS::eComputeShader, AF::eShaderWrite, PS::eVertexShader, AF::eShaderRead);
    }
    if (!off) {
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, *pipeline);
        vp.minDepth = 0.0f;
        vp.maxDepth = 1.0f;
        cmdbuf.setViewport(0, vp);
        cmdbuf.setScissor(0, whole);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, *state.layout, 0, writes);
        cmdbuf.pushConstants(*state.layout, all_stages, 0, sizeof(push), &push);
        cmdbuf.beginRendering(rendering);
        cmdbuf.draw(Count * 6, 1, 0, 0);
        cmdbuf.endRendering();
    }
    host.scheduler.GetDynamicState().Invalidate();
    const Render::Buffer* stream = &cache.GetStreamBuffer();
    for (const Bound& b : bound) {
        if (b.buffer != stream) {
            host.runtime.AccessBuffer(b.buffer, b.offset, b.size,
                                      PS::eComputeShader | PS::eVertexShader, AF::eShaderRead);
        }
    }
    dst->flags |= Render::ImageFlagBits::GpuModified;
    dst->flags &= ~Render::ImageFlagBits::Dirty;
}

} // Anonymous namespace

bool ReadySprites(Host& host, const Draw& draw) {
    if (EffectsQuality() != 1) {
        return false;
    }
    std::array<Render::Image*, GameTextures::SpriteKinds> arrays{};
    for (u32 kind = 0; kind < GameTextures::SpriteKinds; ++kind) {
        vk::ImageView view;
        arrays[kind] = SampledImage(host, GameTextures::SpriteBindings[kind], view);
        if (!arrays[kind]) {
            return false;
        }
    }
    GameTextures::UpdateSprites(host.instance, host.scheduler, host.runtime, arrays);
    DrawSparks(host, draw);
    return false;
}

namespace {

/// Copies the depth the water's shader reads (its texture 4, before the water writes its own)
/// for the powers' lights.
void CopyOpaqueDepth(Host& host) {
    static const bool lights_off = [] {
        const char* env = std::getenv("INFAMOUS_POWER_LIGHTS");
        return env && std::strtof(env, nullptr) <= 0.0f;
    }();
    if (lights_off || opaque_depth.noted) {
        return;
    }
    Input depth{};
    depth.image = SampledImage(host, 4, depth.view);
    if (!depth.image || !depth.IsDepth()) {
        return;
    }
    constexpr vk::Format format = vk::Format::eR32Sfloat;
    struct Push {
        float unused;
    };
    static FullscreenPass& pass = *[&] {
        auto* p = new FullscreenPass;
        p->Create(host.instance.GetDevice(), sizeof(Push), {vk::Filter::eNearest});
        return p;
    }();
    const vk::Device device = host.instance.GetDevice();
    const u32 width = depth.image->info.size.width;
    const u32 height = depth.image->info.size.height;
    if (opaque_depth.width != width || opaque_depth.height != height) {
        opaque_depth.view.reset();
        opaque_depth.image = Render::UniqueImage{device, host.instance.GetAllocator()};
        opaque_depth.image.device = device;
        opaque_depth.image.Create(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D,
            .format = format,
            .extent = {width, height, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .usage = vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eSampled,
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        opaque_depth.view = Check<"create opaque depth view">(device.createImageViewUnique({
            .image = opaque_depth.image,
            .viewType = vk::ImageViewType::e2D,
            .format = format,
            .subresourceRange = {.aspectMask = vk::ImageAspectFlagBits::eColor,
                                 .levelCount = 1,
                                 .layerCount = 1},
        }));
        opaque_depth.width = width;
        opaque_depth.height = height;
        LOG_INFO(Render_Vulkan, "Power lights: depth before the water kept, {}x{}", width, height);
    }
    host.scheduler.EndRendering();
    host.runtime.Transit(depth.image, depth.Layout(), vk::PipelineStageFlagBits2::eFragmentShader,
                         vk::AccessFlagBits2::eShaderRead);
    host.runtime.FlushBarriers();
    const auto cmdbuf = host.scheduler.CommandBuffer();
    using Stage = vk::PipelineStageFlagBits2;
    using Access = vk::AccessFlagBits2;
    const auto barrier = [&](vk::PipelineStageFlags2 from, vk::AccessFlags2 wrote,
                             vk::PipelineStageFlags2 to, vk::AccessFlags2 access,
                             vk::ImageLayout was, vk::ImageLayout now) {
        const vk::ImageMemoryBarrier2 b{
            .srcStageMask = from,
            .srcAccessMask = wrote,
            .dstStageMask = to,
            .dstAccessMask = access,
            .oldLayout = was,
            .newLayout = now,
            .image = opaque_depth.image,
            .subresourceRange = {.aspectMask = vk::ImageAspectFlagBits::eColor,
                                 .levelCount = 1,
                                 .layerCount = 1},
        };
        cmdbuf.pipelineBarrier2(
            vk::DependencyInfo{.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b});
    };
    barrier(Stage::eFragmentShader, {}, Stage::eColorAttachmentOutput, Access::eColorAttachmentWrite,
            vk::ImageLayout::eUndefined, vk::ImageLayout::eColorAttachmentOptimal);
    const vk::DescriptorImageInfo info{.sampler = *pass.samplers[0],
                                       .imageView = depth.view,
                                       .imageLayout = depth.Layout()};
    const vk::WriteDescriptorSet write{.dstBinding = 0,
                                       .descriptorCount = 1,
                                       .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                                       .pImageInfo = &info};
    const vk::RenderingAttachmentInfo attachment{
        .imageView = *opaque_depth.view,
        .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .loadOp = vk::AttachmentLoadOp::eDontCare,
        .storeOp = vk::AttachmentStoreOp::eStore,
    };
    const Push push{};
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics,
                        pass.Get(device, format, OPAQUE_DEPTH_FRAG, "opaque_depth.frag"));
    cmdbuf.setViewport(0, vk::Viewport{.width = static_cast<float>(width),
                                       .height = static_cast<float>(height),
                                       .maxDepth = 1.0f});
    cmdbuf.setScissor(0, vk::Rect2D{.extent = {width, height}});
    cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, *pass.layout, 0, write);
    cmdbuf.pushConstants(*pass.layout, vk::ShaderStageFlagBits::eFragment, 0, sizeof(push), &push);
    cmdbuf.beginRendering(vk::RenderingInfo{
        .renderArea = {.extent = {width, height}},
        .layerCount = 1,
        .colorAttachmentCount = 1,
        .pColorAttachments = &attachment,
    });
    cmdbuf.draw(3, 1, 0, 0);
    cmdbuf.endRendering();
    barrier(Stage::eColorAttachmentOutput, Access::eColorAttachmentWrite, Stage::eFragmentShader,
            Access::eShaderSampledRead, vk::ImageLayout::eColorAttachmentOptimal,
            vk::ImageLayout::eShaderReadOnlyOptimal);
    host.scheduler.GetDynamicState().Invalidate();
    opaque_depth.noted = true;
}

} // Anonymous namespace

vk::ImageView TakeSsrMirror() {
    return std::exchange(ssr_frame.ready, false) ? *ssr_frame.image_view : vk::ImageView{};
}

/// The full-size reflections, from the composite's own views of the quarter-size result (its
/// image 2) and the lit frame (image 3), so their channels are as the composite reads them.
/// INFAMOUS_SSR_MIRROR=0 leaves the game's.
bool ReadySsrMirror(Host& host, const Draw&) {
    static const bool off = [] {
        const char* env = std::getenv("INFAMOUS_SSR_MIRROR");
        return env && env[0] == '0';
    }();
    ssr_frame.ready = false;
    const bool view = std::exchange(ssr_frame.view_noted, false);
    const bool gb = std::exchange(gbuffer.gloss_noted, false);
    if (off || EffectsQuality() != 1) {
        return false;
    }
    static u32 told = 0;
    if (!view || !gb || host.ps.images.size() < 4) {
        if (told++ < 3) {
            LOG_INFO(Render_Vulkan, "Reflections: full size left out (trace {}, G-buffer {}, {} images)",
                     view, gb, host.ps.images.size());
        }
        return false;
    }
    struct Push {
        float f[38];
    };
    if (host.instance.MaxPushConstantsSize() < sizeof(Push)) {
        return false;
    }
    std::array<Input, 5> in{};
    in[0].image = SampledImage(host, 2, in[0].view);
    in[1].image = SampledImage(host, 3, in[1].view);
    in[2].image = SampledImage(host, 0, in[2].view);
    in[3] = {&host.texture_cache.GetImage(gbuffer.depth_id), gbuffer.depth_view};
    in[4] = {&host.texture_cache.GetImage(gbuffer.gloss_id), gbuffer.gloss_view};
    for (const Input& i : in) {
        if (!i.image) {
            return false;
        }
    }
    if (in[0].IsDepth() || in[1].IsDepth() || in[2].IsDepth() || !in[3].IsDepth() ||
        in[4].IsDepth()) {
        if (told++ < 3) {
            LOG_INFO(Render_Vulkan, "Reflections: full size left out (inputs' kinds)");
        }
        return false;
    }
    using S = FullscreenPass::Sampling;
    static FullscreenPass& pass = *[&] {
        auto* p = new FullscreenPass;
        constexpr auto clamp = vk::SamplerAddressMode::eClampToEdge;
        const std::array sampling{S{vk::Filter::eLinear, clamp}, S{vk::Filter::eNearest, clamp},
                                  S{vk::Filter::eNearest, clamp}, S{vk::Filter::eNearest, clamp},
                                  S{vk::Filter::eNearest, clamp}};
        p->Create(host.instance.GetDevice(), sizeof(Push), sampling);
        return p;
    }();
    constexpr vk::Format format = vk::Format::eR16G16B16A16Sfloat;
    const vk::Device device = host.instance.GetDevice();
    const u32 width = in[1].image->info.size.width;
    const u32 height = in[1].image->info.size.height;
    if (ssr_frame.width != width || ssr_frame.height != height) {
        ssr_frame.image_view.reset();
        ssr_frame.image = Render::UniqueImage{device, host.instance.GetAllocator()};
        ssr_frame.image.device = device;
        ssr_frame.image.Create(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D,
            .format = format,
            .extent = {width, height, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .usage = vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eSampled,
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        ssr_frame.image_view = Check<"create ssr mirror view">(device.createImageViewUnique({
            .image = ssr_frame.image,
            .viewType = vk::ImageViewType::e2D,
            .format = format,
            .subresourceRange = {.aspectMask = vk::ImageAspectFlagBits::eColor,
                                 .levelCount = 1,
                                 .layerCount = 1},
        }));
        ssr_frame.width = width;
        ssr_frame.height = height;
        LOG_INFO(Render_Vulkan, "Reflections: full size {}x{} from {}x{}", width, height,
                 in[0].image->info.size.width, in[0].image->info.size.height);
    }
    Push push{};
    std::memcpy(push.f, ssr_frame.view.data(), sizeof(ssr_frame.view));
    push.f[35] = 1.0f / width;
    push.f[36] = 1.0f / height;
    static const float mode = [] {
        const char* env = std::getenv("INFAMOUS_SSR_MIRROR");
        return env && env[0] == '2' ? 2.0f : 1.0f;
    }();
    push.f[37] = mode;

    host.scheduler.EndRendering();
    for (const Input& input : in) {
        host.runtime.Transit(input.image, input.Layout(), vk::PipelineStageFlagBits2::eFragmentShader,
                             vk::AccessFlagBits2::eShaderRead);
    }
    host.runtime.FlushBarriers();
    const auto cmdbuf = host.scheduler.CommandBuffer();
    using Stage = vk::PipelineStageFlagBits2;
    using Access = vk::AccessFlagBits2;
    const auto barrier = [&](vk::PipelineStageFlags2 from, vk::AccessFlags2 wrote,
                             vk::PipelineStageFlags2 to, vk::AccessFlags2 access,
                             vk::ImageLayout was, vk::ImageLayout now) {
        const vk::ImageMemoryBarrier2 b{
            .srcStageMask = from,
            .srcAccessMask = wrote,
            .dstStageMask = to,
            .dstAccessMask = access,
            .oldLayout = was,
            .newLayout = now,
            .image = ssr_frame.image,
            .subresourceRange = {.aspectMask = vk::ImageAspectFlagBits::eColor,
                                 .levelCount = 1,
                                 .layerCount = 1},
        };
        cmdbuf.pipelineBarrier2(
            vk::DependencyInfo{.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b});
    };
    barrier(Stage::eFragmentShader, {}, Stage::eColorAttachmentOutput, Access::eColorAttachmentWrite,
            vk::ImageLayout::eUndefined, vk::ImageLayout::eColorAttachmentOptimal);
    std::array<vk::DescriptorImageInfo, 5> infos{};
    std::array<vk::WriteDescriptorSet, 5> writes{};
    for (u32 i = 0; i < in.size(); ++i) {
        infos[i] = {.sampler = *pass.samplers[i], .imageView = in[i].view, .imageLayout = in[i].Layout()};
        writes[i] = {.dstBinding = i,
                     .descriptorCount = 1,
                     .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                     .pImageInfo = &infos[i]};
    }
    const vk::RenderingAttachmentInfo attachment{
        .imageView = *ssr_frame.image_view,
        .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .loadOp = vk::AttachmentLoadOp::eDontCare,
        .storeOp = vk::AttachmentStoreOp::eStore,
    };
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics,
                        pass.Get(device, format, SSR_MIRROR_FRAG, "ssr_mirror.frag"));
    cmdbuf.setViewport(0, vk::Viewport{.width = static_cast<float>(width),
                                       .height = static_cast<float>(height),
                                       .maxDepth = 1.0f});
    cmdbuf.setScissor(0, vk::Rect2D{.extent = {width, height}});
    cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, *pass.layout, 0, writes);
    cmdbuf.pushConstants(*pass.layout, vk::ShaderStageFlagBits::eFragment, 0, sizeof(push), &push);
    cmdbuf.beginRendering(vk::RenderingInfo{
        .renderArea = {.extent = {width, height}},
        .layerCount = 1,
        .colorAttachmentCount = 1,
        .pColorAttachments = &attachment,
    });
    cmdbuf.draw(3, 1, 0, 0);
    cmdbuf.endRendering();
    barrier(Stage::eColorAttachmentOutput, Access::eColorAttachmentWrite, Stage::eFragmentShader,
            Access::eShaderSampledRead, vk::ImageLayout::eColorAttachmentOptimal,
            vk::ImageLayout::eShaderReadOnlyOptimal);
    host.scheduler.GetDynamicState().Invalidate();
    ssr_frame.ready = true;
    return false;
}

bool ReadyWater(Host& host, const Draw&) {
    if (EffectsQuality() == 1) {
        GameTextures::EnsureWaves(host.instance, host.scheduler, host.runtime);
        CopyOpaqueDepth(host);
    }
    return false;
}

namespace {

/// The far sun shadow map as the last cascade's mask read it, for the volumetric fog.
struct SunShadow {
    bool noted = false;
    Input map{};
    std::array<float, 16> to_map{};
    bool has_camera = false;
    std::array<float, 3> camera{};
} sun_shadow;

} // Anonymous namespace

bool NoteSunShadow(Host& host, const Draw&) {
    sun_shadow.noted = false;
    if (EffectsQuality() != 1 || !ReadConstants(host.ps, 1, 32, sun_shadow.to_map)) {
        return false;
    }
    // A plain placing: scaled, turned and moved.
    const auto& m = sun_shadow.to_map;
    if (m[3] != 0.0f || m[7] != 0.0f || m[11] != 0.0f || m[15] != 1.0f) {
        return false;
    }
    sun_shadow.map.image = SampledImage(host, 3, sun_shadow.map.view);
    sun_shadow.noted = sun_shadow.map.image && sun_shadow.map.IsDepth();
    return false;
}

bool NoteRainMap(Host& host, const Draw& draw) {
    rain_frame.map = rain_frame.scene = false;
    sun_shadow.has_camera = ReadConstants(host.ps, 3, 48, sun_shadow.camera);
    if (!RainOn()) {
        return false;
    }
    std::array<float, 16> view{};  // Buffer 0, dwords 16-31.
    std::array<float, 16> to_map{}; // Buffer 1, dwords 32-47.
    std::array<float, 2> ripple{}; // Buffer 2, dwords 5, 6: 0 when it isn't raining.
    std::array<float, 3> camera{}; // Buffer 3, dwords 48-50.
    if (!ReadConstants(host.ps, 0, 16, view) || !ReadConstants(host.ps, 1, 32, to_map) ||
        !ReadConstants(host.ps, 2, 5, ripple) || !ReadConstants(host.ps, 3, 48, camera)) {
        return false;
    }
    const float strength = std::clamp(ripple[0] * 10.0f, 0.0f, 1.5f);
    {
        const float was = g_rain.load(std::memory_order_relaxed);
        g_rain.store(was + (std::min(strength, 1.0f) - was) * 0.02f, std::memory_order_relaxed);
    }
    static int logged = -1;
    if (const int now = strength > 0.0f; now != std::exchange(logged, now)) {
        LOG_INFO(Render_Vulkan, "Rain: strength {} (ripples {} {})", strength, ripple[0], ripple[1]);
    }
    if (!(strength > 0.0f) || draw.rt0_width == 0 || draw.rt0_height == 0) {
        return false;
    }
    // The rain falls straight down the map's z: its matrix only scales and moves.
    for (const u32 i : {1u, 2u, 3u, 4u, 6u, 7u, 8u, 9u, 11u}) {
        if (to_map[i] != 0.0f) {
            return false;
        }
    }
    rain_frame.depth.image = SampledImage(host, 1, rain_frame.depth.view);
    rain_frame.rain_map.image = SampledImage(host, 2, rain_frame.rain_map.view);
    if (!rain_frame.depth.image || !rain_frame.rain_map.image || !rain_frame.depth.IsDepth() ||
        !rain_frame.rain_map.IsDepth()) {
        return false;
    }
    auto& f = rain_frame.f;
    f[0] = 1.0f / draw.rt0_width;
    f[1] = 1.0f / draw.rt0_height;
    for (u32 i = 0; i < 3; ++i) {
        f[2 + i] = view[12 + i];
        f[5 + i] = view[i];
        f[8 + i] = view[4 + i];
        f[13 + i] = to_map[i * 5];
        f[16 + i] = to_map[12 + i];
        f[21 + i] = camera[i];
    }
    f[11] = view[15];
    f[12] = view[11];
    f[19] = strength;
    f[20] = g_effects_time.load(std::memory_order_relaxed);
    rain_frame.map = true;
    return false;
}

bool NoteRainScene(Host& host, const Draw& draw) {
    if (!rain_frame.map || rain_frame.scene) {
        return false;
    }
    Render::Image* target = host.color_target(host, 0);
    rain_frame.sky.image = SampledImage(host, 2, rain_frame.sky.view);
    if (!target || !rain_frame.sky.image || rain_frame.sky.image->info.resources.layers < 6 ||
        target->info.size.width != draw.rt0_width ||
        target->info.size.height != draw.rt0_height ||
        rain_frame.depth.image->info.size.width != draw.rt0_width ||
        rain_frame.depth.image->info.size.height != draw.rt0_height) {
        return false;
    }
    rain_frame.target = target;
    rain_frame.target_view = Render::ImageViewInfo{draw.regs.color_buffers[0]};
    rain_frame.export_map = PackedExportMap(draw);
    rain_frame.scene = true;
    return false;
}

bool RunRain(Host& host, const Draw&) {
    if (!rain_frame.map || !rain_frame.scene) {
        return false;
    }
    rain_frame.map = rain_frame.scene = false;
    struct Push {
        float f[25];
    };
    static_assert(sizeof(Push) <= 128);
    using S = FullscreenPass::Sampling;
    static FullscreenPass& pass = *[&] {
        auto* p = new FullscreenPass;
        constexpr auto clamp = vk::SamplerAddressMode::eClampToEdge;
        const std::array sampling{
            S{vk::Filter::eNearest, clamp},
            S{vk::Filter::eLinear, clamp, vk::CompareOp::eGreaterOrEqual},
            S{vk::Filter::eLinear, clamp},
        };
        p->Create(host.instance.GetDevice(), sizeof(Push), sampling, Blend::AlphaOverZeroAlpha);
        return p;
    }();
    Push push{};
    std::memcpy(push.f, rain_frame.f.data(), sizeof(rain_frame.f));
    std::memcpy(&push.f[24], &rain_frame.export_map, 4);
    pass.Draw(host, std::array{rain_frame.depth, rain_frame.rain_map, rain_frame.sky},
              *rain_frame.target, rain_frame.target_view,
              pass.Get(host.instance.GetDevice(), rain_frame.target_view.format, RAIN_FRAG,
                       "rain.frag", nullptr, vk::Format::eUndefined, nullptr, 0x7),
              &push, sizeof(push));
    return false;
}

namespace {

/// An image of our own a pass draws into, kept for the run.
struct OwnTarget {
    u32 width = 0, height = 0;
    Render::UniqueImage image;
    vk::UniqueImageView view;
};

/// The sun's light in the air (volumetric.frag) for a scene of `scene`'s size and `depth`; null:
/// no shadow map noted this frame.
vk::ImageView DrawVolume(Host& host, const Render::Image& scene, const Input& depth,
                         std::span<const float, 11> ray, float depth_bias, float depth_scale) {
    if (!std::exchange(sun_shadow.noted, false)) {
        return {};
    }
    struct Push {
        float f[31];
    };
    static_assert(sizeof(Push) <= 128);
    constexpr vk::Format format = vk::Format::eR16G16B16A16Sfloat;
    using S = FullscreenPass::Sampling;
    static FullscreenPass& pass = *[&] {
        auto* p = new FullscreenPass;
        constexpr auto clamp = vk::SamplerAddressMode::eClampToEdge;
        const std::array sampling{
            S{vk::Filter::eNearest, clamp},
            S{vk::Filter::eLinear, clamp, vk::CompareOp::eGreaterOrEqual},
        };
        p->Create(host.instance.GetDevice(), sizeof(Push), sampling);
        return p;
    }();
    static std::vector<std::unique_ptr<OwnTarget>>& targets =
        *new std::vector<std::unique_ptr<OwnTarget>>;
    const u32 width = std::max(1u, (scene.info.size.width + 1) / 2);
    const u32 height = std::max(1u, (scene.info.size.height + 1) / 2);
    const vk::Device device = host.instance.GetDevice();
    OwnTarget* target = nullptr;
    for (const auto& t : targets) {
        if (t->width == width && t->height == height) {
            target = t.get();
        }
    }
    if (!target) {
        auto t = std::make_unique<OwnTarget>();
        t->width = width;
        t->height = height;
        t->image = Render::UniqueImage{device, host.instance.GetAllocator()};
        t->image.device = device;
        t->image.Create(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D,
            .format = format,
            .extent = {width, height, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .usage = vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eSampled,
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        t->view = Check<"create volume view">(device.createImageViewUnique({
            .image = t->image,
            .viewType = vk::ImageViewType::e2D,
            .format = format,
            .subresourceRange = {.aspectMask = vk::ImageAspectFlagBits::eColor,
                                 .levelCount = 1,
                                 .layerCount = 1},
        }));
        target = targets.emplace_back(std::move(t)).get();
        LOG_INFO(Render_Vulkan, "Volumetric fog: {}x{}, shadow map {}x{}, camera {}", width, height,
                 sun_shadow.map.image->info.size.width, sun_shadow.map.image->info.size.height,
                 sun_shadow.has_camera);
    }
    Push push{};
    push.f[0] = 1.0f / width;
    push.f[1] = 1.0f / height;
    for (u32 i = 0; i < 9; ++i) {
        push.f[2 + i] = ray[(i / 3) * 4 + i % 3];
    }
    push.f[11] = depth_bias;
    push.f[12] = depth_scale;
    for (u32 row = 0; row < 3; ++row) {
        for (u32 i = 0; i < 4; ++i) {
            push.f[13 + row * 4 + i] = sun_shadow.to_map[i * 4 + row];
        }
    }
    push.f[25] = g_effects_time.load(std::memory_order_relaxed);
    for (u32 i = 0; i < 3; ++i) {
        push.f[26 + i] = sun_shadow.camera[i];
    }
    push.f[29] = sun_shadow.has_camera ? 1.0f / 75000.0f : 0.0f;
    push.f[30] = WeatherOn() ? g_rain.load(std::memory_order_relaxed) : 0.0f;

    host.scheduler.EndRendering();
    const std::array inputs{depth, sun_shadow.map};
    for (const Input& input : inputs) {
        host.runtime.Transit(input.image, input.Layout(), vk::PipelineStageFlagBits2::eFragmentShader,
                             vk::AccessFlagBits2::eShaderRead);
    }
    host.runtime.FlushBarriers();
    const auto cmdbuf = host.scheduler.CommandBuffer();
    const auto barrier = [&](vk::PipelineStageFlags2 from, vk::AccessFlags2 wrote,
                             vk::PipelineStageFlags2 to, vk::AccessFlags2 access,
                             vk::ImageLayout was, vk::ImageLayout now) {
        const vk::ImageMemoryBarrier2 b{
            .srcStageMask = from,
            .srcAccessMask = wrote,
            .dstStageMask = to,
            .dstAccessMask = access,
            .oldLayout = was,
            .newLayout = now,
            .image = target->image,
            .subresourceRange = {.aspectMask = vk::ImageAspectFlagBits::eColor,
                                 .levelCount = 1,
                                 .layerCount = 1},
        };
        cmdbuf.pipelineBarrier2(
            vk::DependencyInfo{.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b});
    };
    using Stage = vk::PipelineStageFlagBits2;
    using Access = vk::AccessFlagBits2;
    barrier(Stage::eFragmentShader, {}, Stage::eColorAttachmentOutput, Access::eColorAttachmentWrite,
            vk::ImageLayout::eUndefined, vk::ImageLayout::eColorAttachmentOptimal);
    std::array<vk::DescriptorImageInfo, 2> infos{};
    std::array<vk::WriteDescriptorSet, 2> writes{};
    for (u32 i = 0; i < inputs.size(); ++i) {
        infos[i] = {.sampler = *pass.samplers[i],
                    .imageView = inputs[i].view,
                    .imageLayout = inputs[i].Layout()};
        writes[i] = {.dstBinding = i,
                     .descriptorCount = 1,
                     .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                     .pImageInfo = &infos[i]};
    }
    const vk::RenderingAttachmentInfo attachment{
        .imageView = *target->view,
        .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .loadOp = vk::AttachmentLoadOp::eDontCare,
        .storeOp = vk::AttachmentStoreOp::eStore,
    };
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics,
                        pass.Get(device, format, VOLUMETRIC_FRAG, "volumetric.frag"));
    cmdbuf.setViewport(0, vk::Viewport{.width = static_cast<float>(width),
                                       .height = static_cast<float>(height),
                                       .maxDepth = 1.0f});
    cmdbuf.setScissor(0, vk::Rect2D{.extent = {width, height}});
    cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, *pass.layout, 0, writes);
    cmdbuf.pushConstants(*pass.layout, vk::ShaderStageFlagBits::eFragment, 0, sizeof(push), &push);
    cmdbuf.beginRendering(vk::RenderingInfo{
        .renderArea = {.extent = {width, height}},
        .layerCount = 1,
        .colorAttachmentCount = 1,
        .pColorAttachments = &attachment,
    });
    cmdbuf.draw(3, 1, 0, 0);
    cmdbuf.endRendering();
    barrier(Stage::eColorAttachmentOutput, Access::eColorAttachmentWrite, Stage::eFragmentShader,
            Access::eShaderSampledRead, vk::ImageLayout::eColorAttachmentOptimal,
            vk::ImageLayout::eShaderReadOnlyOptimal);
    // The game's draws bind their own state: nothing may be taken as still bound.
    host.scheduler.GetDynamicState().Invalidate();
    return *target->view;
}

} // Anonymous namespace

bool RunSceneFog(Host& host, const Draw& draw) {
    if (RainOn()) {
        NoteRainScene(host, draw);
    }
    struct Push {
        float f[40];
    };
    static u32 refused = 0, logged = 0;
    // Checked before the pass is made: its layout needs them.
    if (host.instance.MaxPushConstantsSize() < sizeof(Push)) {
        LeftToGame(refused, "scene_fog", "push constants {} bytes, {} needed",
                   host.instance.MaxPushConstantsSize(), sizeof(Push));
        return false;
    }
    // By the game's samplers: sampler 0 (depth, the target) and 1 (the shafts, the sky cube),
    // each point or bilinear.
    static std::array<FullscreenPass*, 4>& passes = *[&] {
        auto* p = new std::array<FullscreenPass*, 4>{};
        for (u32 i = 0; i < 4; ++i) {
            const vk::Filter f0 = (i & 1) ? vk::Filter::eLinear : vk::Filter::eNearest;
            const vk::Filter f1 = (i & 2) ? vk::Filter::eLinear : vk::Filter::eNearest;
            (*p)[i] = new FullscreenPass;
            (*p)[i]->Create(host.instance.GetDevice(), sizeof(Push),
                            {f0, f1, f1, f0, vk::Filter::eNearest});
        }
        return p;
    }();
    // The ray's layout is that vertex shader's.
    if (host.vs.pgm_hash != 0x36d2821f) {
        LeftToGame(refused, "scene_fog", "vertex shader {:#x}", host.vs.pgm_hash);
        return false;
    }
    Render::Image* dst = Target(host, draw, "scene_fog", refused);
    std::array<Input, 3> in{};
    if (!dst || !Inputs(host, dst, in, "scene_fog", refused)) {
        return false;
    }
    vk::ImageView before_view{};
    if (SampledImage(host, 3, before_view) != dst || dst->info.resources.levels != 1 ||
        dst->info.resources.layers != 1 || dst->info.num_samples != 1 || dst->info.props.is_depth) {
        LeftToGame(refused, "scene_fog", "input 3 not the target (one mip, one layer)");
        return false;
    }
    // The sky cube as the shader takes it: a 2D array view of its 6 faces.
    const auto& cube_desc = host.ps.images[2];
    const Render::ImageViewInfo cube_view{cube_desc.GetSharp(host.ps), cube_desc};
    const bool cube_array = cube_view.type == AmdGpu::ImageType::Color2DArray ||
                            cube_view.type == AmdGpu::ImageType::Cube;
    if (!in[0].IsDepth() || !SameSize(*in[0].image, *dst) || in[1].IsDepth() ||
        in[2].IsDepth() || !cube_array || cube_view.range.extent.layers < 6) {
        LeftToGame(refused, "scene_fog",
                   "inputs: depth {} {}x{}, shafts {}, sky {} view {} of {} layers",
                   in[0].IsDepth(), in[0].image->info.size.width, in[0].image->info.size.height,
                   vk::to_string(in[1].image->info.pixel_format),
                   vk::to_string(in[2].image->info.pixel_format), u32(cube_view.type),
                   cube_view.range.extent.layers);
        return false;
    }
    // The shafts' occlusion (P457) is an R8 image at an eighth of the target's size. In play
    // (11-17) the image found at its address was 1x1: sampled as if it were the shafts, it let
    // the light toward the sun through everywhere, near surfaces included, and the scene came
    // out washed in the sky's colour (blue at night). Any other shape is left to the game.
    const auto& shafts_info = in[1].image->info;
    const auto eighth = [](u32 target, u32 shafts) {
        return shafts * 8 + 8 > target && shafts * 8 < target + 8;
    };
    // The game's own P468 binds that same 1x1 RGBA8 texture in those frames (Ctrl+F12 trace,
    // 11-17), so the inputs match; why the pass reads it otherwise is still open.
    // With the sun's shadows along the ray the shafts aren't read.
    if (!sun_shadow.noted && (shafts_info.pixel_format != vk::Format::eR8Unorm ||
        !eighth(dst->info.size.width, shafts_info.size.width) ||
        !eighth(dst->info.size.height, shafts_info.size.height))) {
        const auto shafts_sharp = host.ps.images[1].GetSharp(host.ps);
        // A 1x1 RGBA8 texture shows up there in some frames (11-17), where the game's own draw
        // (Ctrl+F12 trace, P468) is to be compared with what the pass resolved: each input as
        // found, and the shafts image's state (written by the GPU, a target, to be rebound).
        static u32 described = 0;
        if (described < 4 && shafts_info.size.width == 1 && shafts_info.size.height == 1) {
            ++described;
            std::string inputs;
            for (u32 i = 0; i < 3; ++i) {
                const auto& info = in[i].image->info;
                inputs += fmt::format("{}{} {:#x} {}x{} {}", i ? "; " : "", i, info.guest_address,
                                      info.size.width, info.size.height,
                                      vk::to_string(info.pixel_format));
            }
            const Render::Image& shafts_image = *in[1].image;
            LOG_INFO(Render_Vulkan,
                     "Host pass scene_fog: 1x1 shafts: inputs {}; 3 the target {:#x}; shafts "
                     "GPU-written {}, dirty {}, render target {}, to rebind {}",
                     inputs, dst->info.guest_address,
                     True(shafts_image.flags & Render::ImageFlagBits::GpuModified),
                     True(shafts_image.flags & Render::ImageFlagBits::Dirty),
                     u32{shafts_image.usage.render_target}, u32{shafts_image.binding.needs_rebind});
        }
        LeftToGame(refused, "scene_fog", "shafts {}x{} {} at {:#x} (T# {}x{}), target {}x{}",
                   shafts_info.size.width, shafts_info.size.height,
                   vk::to_string(shafts_info.pixel_format), shafts_sharp.Address(),
                   u32(shafts_sharp.width) + 1, u32(shafts_sharp.height) + 1, dst->info.size.width,
                   dst->info.size.height);
        return false;
    }
    if (host.ps.samplers.size() != 2) {
        LeftToGame(refused, "scene_fog", "{} samplers", host.ps.samplers.size());
        return false;
    }
    const AmdGpu::Sampler s0 = host.ps.samplers[0].GetSharp(host.ps);
    const AmdGpu::Sampler s1 = host.ps.samplers[1].GetSharp(host.ps);
    const auto clamped = [](const AmdGpu::Sampler& ss) {
        return ss.clamp_x == AmdGpu::ClampMode::ClampLastTexel &&
               ss.clamp_y == AmdGpu::ClampMode::ClampLastTexel;
    };
    const auto linear = [](const AmdGpu::Sampler& ss) {
        return ss.xy_min_filter != AmdGpu::Filter::Point ||
               ss.xy_mag_filter != AmdGpu::Filter::Point;
    };
    if (!clamped(s0) || !clamped(s1)) {
        LeftToGame(refused, "scene_fog", "samplers not clamped to the edge");
        return false;
    }
    const s32 ray_buffer = RayBuffer(host);
    std::array<float, 25> c0{};
    std::array<float, 2> c1{};
    std::array<float, 11> ray{};
    if (ray_buffer < 0 || !ReadConstants(host.ps, 0, 0, c0) || !ReadConstants(host.ps, 1, 0, c1) ||
        !ReadConstants(host.vs, static_cast<u32>(ray_buffer), 32, ray)) {
        LeftToGame(refused, "scene_fog", "constants not read (ray buffer {})", ray_buffer);
        return false;
    }
    Push push{};
    push.f[0] = 1.0f / draw.rt0_width;
    push.f[1] = 1.0f / draw.rt0_height;
    const u32 map = PackedExportMap(draw);
    std::memcpy(&push.f[2], &map, 4);
    std::memcpy(&push.f[3], c0.data(), sizeof(c0));
    std::memcpy(&push.f[28], c1.data(), sizeof(c1));
    for (u32 i = 0; i < 9; ++i) {
        push.f[30 + i] = ray[(i / 3) * 4 + i % 3];
        view_rays.r[i] = push.f[30 + i];
    }
    if (!std::exchange(view_rays.valid, true)) {
        LOG_INFO(Render_Vulkan, "Ambient occlusion: camera rays from the fog, its depth terms {} {}",
                 c1[0], c1[1]);
    }
    const auto& before_desc = host.ps.images[3];
    const Render::ImageViewInfo before_info{before_desc.GetSharp(host.ps), before_desc};
    if (before_info.format != dst->info.pixel_format) {
        LeftToGame(refused, "scene_fog", "target read as {}", vk::to_string(before_info.format));
        return false;
    }
    const AmdGpu::CompMapping before_mapping = before_info.mapping;
    const vk::ImageView volume = DrawVolume(host, *dst, in[0], ray, c1[0], c1[1]);
    push.f[39] = volume ? 1.0f : 0.0f;
    const vk::ImageView copy_view = CopyTarget(host, *dst, before_mapping);
    const u32 variant = (linear(s0) ? 1u : 0u) | (linear(s1) ? 2u : 0u);
    const Render::ImageViewInfo view{draw.regs.color_buffers[0]};
    LogOnce(logged, "scene_fog", draw, *dst, map,
            fmt::format(", shafts {}x{}, sky {}x{}, samplers {} {}, target read as {}{}{}{}, "
                        "ray buffer {}",
                        in[1].image->info.size.width, in[1].image->info.size.height,
                        in[2].image->info.size.width, in[2].image->info.size.height,
                        linear(s0) ? "bilinear" : "point", linear(s1) ? "bilinear" : "point",
                        u32(before_mapping.r), u32(before_mapping.g), u32(before_mapping.b),
                        u32(before_mapping.a), ray_buffer));
    FullscreenPass& pass = *passes[variant];
    pass.Draw(host,
              std::array{in[0], in[1], in[2], Input{nullptr, copy_view},
                         Input{nullptr, volume ? volume : copy_view}},
              *dst, view,
              pass.Get(host.instance.GetDevice(), view.format, SCENE_FOG_FRAG, "scene_fog.frag"),
              &push, sizeof(push));
    return true;
}

bool RunAaBlend(Host& host, const Draw& draw) {
    struct Push {
        float f[6];
    };
    static FullscreenPass& pass = *[&] {
        auto* p = new FullscreenPass;
        p->Create(host.instance.GetDevice(), sizeof(Push),
                  {vk::Filter::eLinear, vk::Filter::eNearest, vk::Filter::eLinear,
                   vk::Filter::eNearest, vk::Filter::eLinear});
        return p;
    }();
    static u32 refused = 0, logged = 0;
    Render::Image* dst = Target(host, draw, "aa_blend", refused);
    std::array<Input, 3> in{};
    if (!dst || !Inputs(host, dst, in, "aa_blend", refused)) {
        return false;
    }
    // Target 1 takes the blended motion's length (R16F, the size of target 0).
    Render::Image* dst1 = host.color_target(host, 1);
    if (!dst1 || dst1 == dst || !SameSize(*dst1, *dst) ||
        dst1->info.pixel_format != vk::Format::eR16Sfloat || host.regs.color_buffers[2]) {
        LeftToGame(refused, "aa_blend", "target 1 {}",
                   dst1 ? fmt::format("{}x{} {}", dst1->info.size.width, dst1->info.size.height,
                                      vk::to_string(dst1->info.pixel_format))
                        : std::string{"not found"});
        return false;
    }
    // The weights (P514), the motion vectors and the colour, all the target's size.
    const bool shapes = SameSize(*in[0].image, *dst) && SameSize(*in[1].image, *dst) &&
                        SameSize(*in[2].image, *dst) && !in[0].IsDepth() && !in[1].IsDepth() &&
                        !in[2].IsDepth() &&
                        in[1].image->info.pixel_format == vk::Format::eR16G16Sfloat;
    if (!shapes) {
        LeftToGame(refused, "aa_blend", "inputs {}x{} {}, {}x{} {}, {}x{} {}",
                   in[0].image->info.size.width, in[0].image->info.size.height,
                   vk::to_string(in[0].image->info.pixel_format), in[1].image->info.size.width,
                   in[1].image->info.size.height, vk::to_string(in[1].image->info.pixel_format),
                   in[2].image->info.size.width, in[2].image->info.size.height,
                   vk::to_string(in[2].image->info.pixel_format));
        return false;
    }
    // The game's samplers: 0 bilinear, 1 point, 2 bilinear, all clamped to the edge.
    if (host.ps.samplers.size() != 3) {
        LeftToGame(refused, "aa_blend", "{} samplers", host.ps.samplers.size());
        return false;
    }
    for (u32 i = 0; i < 3; ++i) {
        const AmdGpu::Sampler s = host.ps.samplers[i].GetSharp(host.ps);
        const bool linear =
            s.xy_min_filter != AmdGpu::Filter::Point || s.xy_mag_filter != AmdGpu::Filter::Point;
        const bool clamped = s.clamp_x == AmdGpu::ClampMode::ClampLastTexel &&
                             s.clamp_y == AmdGpu::ClampMode::ClampLastTexel;
        if (!clamped || linear != (i != 1)) {
            LeftToGame(refused, "aa_blend", "sampler {} {}, {}", i,
                       linear ? "bilinear" : "point", clamped ? "clamped" : "not clamped");
            return false;
        }
    }
    std::array<float, 2> step{};
    if (!ReadConstants(host.ps, 0, 16, step)) {
        LeftToGame(refused, "aa_blend", "constants not read");
        return false;
    }
    Push push{};
    push.f[0] = 1.0f / draw.rt0_width;
    push.f[1] = 1.0f / draw.rt0_height;
    const u32 map = PackedExportMap(draw);
    std::memcpy(&push.f[2], &map, 4);
    const AmdGpu::CompMapping swizzle1 = draw.regs.color_buffers[1].Swizzle();
    u32 map1 = 0;
    for (u32 i = 0; i < 4; ++i) {
        map1 |= swizzle1.Map(i) << (i * 8);
    }
    std::memcpy(&push.f[3], &map1, 4);
    push.f[4] = step[0];
    push.f[5] = step[1];
    const Render::ImageViewInfo view{draw.regs.color_buffers[0]};
    const Render::ImageViewInfo view1{draw.regs.color_buffers[1]};
    if (logged < 2) {
        // Each input's channel select and view, and the targets' formats and swizzles.
        std::string inputs;
        for (u32 i = 0; i < 3; ++i) {
            const auto sharp = host.ps.images[i].GetSharp(host.ps);
            const Render::ImageViewInfo info{sharp, host.ps.images[i]};
            const AmdGpu::CompMapping sel = sharp.DstSelect();
            inputs += fmt::format("{}{}: dst_sel {}{}{}{} view {}{}{}{} {} image {}", i ? "; " : "",
                                  i, u32(sel.r), u32(sel.g), u32(sel.b), u32(sel.a),
                                  u32(info.mapping.r), u32(info.mapping.g), u32(info.mapping.b),
                                  u32(info.mapping.a), vk::to_string(info.format),
                                  vk::to_string(in[i].image->info.pixel_format));
        }
        for (u32 cb = 0; cb < 2; ++cb) {
            const auto& c = draw.regs.color_buffers[cb];
            const AmdGpu::CompMapping sw = c.Swizzle();
            inputs += fmt::format("; target {}: data {} number {} conversion {} swizzle {}{}{}{}",
                                  cb, u32(c.GetDataFmt()), u32(c.GetNumberFmt()),
                                  u32(c.GetNumberConversion()), u32(sw.r), u32(sw.g), u32(sw.b),
                                  u32(sw.a));
        }
        LOG_INFO(Render_Vulkan, "Host pass aa_blend: {}", inputs);
    }
    LogOnce(logged, "aa_blend", draw, *dst, map,
            fmt::format(", target 1 {} export map {:#010x}, step {} {}",
                        vk::to_string(dst1->info.pixel_format), map1, step[0], step[1]));
    pass.Draw(host, std::array{in[0], in[1], in[1], in[2], in[2]}, *dst, view,
              pass.Get(host.instance.GetDevice(), view.format, AA_BLEND_FRAG, "aa_blend.frag",
                       nullptr, view1.format),
              &push, sizeof(push), dst1, &view1);
    return true;
}

/// The game's draw's stencil test and writes, for a native pass to bind its depth-stencil target
/// and do the same: only the plain case (one state for both faces, no depth test, no stencil
/// clear, one reference for the test and the replace); false (logged) for others. Nothing set
/// when the draw doesn't use the stencil.
struct GameStencil {
    std::optional<FullscreenPass::Stencil> stencil;
    Render::Image* image = nullptr;
    std::optional<Render::ImageViewInfo> view;
};

static bool TakeGameStencil(Host& host, const Draw& draw, std::string_view name, u32& refused,
                            GameStencil& out) {
    const auto& regs = draw.regs;
    if (regs.depth_control.stencil_enable && regs.depth_buffer.StencilValid()) {
        const auto& ref = regs.stencil_ref_front;
        const auto& sc = regs.stencil_control;
        const auto uses = [&](AmdGpu::StencilFunc op) {
            return sc.stencil_fail_front == op || sc.stencil_zpass_front == op ||
                   sc.stencil_zfail_front == op;
        };
        const bool op_val = uses(AmdGpu::StencilFunc::ReplaceOp);
        const bool test_val = uses(AmdGpu::StencilFunc::ReplaceTest) ||
                              regs.depth_control.stencil_ref_func != AmdGpu::CompareFunc::Always;
        const bool plain =
            !regs.depth_control.backface_enable && !regs.depth_control.depth_enable &&
            !regs.depth_render_control.stencil_clear_enable && !regs.depth_view.stencil_read_only &&
            !(op_val && test_val && ref.stencil_op_val != ref.stencil_test_val);
        if (!plain) {
            LeftToGame(refused, name,
                       "stencil: func {} test {:#x} mask {:#x} write {:#x} op {:#x}, ops {}/{}/{}, "
                       "back {}, depth {}, clear {}",
                       u32(regs.depth_control.stencil_ref_func), ref.stencil_test_val,
                       ref.stencil_mask, ref.stencil_write_mask, ref.stencil_op_val,
                       u32(sc.stencil_fail_front), u32(sc.stencil_zpass_front),
                       u32(sc.stencil_zfail_front), u32{regs.depth_control.backface_enable},
                       u32{regs.depth_control.depth_enable},
                       u32{regs.depth_render_control.stencil_clear_enable});
            return false;
        }
        const auto htile = regs.depth_htile_data_base.GetAddress();
        Render::TextureCache::ImageDesc desc{regs.depth_buffer, regs.depth_view,
                                             regs.depth_control, htile, host.db_extent};
        const Render::ImageId id = host.texture_cache.FindImage(desc);
        if (!id) {
            LeftToGame(refused, name, "depth-stencil target not found");
            return false;
        }
        out.image = &host.texture_cache.GetImage(id);
        out.view.emplace(regs.depth_buffer, regs.depth_view, regs.depth_control);
        out.stencil = FullscreenPass::Stencil{
            .format = out.image->info.pixel_format,
            .face =
                {
                    .failOp = LiverpoolToVK::StencilOp(sc.stencil_fail_front),
                    .passOp = LiverpoolToVK::StencilOp(sc.stencil_zpass_front),
                    .depthFailOp = LiverpoolToVK::StencilOp(sc.stencil_zfail_front),
                    .compareOp = LiverpoolToVK::CompareOp(regs.depth_control.stencil_ref_func),
                    .compareMask = ref.stencil_mask,
                    .writeMask = ref.stencil_write_mask,
                    .reference = op_val ? ref.stencil_op_val : ref.stencil_test_val,
                },
        };
    }
    return true;
}

bool RunAaEdges(Host& host, const Draw& draw) {
    struct Push {
        float f[5];
    };
    static FullscreenPass& pass = *[&] {
        auto* p = new FullscreenPass;
        p->Create(host.instance.GetDevice(), sizeof(Push), {vk::Filter::eNearest});
        return p;
    }();
    static u32 refused = 0, logged = 0;
    const auto& regs = draw.regs;
    // The game's draw marks the edge pixels in the stencil for the weights' draw to test; the
    // native pass marks them the same way.
    GameStencil game_stencil;
    if (!TakeGameStencil(host, draw, "aa_edges", refused, game_stencil)) {
        return false;
    }
    auto& stencil = game_stencil.stencil;
    Render::Image* stencil_image = game_stencil.image;
    auto& stencil_view = game_stencil.view;
    Render::Image* dst = Target(host, draw, "aa_edges", refused);
    std::array<Input, 1> in{};
    if (!dst || !Inputs(host, dst, in, "aa_edges", refused)) {
        return false;
    }
    if (!SameSize(*in[0].image, *dst) || in[0].IsDepth() || regs.color_buffers[1]) {
        LeftToGame(refused, "aa_edges", "picture {}x{} {}, target {}x{}{}",
                   in[0].image->info.size.width, in[0].image->info.size.height,
                   vk::to_string(in[0].image->info.pixel_format), dst->info.size.width,
                   dst->info.size.height, regs.color_buffers[1] ? ", a second target" : "");
        return false;
    }
    if (host.ps.samplers.size() != 1) {
        LeftToGame(refused, "aa_edges", "{} samplers", host.ps.samplers.size());
        return false;
    }
    const AmdGpu::Sampler s = host.ps.samplers[0].GetSharp(host.ps);
    if (s.xy_min_filter != AmdGpu::Filter::Point || s.xy_mag_filter != AmdGpu::Filter::Point ||
        s.clamp_x != AmdGpu::ClampMode::ClampLastTexel ||
        s.clamp_y != AmdGpu::ClampMode::ClampLastTexel) {
        LeftToGame(refused, "aa_edges", "sampler not point and clamped");
        return false;
    }
    // The texel step: the vertex shader's second buffer, dwords 16 and 17.
    std::array<float, 2> step{};
    if (host.vs.pgm_hash != 0xb9758f18 || !ReadConstants(host.vs, 1, 16, step)) {
        LeftToGame(refused, "aa_edges", "vertex shader {:#x} or its step not read",
                   host.vs.pgm_hash);
        return false;
    }
    Push push{};
    push.f[0] = 1.0f / draw.rt0_width;
    push.f[1] = 1.0f / draw.rt0_height;
    const u32 map = PackedExportMap(draw);
    std::memcpy(&push.f[2], &map, 4);
    push.f[3] = step[0];
    push.f[4] = step[1];
    const Render::ImageViewInfo view{draw.regs.color_buffers[0]};
    LogOnce(logged, "aa_edges", draw, *dst, map,
            fmt::format(", step {} {}{}", step[0], step[1],
                        stencil ? fmt::format(", stencil {} compare {} ops {}/{}/{} ref {:#x} "
                                              "mask {:#x} write {:#x}",
                                              vk::to_string(stencil->format),
                                              vk::to_string(stencil->face.compareOp),
                                              vk::to_string(stencil->face.failOp),
                                              vk::to_string(stencil->face.passOp),
                                              vk::to_string(stencil->face.depthFailOp),
                                              stencil->face.reference,
                                              stencil->face.compareMask,
                                              stencil->face.writeMask)
                                : std::string{}));
    pass.Draw(host, in, *dst, view,
              pass.Get(host.instance.GetDevice(), view.format, AA_EDGES_FRAG, "aa_edges.frag",
                       nullptr, vk::Format::eUndefined, stencil ? &*stencil : nullptr),
              &push, sizeof(push), nullptr, nullptr, stencil_image,
              stencil_view ? &*stencil_view : nullptr);
    return true;
}

bool RunAaWeights(Host& host, const Draw& draw) {
    struct Push {
        float f[11];
    };
    static FullscreenPass& pass = *[&] {
        auto* p = new FullscreenPass;
        p->Create(host.instance.GetDevice(), sizeof(Push),
                  {vk::Filter::eLinear, vk::Filter::eLinear, vk::Filter::eLinear});
        return p;
    }();
    static u32 refused = 0, logged = 0;
    // The game's draw writes only the pixels aa_edges marked in the stencil.
    GameStencil game_stencil;
    if (!TakeGameStencil(host, draw, "aa_weights", refused, game_stencil)) {
        return false;
    }
    Render::Image* dst = Target(host, draw, "aa_weights", refused);
    if (!dst || draw.regs.color_buffers[1]) {
        return false;
    }
    // Input 0 is the target itself (the edges), read from a copy taken before the draw; 1 and 2
    // are the 160x560 RG8 and 64x16 R8 tables.
    vk::ImageView edges_view{};
    std::array<Input, 2> tables{};
    tables[0].image = SampledImage(host, 1, tables[0].view);
    tables[1].image = SampledImage(host, 2, tables[1].view);
    const auto size_is = [](const Render::Image* image, u32 w, u32 h) {
        return image && image->info.size.width == w && image->info.size.height == h &&
               !image->info.props.is_depth;
    };
    if (SampledImage(host, 0, edges_view) != dst || dst->info.resources.levels != 1 ||
        dst->info.resources.layers != 1 || !size_is(tables[0].image, 160, 560) ||
        !size_is(tables[1].image, 64, 16)) {
        LeftToGame(refused, "aa_weights", "inputs not the target and the 160x560 and 64x16 tables");
        return false;
    }
    const auto& edges_desc = host.ps.images[0];
    const Render::ImageViewInfo edges_info{edges_desc.GetSharp(host.ps), edges_desc};
    if (edges_info.format != dst->info.pixel_format) {
        LeftToGame(refused, "aa_weights", "target read as {}", vk::to_string(edges_info.format));
        return false;
    }
    if (host.ps.samplers.size() != 1) {
        LeftToGame(refused, "aa_weights", "{} samplers", host.ps.samplers.size());
        return false;
    }
    const AmdGpu::Sampler s = host.ps.samplers[0].GetSharp(host.ps);
    if (s.xy_min_filter == AmdGpu::Filter::Point || s.xy_mag_filter == AmdGpu::Filter::Point ||
        s.clamp_x != AmdGpu::ClampMode::ClampLastTexel ||
        s.clamp_y != AmdGpu::ClampMode::ClampLastTexel) {
        LeftToGame(refused, "aa_weights", "sampler not bilinear and clamped");
        return false;
    }
    std::array<float, 8> c{};
    if (!ReadConstants(host.ps, 0, 12, c)) {
        LeftToGame(refused, "aa_weights", "constants not read");
        return false;
    }
    Push push{};
    push.f[0] = 1.0f / draw.rt0_width;
    push.f[1] = 1.0f / draw.rt0_height;
    const u32 map = PackedExportMap(draw);
    std::memcpy(&push.f[2], &map, 4);
    std::memcpy(&push.f[3], c.data(), sizeof(c));
    const vk::ImageView copy_view = CopyTarget(host, *dst, edges_info.mapping);
    const Render::ImageViewInfo view{draw.regs.color_buffers[0]};
    const auto& stencil = game_stencil.stencil;
    LogOnce(logged, "aa_weights", draw, *dst, map,
            fmt::format(", constants {} {} {} {} {} {} {} {}{}", c[0], c[1], c[2], c[3], c[4],
                        c[5], c[6], c[7],
                        stencil ? fmt::format(", stencil compare {} ops {}/{}/{} ref {:#x} "
                                              "mask {:#x} write {:#x}",
                                              vk::to_string(stencil->face.compareOp),
                                              vk::to_string(stencil->face.failOp),
                                              vk::to_string(stencil->face.passOp),
                                              vk::to_string(stencil->face.depthFailOp),
                                              stencil->face.reference,
                                              stencil->face.compareMask,
                                              stencil->face.writeMask)
                                : std::string{", no stencil"}));
    pass.Draw(host, std::array{Input{nullptr, copy_view}, tables[0], tables[1]}, *dst, view,
              pass.Get(host.instance.GetDevice(), view.format, AA_WEIGHTS_FRAG, "aa_weights.frag",
                       nullptr, vk::Format::eUndefined, stencil ? &*stencil : nullptr),
              &push, sizeof(push), nullptr, nullptr, game_stencil.image,
              game_stencil.view ? &*game_stencil.view : nullptr);
    return true;
}

bool RunFinalCopy(Host& host, const Draw& draw) {
    struct Push {
        float f[3];
    };
    static FullscreenPass& pass = *[&] {
        auto* p = new FullscreenPass;
        p->Create(host.instance.GetDevice(), sizeof(Push), {vk::Filter::eLinear});
        return p;
    }();
    static u32 refused = 0, logged = 0;
    Render::Image* dst = Target(host, draw, "final_copy", refused);
    std::array<Input, 1> in{};
    if (!dst || !Inputs(host, dst, in, "final_copy", refused)) {
        return false;
    }
    if (in[0].IsDepth() || draw.regs.color_buffers[1] || host.ps.samplers.size() != 1) {
        LeftToGame(refused, "final_copy", "input, targets or samplers not as the game's");
        return false;
    }
    const AmdGpu::Sampler s = host.ps.samplers[0].GetSharp(host.ps);
    if (s.xy_min_filter == AmdGpu::Filter::Point || s.xy_mag_filter == AmdGpu::Filter::Point ||
        s.clamp_x != AmdGpu::ClampMode::ClampLastTexel ||
        s.clamp_y != AmdGpu::ClampMode::ClampLastTexel) {
        LeftToGame(refused, "final_copy", "sampler not bilinear and clamped");
        return false;
    }
    Push push{};
    push.f[0] = 1.0f / draw.rt0_width;
    push.f[1] = 1.0f / draw.rt0_height;
    const u32 map = PackedExportMap(draw);
    std::memcpy(&push.f[2], &map, 4);
    const Render::ImageViewInfo view{draw.regs.color_buffers[0]};
    LogOnce(logged, "final_copy", draw, *dst, map,
            fmt::format(", from {}x{} {}", in[0].image->info.size.width,
                        in[0].image->info.size.height,
                        vk::to_string(in[0].image->info.pixel_format)));
    pass.Draw(host, in, *dst, view,
              pass.Get(host.instance.GetDevice(), view.format, FINAL_COPY_FRAG, "final_copy.frag"),
              &push, sizeof(push));
    return true;
}

bool RunCameraMotion(Host& host, const Draw& draw) {
    if (RainOn()) {
        RunRain(host, draw);
    }
    struct Push {
        float f[14];
    };
    static FullscreenPass& pass = *[&] {
        auto* p = new FullscreenPass;
        p->Create(host.instance.GetDevice(), sizeof(Push), {vk::Filter::eNearest});
        return p;
    }();
    static u32 refused = 0, logged = 0;
    Render::Image* dst = Target(host, draw, "camera_motion", refused);
    std::array<Input, 1> in{};
    if (!dst || !Inputs(host, dst, in, "camera_motion", refused)) {
        return false;
    }
    // Written as x, y: only with the target's export map in that order (the translated game
    // shader the host one was checked against has the swizzle built in).
    const u32 map = PackedExportMap(draw);
    if (!in[0].IsDepth() || !SameSize(*in[0].image, *dst) || draw.regs.color_buffers[1] ||
        (map & 0xffff) != 0x0100 || host.ps.samplers.size() != 1) {
        LeftToGame(refused, "camera_motion", "depth {}, export map {:#010x}, {} samplers",
                   in[0].IsDepth(), map, host.ps.samplers.size());
        return false;
    }
    const AmdGpu::Sampler s = host.ps.samplers[0].GetSharp(host.ps);
    if (s.xy_min_filter != AmdGpu::Filter::Point || s.xy_mag_filter != AmdGpu::Filter::Point) {
        LeftToGame(refused, "camera_motion", "sampler not point");
        return false;
    }
    std::array<float, 12> m{};
    if (!ReadConstants(host.ps, 0, 0, m)) {
        LeftToGame(refused, "camera_motion", "constants not read");
        return false;
    }
    Push push{};
    push.f[0] = 1.0f / draw.rt0_width;
    push.f[1] = 1.0f / draw.rt0_height;
    std::memcpy(&push.f[2], m.data(), sizeof(m));
    const Render::ImageViewInfo view{draw.regs.color_buffers[0]};
    LogOnce(logged, "camera_motion", draw, *dst, map, "");
    pass.Draw(host, in, *dst, view,
              pass.Get(host.instance.GetDevice(), view.format, CAMERA_MOTION_FRAG,
                       "camera_motion.frag"),
              &push, sizeof(push));
    return true;
}

bool RunHalfFar(Host& host, const Draw& draw) {
    struct Push {
        float f[5];
    };
    static FullscreenPass& pass = *[&] {
        auto* p = new FullscreenPass;
        p->Create(host.instance.GetDevice(), sizeof(Push),
                  {vk::Filter::eNearest, vk::Filter::eNearest});
        return p;
    }();
    static u32 refused = 0, logged = 0;
    Render::Image* dst = Target(host, draw, "half_far", refused);
    std::array<Input, 2> in{};
    if (!dst || !Inputs(host, dst, in, "half_far", refused)) {
        return false;
    }
    // The depth and the scene at twice the target's size.
    const auto twice = [&](const Render::Image& image) {
        return image.info.size.width == 2 * dst->info.size.width &&
               image.info.size.height == 2 * dst->info.size.height;
    };
    if (!in[0].IsDepth() || in[1].IsDepth() || !twice(*in[0].image) || !twice(*in[1].image) ||
        draw.regs.color_buffers[1]) {
        LeftToGame(refused, "half_far", "inputs not depth and scene at twice the size");
        return false;
    }
    std::array<float, 6> c{};
    if (!ReadConstants(host.ps, 0, 0, c)) {
        LeftToGame(refused, "half_far", "constants not read");
        return false;
    }
    Push push{};
    const u32 map = PackedExportMap(draw);
    std::memcpy(&push.f[0], &map, 4);
    push.f[1] = c[0];
    push.f[2] = c[1];
    push.f[3] = c[4];
    push.f[4] = c[5];
    const Render::ImageViewInfo view{draw.regs.color_buffers[0]};
    LogOnce(logged, "half_far", draw, *dst, map,
            fmt::format(", constants {} {} {} {}", c[0], c[1], c[4], c[5]));
    pass.Draw(host, in, *dst, view,
              pass.Get(host.instance.GetDevice(), view.format, HALF_FAR_FRAG, "half_far.frag"),
              &push, sizeof(push));
    return true;
}

bool RunFill(Host& host, const Draw& draw) {
    struct Push {
        float f[5];
    };
    static FullscreenPass& pass = *[&] {
        auto* p = new FullscreenPass;
        p->Create(host.instance.GetDevice(), sizeof(Push), {});
        return p;
    }();
    static u32 refused = 0, logged = 0;
    const auto& regs = draw.regs;
    const auto& key = host.pipeline.GetGraphicsKey();
    const auto& cb = regs.color_buffers[0];
    auto masks = key.write_masks;
    Dlss::ApplyHudLayerMask(masks, draw.rt0);
    const u32 mask = static_cast<u32>(masks[0]);
    const auto number = cb.GetNumberFmt();
    const bool float_output = number == AmdGpu::NumberFormat::Float ||
                              number == AmdGpu::NumberFormat::Unorm ||
                              number == AmdGpu::NumberFormat::Snorm;
    if (!draw.rt0 || draw.vs_hash != 0xfd2a358b || host.is_indexed || host.vertex_offset ||
        regs.num_indices != 3 || regs.num_instances.NumInstances() != 1 ||
        regs.primitive_type != AmdGpu::PrimitiveType::TriangleList || regs.IsClipDisabled() ||
        regs.clipper_control.dx_rasterization_kill || regs.vs_output_control.clip_distance_enable ||
        regs.vs_output_control.cull_distance_enable ||
        regs.polygon_control.CullingMode() != AmdGpu::CullMode::None ||
        key.polygon_mode != AmdGpu::PolygonMode::Fill || key.num_color_attachments != 1 ||
        key.mrt_mask != 1 || !mask || regs.blend_control[0].enable ||
        regs.color_control.mode != AmdGpu::ColorControl::OperationMode::Normal ||
        key.logic_op != AmdGpu::ColorControl::LogicOp::Copy || !float_output ||
        cb.GetNumberConversion() != AmdGpu::NumberConversion::None ||
        regs.depth_control.depth_bounds_enable || regs.depth_render_control.depth_clear_enable ||
        regs.depth_render_control.stencil_clear_enable ||
        (regs.depth_buffer.DepthValid() &&
         (regs.depth_control.depth_enable || regs.depth_control.depth_write_enable)) ||
        (regs.depth_buffer.StencilValid() && regs.depth_control.stencil_enable)) {
        LeftToGame(refused, "fill", "unsupported fill geometry or attachment state");
        return false;
    }
    const auto area = host.rasterizer.GetHostFillArea();
    if (!area) {
        return false;
    }
    // The full-screen triangle's positions, at the start of one of the vertex shader's buffers.
    static constexpr std::array<float, 12> Triangle{3, -1, 0, 1, -1, 3, 0, 1, -1, -1, 0, 1};
    bool covers = false;
    for (u32 index = 0; index < host.vs.buffers.size() && !covers; ++index) {
        std::array<float, 12> table{};
        covers = ReadConstants(host.vs, index, 0, table) && table == Triangle;
    }
    std::array<float, 4> colour{};
    if (!covers || !ReadConstants(host.ps, 0, 32, colour)) {
        LeftToGame(refused, "fill", "not the full-screen triangle, or colour not read");
        return false;
    }
    Push push{};
    std::memcpy(&push.f[0], colour.data(), sizeof(colour));
    const u32 map = PackedExportMap(draw);
    std::memcpy(&push.f[4], &map, 4);
    Render::TextureCache::ImageDesc desc{cb, host.cb_extents[0]};
    const auto id = host.texture_cache.FindImage(desc, true);
    if (!id) {
        return false;
    }
    auto& dst = host.texture_cache.GetImage(id);
    if (dst.info.size.width != draw.rt0_width || dst.info.size.height != draw.rt0_height ||
        dst.info.resources != Render::SubresourceExtent{} || dst.info.num_samples != 1 ||
        dst.backing->num_samples != 1 || key.color_samples[0] != 1 ||
        desc.view_info.range != Render::SubresourceRange{}) {
        return false;
    }
    // A partial fill reads the old channels and pixels. Synchronize the target before loading it.
    const auto& view = host.texture_cache.FindRenderTarget(id, desc).info;
    // FindRenderTarget registers previously unseen clear metadata.
    if (host.texture_cache.IsMetaCleared(cb.CmaskAddress(), 0)) {
        return false;
    }
    if (logged < 2) {
        LogOnce(logged, "fill", draw, dst, map,
                fmt::format(", channel mask {:#x}, scissor {}x{}", mask,
                            area->scissor.extent.width, area->scissor.extent.height));
    }
    auto pipeline = pass.Get(host.instance.GetDevice(), view.format, FILL_FRAG, "fill.frag",
                             nullptr, vk::Format::eUndefined, nullptr, mask);
    pass.Draw(host, {}, dst, view, pipeline, &push, sizeof(push), nullptr, nullptr,
              nullptr, nullptr, &*area);
    static u64 masked_runs = 0;
    if (mask != 0xf && std::has_single_bit(++masked_runs)) {
        LOG_INFO(Render_Vulkan, "Host pass fill: {} masked draws, latest channel mask {:#x}",
                 masked_runs, mask);
    }
    return true;
}

/// A game mesh drawn natively: the draw's index buffer and vertex buffer (the latter read raw by
/// the host vertex shader at binding 7), into its colour target and depth target with its depth
/// test, cull mode, viewport and depth range. One push constant block for both stages.
struct MeshPass {
    vk::UniqueDescriptorSetLayout set_layout;
    vk::UniquePipelineLayout layout;
    std::vector<vk::UniqueSampler> samplers;
    std::unordered_map<u64, vk::UniquePipeline> pipelines;
    static constexpr u32 VertexBinding = 7;
    static constexpr u32 PushSize = 32 * 4;

    void Create(vk::Device device, std::initializer_list<vk::Filter> filters) {
        std::vector<vk::DescriptorSetLayoutBinding> bindings;
        for (const vk::Filter filter : filters) {
            bindings.push_back({
                .binding = static_cast<u32>(bindings.size()),
                .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                .descriptorCount = 1,
                .stageFlags = vk::ShaderStageFlagBits::eFragment,
            });
            samplers.push_back(Check<"create mesh pass sampler">(device.createSamplerUnique({
                .magFilter = filter,
                .minFilter = filter,
                .mipmapMode = vk::SamplerMipmapMode::eNearest,
                .addressModeU = vk::SamplerAddressMode::eClampToEdge,
                .addressModeV = vk::SamplerAddressMode::eClampToEdge,
                .addressModeW = vk::SamplerAddressMode::eClampToEdge,
                .maxLod = 0.0f,
            })));
        }
        bindings.push_back({
            .binding = VertexBinding,
            .descriptorType = vk::DescriptorType::eStorageBuffer,
            .descriptorCount = 1,
            .stageFlags = vk::ShaderStageFlagBits::eVertex,
        });
        set_layout = Check<"create mesh pass set layout">(device.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = static_cast<u32>(bindings.size()),
            .pBindings = bindings.data(),
        }));
        const vk::PushConstantRange push{
            .stageFlags = vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment,
            .offset = 0,
            .size = PushSize,
        };
        layout = Check<"create mesh pass layout">(device.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &*set_layout,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &push,
        }));
    }

    /// The draw's fixed state the pipeline is made with.
    struct State {
        vk::Format color;
        vk::Format depth;
        bool depth_test;
        bool depth_write;
        vk::CompareOp depth_compare;
        vk::CullModeFlags cull;
        vk::FrontFace front;
        bool depth_clamp;
    };

    vk::Pipeline Get(vk::Device device, const State& st, std::span<const u32> vertex_spv,
                     std::span<const u32> fragment_spv, const char* name) {
        u64 key = 0xcbf29ce484222325ULL;
        const auto mix = [&key](u32 v) { key = (key ^ v) * 0x100000001b3ULL; };
        mix(static_cast<u32>(st.color));
        mix(static_cast<u32>(st.depth));
        mix(u32{st.depth_test} | u32{st.depth_write} << 1 | u32{st.depth_clamp} << 2);
        mix(static_cast<u32>(st.depth_compare));
        mix(static_cast<u32>(VkCullModeFlags(st.cull)));
        mix(static_cast<u32>(st.front));
        if (const auto it = pipelines.find(key); it != pipelines.end()) {
            return *it->second;
        }
        const vk::ShaderModule vs = CompileSPV(vertex_spv, device);
        const vk::ShaderModule fs = CompileSPV(fragment_spv, device);
        ASSERT(vs && fs);
        SetObjectName(device, fs, name);
        const std::array stages{
            vk::PipelineShaderStageCreateInfo{
                .stage = vk::ShaderStageFlagBits::eVertex, .module = vs, .pName = "main"},
            vk::PipelineShaderStageCreateInfo{
                .stage = vk::ShaderStageFlagBits::eFragment, .module = fs, .pName = "main"},
        };
        const bool has_stencil = st.depth == vk::Format::eD32SfloatS8Uint ||
                                 st.depth == vk::Format::eD24UnormS8Uint ||
                                 st.depth == vk::Format::eD16UnormS8Uint;
        const vk::PipelineRenderingCreateInfo rendering{
            .colorAttachmentCount = 1,
            .pColorAttachmentFormats = &st.color,
            .depthAttachmentFormat = st.depth,
            .stencilAttachmentFormat = has_stencil ? st.depth : vk::Format::eUndefined,
        };
        const vk::PipelineDepthStencilStateCreateInfo depth_state{
            .depthTestEnable = st.depth_test,
            .depthWriteEnable = st.depth_write,
            .depthCompareOp = st.depth_compare,
        };
        const vk::PipelineVertexInputStateCreateInfo vertex_input{};
        const vk::PipelineInputAssemblyStateCreateInfo input_assembly{
            .topology = vk::PrimitiveTopology::eTriangleList,
        };
        const vk::PipelineViewportStateCreateInfo viewport{.viewportCount = 1, .scissorCount = 1};
        const vk::PipelineRasterizationStateCreateInfo raster{
            .depthClampEnable = st.depth_clamp,
            .polygonMode = vk::PolygonMode::eFill,
            .cullMode = st.cull,
            .frontFace = st.front,
            .lineWidth = 1.0f,
        };
        const vk::PipelineMultisampleStateCreateInfo multisample{
            .rasterizationSamples = vk::SampleCountFlagBits::e1,
        };
        const vk::PipelineColorBlendAttachmentState attachment{
            .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                              vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA,
        };
        const vk::PipelineColorBlendStateCreateInfo blend{
            .attachmentCount = 1,
            .pAttachments = &attachment,
        };
        const std::array dynamic_states{vk::DynamicState::eViewport, vk::DynamicState::eScissor};
        const vk::PipelineDynamicStateCreateInfo dynamic{
            .dynamicStateCount = static_cast<u32>(dynamic_states.size()),
            .pDynamicStates = dynamic_states.data(),
        };
        auto pipeline = Check<"create mesh pass pipeline">(device.createGraphicsPipelineUnique(
            {}, vk::GraphicsPipelineCreateInfo{
                    .pNext = &rendering,
                    .stageCount = static_cast<u32>(stages.size()),
                    .pStages = stages.data(),
                    .pVertexInputState = &vertex_input,
                    .pInputAssemblyState = &input_assembly,
                    .pViewportState = &viewport,
                    .pRasterizationState = &raster,
                    .pMultisampleState = &multisample,
                    .pDepthStencilState = &depth_state,
                    .pColorBlendState = &blend,
                    .pDynamicState = &dynamic,
                    .layout = *layout,
                }));
        device.destroyShaderModule(vs);
        device.destroyShaderModule(fs);
        LOG_INFO(Render_Vulkan, "Host mesh pipeline {} for {} and {}", name, vk::to_string(st.color),
                 vk::to_string(st.depth));
        return *pipelines.emplace(key, std::move(pipeline)).first->second;
    }

    /// The game's buffers of the draw: its indices and its vertex attribute 0's buffer.
    struct Buffers {
        const Render::Buffer* index;
        u64 index_offset;
        u32 index_bytes;
        vk::IndexType index_type;
        const Render::Buffer* vertex;
        u64 vertex_offset;
        u32 vertex_bytes;
    };

    void Draw(Host& host, std::span<const Input> inputs, Render::Image& dst,
              const Render::ImageViewInfo& dst_view_info, Render::Image& depth,
              const Render::ImageViewInfo& depth_view_info, vk::Pipeline pipeline,
              const vk::Viewport& vp, const Buffers& buffers, u32 index_count, const void* push) {
        host.scheduler.EndRendering();
        for (const Input& input : inputs) {
            host.runtime.Transit(input.image, input.Layout(),
                                 vk::PipelineStageFlagBits2::eFragmentShader,
                                 vk::AccessFlagBits2::eShaderRead);
        }
        host.runtime.Transit(&dst, vk::ImageLayout::eColorAttachmentOptimal,
                             vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                             vk::AccessFlagBits2::eColorAttachmentWrite |
                                 vk::AccessFlagBits2::eColorAttachmentRead);
        host.runtime.Transit(&depth, vk::ImageLayout::eDepthStencilAttachmentOptimal,
                             vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                                 vk::PipelineStageFlagBits2::eLateFragmentTests,
                             vk::AccessFlagBits2::eDepthStencilAttachmentWrite |
                                 vk::AccessFlagBits2::eDepthStencilAttachmentRead);
        host.runtime.FlushBarriers();
        const vk::RenderingAttachmentInfo color_attachment{
            .imageView = *dst.FindView(dst_view_info).image_view,
            .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
            .loadOp = vk::AttachmentLoadOp::eLoad,
            .storeOp = vk::AttachmentStoreOp::eStore,
        };
        const vk::RenderingAttachmentInfo depth_attachment{
            .imageView = *depth.FindView(depth_view_info).image_view,
            .imageLayout = vk::ImageLayout::eDepthStencilAttachmentOptimal,
            .loadOp = vk::AttachmentLoadOp::eLoad,
            .storeOp = vk::AttachmentStoreOp::eStore,
        };
        const bool has_stencil = static_cast<bool>(depth.aspect_mask & vk::ImageAspectFlagBits::eStencil);
        std::array<vk::DescriptorImageInfo, 8> image_infos{};
        std::array<vk::WriteDescriptorSet, 9> writes{};
        ASSERT(inputs.size() <= image_infos.size() && inputs.size() == samplers.size());
        for (u32 i = 0; i < inputs.size(); ++i) {
            image_infos[i] = {.sampler = *samplers[i],
                              .imageView = inputs[i].view,
                              .imageLayout = inputs[i].Layout()};
            writes[i] = {.dstBinding = i,
                         .descriptorCount = 1,
                         .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                         .pImageInfo = &image_infos[i]};
        }
        const vk::DescriptorBufferInfo vertex_info{
            .buffer = buffers.vertex->Handle(),
            .offset = buffers.vertex_offset,
            .range = buffers.vertex_bytes,
        };
        writes[inputs.size()] = {.dstBinding = VertexBinding,
                                 .descriptorCount = 1,
                                 .descriptorType = vk::DescriptorType::eStorageBuffer,
                                 .pBufferInfo = &vertex_info};
        const u32 width = dst.info.size.width;
        const u32 height = dst.info.size.height;
        const auto cmdbuf = host.scheduler.CommandBuffer();
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, pipeline);
        cmdbuf.setViewport(0, vp);
        cmdbuf.setScissor(0, vk::Rect2D{.extent = {width, height}});
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, *layout, 0,
                                    std::span{writes.data(), inputs.size() + 1});
        cmdbuf.pushConstants(*layout,
                             vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment,
                             0, PushSize, push);
        cmdbuf.bindIndexBuffer(buffers.index->Handle(), buffers.index_offset, buffers.index_type);
        cmdbuf.beginRendering(vk::RenderingInfo{
            .renderArea = {.extent = {width, height}},
            .layerCount = 1,
            .colorAttachmentCount = 1,
            .pColorAttachments = &color_attachment,
            .pDepthAttachment = &depth_attachment,
            .pStencilAttachment = has_stencil ? &depth_attachment : nullptr,
        });
        cmdbuf.drawIndexed(index_count, 1, 0, 0, 0);
        cmdbuf.endRendering();
        host.scheduler.GetDynamicState().Invalidate();
        // As a game draw reports its buffers: copies in the stream buffer need no tracking.
        const Render::Buffer* stream = &host.rasterizer.GetBufferCache().GetStreamBuffer();
        for (const auto [buffer, offset, size] :
             {std::tuple{buffers.index, buffers.index_offset, buffers.index_bytes},
              std::tuple{buffers.vertex, buffers.vertex_offset, buffers.vertex_bytes}}) {
            if (buffer != stream) {
                host.runtime.AccessBuffer(buffer, offset, size,
                                          vk::PipelineStageFlagBits2::eAllGraphics,
                                          vk::AccessFlagBits2::eShaderRead |
                                              vk::AccessFlagBits2::eIndexRead,
                                          false);
            }
        }
        for (Render::Image* target : {&dst, &depth}) {
            target->flags |= Render::ImageFlagBits::GpuModified;
            target->flags &= ~Render::ImageFlagBits::Dirty;
        }
    }
};

/// The game's viewport 0 as a draw sets it (Rasterizer::UpdateViewportScissorState), for the
/// plain case: clipping on, no HUD redirect. False when it isn't that case.
static bool GameViewport(const Host& host, vk::Viewport& out) {
    const auto& regs = host.regs;
    const auto& vp = regs.viewports[0];
    const auto& ctl = regs.viewport_control;
    if (vp.xscale == 0 || regs.IsClipDisabled()) {
        return false;
    }
    const float zoffset = ctl.zoffset_enable ? vp.zoffset : 0.f;
    const float zscale = ctl.zscale_enable ? vp.zscale : 1.f;
    if (regs.clipper_control.clip_space == AmdGpu::ClipSpace::MinusWToW) {
        out.minDepth = zoffset - zscale;
        out.maxDepth = zoffset + zscale;
    } else {
        out.minDepth = zoffset;
        out.maxDepth = zoffset + zscale;
    }
    if (!host.instance.IsDepthRangeUnrestrictedSupported()) {
        out.minDepth = std::max(out.minDepth, 0.f);
        out.maxDepth = std::min(out.maxDepth, 1.f);
    }
    const float xoffset = ctl.xoffset_enable ? vp.xoffset : 0.f;
    const float xscale = ctl.xscale_enable ? vp.xscale : 1.f;
    const float yoffset = ctl.yoffset_enable ? vp.yoffset : 0.f;
    const float yscale = ctl.yscale_enable ? vp.yscale : 1.f;
    out.x = xoffset - xscale;
    out.y = yoffset - yscale;
    out.width = xscale * 2.0f;
    out.height = yscale * 2.0f;
    return true;
}

bool RunSceneCopy(Host& host, const Draw& draw) {
    static MeshPass& pass = *[&] {
        auto* p = new MeshPass;
        p->Create(host.instance.GetDevice(), {vk::Filter::eNearest});
        return p;
    }();
    static u32 refused = 0, logged = 0;
    const auto& regs = draw.regs;
    // One indexed triangle list of the game's vertex shader, depth tested, no stencil or blend.
    const bool plain = host.is_indexed && host.vs.pgm_hash == 0x4ada9d63 && draw.rt0 != 0 &&
                       !regs.color_buffers[1] && regs.num_instances.NumInstances() == 1 &&
                       regs.primitive_type == AmdGpu::PrimitiveType::TriangleList &&
                       regs.depth_buffer.DepthValid() &&
                       !(regs.depth_control.stencil_enable && regs.depth_buffer.StencilValid()) &&
                       !regs.blend_control[0].enable &&
                       regs.color_target_mask.GetMask(0) == 0xf;
    vk::Viewport vp{};
    if (!plain || !GameViewport(host, vp)) {
        LeftToGame(refused, "scene_copy", "not the plain indexed mesh draw (vs {:#x})",
                   host.vs.pgm_hash);
        return false;
    }
    Render::Image* dst = host.color_target(host, 0);
    std::array<Input, 1> in{};
    if (!dst || dst->info.size.width != draw.rt0_width ||
        dst->info.size.height != draw.rt0_height || !Inputs(host, dst, in, "scene_copy", refused)) {
        return false;
    }
    // The vertex buffer: attribute 0, four 16-bit values (unsigned or signed) or three floats.
    const auto& fetch = host.pipeline.GetFetchShader();
    if (fetch.attributes.size() != 1) {
        LeftToGame(refused, "scene_copy", "{} vertex attributes", fetch.attributes.size());
        return false;
    }
    const AmdGpu::Buffer vsharp = fetch.attributes[0].GetSharp(host.vs);
    const auto nfmt = vsharp.GetNumberFmt();
    const auto dfmt = vsharp.GetDataFmt();
    const bool s16x4 = dfmt == AmdGpu::DataFormat::Format16_16_16_16 &&
                       nfmt == AmdGpu::NumberFormat::Sint;
    const bool u16x4 = s16x4 || (dfmt == AmdGpu::DataFormat::Format16_16_16_16 &&
                                 (nfmt == AmdGpu::NumberFormat::Ubnorm ||
                                  nfmt == AmdGpu::NumberFormat::Uint));
    const bool f32x3 = dfmt == AmdGpu::DataFormat::Format32_32_32 &&
                       nfmt == AmdGpu::NumberFormat::Float;
    if (!(u16x4 || f32x3) ||
        fetch.attributes[0].GetStepRate() != Shader::Gcn::VertexAttribute::InstanceIdType::None ||
        vsharp.GetStride() < (f32x3 ? 12u : 8u) || (f32x3 && vsharp.GetStride() % 4 != 0)) {
        LeftToGame(refused, "scene_copy", "vertex format {} / {}, stride {}",
                   u32(vsharp.GetDataFmt()), u32(nfmt), vsharp.GetStride());
        return false;
    }
    std::array<float, 16> m{};
    if (!ReadConstants(host.vs, 0, 44, m)) {
        LeftToGame(refused, "scene_copy", "matrix not read");
        return false;
    }
    // The depth target, as the game's draw binds it.
    const auto htile = regs.depth_htile_data_base.GetAddress();
    Render::TextureCache::ImageDesc depth_desc{regs.depth_buffer, regs.depth_view,
                                               regs.depth_control, htile, host.db_extent};
    const Render::ImageId depth_id = host.texture_cache.FindImage(depth_desc);
    if (!depth_id) {
        LeftToGame(refused, "scene_copy", "depth target not found");
        return false;
    }
    Render::Image& depth = host.texture_cache.GetImage(depth_id);
    const Render::ImageViewInfo depth_view{regs.depth_buffer, regs.depth_view, regs.depth_control};
    // The game's buffers, as its draw would bind them.
    auto& buffer_cache = host.rasterizer.GetBufferCache();
    const bool index16 = regs.index_buffer_type.index_type == AmdGpu::IndexType::Index16;
    const u32 index_size = index16 ? 2u : 4u;
    const u32 index_bytes = regs.num_indices * index_size;
    const VAddr index_address =
        regs.index_base_address.Address<VAddr>() + u64{host.index_offset} * index_size;
    const auto [index_buffer, index_offset] =
        buffer_cache.ObtainBuffer(index_address, index_bytes, false, false, true);
    const u32 stride = vsharp.GetStride();
    const VAddr first_vertex = vsharp.base_address + u64{host.vertex_offset} * stride;
    const u32 vertex_bytes = static_cast<u32>(vsharp.GetSize() - u64{host.vertex_offset} * stride);
    // Bound from an offset the storage buffer alignment allows, the rest passed in bytes.
    const auto [vertex_buffer, vertex_offset] =
        buffer_cache.ObtainBuffer(first_vertex, vertex_bytes, false, false, true);
    const u64 align = host.instance.StorageMinAlignment();
    const u64 bound_offset = Common::AlignDown(vertex_offset, align);
    const u32 shift = static_cast<u32>(vertex_offset - bound_offset);
    std::array<float, 32> push{};
    std::memcpy(push.data(), m.data(), sizeof(m));
    std::memcpy(&push[16], &shift, 4);
    std::memcpy(&push[17], &stride, 4);
    const u32 map = PackedExportMap(draw);
    std::memcpy(&push[18], &map, 4);
    const u32 vertex_format = f32x3 ? 1u : s16x4 ? 2u : 0u;
    std::memcpy(&push[19], &vertex_format, 4);
    const MeshPass::State state{
        .color = Render::ImageViewInfo{regs.color_buffers[0]}.format,
        .depth = depth.info.pixel_format,
        .depth_test = static_cast<bool>(regs.depth_control.depth_enable),
        .depth_write = static_cast<bool>(regs.depth_control.depth_enable &&
                                         regs.depth_control.depth_write_enable),
        .depth_compare = LiverpoolToVK::CompareOp(regs.depth_control.depth_func),
        .cull = LiverpoolToVK::CullMode(regs.polygon_control.CullingMode()),
        .front = LiverpoolToVK::FrontFace(regs.polygon_control.front_face),
        .depth_clamp = !regs.depth_render_override.disable_viewport_clamp,
    };
    const Render::ImageViewInfo view{regs.color_buffers[0]};
    LogOnce(logged, "scene_copy", draw, *dst, map,
            fmt::format(", {} indices, vertex format {}/{} stride {}, depth {} test {} write {} "
                        "compare {}, cull {}, viewport {} {} {}x{} depth {}-{}",
                        regs.num_indices, u32(vsharp.GetDataFmt()), u32(nfmt), stride,
                        vk::to_string(state.depth), state.depth_test, state.depth_write,
                        vk::to_string(state.depth_compare), vk::to_string(state.cull), vp.x, vp.y,
                        vp.width, vp.height, vp.minDepth, vp.maxDepth));
    pass.Draw(host, in, *dst, view, depth, depth_view,
              pass.Get(host.instance.GetDevice(), state, MESH_U16X4_VERT, SCENE_COPY_FRAG,
                       "scene_copy.frag"),
              vp,
              MeshPass::Buffers{index_buffer, index_offset, index_bytes,
                                index16 ? vk::IndexType::eUint16 : vk::IndexType::eUint32,
                                vertex_buffer, bound_offset, vertex_bytes + shift},
              regs.num_indices, push.data());
    return true;
}

} // namespace Render::Vk::PassReplace
