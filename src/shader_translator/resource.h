// SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"
#include "shader_translator/ir/type.h"
#include "render/amdgpu/resource.h"

#include <cstdlib>
#include <string_view>
#include <array>
#include <boost/container/static_vector.hpp>

namespace Shader {

static constexpr u32 NUM_USER_DATA_REGS = 16;
static constexpr u32 NUM_IMAGES = 64;
static constexpr u32 NUM_BUFFERS = 40;
static constexpr u32 NUM_SAMPLERS = 16;
static constexpr u32 NUM_FMASKS = 8;

using SharpLocation = u16;

constexpr SharpLocation UNKNOWN_LOCATION = std::numeric_limits<u16>::max();

template <typename T>
struct SharpFetch {
    static constexpr std::size_t N = sizeof(T) / sizeof(u32);
    static_assert(N <= 8);

    enum class Summary : u8 {
        SingleLoad,
        MultiLoad,
        Invalid,
    };

    Summary summary{Summary::MultiLoad};
    std::array<u32, N> immediates;
    std::array<SharpLocation, N> offsets;
    u8 load_mask;

    bool operator==(const SharpFetch&) const = default;

    template <u32 num_dwords = N>
        requires(num_dwords <= N)
    constexpr bool Fetch(const u32* flatbuf, T* out) const {
        if (summary == Summary::SingleLoad) [[likely]] {
            std::memcpy(out, flatbuf + offsets[0], num_dwords * sizeof(u32));
            return true;
        } else if (summary == Summary::Invalid) [[unlikely]] {
            return false;
        }
        u8 mask = load_mask;
        std::array<u32, num_dwords> out_dw;
        for (u32 i = 0; i < num_dwords; i++) {
            out_dw[i] = (mask & 1) ? flatbuf[offsets[i]] : immediates[i];
            mask >>= 1;
        }
        std::memcpy(out, out_dw.data(), sizeof(out_dw));
        return true;
    }
};

enum class SharpFetchPostOp : u8 {
    None,
    // For buffers
    BitwiseOrDw1WithImm,
    OffsetByProgramBase,
    // For images,
    ConvertCubeTo2DArray,
    // For samplers
    DisableAnisoIfSingleLod,
    ForceRepeatXyzClamp,
    ForceLastTexelXyClamp,
    ClearAnisoRatioAndThreshold,
};

enum class BufferType : u8 {
    Guest,
    Flatbuf,
    BdaPagetable,
    FaultBuffer,
    GdsBuffer,
    SharedMemory,
    ClipPlanes,
};

struct BufferResource {
    SharpFetch<AmdGpu::Buffer> sharp_fetch{};
    IR::Type used_types{};
    BufferType buffer_type{};
    bool is_written{};
    bool is_formatted{};
    SharpFetchPostOp post_op{};
    u32 post_op_dw1_mask{};

    bool IsSpecial() const noexcept {
        return buffer_type != BufferType::Guest;
    }

    constexpr AmdGpu::Buffer GetSharp(const auto& info) const noexcept {
        AmdGpu::Buffer buffer;
        if (!sharp_fetch.Fetch(info.FlatBuf().data(), &buffer)) {
            return AmdGpu::Buffer::Null();
        }
        if (info.generic_buffers && IsRuntimeFormat()) {
            // Translated ahead without V#s (Info::generic_buffers): a formatted buffer is taken
            // as having 32-bit components, as inFAMOUS Second Son's compute shaders' are, for
            // the address calculation. Untyped loads and stores read the actual format when the
            // shader runs (LoadBufferFormatGeneric); dispatches binding a format they can't take
            // don't use the translation (IsGenericLoadFormat, IsGenericStoreFormat).
            buffer.data_format = u32(AmdGpu::DataFormat::Format32_32_32_32);
            buffer.num_format = u32(AmdGpu::NumberFormat::Float);
            buffer.dst_sel_x = u32(AmdGpu::CompSwizzle::Red);
            buffer.dst_sel_y = u32(AmdGpu::CompSwizzle::Green);
            buffer.dst_sel_z = u32(AmdGpu::CompSwizzle::Blue);
            buffer.dst_sel_w = u32(AmdGpu::CompSwizzle::Alpha);
        }
        if (post_op == SharpFetchPostOp::BitwiseOrDw1WithImm) {
            reinterpret_cast<u32*>(&buffer)[1] |= post_op_dw1_mask;
        } else if (post_op == SharpFetchPostOp::OffsetByProgramBase) {
            buffer.base_address += info.PgmBase();
        }
        if (!buffer.Valid()) {
            return AmdGpu::Buffer::Null();
        }
        return buffer;
    }

    /// Whether this is a formatted buffer whose format comes from user data, so only known when
    /// the shader runs, rather than from constants of the code.
    bool IsRuntimeFormat() const noexcept {
        return is_formatted && sharp_fetch.summary != SharpFetch<AmdGpu::Buffer>::Summary::Invalid &&
               (sharp_fetch.load_mask & 8) != 0;
    }

    /// Whether a V#'s format has 32-bit components that need no conversion.
    static bool Is32BitFormat(const AmdGpu::Buffer& buffer) noexcept {
        const auto format = AmdGpu::DataFormat(buffer.data_format);
        const auto number = AmdGpu::NumberFormat(buffer.num_format);
        return (format == AmdGpu::DataFormat::Format32 ||
                format == AmdGpu::DataFormat::Format32_32 ||
                format == AmdGpu::DataFormat::Format32_32_32 ||
                format == AmdGpu::DataFormat::Format32_32_32_32) &&
               (number == AmdGpu::NumberFormat::Float || number == AmdGpu::NumberFormat::Uint ||
                number == AmdGpu::NumberFormat::Sint);
    }

    /// Whether generic loads can read a formatted buffer with this V#: 32-bit components, or
    /// 16_16_16_16 as unorm, snorm, uint, sint, snorm_nz or float, with any dst_sel (see
    /// LoadBufferFormatGeneric).
    static bool IsGenericLoadFormat(const AmdGpu::Buffer& buffer) noexcept {
        if (Is32BitFormat(buffer)) {
            return true;
        }
        const auto number = AmdGpu::NumberFormat(buffer.num_format);
        return AmdGpu::DataFormat(buffer.data_format) == AmdGpu::DataFormat::Format16_16_16_16 &&
               number != AmdGpu::NumberFormat::Uscaled && number != AmdGpu::NumberFormat::Sscaled;
    }

    /// Whether generic stores can write a formatted buffer with this V#: 32-bit components put
    /// in order by dst_sel (see StoreBufferFormatGeneric).
    static bool IsGenericStoreFormat(const AmdGpu::Buffer& buffer) noexcept {
        if (!Is32BitFormat(buffer)) {
            return false;
        }
        const u32 num_components = AmdGpu::NumComponents(AmdGpu::DataFormat(buffer.data_format));
        const std::array<u32, 4> selects = {u32(buffer.dst_sel_x), u32(buffer.dst_sel_y),
                                            u32(buffer.dst_sel_z), u32(buffer.dst_sel_w)};
        for (u32 i = 0; i < num_components; ++i) {
            if (selects[i] != u32(AmdGpu::CompSwizzle::Red) + i) {
                return false;
            }
        }
        return true;
    }
};
using BufferResourceList = boost::container::static_vector<BufferResource, NUM_BUFFERS>;

enum class MipStorageFallbackMode : u16 {
    None,
    DynamicIndex,
    ConstantIndex,
};

struct ImageResource {
    SharpFetch<AmdGpu::Image> sharp_fetch{};
    bool is_depth{};
    bool is_atomic{};
    bool is_array{};
    bool is_written{};
    bool is_r128{};
    u8 constant_mip_index{};
    MipStorageFallbackMode mip_fallback_mode{};
    SharpFetchPostOp post_op{};

    constexpr AmdGpu::Image GetSharp(const auto& info) const noexcept {
        AmdGpu::Image image{};
        if (!Fetch(info.FlatBuf().data(), &image)) {
            return AmdGpu::Image::Null(is_depth);
        }
        if (post_op == SharpFetchPostOp::ConvertCubeTo2DArray) {
            image.type = u64(AmdGpu::ImageType::Color2DArray);
            image.depth = (image.depth + 1) * 6 - 1;
        }
        if (!image.Valid()) {
            image = AmdGpu::Image::Null(is_depth);
        } else if (is_depth) {
            const auto data_fmt = image.GetDataFmt();
            if (data_fmt != AmdGpu::DataFormat::Format16 &&
                data_fmt != AmdGpu::DataFormat::Format32) {
                image = AmdGpu::Image::Null(true);
            }
        }
        return image;
    }

    constexpr bool Fetch(const u32* flatbuf, AmdGpu::Image* out) const {
        if (!is_r128) {
            // Fetch full 8 byte T#
            return sharp_fetch.Fetch(flatbuf, out);
        }
        // Fetch r128 T# and fix pitch
        if (!sharp_fetch.Fetch<4>(flatbuf, out)) {
            return false;
        }
        out->pitch = out->width;
        return true;
    }

    u32 NumBindings(const auto& info) const {
        const AmdGpu::Image tsharp = GetSharp(info);
        return (mip_fallback_mode == MipStorageFallbackMode::DynamicIndex)
                   ? (tsharp.last_level - tsharp.base_level + 1)
                   : 1;
    }
};
using ImageResourceList = boost::container::static_vector<ImageResource, NUM_IMAGES>;

struct SamplerResource {
    SharpFetch<AmdGpu::Sampler> sharp_fetch{};
    SharpFetchPostOp post_op{};
    SharpLocation post_op_tsharp_dw3_off{};
    bool is_depth{};

    constexpr AmdGpu::Sampler GetSharp(const auto& info) const noexcept {
        AmdGpu::Sampler sampler{};
        sharp_fetch.Fetch(info.FlatBuf().data(), &sampler);
        if (post_op == SharpFetchPostOp::DisableAnisoIfSingleLod) {
            const u32 tsharp_dw3 = info.FlatBuf()[post_op_tsharp_dw3_off];
            if (((tsharp_dw3 >> 12) & 0xff) == 0) {
                sampler.max_aniso.Assign(AmdGpu::AnisoRatio::One);
            }
        } else if (post_op == SharpFetchPostOp::ForceRepeatXyzClamp) {
            sampler.clamp_x.Assign(AmdGpu::ClampMode::Wrap);
            sampler.clamp_y.Assign(AmdGpu::ClampMode::Wrap);
            sampler.clamp_z.Assign(AmdGpu::ClampMode::Wrap);
        } else if (post_op == SharpFetchPostOp::ForceLastTexelXyClamp) {
            sampler.clamp_x.Assign(AmdGpu::ClampMode::ClampLastTexel);
            sampler.clamp_y.Assign(AmdGpu::ClampMode::ClampLastTexel);
            sampler.clamp_z.Assign(AmdGpu::ClampMode::Wrap);
        } else if (post_op == SharpFetchPostOp::ClearAnisoRatioAndThreshold) {
            sampler.max_aniso.Assign(AmdGpu::AnisoRatio::One);
            sampler.aniso_threshold.Assign(0);
        }
        return sampler;
    }
};
using SamplerResourceList = boost::container::static_vector<SamplerResource, NUM_SAMPLERS>;

struct FMaskResource {
    SharpLocation sharp_idx;

    constexpr AmdGpu::Image GetSharp(const auto& info) const noexcept {
        return info.template ReadUdSharp<AmdGpu::Image>(sharp_idx);
    }
};
using FMaskResourceList = boost::container::static_vector<FMaskResource, NUM_FMASKS>;

/// settings.ini dlss_lod_bias (INFAMOUS_DLSS_LOD_BIAS): off leaves the upscaler's LOD bias out of
/// pixel shaders, so their translations are the same as before it existed (and so is the cache key).
inline bool SceneLodBiasInShaders() {
    static const bool on = [] {
        const char* v = std::getenv("INFAMOUS_DLSS_LOD_BIAS");
        return !(v && std::string_view{v} == "off");
    }();
    return on;
}

struct PushData {
    static constexpr u32 XOffsetIndex = 0;
    static constexpr u32 YOffsetIndex = 1;
    static constexpr u32 XScaleIndex = 2;
    static constexpr u32 YScaleIndex = 3;
    static constexpr u32 BufOffsetIndex = 4;
    /// After the three buf_offsets members.
    static constexpr u32 JitterXIndex = 7;
    static constexpr u32 JitterYIndex = 8;

    float xoffset;
    float yoffset;
    float xscale;
    float yscale;
    std::array<u8, NUM_BUFFERS> buf_offsets;
    /// Added to a vertex shader's clip-space position times w: DLSS's sub-pixel jitter in
    /// place of the game's own (vk_dlss.h). 0 for every draw but the scene's.
    float jitter_x;
    /// Not read since the jitter went off (EmitEpilogue), so it carries the LOD bias added to pixel
    /// shaders' implicit-LOD samples (vk_dlss.h SceneLodBias). Keeps its place and name: the block
    /// is part of every translation, and the hand-written game shaders are used only when a
    /// translation is the same byte for byte (PipelineCache::GetGameShader).
    float jitter_y;

    void AddOffset(u32 binding, u32 offset) {
        ASSERT(offset < 256 && binding < buf_offsets.size());
        buf_offsets[binding] = offset;
    }
};
static_assert(sizeof(PushData) <= 128,
              "PushData size is greater than minimum size guaranteed by Vulkan spec");

} // namespace Shader
