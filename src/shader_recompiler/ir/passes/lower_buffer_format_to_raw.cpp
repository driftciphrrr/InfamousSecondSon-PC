// SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include "shader_recompiler/info.h"
#include "shader_recompiler/ir/basic_block.h"
#include "shader_recompiler/ir/ir_emitter.h"
#include "shader_recompiler/ir/program.h"
#include "shader_recompiler/ir/reinterpret.h"
#include "video_core/amdgpu/resource.h"

namespace Shader::Optimization {

struct FormatInfo {
    AmdGpu::DataFormat data_format;
    AmdGpu::NumberFormat num_format;
    AmdGpu::CompMapping swizzle;
    AmdGpu::NumberConversion num_conversion;
    u32 num_components;
};

static bool IsBufferFormatLoad(const IR::Inst& inst) {
    return inst.GetOpcode() == IR::Opcode::LoadBufferFormatF32;
}

static bool IsBufferFormatStore(const IR::Inst& inst) {
    return inst.GetOpcode() == IR::Opcode::StoreBufferFormatF32;
}

static IR::Value LoadBufferFormat(IR::IREmitter& ir, const IR::Value handle, const IR::U32 address,
                                  const IR::BufferInstInfo info, const FormatInfo& format_info) {
    IR::Value interpreted;
    switch (format_info.data_format) {
    case AmdGpu::DataFormat::FormatInvalid:
        interpreted = ir.Imm32(0.f);
        break;
    case AmdGpu::DataFormat::Format8: {
        const auto raw = ir.UConvert(32, ir.LoadBufferU8(handle, address, info));
        const auto unpacked = ir.Unpack4x8(format_info.num_format, raw);
        interpreted = ir.CompositeExtract(unpacked, 0);
        break;
    }
    case AmdGpu::DataFormat::Format8_8: {
        const auto raw = ir.UConvert(32, ir.LoadBufferU16(handle, address, info));
        const auto unpacked = ir.Unpack4x8(format_info.num_format, raw);
        interpreted = ir.CompositeConstruct(ir.CompositeExtract(unpacked, 0),
                                            ir.CompositeExtract(unpacked, 1));
        break;
    }
    case AmdGpu::DataFormat::Format8_8_8_8:
        interpreted = ir.Unpack4x8(format_info.num_format,
                                   IR::U32{ir.LoadBufferU32(1, handle, address, info)});
        break;
    case AmdGpu::DataFormat::Format16: {
        const auto raw = ir.UConvert(32, ir.LoadBufferU16(handle, address, info));
        const auto unpacked = ir.Unpack2x16(format_info.num_format, raw);
        interpreted = ir.CompositeExtract(unpacked, 0);
        break;
    }
    case AmdGpu::DataFormat::Format16_16:
        interpreted = ir.Unpack2x16(format_info.num_format,
                                    IR::U32{ir.LoadBufferU32(1, handle, address, info)});
        break;
    case AmdGpu::DataFormat::Format10_11_11:
        interpreted = ir.Unpack10_11_11(format_info.num_format,
                                        IR::U32{ir.LoadBufferU32(1, handle, address, info)});
        break;
    case AmdGpu::DataFormat::Format2_10_10_10:
        interpreted = ir.Unpack2_10_10_10(format_info.num_format,
                                          IR::U32{ir.LoadBufferU32(1, handle, address, info)});
        break;
    case AmdGpu::DataFormat::Format16_16_16_16: {
        const auto raw = ir.LoadBufferU32(2, handle, address, info);
        interpreted = ir.CompositeConstruct(
            ir.Unpack2x16(format_info.num_format, IR::U32{ir.CompositeExtract(raw, 0)}),
            ir.Unpack2x16(format_info.num_format, IR::U32{ir.CompositeExtract(raw, 1)}));
        break;
    }
    case AmdGpu::DataFormat::Format32:
    case AmdGpu::DataFormat::Format32_32:
    case AmdGpu::DataFormat::Format32_32_32:
    case AmdGpu::DataFormat::Format32_32_32_32: {
        ASSERT(format_info.num_format == AmdGpu::NumberFormat::Uint ||
               format_info.num_format == AmdGpu::NumberFormat::Sint ||
               format_info.num_format == AmdGpu::NumberFormat::Float);
        interpreted = ir.LoadBufferF32(format_info.num_components, handle, address, info);
        break;
    }
    default:
        UNREACHABLE_MSG("Unsupported buffer data format: {}", format_info.data_format);
    }

    // Pad to 4 components and apply additional modifications.
    boost::container::static_vector<IR::Value, 4> components;
    for (u32 i = 0; i < 4; i++) {
        if (i < format_info.num_components) {
            const auto component =
                IR::F32{format_info.num_components == 1 ? interpreted
                                                        : ir.CompositeExtract(interpreted, i)};
            components.push_back(
                ApplyReadNumberConversion(ir, component, format_info.num_conversion));
        } else {
            components.push_back(ir.Imm32(0.f));
        }
    }
    const auto swizzled = ApplySwizzle(ir, ir.CompositeConstruct(components), format_info.swizzle);
    return swizzled;
}

/// A formatted load for a generic translation (Info::generic_buffers), made before the V# is
/// known: the format is read from the V# when the shader runs. Handles the formats with 32-bit
/// components, the ones inFAMOUS Second Son's compute shaders read, with any dst_sel; dispatches
/// binding others don't use the translation.
/// dw3 of a buffer's V#, read when the shader runs: dst_sel x, y, z, w in bits 0-11,
/// num_format in 12-14, data_format in 15-18.
static IR::U32 RuntimeDword3(IR::IREmitter& ir, const BufferResource& desc) {
    IR::U32 dw3 = ir.ReadConst(ir.Imm64(u64{0}), ir.Imm32(0U));
    dw3.Inst()->SetFlags(static_cast<u16>(desc.sharp_fetch.offsets[3]));
    return dw3;
}

/// The number of dwords an element of a V#'s format has, from its dw3: the number of components
/// of formats with 32-bit ones, and 2 for 16_16_16_16.
static IR::U32 RuntimeNumComponents(IR::IREmitter& ir, const IR::U32& dw3) {
    const IR::U32 data_format = ir.BitFieldExtract(dw3, ir.Imm32(15U), ir.Imm32(4U));
    const auto is_format = [&](AmdGpu::DataFormat format) {
        return ir.IEqual(data_format, ir.Imm32(static_cast<u32>(format)));
    };
    IR::U32 num_components = ir.Imm32(4U);
    num_components = IR::U32{
        ir.Select(is_format(AmdGpu::DataFormat::Format16_16_16_16), ir.Imm32(2U), num_components)};
    num_components = IR::U32{
        ir.Select(is_format(AmdGpu::DataFormat::Format32_32_32), ir.Imm32(3U), num_components)};
    num_components = IR::U32{
        ir.Select(is_format(AmdGpu::DataFormat::Format32_32), ir.Imm32(2U), num_components)};
    return IR::U32{
        ir.Select(is_format(AmdGpu::DataFormat::Format32), ir.Imm32(1U), num_components)};
}

static IR::Value LoadBufferFormatGeneric(IR::IREmitter& ir, const IR::Value handle,
                                         const IR::U32 address, const IR::BufferInstInfo info,
                                         const BufferResource& desc) {
    const IR::U32 dw3 = RuntimeDword3(ir, desc);
    const IR::U32 num_components = RuntimeNumComponents(ir, dw3);

    // Components past the format's read the first one's dword instead, to stay in the element.
    std::array<IR::F32, 4> components;
    for (u32 i = 0; i < 4; i++) {
        const IR::U1 present = ir.ILessThan(ir.Imm32(i), num_components, false);
        const IR::U32 at{ir.Select(present, ir.IAdd(address, ir.Imm32(i)), address)};
        const IR::F32 loaded{ir.LoadBufferF32(1, handle, at, info)};
        components[i] = IR::F32{ir.Select(present, loaded, ir.Imm32(0.f))};
    }
    // 16_16_16_16: the two dwords hold four 16-bit components, converted as the number format
    // says. Every way is worked out and the one for the V# picked.
    {
        const IR::U32 data_format = ir.BitFieldExtract(dw3, ir.Imm32(15U), ir.Imm32(4U));
        const IR::U32 num_format = ir.BitFieldExtract(dw3, ir.Imm32(12U), ir.Imm32(3U));
        const IR::U1 is_16x4 = ir.IEqual(
            data_format, ir.Imm32(static_cast<u32>(AmdGpu::DataFormat::Format16_16_16_16)));
        const std::array<IR::U32, 2> raw = {ir.BitCast<IR::U32>(components[0]),
                                            ir.BitCast<IR::U32>(components[1])};
        const auto unpack = [&](AmdGpu::NumberFormat format) {
            std::array<IR::F32, 4> halves;
            for (u32 i = 0; i < 2; i++) {
                const IR::Value pair = ir.Unpack2x16(format, raw[i]);
                halves[i * 2] = IR::F32{ir.CompositeExtract(pair, 0)};
                halves[i * 2 + 1] = IR::F32{ir.CompositeExtract(pair, 1)};
            }
            return halves;
        };
        auto halves = unpack(AmdGpu::NumberFormat::Float);
        const auto pick = [&](AmdGpu::NumberFormat raw_format, const std::array<IR::F32, 4>& v) {
            const IR::U1 is_number_format =
                ir.IEqual(num_format, ir.Imm32(static_cast<u32>(raw_format)));
            for (u32 i = 0; i < 4; i++) {
                halves[i] = IR::F32{ir.Select(is_number_format, v[i], halves[i])};
            }
        };
        pick(AmdGpu::NumberFormat::Unorm, unpack(AmdGpu::NumberFormat::Unorm));
        pick(AmdGpu::NumberFormat::Snorm, unpack(AmdGpu::NumberFormat::Snorm));
        pick(AmdGpu::NumberFormat::Uint, unpack(AmdGpu::NumberFormat::Uint));
        const auto sint = unpack(AmdGpu::NumberFormat::Sint);
        pick(AmdGpu::NumberFormat::Sint, sint);
        std::array<IR::F32, 4> snorm_nz;
        for (u32 i = 0; i < 4; i++) {
            snorm_nz[i] =
                ApplyReadNumberConversion(ir, sint[i], AmdGpu::NumberConversion::Sint16ToSnormNz);
        }
        pick(AmdGpu::NumberFormat::SnormNz, snorm_nz);
        for (u32 i = 0; i < 4; i++) {
            components[i] = IR::F32{ir.Select(is_16x4, halves[i], components[i])};
        }
    }
    // dst_sel: 0 zero, 1 one, 4-7 the components.
    std::array<IR::Value, 4> swizzled;
    for (u32 i = 0; i < 4; i++) {
        const IR::U32 select = ir.BitFieldExtract(dw3, ir.Imm32(i * 3), ir.Imm32(3U));
        IR::Value value = ir.Imm32(0.f);
        value = ir.Select(ir.IEqual(select, ir.Imm32(1U)), ir.Imm32(1.f), value);
        for (u32 c = 0; c < 4; c++) {
            value = ir.Select(ir.IEqual(select, ir.Imm32(4 + c)), components[c], value);
        }
        swizzled[i] = value;
    }
    return ir.CompositeConstruct(swizzled[0], swizzled[1], swizzled[2], swizzled[3]);
}

/// A formatted store for a generic translation, the format read from the V# when the shader
/// runs: formats with 32-bit components whose dst_sel puts them in order (IsGenericStoreFormat).
/// Components past the format's write the first one again, to its own place.
static void StoreBufferFormatGeneric(IR::IREmitter& ir, const IR::Value handle,
                                     const IR::U32 address, const IR::Value& value,
                                     const IR::BufferInstInfo info, const BufferResource& desc) {
    const IR::U32 num_components = RuntimeNumComponents(ir, RuntimeDword3(ir, desc));
    const IR::F32 first{ir.CompositeExtract(value, 0)};
    for (u32 i = 0; i < 4; i++) {
        const IR::U1 present = ir.ILessThan(ir.Imm32(i), num_components, false);
        const IR::U32 at{ir.Select(present, ir.IAdd(address, ir.Imm32(i)), address)};
        const IR::F32 component{
            ir.Select(present, IR::F32{ir.CompositeExtract(value, i)}, first)};
        ir.StoreBufferF32(1, handle, at, component, info);
    }
}

static void StoreBufferFormat(IR::IREmitter& ir, const IR::Value handle, const IR::U32 address,
                              const IR::Value& value, const IR::BufferInstInfo info,
                              const FormatInfo& format_info) {
    // Extract actual number of components and apply additional modifications.
    const auto swizzled = ApplySwizzle(ir, value, format_info.swizzle.Inverse());
    boost::container::static_vector<IR::Value, 4> components;
    for (u32 i = 0; i < format_info.num_components; i++) {
        const auto component = IR::F32{ir.CompositeExtract(swizzled, i)};
        components.push_back(ApplyWriteNumberConversion(ir, component, format_info.num_conversion));
    }
    const auto real_value =
        components.size() == 1 ? components[0] : ir.CompositeConstruct(components);

    switch (format_info.data_format) {
    case AmdGpu::DataFormat::FormatInvalid:
        break;
    case AmdGpu::DataFormat::Format8: {
        const auto packed =
            ir.Pack4x8(format_info.num_format, ir.CompositeConstruct(real_value, ir.Imm32(0.f),
                                                                     ir.Imm32(0.f), ir.Imm32(0.f)));
        ir.StoreBufferU8(handle, address, ir.UConvert(8, packed), info);
        break;
    }
    case AmdGpu::DataFormat::Format8_8: {
        const auto packed = ir.Pack4x8(format_info.num_format,
                                       ir.CompositeConstruct(ir.CompositeExtract(real_value, 0),
                                                             ir.CompositeExtract(real_value, 1),
                                                             ir.Imm32(0.f), ir.Imm32(0.f)));
        ir.StoreBufferU16(handle, address, ir.UConvert(16, packed), info);
        break;
    }
    case AmdGpu::DataFormat::Format8_8_8_8: {
        auto packed = ir.Pack4x8(format_info.num_format, real_value);
        ir.StoreBufferU32(1, handle, address, packed, info);
        break;
    }
    case AmdGpu::DataFormat::Format16: {
        const auto packed =
            ir.Pack2x16(format_info.num_format, ir.CompositeConstruct(real_value, ir.Imm32(0.f)));
        ir.StoreBufferU16(handle, address, ir.UConvert(16, packed), info);
        break;
    }
    case AmdGpu::DataFormat::Format16_16: {
        const auto packed = ir.Pack2x16(format_info.num_format, real_value);
        ir.StoreBufferU32(1, handle, address, packed, info);
        break;
    }
    case AmdGpu::DataFormat::Format10_11_11: {
        const auto packed = ir.Pack10_11_11(format_info.num_format, real_value);
        ir.StoreBufferU32(1, handle, address, packed, info);
        break;
    }
    case AmdGpu::DataFormat::Format2_10_10_10: {
        const auto packed = ir.Pack2_10_10_10(format_info.num_format, real_value);
        ir.StoreBufferU32(1, handle, address, packed, info);
        break;
    }
    case AmdGpu::DataFormat::Format16_16_16_16: {
        const auto packed = ir.CompositeConstruct(
            ir.Pack2x16(format_info.num_format,
                        ir.CompositeConstruct(ir.CompositeExtract(real_value, 0),
                                              ir.CompositeExtract(real_value, 1))),
            ir.Pack2x16(format_info.num_format,
                        ir.CompositeConstruct(ir.CompositeExtract(real_value, 2),
                                              ir.CompositeExtract(real_value, 3))));
        ir.StoreBufferU32(2, handle, address, packed, info);
        break;
    }
    case AmdGpu::DataFormat::Format32:
    case AmdGpu::DataFormat::Format32_32:
    case AmdGpu::DataFormat::Format32_32_32:
    case AmdGpu::DataFormat::Format32_32_32_32: {
        ASSERT(format_info.num_format == AmdGpu::NumberFormat::Uint ||
               format_info.num_format == AmdGpu::NumberFormat::Sint ||
               format_info.num_format == AmdGpu::NumberFormat::Float);
        ir.StoreBufferF32(format_info.num_components, handle, address, real_value, info);
        break;
    }
    default:
        UNREACHABLE_MSG("Unsupported buffer data format: {}", format_info.data_format);
    }
}

static void LowerBufferFormatInst(IR::Block& block, IR::Inst& inst, Info& info) {
    IR::IREmitter ir{block, IR::Block::InstructionList::s_iterator_to(inst)};
    const auto flags = inst.Flags<IR::BufferInstInfo>();
    const auto desc{info.buffers[inst.Arg(0).U32()]};
    const auto buffer{desc.GetSharp(info)};

    const auto is_inst_typed = flags.inst_data_fmt != AmdGpu::DataFormat::FormatInvalid;
    if (info.generic_buffers && !is_inst_typed && desc.IsRuntimeFormat()) {
        const u64 bit = u64{1} << inst.Arg(0).U32();
        if (IsBufferFormatLoad(inst)) {
            info.generic_format_loads |= bit;
            inst.ReplaceUsesWithAndRemove(
                LoadBufferFormatGeneric(ir, inst.Arg(0), IR::U32{inst.Arg(1)}, flags, desc));
            return;
        }
        info.generic_format_stores |= bit;
        StoreBufferFormatGeneric(ir, inst.Arg(0), IR::U32{inst.Arg(1)}, inst.Arg(2), flags, desc);
        inst.Invalidate();
        return;
    }
    const auto data_format =
        is_inst_typed ? AmdGpu::RemapDataFormat(flags.inst_data_fmt.Value()) : buffer.GetDataFmt();
    const auto format_info = FormatInfo{
        .data_format = data_format,
        .num_format = is_inst_typed
                          ? AmdGpu::RemapNumberFormat(flags.inst_num_fmt.Value(), data_format)
                          : buffer.GetNumberFmt(),
        .swizzle = is_inst_typed
                       ? AmdGpu::RemapSwizzle(flags.inst_data_fmt.Value(), AmdGpu::IdentityMapping)
                       : buffer.DstSelect(),
        .num_conversion = is_inst_typed ? AmdGpu::MapNumberConversion(flags.inst_num_fmt.Value(),
                                                                      flags.inst_data_fmt.Value())
                                        : buffer.GetNumberConversion(),
        .num_components = AmdGpu::NumComponents(data_format),
    };

    if (data_format == AmdGpu::DataFormat::FormatInvalid) {
        LOG_WARNING(Render_Recompiler, "Skipping lowering for null buffer sharp");
        if (IsBufferFormatLoad(inst)) {
            inst.ReplaceUsesWithAndRemove(
                ir.CompositeConstruct(ir.Imm32(0.f), ir.Imm32(0.f), ir.Imm32(0.f), ir.Imm32(0.f)));
        } else {
            inst.Invalidate();
        }
        return;
    }

    if (IsBufferFormatLoad(inst)) {
        const auto interpreted =
            LoadBufferFormat(ir, inst.Arg(0), IR::U32{inst.Arg(1)}, flags, format_info);
        inst.ReplaceUsesWithAndRemove(interpreted);
    } else if (IsBufferFormatStore(inst)) {
        StoreBufferFormat(ir, inst.Arg(0), IR::U32{inst.Arg(1)}, inst.Arg(2), flags, format_info);
        inst.Invalidate();
    }
}

void LowerBufferFormatToRaw(IR::Program& program) {
    auto& info = program.info;
    for (IR::Block* const block : program.blocks) {
        for (IR::Inst& inst : block->Instructions()) {
            if (IsBufferFormatLoad(inst) || IsBufferFormatStore(inst)) {
                LowerBufferFormatInst(*block, inst, info);
            }
        }
    }
}

} // namespace Shader::Optimization
