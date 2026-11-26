// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <cstdlib>

#include "common/assert.h"
#include "common/memory_patcher.h"
#include "core/libraries/kernel/process.h"
#include "core/libraries/videoout/buffer.h"
#include "shader_translator/resource.h"
#include "render/amdgpu/tiling.h"
#include "render/vulkan/liverpool_to_vk.h"
#include "render/texture_cache/host_compatibility.h"
#include "render/texture_cache/image_info.h"
#include "render/texture_cache/sampler.h"
#include "render/texture_cache/tile.h"

namespace Render {

using namespace Render::Vk;
using Libraries::VideoOut::TilingMode;
using VideoOutFormat = Libraries::VideoOut::PixelFormat;

u32 TextureMipDrop(const AmdGpu::Image& image, const Shader::ImageResource& desc) {
    // Low: the largest textures (2048 and more a side) down to 256, three levels; 1024 ones to
    // 512, normal and mask maps of 512 to 256, one level. Medium: one level down from 1024 a side
    // on (until 11-24 on 2048 and on 1024 normal and mask maps only). High and Epic keep them all.
    // One level on all looked hardly different from Epic, everything down to 256 far too bad,
    // and a 512 floor not low enough for 4 GB cards (11-22): this is between.
    const TextureQualityLevel quality = TextureQuality();
    u32 drop = quality == TextureQualityLevel::Low      ? 3u
               : quality == TextureQualityLevel::Medium ? 1u
                                                        : 0u;
    if (drop == 0 || desc.is_written || desc.is_depth) {
        return 0;
    }
    const auto type = image.GetType();
    const auto dfmt = image.GetDataFmt();
    // The reflection probes: 2048 faces of 256x256, 176 MB, the largest texture there is. Low:
    // 128 a side (44 MB), their reflections a step blurrier.
    if (quality == TextureQualityLevel::Low && dfmt == AmdGpu::DataFormat::FormatBc6 &&
        (type == AmdGpu::ImageType::Cube || type == AmdGpu::ImageType::Color2DArray) &&
        image.NumLayers() >= 512 && image.width + 1 >= 256 && image.NumLevels() > 1) {
        return 1;
    }
    if (type != AmdGpu::ImageType::Color2D && type != AmdGpu::ImageType::Color2DArray) {
        return 0;
    }
    if (dfmt < AmdGpu::DataFormat::FormatBc1 || dfmt > AmdGpu::DataFormat::FormatBc7) {
        return 0;
    }
    // HUD and menu art is under these sizes (button atlas 512x512 BC3).
    const u32 size = std::max<u32>(image.width + 1, image.height + 1);
    const bool normals_or_masks =
        dfmt == AmdGpu::DataFormat::FormatBc4 || dfmt == AmdGpu::DataFormat::FormatBc5;
    if (size < 1024 && !(normals_or_masks && size >= 512)) {
        return 0;
    }
    if (quality == TextureQualityLevel::Medium && size < 1024) {
        return 0;
    }
    // 512 (normal and mask maps) to 256, 1024 to 512; only 2048 and more go lower.
    if (size < 2048) {
        drop = std::min(drop, 1u);
    }
    const u32 levels = image.NumLevels();
    return levels > 1 ? std::min(drop, levels - 1) : 0;
}

namespace {
float SizeScale(const char* env_name, bool allow_8192) {
    const char* env = std::getenv(env_name);
    const int size = env ? std::atoi(env) : 2048;
    return size == 1024 || size == 4096 || (allow_8192 && size == 8192)
               ? static_cast<float>(size) / 2048.0f
               : 1.0f;
}

/// The shadow maps' host scales in use (0 = not read yet: from the environment) and the ones
/// PC settings asked for, taken between submissions (TakeShadowScaleChange).
std::atomic<float> g_sun_scale{0.0f};
std::atomic<float> g_spot_scale{0.0f};
std::atomic<float> g_sun_scale_wanted{0.0f};
std::atomic<float> g_spot_scale_wanted{0.0f};

/// The atlas's address once a depth target like it was made: its sampled views are scaled too.
std::atomic<VAddr> g_sun_shadow_atlas{0};
/// The spot lights' shadow map: four 2048x2048 D32 layers, drawn one layer at a time through
/// the depth view's slice (seen at night, 11-22) and read as one 4-layer array.
std::atomic<VAddr> g_spot_shadow_atlas{0};
constexpr u32 SunShadowSize = 2048;
constexpr u32 SpotShadowLayers = 4;
} // Anonymous namespace

float SunShadowScale() {
    const float scale = g_sun_scale.load(std::memory_order_relaxed);
    if (scale != 0.0f) [[likely]] {
        return scale;
    }
    float expected = 0.0f;
    g_sun_scale.compare_exchange_strong(expected, SizeScale("INFAMOUS_SHADOW_RES", true),
                                        std::memory_order_relaxed);
    return g_sun_scale.load(std::memory_order_relaxed);
}

float SpotShadowScale() {
    const float scale = g_spot_scale.load(std::memory_order_relaxed);
    if (scale != 0.0f) [[likely]] {
        return scale;
    }
    float expected = 0.0f;
    g_spot_scale.compare_exchange_strong(expected, SizeScale("INFAMOUS_SPOT_SHADOW_RES", false),
                                         std::memory_order_relaxed);
    return g_spot_scale.load(std::memory_order_relaxed);
}

void RequestShadowSizes(u32 sun, u32 spot) {
    g_sun_scale_wanted.store(static_cast<float>(sun) / 2048.0f, std::memory_order_relaxed);
    g_spot_scale_wanted.store(static_cast<float>(spot) / 2048.0f, std::memory_order_relaxed);
}

bool TakeShadowScaleChange() {
    const float sun = g_sun_scale_wanted.load(std::memory_order_relaxed);
    const float spot = g_spot_scale_wanted.load(std::memory_order_relaxed);
    if (sun == 0.0f || (sun == SunShadowScale() && spot == SpotShadowScale())) {
        return false;
    }
    g_sun_scale.store(sun, std::memory_order_relaxed);
    g_spot_scale.store(spot, std::memory_order_relaxed);
    return true;
}

VAddr GameSunShadowAtlas();

VAddr SunShadowAtlasAddress() {
    // The game's own T# first: the atlas is often made before the game set it, so the address
    // noted when it was made can be missing.
    const VAddr game = GameSunShadowAtlas();
    return game != 0 ? game : g_sun_shadow_atlas.load(std::memory_order_relaxed);
}

VAddr SpotShadowAtlasAddress() {
    return g_spot_shadow_atlas.load(std::memory_order_relaxed);
}

/// The address in the T# of the sun shadow manager's first live cascade (eboot 0x7d45120: four
/// cascades of 0x8e0 bytes, each's shadow map T# at +0x8ac; RESEARCH_NOTES "Sun shadow mask"),
/// or 0 before the game set one.
VAddr GameSunShadowAtlas() {
    const uintptr_t base = MemoryPatcher::g_eboot_address;
    if (base == 0) {
        return 0;
    }
    for (u32 cascade = 0; cascade < 4; ++cascade) {
        const auto* t = reinterpret_cast<const u32*>(base + 0x7d45120 + cascade * 0x8e0 + 0x8ac);
        const VAddr address = ((u64{t[1] & 0x3f} << 32) | t[0]) << 8;
        if (address != 0) {
            return address;
        }
    }
    return 0;
}

bool IsSunShadowAtlas(const AmdGpu::DepthBuffer& buffer, u32 num_slices) {
    return buffer.z_info.format == AmdGpu::DepthBuffer::ZFormat::Z32Float &&
           buffer.stencil_info.format == AmdGpu::DepthBuffer::StencilFormat::Invalid &&
           buffer.Pitch() == SunShadowSize && buffer.Height() == SunShadowSize &&
           num_slices == 1 && buffer.NumSamples() == 1 &&
           // Exactly the game's: the spot lights' shadow maps are 2048x2048 D32 too.
           buffer.DepthAddress() == GameSunShadowAtlas();
}

float ShadowTargetScale(const AmdGpu::DepthBuffer& buffer, u32 num_slices) {
    // The addresses are noted at any size, so a size picked while playing finds them.
    if (IsSunShadowAtlas(buffer, num_slices)) {
        g_sun_shadow_atlas.store(buffer.DepthAddress(), std::memory_order_relaxed);
        return SunShadowScale();
    }
    if (buffer.z_info.format != AmdGpu::DepthBuffer::ZFormat::Z32Float ||
        buffer.stencil_info.format != AmdGpu::DepthBuffer::StencilFormat::Invalid ||
        buffer.Pitch() != SunShadowSize || buffer.Height() != SunShadowSize ||
        num_slices > SpotShadowLayers || buffer.NumSamples() != 1) {
        return 1.0f;
    }
    // Any other 2048x2048 D32 target is the spot lights' map, once the sun's address is known
    // (before it, the sun's own first draw could be taken for it).
    const VAddr address = buffer.DepthAddress();
    const VAddr sun = GameSunShadowAtlas();
    if (sun == 0 || address == sun) {
        return 1.0f;
    }
    VAddr spot = 0;
    if (!g_spot_shadow_atlas.compare_exchange_strong(spot, address, std::memory_order_relaxed) &&
        spot != address) {
        return 1.0f;
    }
    return SpotShadowScale();
}

static vk::Format ConvertPixelFormat(const VideoOutFormat format) {
    switch (format) {
    case VideoOutFormat::A8B8G8R8Srgb:
    // Remaining formats are mapped to RGBA for internal consistency and changed to BGRA in the
    // frame image view.
    case VideoOutFormat::A8R8G8B8Srgb:
        return vk::Format::eR8G8B8A8Srgb;
    case VideoOutFormat::A2R10G10B10:
    case VideoOutFormat::A2R10G10B10Srgb:
    case VideoOutFormat::A2R10G10B10Bt2020Pq:
        return vk::Format::eA2B10G10R10UnormPack32;
    default:
        break;
    }
    UNREACHABLE_MSG("Unknown format={}", static_cast<u32>(format));
    return {};
}

ImageInfo::ImageInfo(const Libraries::VideoOut::BufferAttributeGroup& group,
                     VAddr cpu_address) noexcept {
    const auto& attrib = group.attrib;
    props = ImageProperties{
        .is_tiled = attrib.tiling_mode == TilingMode::Tile,
    };
    tile_mode =
        props.is_tiled ? AmdGpu::TileMode::Display2DThin : AmdGpu::TileMode::DisplayLinearAligned;
    array_mode = AmdGpu::GetArrayMode(tile_mode);
    pixel_format = ConvertPixelFormat(attrib.pixel_format);
    num_samples = 1;
    type = AmdGpu::ImageType::Color2D;
    size.width = attrib.width;
    size.height = attrib.height;
    size.depth = 1;
    pitch = attrib.tiling_mode == TilingMode::Linear ? size.width : (size.width + 127) & (~127);
    num_bits = attrib.pixel_format != VideoOutFormat::A16R16G16B16Float ? 32 : 64;
    ASSERT(num_bits == 32);

    guest_address = cpu_address;
    UpdateSize();
}

ImageInfo::ImageInfo(const AmdGpu::ColorBuffer& buffer, AmdGpu::CbDbExtent hint) noexcept {
    props = ImageProperties{
        .is_tiled = buffer.IsTiled(),
    };
    tile_mode = buffer.GetTileMode();
    array_mode = AmdGpu::GetArrayMode(tile_mode);
    pixel_format = LiverpoolToVK::SurfaceFormat(buffer.GetDataFmt(), buffer.GetNumberFmt());
    num_samples = buffer.NumSamples();
    num_bits = NumBitsPerBlock(buffer.GetDataFmt());
    type = AmdGpu::ImageType::Color2D;
    size.width = hint.Valid() ? hint.width : buffer.Pitch();
    size.height = hint.Valid() ? hint.height : buffer.Height();
    size.depth = 1;
    pitch = buffer.Pitch();
    resources.layers = buffer.NumSlices();
    meta_info.cmask_addr = buffer.info.fast_clear ? buffer.CmaskAddress() : 0;
    meta_info.fmask_addr = buffer.info.compression ? buffer.FmaskAddress() : 0;

    guest_address = buffer.Address();
    if (props.is_tiled) {
        guest_size = buffer.GetColorSliceSize() * resources.layers;
        mips_layout[0] = MipInfo(guest_size, pitch, buffer.Height(), 0);
    } else {
        std::tie(std::ignore, std::ignore, guest_size) =
            ImageSizeLinearAligned(pitch, size.height, num_bits, num_samples);
        guest_size *= resources.layers;
        mips_layout[0] = MipInfo(guest_size, pitch, size.height, 0);
    }
    alt_tile = Libraries::Kernel::sceKernelIsNeoMode() && buffer.info.alt_tile_mode;
}

ImageInfo::ImageInfo(const AmdGpu::DepthBuffer& buffer, u32 num_slices, VAddr htile_address,
                     AmdGpu::CbDbExtent hint, bool write_buffer) noexcept {
    tile_mode = buffer.GetTileMode();
    array_mode = AmdGpu::GetArrayMode(tile_mode);
    pixel_format = LiverpoolToVK::DepthFormat(buffer.z_info.format, buffer.stencil_info.format);
    type = AmdGpu::ImageType::Color2D;
    props = ImageProperties{
        .is_tiled = buffer.IsTiled(),
        .is_depth = true,
        .has_stencil = buffer.stencil_info.format != AmdGpu::DepthBuffer::StencilFormat::Invalid,
    };
    num_samples = buffer.NumSamples();
    num_bits = buffer.NumBits();
    size.width = hint.Valid() ? hint.width : buffer.Pitch();
    size.height = hint.Valid() ? hint.height : buffer.Height();
    size.depth = 1;
    pitch = buffer.Pitch();
    resources.layers = num_slices;
    meta_info.htile_addr = buffer.z_info.tile_surface_enable ? htile_address : 0;

    stencil_addr = write_buffer ? buffer.StencilWriteAddress() : buffer.StencilAddress();
    stencil_size = pitch * size.height * sizeof(u8);

    guest_address = write_buffer ? buffer.DepthWriteAddress() : buffer.DepthAddress();
    if (props.is_tiled) {
        guest_size = buffer.GetDepthSliceSize() * resources.layers;
        mips_layout[0] = MipInfo(guest_size, pitch, buffer.Height(), 0);
    } else {
        std::tie(std::ignore, std::ignore, guest_size) =
            ImageSizeLinearAligned(pitch, size.height, num_bits, num_samples);
        guest_size *= resources.layers;
        mips_layout[0] = MipInfo(guest_size, pitch, size.height, 0);
    }
    // Whatever extent the draw hints: every binding of it must find the one host image.
    if (const float scale = ShadowTargetScale(buffer, num_slices); scale != 1.0f) {
        if (IsSunShadowAtlas(buffer, num_slices)) {
            g_sun_shadow_atlas.store(guest_address, std::memory_order_relaxed);
        }
        host_scale = scale;
        size.width = static_cast<u32>(SunShadowSize * host_scale);
        size.height = size.width;
    }
}

ImageInfo::ImageInfo(const AmdGpu::Image& sharp, const Shader::ImageResource& desc) noexcept {
    const bool is_depth = desc.is_depth;
    const auto image = sharp;
    const auto data_fmt = image.GetDataFmt();
    tile_mode = image.GetTileMode();
    array_mode = AmdGpu::GetArrayMode(tile_mode);
    pixel_format = LiverpoolToVK::SurfaceFormat(data_fmt, image.GetNumberFmt());
    if (is_depth) {
        pixel_format = LiverpoolToVK::PromoteFormatToDepth(pixel_format);
    }
    type = image.GetBaseType();
    props = ImageProperties{
        .is_volume = type == AmdGpu::ImageType::Color3D,
        .is_tiled = image.IsTiled(),
        .is_pow2 = static_cast<u32>(image.pow2pad),
        .is_block = AmdGpu::IsBlockCoded(data_fmt),
        .is_depth = is_depth,
    };
    size.width = image.width + 1;
    size.height = image.height + 1;
    size.depth = props.is_volume ? image.depth + 1 : 1;
    pitch = image.Pitch();
    resources.levels = image.NumLevels();
    resources.layers = image.NumLayers();
    num_samples = image.NumSamples();
    num_bits = NumBitsPerBlock(data_fmt);
    guest_address = image.Address();
    if (image.alt_tile_mode) {
        bank_swizzle = sharp.GetBankSwizzle();
        alt_tile = Libraries::Kernel::sceKernelIsNeoMode();
    }
    UpdateSize();
    if (const u32 drop = TextureMipDrop(sharp, desc); drop != 0) {
        host_mip_drop = drop;
        for (u32 m = 0; m + drop < resources.levels; ++m) {
            mips_layout[m] = mips_layout[m + drop];
        }
        resources.levels -= drop;
        micro_tiled_mips >>= drop;
        size.width = std::max(size.width >> drop, 1u);
        size.height = std::max(size.height >> drop, 1u);
        pitch = mips_layout[0].pitch;
    }
    // The shadow atlas sampled (the resolve, water, particles): the same host size as drawn.
    if (SunShadowScale() != 1.0f && guest_address != 0 &&
        guest_address == SunShadowAtlasAddress() &&
        size.width == SunShadowSize && size.height == SunShadowSize && size.depth == 1 &&
        resources.levels == 1 && resources.layers == 1 && num_bits == 32) {
        host_scale = SunShadowScale();
        size.width = static_cast<u32>(SunShadowSize * host_scale);
        size.height = size.width;
    }
    // The spot lights' map read as its 4-layer array (every material binds it), or a layer of it.
    // Seen sampled before it's ever drawn, so the address is taken from here as well.
    if (SpotShadowScale() != 1.0f && is_depth && guest_address != 0 &&
        size.width == SunShadowSize && size.height == SunShadowSize && size.depth == 1 &&
        resources.levels == 1 && resources.layers <= SpotShadowLayers && num_bits == 32 &&
        guest_address != GameSunShadowAtlas()) {
        VAddr spot = 0;
        const bool is_spot =
            resources.layers == SpotShadowLayers
                ? g_spot_shadow_atlas.compare_exchange_strong(spot, guest_address,
                                                              std::memory_order_relaxed) ||
                      spot == guest_address
                : g_spot_shadow_atlas.load(std::memory_order_relaxed) == guest_address;
        if (is_spot) {
            host_scale = SpotShadowScale();
            size.width = static_cast<u32>(SunShadowSize * host_scale);
            size.height = size.width;
        }
    }
}

bool ImageInfo::IsCompatible(const ImageInfo& info) const {
    return (IsVulkanFormatCompatible(pixel_format, info.pixel_format) ||
            IsVulkanFormatCompatible(info.pixel_format, pixel_format)) &&
           num_samples == info.num_samples && num_bits == info.num_bits;
}

void ImageInfo::UpdateSize() noexcept {
    ASSERT_MSG(array_mode != AmdGpu::ArrayMode::ArrayLinearGeneral,
               "Unhandled array mode: ArrayLinearGeneral");
    if (std::has_single_bit(pitch) && pitch <= 1024 && pitch == size.height && size.depth == 1 &&
        resources.levels == std::bit_width(pitch) && resources.layers == 1 && num_samples == 1 &&
        props.is_block && props.is_pow2 && !alt_tile && tile_mode == AmdGpu::TileMode::Thin1DThin) {
        if (num_bits == 128) {
            const auto& entry = Pow2Bcn128ImageTable[std::bit_width(pitch) - 1];
            mips_layout = entry.mips_layout;
            guest_size = entry.guest_size;
            micro_tiled_mips = entry.micro_tiled_mips;
            return;
        } else if (num_bits == 64) {
            const auto& entry = Pow2Bcn64ImageTable[std::bit_width(pitch) - 1];
            mips_layout = entry.mips_layout;
            guest_size = entry.guest_size;
            micro_tiled_mips = entry.micro_tiled_mips;
            return;
        }
    }
    ComputeImageSize(pitch, size.height, size.depth, resources.levels, resources.layers, num_bits,
                     num_samples, props.is_block, props.is_pow2, alt_tile, tile_mode, array_mode,
                     &guest_size, &micro_tiled_mips, mips_layout.data());
}

s32 ImageInfo::MipOf(const ImageInfo& info) const {
    if (!IsCompatible(info)) {
        return -1;
    }

    if (info.array_mode != array_mode) {
        return -1;
    }

    // Currently we expect only one level to be copied.
    if (resources.levels != 1) {
        return -1;
    }

    const auto info_dim = info.props.is_block ? 2 : 0;
    const auto this_dim = props.is_block ? 2 : 0;

    // Find mip
    auto mip = -1;
    for (auto m = 0; m < info.resources.levels; ++m) {
        const auto& [mip_size, mip_pitch, mip_height, mip_ofs] = info.mips_layout[m];
        const VAddr mip_base = info.guest_address + mip_ofs;
        const VAddr mip_end = mip_base + mip_size;
        const u32 slice_size = mip_size / info.resources.layers;
        if (guest_address >= mip_base && guest_address < mip_end &&
            (guest_address - mip_base) % slice_size == 0 &&
            (pitch >> this_dim) == (mip_pitch >> info_dim)) {
            mip = m;
            break;
        }
    }

    if (mip < 0) {
        return -1;
    }

    // 2D block dimensions of both images should be the same.
    const auto mip_w = std::max(info.size.width >> (mip + info_dim), 1u);
    const auto mip_h = std::max(info.size.height >> (mip + info_dim), 1u);
    const auto this_w = std::max(size.width >> this_dim, 1u);
    const auto this_h = std::max(size.height >> this_dim, 1u);
    if ((this_w != mip_w) || (this_h != mip_h)) {
        return -1;
    }

    const auto mip_d = std::max(info.size.depth >> mip, 1u);
    if (info.type == AmdGpu::ImageType::Color3D && type == AmdGpu::ImageType::Color2D) {
        // In case of 2D array to 3D copy, make sure we have proper number of layers.
        if (resources.layers != mip_d) {
            return -1;
        }
    } else {
        if (type != info.type) {
            return -1;
        }
    }

    return mip;
}

s32 ImageInfo::SliceOf(const ImageInfo& info, s32 mip) const {
    if (!IsCompatible(info)) {
        return -1;
    }

    // Array slices should be of the same type.
    if (type != info.type) {
        return -1;
    }

    // 2D block dimensions of both images should be the same.
    const auto info_dim = info.props.is_block ? 2 : 0;
    const auto mip_w = std::max(info.size.width >> (mip + info_dim), 1u);
    const auto mip_h = std::max(info.size.height >> (mip + info_dim), 1u);
    const auto mip_p = std::max<u32>(info.mips_layout[mip].pitch >> info_dim, 1u);

    const auto this_dim = props.is_block ? 2 : 0;
    const auto this_w = std::max(size.width >> this_dim, 1u);
    const auto this_h = std::max(size.height >> this_dim, 1u);
    const auto this_p = std::max(pitch >> this_dim, 1u);
    if ((this_w != mip_w) || (this_h != mip_h) || (this_p != mip_p)) {
        return -1;
    }

    // Check for size alignment.
    const u32 slice_size = info.mips_layout[mip].size / info.resources.layers;
    if (guest_size % slice_size != 0) {
        return -1;
    }

    // Ensure that address is aligned too.
    const auto addr_diff = guest_address - (info.guest_address + info.mips_layout[mip].offset);
    if ((addr_diff % guest_size) != 0) {
        return -1;
    }

    return addr_diff / guest_size;
}

} // namespace Render
