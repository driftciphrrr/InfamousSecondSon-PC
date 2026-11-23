// SPDX-FileCopyrightText: Copyright 2026 InfamousSecondSon-PC
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <memory>
#include <vector>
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
/// Step 2, the draw from its capture. At 0x43d480's end (after its draw call, 0x43d562) the
/// packets it wrote are checked: contiguous, only register sets, index setup, embedded data
/// (NOPs), the commit's shader prefetch (DMA_DATA) and a DRAW_INDEX_2, after which the check
/// stops. Each packet taken becomes a NOP of its own length, and the draw's is the marker
/// (MarkerMagic in its first data dword). The embedded constants stay where they are, as the
/// V#s point at them.
///
/// Step 3, a native draw. The capture is no longer packets but a NativeDraw: the register
/// writes (SH user data and shader registers, context and uconfig registers), index setup and
/// the draw's parameters. The commit's shader prefetch (DMA_DATA to 0x3022c, which the decoder
/// skips) is dropped. At the marker, the GPU command thread applies them through the handlers
/// the decoder uses (Liverpool::Apply*) and draws, in stream order.
///
/// Step 4c (=3): the call writes into a ring of guest memory (the command buffer is pointed at
/// a 64 KB window for the call), not the game's command buffer, which gets only a 5-dword
/// marker: the native draw's, or a raw one naming the window's packets when they aren't
/// taken. The game's Gnm calls still run, into the ring; building the user data without them
/// needs the rest of the commit (the VS fetch shader and vertex table, ES/GS and LS/HS paths).
///
/// INFAMOUS_NATIVE_DRAWS=1 turns step 1 on, =2 steps 1 and 2, =3 4c. With =2 and
/// INFAMOUS_AB=native_draws, step 2 is off in every other 10 s window.
namespace Core::NativeDraws {

void Install(VAddr eboot_base, u64 eboot_size);

/// GPU command thread, at each indexed draw it decodes: the draw's packet address and state.
void OnDecodedDraw(VAddr packet, VAddr index_address, u32 index_count, u32 instances,
                   VAddr vs_code, VAddr ps_code);

/// Whether step 1 is on (cheap; for the decoder to skip the call otherwise).
bool Active();

/// First data dword of a step 2 marker NOP.
constexpr u32 MarkerMagic = 0x4e445257; // "WRDN"
/// Step 4c: a marker whose data dwords 1-3 name packets in the ring (address lo, hi, dwords)
/// for the decoder to run in its place, as an indirect buffer but keeping the CE/DE counters.
constexpr u32 MarkerMagicRaw = 0x4e445258;

/// A draw as the engine described it: register writes in order, then the indexed draw.
struct NativeDraw {
    enum class Kind : u8 { Sh, Context, Uconfig, IndexType, NumInstances, IndexBase, IndexBufferSize };
    struct Write {
        Kind kind;
        u16 count;   ///< values
        u32 offset;  ///< register offset in its space (SET_*_REG), else unused
        u32 first;   ///< index of its first value
    };
    std::vector<Write> writes;
    std::vector<u32> values;
    std::array<u32, 6> draw{}; ///< the DRAW_INDEX_2 packet
};

/// A packet a native draw took: its header is a NOP with HiddenFlag and its kind (a
/// NativeDraw::Kind, HiddenDmaSkip or HiddenDraw) at HiddenKindShift; its body is untouched.
/// The marker (a NOP: MarkerMagic, then the address its packets begin at) has the GPU command
/// thread walk them from there, apply the hidden ones and draw at the HiddenDraw.
constexpr u32 HiddenFlag = 0x80;
constexpr u32 HiddenKindShift = 3;
constexpr u32 HiddenDmaSkip = 7;
constexpr u32 HiddenDraw = 8;

/// GPU command thread: a native draw was made (counted for the log).
void CountMade();

/// Whether an address is in step 4c's ring.
bool InRing(VAddr address);

/// Whether the per-draw checks run (steps 1, 4a, 4b: INFAMOUS_NATIVE_DRAWS_CHECK=1, or =1).
bool Checking();

} // namespace Core::NativeDraws
