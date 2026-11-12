// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// The in-game overlay: the frame rate card, the cutscene skip ring, the quit prompt and the
// paused tag, all in the game's style (imgui/game_style.h).

#include "layer.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <numeric>
#include <SDL3/SDL_events.h>
#include <fmt/format.h>
#include <imgui.h>

#include "common/types.h"
#include "core/cutscene_skip.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "imgui/game_style.h"
#include "imgui/renderer/imgui_core.h"
#include "imgui/notifications_layer.h"
#include "render/vulkan/vk_dlss.h"

using namespace ImGui;
using L = ::Core::Devtools::Layer;

static bool show_simple_fps = false;
static bool show_quit_window = false;
static float fps_scale = 1.0f;

void L::SetupSettings() {
    show_simple_fps = EmulatorSettings.IsShowFpsCounter();
}

bool L::ShouldKeepDrawing() {
    return false;
}

void L::Draw() {
    PushID("DevtoolsLayer");

    if (DebugState.IsGuestThreadsPaused()) {
        GameStyle::GlowText(GetForegroundDrawList(), ImGui::Core::GetGameMenuFont(),
                            30.0f * GetMainViewport()->Size.y / 1080.0f,
                            {GetMainViewport()->Pos.x + 24.0f, GetMainViewport()->Pos.y + 18.0f},
                            GameStyle::Gold, "PAUSED");
    }

    ::Core::CutsceneSkip::Draw();

    if (show_simple_fps) {
        // In the game's HUD style: the rate in its gold, condensed, on a soft dark fade in the
        // top-right corner, with the frame time under it. No window, so nothing to grab.
        ImFont* font = ImGui::Core::GetGameMenuFont();
        const ImGuiViewport* viewport = GetMainViewport();
        const float scale = viewport->Size.y / 1080.0f * fps_scale;
        const float rate = DebugState.Framerate;
        // With frame generation the big number is the frames shown, and the game's own rate
        // (what the colour and the graph follow) stands where the frame time does.
        const u32 shown_per_frame =
            Render::Vk::Dlss::g_frames_shown_per_frame.load(std::memory_order_relaxed);
        const std::string number = fmt::format(
            "{}", static_cast<int>(std::round(rate * static_cast<float>(shown_per_frame))));
        const std::string time =
            shown_per_frame > 1
                ? fmt::format("{} game", static_cast<int>(std::round(rate)))
                : fmt::format("{:.1f} ms", rate > 0.0f ? 1000.0f / rate : 0.0f);
        const float big = 40.0f * scale, small = 18.0f * scale;
        const ImVec2 number_size = font->CalcTextSizeA(big, FLT_MAX, 0.0f, number.c_str());
        const ImVec2 label_size = font->CalcTextSizeA(small, FLT_MAX, 0.0f, "FPS");
        const ImVec2 time_size = font->CalcTextSizeA(small, FLT_MAX, 0.0f, time.c_str());
        const float right = viewport->Pos.x + viewport->Size.x - 24.0f * scale;
        const float top = viewport->Pos.y + 14.0f * scale;
        // A small glass card: the rate glowing in gold, the frame time, and a graph of the last
        // frames' times under them, red where one spiked.
        static std::array<float, 96> history{};
        static size_t history_at = 0;
        history[history_at++ % history.size()] = rate > 0.0f ? 1000.0f / rate : 0.0f;
        const float graph_w = 150.0f * scale, graph_h = 26.0f * scale, pad = 12.0f * scale;
        const float width = std::max(
            {number_size.x + 8.0f * scale + label_size.x + 14.0f * scale + time_size.x, graph_w});
        ImDrawList* list = GetForegroundDrawList();
        const ImVec2 card_min{right - width - pad, top - 4.0f * scale};
        const ImVec2 card_max{right + pad, top + number_size.y + graph_h + 10.0f * scale};
        list->AddRectFilledMultiColor(card_min, card_max, IM_COL32(28, 28, 32, 200),
                                      IM_COL32(28, 28, 32, 200), IM_COL32(8, 8, 10, 215),
                                      IM_COL32(8, 8, 10, 215));
        list->AddRect(card_min, card_max, IM_COL32(255, 255, 255, 30));
        const ImU32 rate_colour = rate < 20.0f   ? IM_COL32(235, 70, 50, 255)
                                  : rate < 30.0f ? IM_COL32(245, 140, 40, 255)
                                                 : GameStyle::Gold;
        list->AddRectFilled(card_min, {card_min.x + 3.0f * scale, card_max.y}, rate_colour);
        const float x0 = card_min.x + pad + 2.0f * scale;
        GameStyle::GlowText(list, font, big, {x0, top}, rate_colour, number.c_str());
        const float base = top + number_size.y - label_size.y - 6.0f * scale;
        list->AddText(font, small, {x0 + number_size.x + 8.0f * scale, base}, GameStyle::White,
                      "FPS");
        list->AddText(font, small, {right - time_size.x, base}, GameStyle::Grey, time.c_str());
        // The graph, scaled to the slowest recent frame (at least 33 ms).
        const float gy = top + number_size.y + 4.0f * scale;
        const float peak = std::max(33.3f, *std::max_element(history.begin(), history.end()));
        const float average = std::accumulate(history.begin(), history.end(), 0.0f) /
                              static_cast<float>(history.size());
        const float step = (right - x0) / static_cast<float>(history.size() - 1);
        for (size_t i = 0; i + 1 < history.size(); ++i) {
            const float a = history[(history_at + i) % history.size()];
            const float b = history[(history_at + i + 1) % history.size()];
            const ImVec2 p0{x0 + step * i, gy + graph_h - graph_h * a / peak};
            const ImVec2 p1{x0 + step * (i + 1), gy + graph_h - graph_h * b / peak};
            const bool spike = b > average * 1.6f && b > 20.0f;
            list->AddLine(p0, p1, spike ? IM_COL32(235, 70, 50, 255)
                                        : GameStyle::WithAlpha(GameStyle::Gold, 0.85f),
                          std::max(1.0f, 1.5f * scale));
        }
    }

    if (show_quit_window) {
        // In the game's style: a dimmed screen, a gold-edged panel, the keys as chips.
        const ImGuiViewport* viewport = GetMainViewport();
        const float s = viewport->Size.y / 1080.0f;
        ImFont* font = ImGui::Core::GetGameMenuFont();
        ImDrawList* list = GetForegroundDrawList();
        GameStyle::Backdrop(list, viewport->Pos,
                            {viewport->Pos.x + viewport->Size.x, viewport->Pos.y + viewport->Size.y},
                            0.8f);
        const ImVec2 c = viewport->GetCenter();
        const ImVec2 min{c.x - 330.0f * s, c.y - 105.0f * s}, max{c.x + 330.0f * s, c.y + 105.0f * s};
        GameStyle::Panel(list, min, max, s);
        const char* title = "QUIT TO DESKTOP?";
        const char* note = "Progress since your last checkpoint will be lost.";
        const ImVec2 title_size = font->CalcTextSizeA(40.0f * s, FLT_MAX, 0.0f, title);
        const ImVec2 note_size = font->CalcTextSizeA(22.0f * s, FLT_MAX, 0.0f, note);
        GameStyle::GlowText(list, font, 40.0f * s, {c.x - title_size.x * 0.5f, min.y + 28.0f * s},
                            GameStyle::Gold, title);
        list->AddText(font, 22.0f * s, {c.x - note_size.x * 0.5f, min.y + 86.0f * s},
                      GameStyle::White, note);
        float x = c.x - 150.0f * s;
        x = GameStyle::KeyChip(list, font, 22.0f * s, {x, max.y - 56.0f * s}, "ENTER", "QUIT", s);
        GameStyle::KeyChip(list, font, 22.0f * s, {x, max.y - 56.0f * s}, "ESC", "CANCEL", s);

        if (IsKeyPressed(ImGuiKey_Escape, false) ||
            IsKeyPressed(ImGuiKey_GamepadFaceRight, false)) {
            show_quit_window = false;
        }
        if (IsKeyPressed(ImGuiKey_Enter, false) || IsKeyPressed(ImGuiKey_GamepadFaceDown, false)) {
            SDL_Event event;
            SDL_memset(&event, 0, sizeof(event));
            event.type = SDL_EVENT_QUIT;
            SDL_PushEvent(&event);
        }
    }

    PopID();
}

namespace Overlay {

void ToggleSimpleFps() {
    show_simple_fps = !show_simple_fps;
}

void SetSimpleFps(bool enabled) {
    show_simple_fps = enabled;
}

void ToggleQuitWindow() {
    show_quit_window = !show_quit_window;
}

void ShowVolume() {
    Notifications::QueueNotification(
        fmt::format("VOLUME\n{}%", EmulatorSettings.GetVolumeSlider()), 1.5f,
        Notifications::position::TopRight);
}

} // namespace Overlay
