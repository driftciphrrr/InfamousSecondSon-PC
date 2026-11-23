// SPDX-FileCopyrightText: Copyright 2026 InfamousSecondSon-PC
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"

/// Native renderer, draw-list track: how much of the frame goes through the engine's sorted
/// render-key lists, above Gnm.
///
/// The list draw (eboot 0x198670, rdi = list, rsi = key mask) draws the list's entries
/// [list +0x18, list +0x1c) out of a context (list +0x8): u64 sort keys at context +0x4dc0 and
/// 0x80-byte renderer records at context +0x4db8. It groups consecutive keys equal under the
/// mask, and for each group calls 0x448260 with the record that the key's low 16 bits name
/// (record +0x8). The sun shadow cascades (0x442ba0) draw their casters through it; so may the
/// scene and other passes.
///
/// With INFAMOUS_DRAW_LIST_CENSUS=1 a hook at its entry counts, every 10 s: calls by caller,
/// the entries and groups they draw, and the renderer records the groups go to. Once, it also
/// logs four programs (renderer object +0x10): their fetch shader, VS and PS structs, and
/// where the shader code is. The game's own code runs unchanged.
namespace Core::DrawListCensus {

void Install(VAddr eboot_base, u64 eboot_size);

} // namespace Core::DrawListCensus
