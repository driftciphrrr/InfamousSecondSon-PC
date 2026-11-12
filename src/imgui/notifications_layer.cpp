// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <mutex>
#include <optional>
#include <queue>
#include <cmrc/cmrc.hpp>
#include <imgui.h>

#include "imgui/game_style.h"
#include "imgui/renderer/imgui_core.h"
#include "notifications_layer.h"

CMRC_DECLARE(res);
namespace Notifications {

std::optional<NotificationsUI> current_notif;
std::queue<NotificationInfo> notif_queue;
std::mutex queueMtx;

NotificationsUI::NotificationsUI(NotificationInfo info) : currentInfo{std::move(info)} {
    AddLayer(this);
}

NotificationsUI::~NotificationsUI() {
    RemoveLayer(this);
}

void NotificationsUI::Draw() {
    const float dt = ImGui::GetIO().DeltaTime;
    currentInfo.timer -= dt;
    elapsed_time += dt;

    const std::string& message = currentInfo.message;
    const size_t line_end = message.find('\n');
    const std::string title = message.substr(0, line_end);
    const std::string body = line_end == std::string::npos ? "" : message.substr(line_end + 1);
    using ImGui::GameStyle::ToastPlace;
    const ToastPlace place = currentInfo.pos == position::TopLeft      ? ToastPlace::TopLeft
                             : currentInfo.pos == position::TopRight   ? ToastPlace::TopRight
                             : currentInfo.pos == position::BottomLeft ? ToastPlace::BottomLeft
                                                                       : ToastPlace::BottomRight;
    const auto image = currentInfo.icon.GetTexture();
    const float aspect = image.height ? static_cast<float>(image.width) /
                                            static_cast<float>(image.height)
                                      : 1.0f;
    ImGui::GameStyle::Toast(ImGui::Core::GetGameMenuFont(), place, elapsed_time,
                            currentInfo.timer, image.im_id, aspect, ImTextureID{}, title, body);

    if (currentInfo.timer <= 0) {
        std::lock_guard<std::mutex> lock(queueMtx);
        if (!notif_queue.empty()) {
            NotificationInfo next = notif_queue.front();
            notif_queue.pop();
            current_notif.emplace(next);
        } else {
            current_notif.reset();
        }
    }
}

void QueueNotification(std::string message, float timer, position pos, stockIcons) {
    auto resource = cmrc::res::get_filesystem();
    auto file = resource.open("src/resources/infamous.png");
    QueueNotification(std::move(message), timer, pos, std::vector<u8>(file.begin(), file.end()));
}

void QueueNotification(std::string message, float timer, position pos, std::vector<u8> pngData,
                       bool) {
    std::lock_guard<std::mutex> lock(queueMtx);

    NotificationInfo info;
    info.message = std::move(message);
    info.timer = timer;
    info.pos = pos;
    if (!pngData.empty()) {
        info.icon = ImGui::RefCountedTexture::DecodePngTexture(pngData);
    }

    if (!current_notif.has_value()) {
        current_notif.emplace(info);
    } else {
        notif_queue.push(info);
    }
}

} // namespace Notifications
