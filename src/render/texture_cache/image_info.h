// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"
#include "render/amdgpu/cb_db_extent.h"
#include "render/amdgpu/tiling.h"
#include "render/vulkan/vk_common.h"
#include "render/texture_cache/tile.h"
#include "render/texture_cache/types.h"

namespace AmdGpu {
struct ColorBuffer;
struct DepthBuffer;
struct Image;
enum class ImageType : u64;
} // namespace AmdGpu

namespace Libraries::VideoOut {
struct BufferAttributeGroup;
}

namespace Shader {
struct ImageResource;
}

namespace Render {

struct ImageProperties {
    u32 is_volume : 1;
    u32 is_tiled : 1;
    u32 is_pow2 : 1;
    u32 is_block : 1;
    u32 is_depth : 1;
    u32 has_stencil : 1;
};

struct ImageInfo {
    ImageInfo() = default;
    ImageInfo(const Libraries::VideoOut::BufferAttributeGroup& group, VAddr cpu_address) noexcept;
    ImageInfo(const AmdGpu::ColorBuffer& buffer, AmdGpu::CbDbExtent hint) noexcept;
    ImageInfo(const AmdGpu::DepthBuffer& buffer, u32 num_slices, VAddr htile_address,
              AmdGpu::CbDbExtent hint, bool write_buffer = false) noexcept;
    ImageInfo(const AmdGpu::Image& sharp, const Shader::ImageResource& desc) noexcept;

    bool IsTiled() const {
        return tile_mode != AmdGpu::TileMode::DisplayLinearAligned;
    }

    Extent2D BlockDim() const {
        const auto dim = props.is_block ? 2 : 0;
        return Extent2D{pitch >> dim, size.height >> dim};
    }

    s32 MipOf(const ImageInfo& info) const;
    s32 SliceOf(const ImageInfo& info, s32 mip) const;

    bool IsCompatible(const ImageInfo& info) const;
    void UpdateSize() noexcept;

    struct {
        VAddr cmask_addr;
        VAddr fmask_addr;
        VAddr htile_addr;
        s32 htile_clear_mask = -1;
    } meta_info{};

    ImageProperties props;
    vk::Format pixel_format;
    AmdGpu::ImageType type;
    SubresourceExtent resources;
    Extent3D size;
    u32 num_bits;
    u32 num_samples;
    u32 pitch;
    AmdGpu::TileMode tile_mode;
    AmdGpu::ArrayMode array_mode;
    std::array<MipInfo, MAX_MIPS> mips_layout;
    u32 micro_tiled_mips{};
    VAddr guest_address;
    u32 guest_size;
    u8 bank_swizzle{};
    bool alt_tile{};
    VAddr stencil_addr{};
    u32 stencil_size{};
    /// Host size over the guest's (the sun shadow atlas at shadow_detail's resolution, else 1).
    /// guest_size, pitch and mips_layout stay the guest's: such an image is never uploaded from
    /// or downloaded to memory, only drawn to and sampled.
    float host_scale{1.0f};
    /// Guest mip levels left out of the host image (texture_detail low | medium: TextureMipDrop).
    /// size, pitch, resources.levels, mips_layout and micro_tiled_mips are then the first kept
    /// level's on: the image is that much smaller in video memory and to upload. guest_size and
    /// guest_address stay the whole texture's, for memory tracking.
    u32 host_mip_drop{};
};

/// Mip levels texture_detail = low (2) or medium (1) leaves out of a large compressed texture
/// (BC1-7 of 1024 or more a side, BC4/BC5 normal and mask maps of 512 or more), keeping one at
/// least; 0 for any other texture or at high and epic. Images and their views both use it.
u32 TextureMipDrop(const AmdGpu::Image& image, const Shader::ImageResource& desc);

/// The sun's cascaded shadow map: one 2048x2048 D32 atlas the game draws every cascade's tile
/// into (eboot 0x439ab0) and its resolve samples by normalised coordinates (RESEARCH_NOTES "Sun
/// shadow mask"). settings.ini shadow_detail makes it 1024 (low), 2048 (medium, the game's own),
/// 4096 (high) or 8192 (epic) on the host: INFAMOUS_SHADOW_RES. Viewports and scissors of draws
/// into it are scaled the same way (Rasterizer::GetViewportScissorState). Told apart from the
/// spot lights' 2048x2048 D32 maps by the address in the game's own cascade T#.
float SunShadowScale();
bool IsSunShadowAtlas(const AmdGpu::DepthBuffer& buffer, u32 num_slices);
/// The spot lights' shadow map (2048x2048 D32, 4 layers) on the host: 1024 with shadow_detail =
/// low (0.5), 4096 with epic (2), else the game's 2048 (INFAMOUS_SPOT_SHADOW_RES).
float SpotShadowScale();
/// A depth target's host size over the guest's: the sun's or the spot lights' shadow map at
/// shadow_detail's size, else 1. Both the image and the viewports of draws into it use it.
float ShadowTargetScale(const AmdGpu::DepthBuffer& buffer, u32 num_slices);
/// PC settings while playing: the sun's and spot lights' shadow map sizes (1024-8192), taken by
/// the texture cache between submissions (TakeShadowScaleChange), which then drops both maps so
/// they are made again at the new size.
void RequestShadowSizes(u32 sun, u32 spot);
bool TakeShadowScaleChange();
/// The shadow maps' guest addresses once seen, else 0.
VAddr SunShadowAtlasAddress();
VAddr SpotShadowAtlasAddress();

} // namespace Render
