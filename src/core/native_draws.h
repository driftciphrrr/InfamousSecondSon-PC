// SPDX-FileCopyrightText: Copyright 2026 InfamousSecondSon-PC
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"

/// Native renderer groundwork: draws taken from the engine above Gnm (docs/native/draw_lists.md).
///
/// Step 1, capture and match. The emitter's instanced draw 0x43d480(object, dc, instance data,
/// instance count, mesh part) is hooked at its entry. Each call is captured with what a native
/// draw needs: the VS and PS code addresses (object +0x10 → program +0x38 / +0x40, dwords 2/3),
/// the index buffer and count (mesh part +0x58 / +0x68), the instance count, and where in the
/// game's command buffer its packets begin (dc +0x18, the write pointer). When the GPU command
/// thread decodes an indexed draw, it looks for the capture whose packets it is in and checks
/// that both describe the same draw. Counts are logged every 10 s. Rendering is unchanged.
///
/// Step 2 (not done) drops the game's packets for captured draws and gives the captures to the
/// rasterizer in their place, in stream order.
///
/// INFAMOUS_NATIVE_DRAWS=1 turns step 1 on.
namespace Core::NativeDraws {

void Install(VAddr eboot_base, u64 eboot_size);

/// GPU command thread, at each indexed draw it decodes: the draw's packet address and state.
void OnDecodedDraw(VAddr packet, VAddr index_address, u32 index_count, u32 instances,
                   VAddr vs_code, VAddr ps_code);

/// Whether step 1 is on (cheap; for the decoder to skip the call otherwise).
bool Active();

} // namespace Core::NativeDraws
