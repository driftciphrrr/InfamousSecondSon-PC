// SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <utility>
#include "render/amdgpu/regs_color.h"
#include "render/amdgpu/regs_depth.h"
#include "render/amdgpu/regs_primitive.h"
#include "render/amdgpu/regs_shader.h"
#include "render/amdgpu/regs_texture.h"
#include "render/amdgpu/regs_vertex.h"

namespace AmdGpu {

#define DO_CONCAT2(x, y) x##y
#define CONCAT2(x, y) DO_CONCAT2(x, y)
#define INSERT_PADDING_WORDS(num_words)                                                            \
    [[maybe_unused]] std::array<u32, num_words> CONCAT2(pad, __LINE__)

union Regs {
    static constexpr u32 NumRegs = 0xD000;
    static constexpr u32 UconfigRegWordOffset = 0xC000;
    static constexpr u32 ContextRegWordOffset = 0xA000;
    static constexpr u32 ConfigRegWordOffset = 0x2000;
    static constexpr u32 ShRegWordOffset = 0x2C00;

    struct {
        INSERT_PADDING_WORDS(11272);
        ShaderProgram ps_program;
        INSERT_PADDING_WORDS(44);
        ShaderProgram vs_program;
        INSERT_PADDING_WORDS(44);
        ShaderProgram gs_program;
        INSERT_PADDING_WORDS(44);
        ShaderProgram es_program;
        INSERT_PADDING_WORDS(44);
        ShaderProgram hs_program;
        INSERT_PADDING_WORDS(44);
        ShaderProgram ls_program;
        INSERT_PADDING_WORDS(164);
        ComputeProgram cs_program;
        INSERT_PADDING_WORDS(29104);
        DepthRenderControl depth_render_control;
        INSERT_PADDING_WORDS(1);
        DepthView depth_view;
        DepthRenderOverride depth_render_override;
        INSERT_PADDING_WORDS(1);
        Address depth_htile_data_base;
        INSERT_PADDING_WORDS(2);
        float depth_bounds_min;
        float depth_bounds_max;
        u32 stencil_clear;
        float depth_clear;
        Scissor screen_scissor;
        INSERT_PADDING_WORDS(2);
        DepthBuffer depth_buffer;
        INSERT_PADDING_WORDS(8);
        BorderColorBuffer ta_bc_base;
        INSERT_PADDING_WORDS(94);
        WindowOffset window_offset;
        ViewportScissor window_scissor;
        INSERT_PADDING_WORDS(11);
        ColorBufferMask color_target_mask;
        ColorBufferMask color_shader_mask;
        ViewportScissor generic_scissor;
        INSERT_PADDING_WORDS(2);
        std::array<ViewportScissor, NUM_VIEWPORTS> viewport_scissors;
        std::array<ViewportDepth, NUM_VIEWPORTS> viewport_depths;
        INSERT_PADDING_WORDS(46);
        u32 index_offset;
        u32 primitive_restart_index;
        INSERT_PADDING_WORDS(1);
        BlendConstants blend_constants;
        INSERT_PADDING_WORDS(2);
        StencilControl stencil_control;
        StencilRefMask stencil_ref_front;
        StencilRefMask stencil_ref_back;
        INSERT_PADDING_WORDS(1);
        std::array<ViewportBounds, NUM_VIEWPORTS> viewports;
        std::array<ClipUserData, NUM_CLIP_PLANES> clip_user_data;
        INSERT_PADDING_WORDS(10);
        std::array<PsInputControl, 32> ps_inputs;
        VsOutputConfig vs_output_config;
        INSERT_PADDING_WORDS(1);
        PsInput ps_input_ena;
        PsInput ps_input_addr;
        INSERT_PADDING_WORDS(1);
        u32 num_interp : 6;
        INSERT_PADDING_WORDS(1);
        BarycentricControl barycentric_control;
        INSERT_PADDING_WORDS(10);
        ShaderPosFormat shader_pos_format;
        ShaderExportFormat z_export_format;
        ColorExportFormat color_export_format;
        INSERT_PADDING_WORDS(26);
        std::array<BlendControl, NUM_COLOR_BUFFERS> blend_control;
        INSERT_PADDING_WORDS(17);
        IndexBufferBase index_base_address;
        INSERT_PADDING_WORDS(1);
        u32 draw_initiator;
        INSERT_PADDING_WORDS(3);
        DepthControl depth_control;
        INSERT_PADDING_WORDS(1);
        ColorControl color_control;
        DepthShaderControl depth_shader_control;
        ClipperControl clipper_control;
        PolygonControl polygon_control;
        ViewportControl viewport_control;
        VsOutputControl vs_output_control;
        INSERT_PADDING_WORDS(122);
        LineControl line_control;
        INSERT_PADDING_WORDS(4);
        TessFactorClamp hs_clamp;
        INSERT_PADDING_WORDS(7);
        GsMode vgt_gs_mode;
        GsOnchip vgt_gs_onchip_control;
        ModeControl mode_control;
        INSERT_PADDING_WORDS(5);
        RingOffset vgt_gsvs_ring_offset_1;
        RingOffset vgt_gsvs_ring_offset_2;
        RingOffset vgt_gsvs_ring_offset_3;
        GsOutPrimitiveType vgt_gs_out_prim_type;
        INSERT_PADDING_WORDS(1);
        u32 index_size;
        u32 max_index_size;
        IndexBufferType index_buffer_type;
        INSERT_PADDING_WORDS(1);
        u32 enable_primitive_id;
        INSERT_PADDING_WORDS(3);
        u32 enable_primitive_restart;
        INSERT_PADDING_WORDS(2);
        u32 vgt_instance_step_rate_0;
        u32 vgt_instance_step_rate_1;
        INSERT_PADDING_WORDS(1);
        u32 vgt_esgs_ring_itemsize;
        u32 vgt_gsvs_ring_itemsize;
        INSERT_PADDING_WORDS(33);
        u32 vgt_gs_max_vert_out : 11;
        INSERT_PADDING_WORDS(6);
        ShaderStageEnable stage_enable;
        LsHsConfig ls_hs_config;
        u32 vgt_gs_vert_itemsize[4];
        TessellationConfig tess_config;
        INSERT_PADDING_WORDS(3);
        PolygonOffset poly_offset;
        GsInstances vgt_gs_instance_cnt;
        StreamOutConfig vgt_strmout_config;
        StreamOutBufferConfig vgt_strmout_buffer_config;
        INSERT_PADDING_WORDS(17);
        AaConfig aa_config;
        INSERT_PADDING_WORDS(31);
        ColorBuffer color_buffers[NUM_COLOR_BUFFERS];
        INSERT_PADDING_WORDS(7343);
        StreamOutControl cp_strmout_cntl;
        INSERT_PADDING_WORDS(512);
        u32 vgt_esgs_ring_size;
        u32 vgt_gsvs_ring_size;
        PrimitiveType primitive_type;
        INSERT_PADDING_WORDS(9);
        u32 num_indices;
        VgtNumInstances num_instances;
        INSERT_PADDING_WORDS(2);
        TessFactorMemoryBase vgt_tf_memory_base;
    };
    std::array<u32, NumRegs> reg_array;

    const ShaderProgram* ProgramForStage(u32 index) const {
        switch (index) {
        case 0:
            return &ps_program;
        case 1:
            return &vs_program;
        case 2:
            return &gs_program;
        case 3:
            return &es_program;
        case 4:
            return &hs_program;
        case 5:
            return &ls_program;
        }
        return nullptr;
    }

    bool IsClipDisabled() const {
        return clipper_control.clip_disable || primitive_type == PrimitiveType::RectList;
    }

    void SetDefaults();
};

/// Register blocks written since they were last handed to the draw recording thread
/// (vk_draw_pipe.h), which keeps its own copy of the registers.
/// Adapted from bbport (github.com/Mrsuss60/bloodborne_pc_windows_port, GPL-2.0-or-later).
struct RegDirty {
    static constexpr u32 BlockWords = 32;
    static constexpr u32 NumBlocks = Regs::NumRegs / BlockWords;
    static constexpr u32 NumMaskWords = (NumBlocks + 63) / 64;
    static_assert(Regs::NumRegs % BlockWords == 0);

    std::array<u64, NumMaskWords> mask{};
    /// Bumped by every write of registers other than shader (SH) ones and the per-draw fields
    /// marked with MarkDrawField, so state worked out from the others (dynamic state) can be
    /// kept while it stays the same.
    u64 state_serial{};
    /// The same, but not bumped by writes of only the stencil references or the polygon control
    /// (cull mode, front face, depth bias): state draws mostly set apart from their pipeline,
    /// which repeat draws apply as dynamic state (Rasterizer::TryRepeatDraw); nor by registers
    /// only the pipeline key reads (see DynamicOnly).
    u64 nondynamic_serial{};
    /// The same as state_serial, but not bumped by writes of only the stencil references or
    /// DB_DEPTH_CONTROL, which nothing the pipeline cache makes reads: a repeat draw after only
    /// those needs no pipeline lookup.
    u64 pipeline_serial{};
    /// The first register of the write that bumped the serial last, for diagnostics.
    u32 last_bump_word{};

    static constexpr u32 StencilRefWord =
        static_cast<u32>(offsetof(Regs, stencil_ref_front) / sizeof(u32));
    static constexpr u32 PolygonControlWord =
        static_cast<u32>(offsetof(Regs, polygon_control) / sizeof(u32));
    /// Pixel shader input setup (SPI_PS_INPUT_CNTL_0 .. SPI_BARYC_CNTL) and DB_SHADER_CONTROL
    /// are only read into the pipeline key, which a repeat draw looks up again when they change.
    static constexpr u32 PsInputsFirstWord =
        static_cast<u32>(offsetof(Regs, ps_inputs) / sizeof(u32));
    static constexpr u32 PsInputsEndWord =
        static_cast<u32>(offsetof(Regs, barycentric_control) / sizeof(u32)) + 1;
    static constexpr u32 DepthShaderControlWord =
        static_cast<u32>(offsetof(Regs, depth_shader_control) / sizeof(u32));
    /// DB_RENDER_OVERRIDE: the pipeline key's depth clamp, and the depth copy FilterDraw checks
    /// for every draw before repeats are tried.
    static constexpr u32 DepthRenderOverrideWord =
        static_cast<u32>(offsetof(Regs, depth_render_override) / sizeof(u32));
    /// DB_DEPTH_CONTROL: dynamic depth/stencil state, and the depth target's layout through its
    /// enable bits, which a repeat draw compares itself.
    static constexpr u32 DepthControlWord =
        static_cast<u32>(offsetof(Regs, depth_control) / sizeof(u32));
    /// CB_BLEND0..7_CONTROL: only read into the pipeline key and runtime info.
    static constexpr u32 BlendControlFirstWord =
        static_cast<u32>(offsetof(Regs, blend_control) / sizeof(u32));
    static constexpr u32 BlendControlEndWord = BlendControlFirstWord + NUM_COLOR_BUFFERS;
    /// DB_DEPTH_BOUNDS_MIN/MAX, DB_STENCIL_CONTROL and PA_SC_WINDOW_SCISSOR_TL/BR: only read for
    /// dynamic state (UpdateDepthStencilState, UpdateViewportScissorState). Written ~60 times a
    /// frame at the low end of the 11-04 log, each ending a repeat chain and a worker run.
    static constexpr u32 DepthBoundsWord =
        static_cast<u32>(offsetof(Regs, depth_bounds_min) / sizeof(u32));
    static constexpr u32 StencilControlWord =
        static_cast<u32>(offsetof(Regs, stencil_control) / sizeof(u32));
    static constexpr u32 WindowScissorWord =
        static_cast<u32>(offsetof(Regs, window_scissor) / sizeof(u32));
    static constexpr bool OnlyDynamicStateReads(u32 word, u32 count) {
        return (word >= DepthBoundsWord && word + count <= DepthBoundsWord + 2) ||
               (word >= WindowScissorWord && word + count <= WindowScissorWord + 2) ||
               // Up to the stencil references after it.
               (word >= StencilControlWord && word + count <= StencilRefWord + 2);
    }
    static constexpr bool PipelineIrrelevant(u32 word, u32 count) {
        return OnlyDynamicStateReads(word, count) || (word == DepthControlWord && count == 1);
    }
    static constexpr bool DynamicOnly(u32 word, u32 count) {
        return OnlyDynamicStateReads(word, count) ||
               (word == PolygonControlWord && count == 1) ||
               (word >= PsInputsFirstWord && word + count <= PsInputsEndWord) ||
               (word == DepthShaderControlWord && count == 1) ||
               (word == DepthRenderOverrideWord && count == 1) ||
               (word == DepthControlWord && count == 1) ||
               (word >= BlendControlFirstWord && word + count <= BlendControlEndWord);
    }

    /// `changed`: whether the write gave any of the words another value. Games set the same
    /// state again before many draws, which leaves state worked out from it as it was.
    void Mark(u32 word, u32 count, bool changed = true) {
        MarkBlocks(word, count);
        if (changed && count != 0 &&
            (word < Regs::ShRegWordOffset || word + count > Regs::ContextRegWordOffset)) {
            ++state_serial;
            if (!PipelineIrrelevant(word, count)) {
                ++pipeline_serial;
            }
            if (!DynamicOnly(word, count)) {
                ++nondynamic_serial;
                last_bump_word = word;
            }
        }
    }

    /// CB_TARGET_MASK and CB_SHADER_MASK, written alone, with every target that was written to
    /// still written to and none added: the same attachments, another pipeline. See
    /// RenderCompatible.
    static constexpr u32 TargetMaskWord =
        static_cast<u32>(offsetof(Regs, color_target_mask) / sizeof(u32));
    static constexpr bool KeepsTargets(u32 word, u32 count, u32 old_mask, const u32* values) {
        if (word == TargetMaskWord + 1 && count == 1) {
            return true;
        }
        if (word != TargetMaskWord || count == 0 || count > 2) {
            return false;
        }
        const u32 now = values[0];
        for (u32 cb = 0; cb < NUM_COLOR_BUFFERS; ++cb) {
            if ((((old_mask >> (cb * 4)) & 0xF) == 0) != (((now >> (cb * 4)) & 0xF) == 0)) {
                return false;
            }
        }
        return true;
    }

    /// A write of registers only the pipeline key reads, the render targets staying as they are.
    void MarkPipelineOnly(u32 word, u32 count, bool changed) {
        MarkBlocks(word, count);
        if (changed && count != 0) {
            ++state_serial;
            ++pipeline_serial;
        }
    }

    /// Marks per-draw fields (index count, base, instances), which don't count as state.
    template <typename T>
    void MarkDrawField(const Regs& regs, const T& field) {
        const auto offset = reinterpret_cast<const u8*>(&field) -
                            reinterpret_cast<const u8*>(regs.reg_array.data());
        MarkBlocks(static_cast<u32>(offset / sizeof(u32)),
                   static_cast<u32>((sizeof(T) + sizeof(u32) - 1) / sizeof(u32)));
    }

    void MarkBlocks(u32 word, u32 count) {
        if (count == 0 || word >= Regs::NumRegs) {
            return;
        }
        const u32 last = std::min(word + count, Regs::NumRegs) - 1;
        for (u32 block = word / BlockWords; block <= last / BlockWords; ++block) {
            mask[block / 64] |= u64{1} << (block % 64);
        }
    }

    /// Calls func with each marked block, in order, and clears the marks.
    template <typename Func>
    void Take(Func&& func) {
        for (u32 i = 0; i < NumMaskWords; ++i) {
            u64 bits = std::exchange(mask[i], 0);
            while (bits != 0) {
                func(i * 64 + static_cast<u32>(std::countr_zero(bits)));
                bits &= bits - 1;
            }
        }
    }

    [[nodiscard]] u32 Count() const {
        u32 count = 0;
        for (const u64 bits : mask) {
            count += static_cast<u32>(std::popcount(bits));
        }
        return count;
    }

    /// Marks the words of a field of `regs`.
    template <typename T>
    void MarkField(const Regs& regs, const T& field) {
        const auto offset = reinterpret_cast<const u8*>(&field) -
                            reinterpret_cast<const u8*>(regs.reg_array.data());
        Mark(static_cast<u32>(offset / sizeof(u32)),
             static_cast<u32>((sizeof(T) + sizeof(u32) - 1) / sizeof(u32)));
    }

    void MarkAll() {
        Mark(0, Regs::NumRegs);
    }
};

#undef DO_CONCAT2
#undef CONCAT2
#undef INSERT_PADDING_WORDS

} // namespace AmdGpu
