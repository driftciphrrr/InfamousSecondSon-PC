// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

namespace ImGui::PcSettings {

void Register();
void Unregister();

/// The PC settings page is on screen, taking the keyboard, mouse and controller from the game.
bool IsOpen();

/// The pointer is on the "[P] PC Settings" prompt in the game's menu: a click there is the
/// overlay's, not the menu's Cross.
bool PromptHovered();

} // namespace ImGui::PcSettings
