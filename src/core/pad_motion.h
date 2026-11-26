// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"

/// What the game's scripts read of the pad's motion. Only graffiti reads it in play, so this tells
/// when the spray can is out without the player having to say so (pads without motion sensors).
namespace Core::PadMotion {

/// Counts the script getters' calls: the pad's roll and pitch, its gyro and the gyro reticle.
void Install(VAddr eboot_base, u64 eboot_size);

/// Every few milliseconds (the window's pad timer): updates what's below.
void Tick();

/// A script has been reading the gyro reticle or the gyro in the last fraction of a second.
bool GyroInUse();

/// A script has been reading the pad's roll or pitch in the last fraction of a second (how the
/// can is held).
bool TiltInUse();

} // namespace Core::PadMotion
