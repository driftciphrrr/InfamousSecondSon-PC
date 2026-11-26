// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <functional>
#include <string_view>

#include "common/types.h"

/// The game's button prompts in its text, for the device used last (TexReplace::ActiveDevice).
/// The keyboard text patch (tools/kbm_text_prompts.py, the game folder's -patch overlay) writes key
/// labels over the game's button glyphs, for good: with a pad the prompts still said "Spc" and
/// "LMB". The strings it changed go back to the game's own while a pad is used, where the glyph
/// pictures then show that pad's buttons, and the few that name the PlayStation pad's touchpad or
/// motion are worded for an Xbox pad. All in place in the loaded text: the lengths are the same.
namespace Core::DeviceText {

/// Reads the patch's changes from the game's files, on a thread of its own.
void Install();

/// Game thread, once the text system is up: finds the strings (`find` gives an id's language record
/// or 0). Does it once.
void Find(const std::function<u64(u64 hash)>& find);

/// One timer thread, every few milliseconds: rewrites them when the device changed.
void Tick();

} // namespace Core::DeviceText
