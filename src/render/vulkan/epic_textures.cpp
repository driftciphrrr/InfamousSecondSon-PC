// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#include <spirv/unified1/GLSL.std.450.h>
#include <spirv/unified1/spirv.hpp>

#include "common/logging/log.h"
#include "render/texture_cache/sampler.h"
#include "render/vulkan/epic_textures.h"
#include "render/vulkan/vk_dlss.h"

namespace Render::Vk {
namespace {

using Id = u32;

/// The G-buffer passes write 5 or 6 targets.
constexpr u32 MinOutputs = 5;

float UpscalerBias() {
    switch (Dlss::GetMode()) {
    case Dlss::Mode::Quality:
        return -0.585f;
    case Dlss::Mode::Balanced:
        return -0.786f;
    case Dlss::Mode::Performance:
        return -1.0f;
    case Dlss::Mode::UltraPerformance:
        return -1.585f;
    default:
        return 0.0f;
    }
}

struct Sample {
    size_t end;  ///< Index of the word after the instruction.
    Id sampled_image;
    Id image;
    Id coords;
    Id result;
};

/// Appends SPIR-V instructions.
struct Writer {
    std::vector<u32> words;
    u32& bound;

    Id Next() {
        return bound++;
    }
    void Op(spv::Op op, std::initializer_list<u32> operands) {
        words.push_back(static_cast<u32>(operands.size() + 1) << 16 | static_cast<u32>(op));
        words.insert(words.end(), operands);
    }
    /// An instruction with a result: type, then its id, then the operands.
    Id Res(spv::Op op, Id type, std::initializer_list<u32> operands) {
        const Id id = Next();
        words.push_back(static_cast<u32>(operands.size() + 3) << 16 | static_cast<u32>(op));
        words.push_back(type);
        words.push_back(id);
        words.insert(words.end(), operands);
        return id;
    }
};

} // namespace

std::optional<std::vector<u32>> EpicTextureShader(std::span<const u32> spv) {
    static const bool enabled = [] {
        const char* env = std::getenv("INFAMOUS_EPIC_DETAIL");
        return !(env && env[0] == '0');
    }();
    if (!enabled || TextureQuality() != TextureQualityLevel::Epic || spv.size() < 5 ||
        spv[0] != spv::MagicNumber) {
        return std::nullopt;
    }

    // ---- What the module has ----
    Id f32{}, vec2{}, vec4{}, glsl{};
    bool fragment = false, image_query = false;
    size_t first_function = 0;
    std::unordered_set<Id> output_vars, image_types, sampled_types, vec2_values;
    std::unordered_map<Id, Id> sampled_source; // OpSampledImage result -> image
    std::unordered_set<Id> located;
    std::vector<Sample> samples;
    for (size_t i = 5; i < spv.size();) {
        const u32 length = spv[i] >> 16;
        const auto op = static_cast<spv::Op>(spv[i] & 0xffff);
        if (length == 0 || i + length > spv.size()) {
            return std::nullopt;
        }
        const u32* w = &spv[i];
        switch (op) {
        case spv::OpCapability:
            image_query |= w[1] == spv::CapabilityImageQuery;
            break;
        case spv::OpExtInstImport:
            if (std::string_view{reinterpret_cast<const char*>(w + 2)} == "GLSL.std.450") {
                glsl = w[1];
            }
            break;
        case spv::OpEntryPoint:
            fragment |= w[1] == spv::ExecutionModelFragment;
            break;
        case spv::OpDecorate:
            if (w[2] == spv::DecorationLocation) {
                located.insert(w[1]);
            }
            break;
        case spv::OpTypeFloat:
            if (w[2] == 32) {
                f32 = w[1];
            }
            break;
        case spv::OpTypeVector:
            if (w[2] == f32 && w[3] == 2) {
                vec2 = w[1];
            } else if (w[2] == f32 && w[3] == 4) {
                vec4 = w[1];
            }
            break;
        case spv::OpTypeImage:
            // Plain 2D colour textures: float, not depth, arrayed or multisampled, sampled.
            if (w[2] == f32 && w[3] == spv::Dim2D && w[4] == 0 && w[5] == 0 && w[6] == 0 &&
                w[7] == 1) {
                image_types.insert(w[1]);
            }
            break;
        case spv::OpTypeSampledImage:
            if (image_types.contains(w[2])) {
                sampled_types.insert(w[1]);
            }
            break;
        case spv::OpVariable:
            if (w[3] == spv::StorageClassOutput && located.contains(w[2])) {
                output_vars.insert(w[2]);
            }
            break;
        case spv::OpFunction:
            if (first_function == 0) {
                first_function = i;
            }
            break;
        case spv::OpSampledImage:
            if (sampled_types.contains(w[1])) {
                sampled_source[w[2]] = w[3];
            }
            break;
        case spv::OpImageSampleImplicitLod:
            // No image operands: the plain reads surfaces are made of.
            if (w[1] == vec4 && sampled_source.contains(w[3]) &&
                (length == 5 || (length == 6 && w[5] == 0))) {
                samples.push_back({i + length, w[3], sampled_source[w[3]], w[4], w[2]});
            }
            break;
        default:
            // Coordinates have to be vec2 (checked by type below).
            if (length >= 3 && vec2 != 0 && first_function != 0 && w[1] == vec2) {
                vec2_values.insert(w[2]);
            }
            break;
        }
        i += length;
    }
    std::erase_if(samples, [&](const Sample& s) { return !vec2_values.contains(s.coords); });
    if (!fragment || output_vars.size() < MinOutputs || samples.empty() || !image_query ||
        first_function == 0 || !f32 || !vec2 || !vec4 || !glsl) {
        return std::nullopt;
    }

    // ---- New types and constants ----
    u32 bound = spv[3];
    Writer decl{{}, bound};
    const auto constant = [&](float v) {
        return decl.Res(spv::OpConstant, f32, {std::bit_cast<u32>(v)});
    };
    const auto splat = [&](Id c) {
        return decl.Res(spv::OpConstantComposite, vec4, {c, c, c, c});
    };
    const Id zero = constant(0.0f), one = constant(1.0f), half = constant(0.5f);
    const Id zero4 = splat(zero), one4 = splat(one);
    const float bias_value = UpscalerBias();
    const Id bias = constant(bias_value);
    const Id blur_step = constant(2.5f);
    const Id sharpness = constant(0.45f);
    // Function types, unless the module has them.
    const auto function_type = [&](std::initializer_list<u32> params, Id result) {
        for (size_t i = 5; i < first_function; i += spv[i] >> 16) {
            const u32 length = spv[i] >> 16;
            if (static_cast<spv::Op>(spv[i] & 0xffff) == spv::OpTypeFunction &&
                length == params.size() + 3 && spv[i + 2] == result &&
                std::equal(params.begin(), params.end(), spv.begin() + i + 3)) {
                return spv[i + 1];
            }
        }
        const Id id = decl.Next();
        decl.words.push_back(static_cast<u32>(params.size() + 3) << 16 | spv::OpTypeFunction);
        decl.words.push_back(id);
        decl.words.push_back(result);
        decl.words.insert(decl.words.end(), params);
        return id;
    };
    const Id detail_type = function_type({vec4, vec4, f32}, vec4);

    // ---- EpicDetail(s, blur, lod) ----
    // Sharper as soon as the texture is drawn near its own size, by its own contrast (s - blur).
    // Nothing is made up: noise finer than the texels was tried and looked like dirt on clean
    // surfaces (2026-11-24).
    Writer fn{{}, bound};
    const auto ext = [&](Id type, u32 inst, std::initializer_list<u32> args) {
        const Id id = fn.Next();
        fn.words.push_back(static_cast<u32>(args.size() + 5) << 16 | spv::OpExtInst);
        fn.words.insert(fn.words.end(), {type, id, glsl, inst});
        fn.words.insert(fn.words.end(), args);
        return id;
    };
    const Id detail = fn.Next();
    {
        fn.Op(spv::OpFunction, {vec4, detail, spv::FunctionControlMaskNone, detail_type});
        const Id s = fn.Res(spv::OpFunctionParameter, vec4, {});
        const Id blur = fn.Res(spv::OpFunctionParameter, vec4, {});
        const Id lod = fn.Res(spv::OpFunctionParameter, f32, {});
        fn.Op(spv::OpLabel, {fn.Next()});
        const Id diff = fn.Res(spv::OpFSub, vec4, {s, blur});
        const Id mag = fn.Res(spv::OpFNegate, f32, {lod}); // > 0: larger than its texels
        const Id m0 = fn.Res(spv::OpFMul, f32, {fn.Res(spv::OpFAdd, f32, {mag, one}), half});
        const Id m1 = ext(f32, GLSLstd450FClamp, {m0, zero, one});
        const Id m = fn.Res(spv::OpFMul, f32, {m1, sharpness});
        const Id add = fn.Res(spv::OpVectorTimesScalar, vec4, {diff, m});
        const Id out = fn.Res(spv::OpFAdd, vec4, {s, add});
        // Inside the format's range (0..1, or what it held if it goes further); alpha as it was.
        const Id low = ext(vec4, GLSLstd450FMin, {s, zero4});
        const Id high = ext(vec4, GLSLstd450FMax, {s, one4});
        const Id clamped = ext(vec4, GLSLstd450FClamp, {out, low, high});
        fn.Op(spv::OpReturnValue,
              {fn.Res(spv::OpVectorShuffle, vec4, {clamped, s, 0, 1, 2, 7})});
        fn.Op(spv::OpFunctionEnd, {});
    }

    // ---- The module again, with each sample followed by its detail ----
    std::vector<u32> out;
    out.reserve(spv.size() + decl.words.size() + fn.words.size() + samples.size() * 48);
    out.insert(out.end(), spv.begin(), spv.begin() + first_function);
    const size_t declarations_at = out.size();
    size_t from = first_function;
    Writer call{{}, bound};
    for (const Sample& s : samples) {
        // The sample itself under a new id, the result keeps the old one.
        const size_t start = [&] {
            size_t at = s.end - 6;
            return (spv[at] & 0xffff) == spv::OpImageSampleImplicitLod && (spv[at] >> 16) == 6
                       ? at
                       : s.end - 5;
        }();
        out.insert(out.end(), spv.begin() + from, spv.begin() + start);
        call.words.clear();
        const Id raw = bias_value != 0.0f
                           ? call.Res(spv::OpImageSampleImplicitLod, vec4,
                                      {s.sampled_image, s.coords, spv::ImageOperandsBiasMask, bias})
                           : call.Res(spv::OpImageSampleImplicitLod, vec4,
                                      {s.sampled_image, s.coords});
        const Id query = call.Res(spv::OpImageQueryLod, vec2, {s.sampled_image, s.coords});
        const Id lod = call.Res(spv::OpCompositeExtract, f32, {query, 1});
        const Id biased = call.Res(spv::OpFAdd, f32, {lod, bias});
        Id positive = call.Next();
        call.Op(spv::OpExtInst, {f32, positive, glsl, GLSLstd450FMax, biased, zero});
        const Id blur_lod = call.Res(spv::OpFAdd, f32, {positive, blur_step});
        const Id blur = call.Res(spv::OpImageSampleExplicitLod, vec4,
                                 {s.sampled_image, s.coords, spv::ImageOperandsLodMask, blur_lod});
        call.Op(spv::OpFunctionCall, {vec4, s.result, detail, raw, blur, lod});
        out.insert(out.end(), call.words.begin(), call.words.end());
        from = s.end;
    }
    out.insert(out.end(), spv.begin() + from, spv.end());
    out.insert(out.end(), fn.words.begin(), fn.words.end());
    out.insert(out.begin() + declarations_at, decl.words.begin(), decl.words.end());
    out[3] = bound;

    static std::atomic<u32> made{0};
    if (const u32 n = made.fetch_add(1, std::memory_order_relaxed); n == 0 || (n + 1) % 100 == 0) {
        LOG_INFO(Render_Vulkan, "Epic textures: {} surface shaders ({} samples in this one, bias {})",
                 n + 1, samples.size(), bias_value);
    }
    return out;
}

} // namespace Render::Vk
