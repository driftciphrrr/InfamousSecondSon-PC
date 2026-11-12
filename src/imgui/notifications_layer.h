// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include <vector>

#include "imgui/imgui_layer.h"
#include "imgui/imgui_texture.h"

namespace Notifications {

enum class position {
    TopLeft,
    TopRight,
    BottomLeft,
    BottomRight,
};

enum class stockIcons {
    App,
};

struct NotificationInfo {
    /// The first line of the message is the card's title, the rest the line under it.
    std::string message;
    float timer;
    position pos;
    ImGui::RefCountedTexture icon;
};

/// One notice card on screen at a time (ImGui::GameStyle::Toast); the others wait in turn.
class NotificationsUI final : public ImGui::Layer {
public:
    NotificationsUI(NotificationInfo info);
    ~NotificationsUI() override;

    void Draw() override;

private:
    NotificationInfo currentInfo;
    float elapsed_time = 0.0f;
};

void QueueNotification(std::string message, float timer, position pos,
                       stockIcons = Notifications::stockIcons::App);
void QueueNotification(std::string message, float timer, position pos, std::vector<u8> pngData,
                       bool iconBackground = false);

}; // namespace Notifications
