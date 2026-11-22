// SPDX-FileCopyrightText: Copyright 2026 InfamousSecondSon-PC
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"

/// Hybrid renderer, first step: the sun shadow casters. The game draws them for each live
/// cascade through one function (eboot 0x198bc0, material passes 0x27/0x28 - the shadow-depth
/// passes; RESEARCH_NOTES "Sun shadow mask"). A hook at its entry is where the native shadow pass
/// takes them over.
///
/// For now it measures what taking them over can save: with INFAMOUS_AB=shadow_casters the
/// game's caster draws are skipped in every other 10 s window (shadows go missing there), so the
/// A/B shows the whole cost of building, decoding and recording them.
namespace Core::NativeShadows {

void Install(VAddr eboot_base, u64 eboot_size);

} // namespace Core::NativeShadows
