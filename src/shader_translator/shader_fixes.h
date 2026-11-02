// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdlib>

#include "common/types.h"

/// GCN float rules the recompiler follows, which can be switched off one by one (settings.ini
/// [Advanced] shader_fixes, INFAMOUS_SHADER_FIXES) to tell whether an effect depends on one.
/// Shaders translated with some of them off are cached apart, see DataBase::Open.
namespace Shader::Fixes {

enum : u32 {
    /// v_mac_legacy_f32 / v_mad_legacy_f32: 0 * anything = 0, as v_mul_legacy_f32.
    LegacyMad = 1u << 0,
    /// v_rsq_legacy / v_rcp_legacy: an infinite result is 0; the _clamp ones: max float.
    LegacyRecip = 1u << 1,
    All = LegacyMad | LegacyRecip,
};

inline u32 Enabled() {
    static const u32 bits = [] {
        const char* value = std::getenv("INFAMOUS_SHADER_FIXES");
        return value ? static_cast<u32>(std::strtoul(value, nullptr, 10)) & All : u32{All};
    }();
    return bits;
}

inline bool On(u32 fix) {
    return (Enabled() & fix) != 0;
}

} // namespace Shader::Fixes

/// Pixel shaders run once a pixel instead of once a sample. The smoke and fire sprites' G-buffer
/// shader (ps 0x0f123a9f) interpolates at its sample (SampleId, InterpolateAtSample) and writes
/// six targets: 5-12 ms of a 16 ms frame with smoke on screen (sampled GPU profile, 10-26). Its
/// target has one sample, so the picture is the same; without the sample shading it fell to
/// under 1 ms (10-26 18:3x log). Its burning-ground twin (ps 0xa60c442f, same six targets and
/// sample interpolation) took 6.6 ms a draw, ~10 ms a frame, at the Betty fire scene on a GTX
/// 1650 (11-02 sampled profile). settings.ini [Graphics] smoke_shading = full
/// (INFAMOUS_SMOKE_PER_PIXEL=0) keeps it as translated. Cached apart (shader binary key "_pp").
namespace Shader::PerPixel {

inline bool Enabled() {
    static const bool on = [] {
        const char* value = std::getenv("INFAMOUS_SMOKE_PER_PIXEL");
        return !(value && value[0] == '0');
    }();
    return on;
}

inline bool Applies(u64 pgm_hash) {
    return Enabled() && (pgm_hash == 0x0f123a9full || pgm_hash == 0xa60c442full);
}

} // namespace Shader::PerPixel

/// Vertices with a position no object can have (not finite, or a coordinate past 1e6) are made
/// NaN, which drops their triangles. The character skinning shader (vs 0xdd6806a1, 4 bones a
/// vertex) hung a GTX 1650 at the Betty fire scene (10-26, 11-02): the GPU stuck in that draw
/// until Windows reset it. Skinning with bad bone matrices throws vertices far out, and the
/// triangles then cover the screen many times over, which a slow GPU can't shade within the 2 s
/// timeout. settings.ini position_guard = false (INFAMOUS_POSITION_GUARD=0) leaves it as
/// translated. Cached apart (shader binary key "_pg").
namespace Shader::PositionGuard {

inline bool Enabled() {
    static const bool on = [] {
        const char* value = std::getenv("INFAMOUS_POSITION_GUARD");
        return !(value && value[0] == '0');
    }();
    return on;
}

inline bool Applies(u64 pgm_hash) {
    return Enabled() && pgm_hash == 0xdd6806a1ull;
}

} // namespace Shader::PositionGuard
