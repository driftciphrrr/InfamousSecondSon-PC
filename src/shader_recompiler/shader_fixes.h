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
/// under 1 ms (10-26 18:3x log). settings.ini [Graphics] smoke_shading = full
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
    return Enabled() && pgm_hash == 0x0f123a9full;
}

} // namespace Shader::PerPixel
