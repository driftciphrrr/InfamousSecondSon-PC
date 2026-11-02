// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <limits>

#include "shader_translator/backend/spirv/emit_spirv_instructions.h"
#include "shader_translator/backend/spirv/spirv_emit_context.h"
#include "shader_translator/ir/debug_print.h"
#include "shader_translator/ir/microinstruction.h"
#include "shader_translator/shader_fixes.h"

namespace Shader::Backend::SPIRV {

/// Shader::PositionGuard: a position not finite or past 1e6 becomes NaN, dropping its triangles.
void GuardPosition(EmitContext& ctx) {
    const Id position{ctx.OpLoad(ctx.F32[4], ctx.output_position)};
    const Id bad_float{ctx.OpLogicalOr(ctx.U1[1], ctx.OpAny(ctx.U1[1], ctx.OpIsNan(ctx.U1[4], position)),
                                       ctx.OpAny(ctx.U1[1], ctx.OpIsInf(ctx.U1[4], position)))};
    const Id limit{ctx.Constant(ctx.F32[1], 1.0e6f)};
    const Id limits{ctx.OpCompositeConstruct(ctx.F32[4], std::array<Id, 4>{limit, limit, limit, limit})};
    const Id too_far{ctx.OpAny(ctx.U1[1], ctx.OpFOrdGreaterThan(
                                               ctx.U1[4], ctx.OpFAbs(ctx.F32[4], position), limits))};
    const Id bad{ctx.OpLogicalOr(ctx.U1[1], bad_float, too_far)};
    const Id nan{ctx.Constant(ctx.F32[1], std::numeric_limits<float>::quiet_NaN())};
    const Id nans{ctx.OpCompositeConstruct(ctx.F32[4], std::array<Id, 4>{nan, nan, nan, nan})};
    const Id bads{ctx.OpCompositeConstruct(ctx.U1[4], std::array<Id, 4>{bad, bad, bad, bad})};
    ctx.OpStore(ctx.output_position, ctx.OpSelect(ctx.F32[4], bads, nans, position));
    ctx.Name(position, "infamous_position_guard");
}

void EmitPrologue(EmitContext& ctx) {
    if (ctx.hw_stage == HwStage::Fragment) {
        ctx.DefineAmdPerVertexAttribs();
    }
    if (ctx.info.loads.Get(IR::Attribute::WorkgroupIndex)) {
        ctx.DefineWorkgroupIndex();
    }
    ctx.DefineBufferProperties();
}

void ConvertDepthMode(EmitContext& ctx) {
    const Id type{ctx.F32[1]};
    const Id position{ctx.OpLoad(ctx.F32[4], ctx.output_position)};
    const Id z{ctx.OpCompositeExtract(type, position, 2u)};
    const Id w{ctx.OpCompositeExtract(type, position, 3u)};
    const Id screen_depth{ctx.OpFMul(type, ctx.OpFAdd(type, z, w), ctx.Constant(type, 0.5f))};
    const Id vector{ctx.OpCompositeInsert(ctx.F32[4], screen_depth, position, 2u)};
    ctx.OpStore(ctx.output_position, vector);
}

void ConvertPositionToClipSpace(EmitContext& ctx) {
    ASSERT_MSG(!ctx.info.stores.GetAny(IR::Attribute::ViewportIndex),
               "Multi-viewport with shader clip space conversion not yet implemented.");

    const Id type{ctx.F32[1]};
    Id position{ctx.OpLoad(ctx.F32[4], ctx.output_position)};
    const Id x{ctx.OpCompositeExtract(type, position, 0u)};
    const Id y{ctx.OpCompositeExtract(type, position, 1u)};
    const Id z{ctx.OpCompositeExtract(type, position, 2u)};
    const Id w{ctx.OpCompositeExtract(type, position, 3u)};
    const Id xoffset_ptr{ctx.OpAccessChain(ctx.TypePointer(spv::StorageClass::PushConstant, type),
                                           ctx.push_data_block,
                                           ctx.ConstU32(PushData::XOffsetIndex))};
    const Id xoffset{ctx.OpLoad(type, xoffset_ptr)};
    const Id yoffset_ptr{ctx.OpAccessChain(ctx.TypePointer(spv::StorageClass::PushConstant, type),
                                           ctx.push_data_block,
                                           ctx.ConstU32(PushData::YOffsetIndex))};
    const Id yoffset{ctx.OpLoad(type, yoffset_ptr)};
    const Id xscale_ptr{ctx.OpAccessChain(ctx.TypePointer(spv::StorageClass::PushConstant, type),
                                          ctx.push_data_block,
                                          ctx.ConstU32(PushData::XScaleIndex))};
    const Id xscale{ctx.OpLoad(type, xscale_ptr)};
    const Id yscale_ptr{ctx.OpAccessChain(ctx.TypePointer(spv::StorageClass::PushConstant, type),
                                          ctx.push_data_block,
                                          ctx.ConstU32(PushData::YScaleIndex))};
    const Id yscale{ctx.OpLoad(type, yscale_ptr)};
    const Id vport_w =
        ctx.Constant(type, float(std::min<u32>(ctx.profile.max_viewport_width / 2, 8_KB)));
    const Id wnd_x = ctx.OpFAdd(type, ctx.OpFMul(type, x, xscale), xoffset);
    const Id ndc_x = ctx.OpFSub(type, ctx.OpFDiv(type, wnd_x, vport_w), ctx.Constant(type, 1.f));
    const Id vport_h =
        ctx.Constant(type, float(std::min<u32>(ctx.profile.max_viewport_height / 2, 8_KB)));
    const Id wnd_y = ctx.OpFAdd(type, ctx.OpFMul(type, y, yscale), yoffset);
    const Id ndc_y = ctx.OpFSub(type, ctx.OpFDiv(type, wnd_y, vport_h), ctx.Constant(type, 1.f));
    const Id vector{ctx.OpCompositeConstruct(ctx.F32[4], std::array<Id, 4>({ndc_x, ndc_y, z, w}))};
    ctx.OpStore(ctx.output_position, vector);
}

/// DLSS's sub-pixel jitter (push constants, 0 for draws outside the game's scene): clip-space
/// x and y move by jitter * w, a fixed offset in pixels after the divide, as a projection
/// matrix's jitter does.
void ApplyJitter(EmitContext& ctx) {
    const Id type{ctx.F32[1]};
    const auto load = [&](u32 index) {
        return ctx.OpLoad(type, ctx.OpAccessChain(
                                    ctx.TypePointer(spv::StorageClass::PushConstant, type),
                                    ctx.push_data_block, ctx.ConstU32(index)));
    };
    const Id position{ctx.OpLoad(ctx.F32[4], ctx.output_position)};
    const Id w{ctx.OpCompositeExtract(type, position, 3u)};
    const Id x{ctx.OpFAdd(type, ctx.OpCompositeExtract(type, position, 0u),
                          ctx.OpFMul(type, load(PushData::JitterXIndex), w))};
    const Id y{ctx.OpFAdd(type, ctx.OpCompositeExtract(type, position, 1u),
                          ctx.OpFMul(type, load(PushData::JitterYIndex), w))};
    const Id with_x{ctx.OpCompositeInsert(ctx.F32[4], x, position, 0u)};
    ctx.OpStore(ctx.output_position, ctx.OpCompositeInsert(ctx.F32[4], y, with_x, 1u));
}

void EmitEpilogue(EmitContext& ctx) {
    if (ctx.hw_stage == HwStage::Vertex && ctx.output_position.value != 0 &&
        PositionGuard::Applies(ctx.info.pgm_hash)) {
        GuardPosition(ctx);
    }
    if (ctx.hw_stage == HwStage::Vertex &&
        ctx.runtime_info.hw.vs.emulate_depth_negative_one_to_one) {
        ConvertDepthMode(ctx);
    }
    if (ctx.hw_stage == HwStage::Vertex && ctx.runtime_info.hw.vs.clip_disable) {
        ConvertPositionToClipSpace(ctx);
    } else if (false && ctx.hw_stage == HwStage::Vertex && ctx.output_position.value != 0) {
        // Off: the Halton jitter failed (2026-10-25) and every scene shader changed with it.
        // Screen-space draws (clip disabled) never had the game's projection jitter.
        ApplyJitter(ctx);
    }
}

void EmitDiscard(EmitContext& ctx) {
    ctx.OpDemoteToHelperInvocationEXT();
}

void EmitDiscardCond(EmitContext& ctx, Id condition) {
    const Id kill_label{ctx.OpLabel()};
    const Id merge_label{ctx.OpLabel()};
    ctx.OpSelectionMerge(merge_label, spv::SelectionControlMask::MaskNone);
    ctx.OpBranchConditional(condition, kill_label, merge_label);
    ctx.AddLabel(kill_label);
    ctx.OpDemoteToHelperInvocationEXT();
    ctx.OpBranch(merge_label);
    ctx.AddLabel(merge_label);
}

void EmitEmitVertex(EmitContext& ctx) {
    ctx.OpEmitVertex();
}

void EmitEmitPrimitive(EmitContext& ctx) {
    ctx.OpEndPrimitive();
}

void EmitEmitVertex(EmitContext& ctx, const IR::Value& stream) {
    UNREACHABLE_MSG("Geometry streams");
}

void EmitEndPrimitive(EmitContext& ctx, const IR::Value& stream) {
    UNREACHABLE_MSG("Geometry streams");
}

void EmitDebugPrint(EmitContext& ctx, IR::Inst* inst, Id fmt, Id arg0, Id arg1, Id arg2, Id arg3) {
    IR::DebugPrintFlags flags = inst->Flags<IR::DebugPrintFlags>();
    std::array<Id, IR::DEBUGPRINT_NUM_FORMAT_ARGS> fmt_args = {arg0, arg1, arg2, arg3};
    auto fmt_args_span = std::span<Id>(fmt_args.begin(), fmt_args.begin() + flags.num_args);
    ctx.OpDebugPrintf(fmt, fmt_args_span);
}

Id EmitMemtime(EmitContext& ctx) {
    if (ctx.profile.supports_shader_subgroup_clock) {
        return ctx.OpReadClockKHR(ctx.U64, ctx.ConstU32(std::to_underlying(spv::Scope::Subgroup)));
    } else {
        return ctx.Constant(ctx.U64, 1U);
    }
}

} // namespace Shader::Backend::SPIRV
