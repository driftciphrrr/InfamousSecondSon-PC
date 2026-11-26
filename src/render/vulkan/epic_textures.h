// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>
#include <span>
#include <vector>

#include "common/types.h"

namespace Render::Vk {

/// Texture detail Epic (settings.ini texture_detail, INFAMOUS_TEXTURE_QUALITY): rewrites a
/// translated pixel shader that fills the G-buffer so every surface texture it samples
/// - is read at the mip level of the output size while an upscaler draws the scene smaller, and
/// - is sharpened a little by its own contrast where it is drawn near its own size or larger.
/// Works on the SPIR-V alone, so cached translations stay as they are. nullopt when it isn't such
/// a shader or the setting is lower. INFAMOUS_EPIC_DETAIL=0 turns it off.
std::optional<std::vector<u32>> EpicTextureShader(std::span<const u32> spv);

} // namespace Render::Vk
