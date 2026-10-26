// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <span>

namespace ImGui::KbmHelp {

void Register();
void Unregister();
void Toggle();
bool DetectDrainPrompt(std::span<const std::uint8_t> rgba, std::uint32_t width,
                       std::uint32_t height);
void SetDrainPromptVisible(bool visible);
void SetShakeActive(bool active);
void SetTouchpadDebug(bool active, float x, float y);

} // namespace ImGui::KbmHelp
