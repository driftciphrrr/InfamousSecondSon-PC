// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include <vector>

namespace ImGui::PcSettings {

void Register();
void Unregister();

/// The PC settings page is on screen, taking the keyboard, mouse and controller from the game.
bool IsOpen();
/// A render size change asked for while the game's pause menu was up, made now (the menu's
/// clock runs again): one made with its page open broke the page (11-09).
void ApplyPendingUpscaler();

/// The pointer is on the "[P] PC Settings" prompt in the game's menu: a click there is the
/// overlay's, not the menu's Cross.
bool PromptHovered();

/// The settings as rows of the game's own Options page (Core::GameUi): one group per tab.
struct GameRow {
    int group;                      ///< index into GameGroups()
    std::string key;
    std::string label;
    std::vector<std::string> names; ///< the choices, as shown
    int index;                      ///< the current choice
    bool live;                      ///< takes effect at once; else on the next start
    std::string locked;             ///< why it can't be changed just now, shown as its value
};
std::vector<GameRow> GameRows();
const std::vector<std::string>& GameGroups();

/// The game's Options page moved row `key` to choice `index`: saved and applied as the overlay
/// page does.
void SetGameRow(const std::string& key, int index);

} // namespace ImGui::PcSettings
