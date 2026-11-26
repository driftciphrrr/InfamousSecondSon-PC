// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <utility>

#include "common/types.h"

/// DLSS / FSR 3's jitter, put into the game's own projection.
///
/// The game moves its camera's window between two positions (SMAA T2x, +-0.25 px), too few for an
/// upscaler, which then leaves a lattice of dots. Moving vertices or viewports instead doesn't work:
/// meshes that read screen textures at their projected position come out moved twice. So the game's
/// own code picks the position from a Halton sequence here, and every matrix follows.
namespace Core::DlssJitter {

/// Two caves in the eboot: where the window's offset is picked, and where the SMAA weights draw's
/// subsample indices are, whose fourth value then carries the position's number to the renderer.
void Install(VAddr eboot_base, u64 eboot_size);

/// Whether the caves are in.
bool Installed();

/// From the next frame the game draws: `count` Halton positions, or 0 for the game's own two.
void SetPhases(u32 count);

/// The picture's shift in pixels (x right, y down) of a frame whose weights draw had `tag` as its
/// fourth subsample index. False: the game's own jitter.
bool FromTag(float tag, std::pair<float, float>& out);

} // namespace Core::DlssJitter
