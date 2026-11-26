// SPDX-License-Identifier: GPL-2.0-or-later

#include "imgui/kbm_help_layer.h"

#include <array>
#include <atomic>
#include <algorithm>
#include <cstddef>
#include <string_view>
#include <imgui.h>

#include "common/elf_info.h"
#include "common/game_serial.h"
#include "imgui/game_style.h"
#include "imgui/imgui_layer.h"
#include "imgui/renderer/imgui_core.h"
#include "input/input_handler.h"
#include "render/texture_cache/tex_replace.h"

namespace ImGui::KbmHelp {

namespace {
// F1 opens the optional full guide. Prompt keys are shown independently when
// the rendered game frame contains the corresponding prompt.
bool g_open = false;
// Keep the badge steady across two missed samples. At the current cadence this
// limits the hide delay to about 0.4 seconds while avoiding a one-frame blink.
std::atomic<unsigned> g_drain_prompt_samples_remaining{0};
std::atomic<bool> g_shake_active{false};
std::atomic<bool> g_touchpad_debug_active{false};
std::atomic<float> g_touchpad_debug_x{0.5f};
std::atomic<float> g_touchpad_debug_y{0.5f};

// 32x32 binary reference sampled from the game's extracted fingerprint icon.
// Keeping only the mask avoids embedding/re-distributing the game texture.
constexpr std::array<std::string_view, 32> kFingerprintMask{
    "00000000000000000000000000000000", "00000000000000000000000000000000",
    "00000000000000000000000000000000", "00000000000000000000000000000000",
    "00000000000000011000000000000000", "00000000000011111111000000000000",
    "00000000000111111111100000000000", "00000000001111111111110000000000",
    "00000000011111111111111000000000", "00000000111111111111111000000000",
    "00000000111111111111110100000000", "00000001111111110111010110000000",
    "00000001111111111111101110000000", "00000001111111100010111111000000",
    "00000001111111011101010111000000", "00000001111110100000111111000000",
    "00000001111111101010111111000000", "00000001111111010110110110000000",
    "00000001111111010111110110000000", "00000001110110110011110110000000",
    "00000000110111011011111100000000", "00000000010111111110111100000000",
    "00000000001010111001011100000000", "00000000010101111110111000000000",
    "00000000001011000011111000000000", "00000000000110110111110000000000",
    "00000000000011010011100000000000", "00000000000000100011000000000000",
    "00000000000000000000000000000000", "00000000000000000000000000000000",
    "00000000000000000000000000000000", "00000000000000000000000000000000",
};

bool IsFingerprintMatch(std::span<const std::uint8_t> rgba, const std::uint32_t image_width,
                        const std::uint32_t image_height, const int left, const int top,
                        const int patch_width, const int patch_height) {
    constexpr int side = 32;
    int intersection = 0;
    int union_count = 0;
    for (int y = 0; y < side; ++y) {
        const int py = top + (y * patch_height + patch_height / 2) / side;
        for (int x = 0; x < side; ++x) {
            const bool expected = kFingerprintMask[y][x] == '1';
            const int px = left + (x * patch_width + patch_width / 2) / side;
            const auto offset = (static_cast<std::size_t>(py) * image_width + px) * 4;
            const auto luminance = (54u * rgba[offset] + 183u * rgba[offset + 1] +
                                    19u * rgba[offset + 2]) >>
                                   8;
            const bool observed = luminance > 128;
            intersection += expected && observed;
            union_count += expected || observed;
        }
    }
    return union_count != 0 && static_cast<float>(intersection) / union_count >= 0.38f;
}

class KbmHelpLayer final : public ImGui::Layer {
public:
    void Draw() override;
    bool ShouldKeepDrawing() override {
        return g_open || g_drain_prompt_samples_remaining.load(std::memory_order_relaxed) != 0 ||
               g_shake_active.load(std::memory_order_relaxed) ||
               g_touchpad_debug_active.load(std::memory_order_relaxed);
    }
};

KbmHelpLayer g_layer;
} // namespace

void Register() {
    ImGui::Layer::AddLayer(&g_layer);
}

void Unregister() {
    ImGui::Layer::RemoveLayer(&g_layer);
}

void Toggle() {
    g_open = !g_open;
}

void SetDrainPromptVisible(const bool visible) {
    if (visible) {
        g_drain_prompt_samples_remaining.store(2, std::memory_order_relaxed);
        return;
    }
    unsigned remaining = g_drain_prompt_samples_remaining.load(std::memory_order_relaxed);
    while (remaining != 0 &&
           !g_drain_prompt_samples_remaining.compare_exchange_weak(
               remaining, remaining - 1, std::memory_order_relaxed)) {
    }
}

void SetShakeActive(const bool active) {
    g_shake_active.store(active, std::memory_order_relaxed);
}

void SetTouchpadDebug(const bool active, const float x, const float y) {
    g_touchpad_debug_x.store(x, std::memory_order_relaxed);
    g_touchpad_debug_y.store(y, std::memory_order_relaxed);
    g_touchpad_debug_active.store(active, std::memory_order_relaxed);
}

bool DetectDrainPrompt(const std::span<const std::uint8_t> rgba, const std::uint32_t width,
                       const std::uint32_t height) {
    if (width == 0 || height == 0 || rgba.size() < static_cast<std::size_t>(width) * height * 4) {
        return false;
    }

    // The sampled crop is already restricted to the lower-middle drain prompt
    // region. Search around its expected fingerprint center and a handful of
    // icon sizes to tolerate scaling without scanning the full game image.
    constexpr float expected_center_x = 0.48f;
    constexpr float expected_center_y = 0.48f;
    const int base_x = static_cast<int>(width * expected_center_x);
    const int base_y = static_cast<int>(height * expected_center_y);
    for (int patch_width = 56; patch_width <= 112; patch_width += 8) {
        for (int patch_height = 56; patch_height <= 112; patch_height += 8) {
            for (int offset_y = -24; offset_y <= 24; offset_y += 8) {
                for (int offset_x = -24; offset_x <= 24; offset_x += 8) {
                    const int left = base_x + offset_x - patch_width / 2;
                    const int top = base_y + offset_y - patch_height / 2;
                    if (left < 0 || top < 0 || left + patch_width > static_cast<int>(width) ||
                        top + patch_height > static_cast<int>(height)) {
                        continue;
                    }
                    if (IsFingerprintMatch(rgba, width, height, left, top, patch_width,
                                           patch_height)) {
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

void KbmHelpLayer::Draw() {
    if (!Common::IsInfamousSecondSonTitle(Common::ElfInfo::Instance().GameSerial())) {
        return;
    }

    ImGuiViewport* viewport = ImGui::GetMainViewport();
    if (g_open) {
        ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + viewport->WorkSize.x - 16.0f,
                                       viewport->WorkPos.y + 16.0f),
                                ImGuiCond_Always, ImVec2(1.0f, 0.0f));
        // In the game's style: a gold-edged glass panel, keys in gold, what they do in white.
        const float s = viewport->Size.y / 1080.0f;
        ImFont* font = ImGui::Core::GetGameMenuFont();
        ImGui::PushFont(font, 22.0f * s);
        ImGui::PushStyleColor(ImGuiCol_WindowBg, IM_COL32(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_Border, IM_COL32(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_FrameBg, IM_COL32(255, 255, 255, 22));
        ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, IM_COL32(255, 255, 255, 34));
        ImGui::PushStyleColor(ImGuiCol_FrameBgActive, IM_COL32(255, 255, 255, 44));
        ImGui::PushStyleColor(ImGuiCol_SliderGrab, ImGui::GameStyle::Gold);
        ImGui::PushStyleColor(ImGuiCol_SliderGrabActive, ImGui::GameStyle::Gold);
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GameStyle::White);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {26.0f * s, 22.0f * s});
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {10.0f * s, 5.0f * s});
        constexpr ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration |
                                           ImGuiWindowFlags_AlwaysAutoResize |
                                           ImGuiWindowFlags_NoNav |
                                           ImGuiWindowFlags_NoSavedSettings;
        if (ImGui::Begin("##infamous_kbm_controls", &g_open, flags)) {
            const ImVec2 pos = ImGui::GetWindowPos(), size = ImGui::GetWindowSize();
            ImDrawList* bg = ImGui::GetWindowDrawList();
            bg->PushClipRectFullScreen();
            ImGui::GameStyle::Panel(bg, pos, {pos.x + size.x, pos.y + size.y}, s);
            bg->PopClipRect();
            const ImVec2 at = ImGui::GetCursorScreenPos();
            ImGui::GameStyle::GlowText(bg, font, 32.0f * s, at, ImGui::GameStyle::Gold,
                                       "KEYBOARD & MOUSE");
            ImGui::Dummy({0.0f, 40.0f * s});
            float sensitivity = Input::GetInfamousMouseSensitivity();
            ImGui::SetNextItemWidth(260.0f * s);
            ImGui::SliderFloat("Mouse sensitivity", &sensitivity, 0.25f, 100.0f, "%.2fx");
            if (ImGui::IsItemActive()) {
                Input::SetInfamousMouseSensitivity(sensitivity, false);
            }
            if (ImGui::IsItemDeactivatedAfterEdit()) {
                Input::SetInfamousMouseSensitivity(sensitivity, true);
            }
            ImGui::Dummy({0.0f, 6.0f * s});
            struct Row {
                const char* key;
                const char* action;
            };
            static constexpr Row Rows[] = {
                {"W A S D", "Move"},
                {"MOUSE", "Look"},
                {"LEFT CLICK", "Fire power"},
                {"RIGHT CLICK", "Aim / zoom"},
                {"SPACE", "Jump / hover"},
                {"E", "Dash"},
                {"F", "Execute / melee / Comet Drop"},
                {"G", "Subdue / heal / Good Karma"},
                {"Q", "Drain / absorb power"},
                {"B (HOLD)", "Move car"},
                {"LEFT SHIFT", "Heavy ammo"},
                {"LEFT CTRL", "Special ability"},
                {"C", "Left stick press"},
                {"SIDE MOUSE", "Right stick press"},
                {"ARROW KEYS", "Touchpad swipes"},
                {"T (HOLD)", "Finger on the touchpad, placed by the mouse"},
                {"NUMPAD 8 2 4 6", "D-pad / menus"},
                {"ESCAPE", "Pause / menus"},
                {"Z / X", "Tilt for graffiti"},
                {"F", "Shake the spray can (hold)"},
                {"F7", "Mouse capture on / off"},
                {"F10", "Frame rate"},
                {"F11", "Fullscreen"},
                {"F12", "Screenshot"},
                {"TAB (HOLD)", "Skip cutscene"},
                {"CTRL+SHIFT+END", "Quit"},
                {"F1", "Hide this guide"},
            };
            const float key_w = 190.0f * s;
            for (const auto& row : Rows) {
                ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GameStyle::Gold);
                ImGui::TextUnformatted(row.key);
                ImGui::PopStyleColor();
                ImGui::SameLine(ImGui::GetStyle().WindowPadding.x + key_w);
                ImGui::TextUnformatted(row.action);
            }
            ImGui::Dummy({0.0f, 4.0f * s});
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GameStyle::Grey);
            ImGui::TextUnformatted("Graffiti: Z holds out the can, F shakes it, the mouse aims, left click sprays; walk to stop.");
            ImGui::TextUnformatted("Pad without motion: Back + D-pad raises the can; D-pad left/right tilt, up shakes,");
            ImGui::TextUnformatted("right stick aims, R2 sprays; D-pad down or B puts it away.");
            ImGui::TextUnformatted("Xbox pad: View is the touchpad (hold: both thumbs, to move a car);");
            ImGui::TextUnformatted("View + right stick swipes the touchpad. Prompts follow the device used last.");
            ImGui::PopStyleColor();
        }
        ImGui::End();
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor(8);
        ImGui::PopFont();
    }

    ImDrawList* foreground = ImGui::GetForegroundDrawList(viewport);
    // The drain prompt's key: Q on the keyboard, View on an Xbox pad; a PlayStation pad has the
    // game's own touchpad prompt.
    const auto device = Render::TexReplace::ActiveDevice();
    const char* drain_key = device == Render::TexReplace::InputDevice::KeyboardMouse ? "Q"
                            : device == Render::TexReplace::InputDevice::Xbox        ? "VIEW"
                                                                                      : nullptr;
    if (drain_key && g_drain_prompt_samples_remaining.load(std::memory_order_relaxed) != 0) {
        // Preserve the Q badge placement requested for the drain prompt.
        const ImVec2 badge_min{viewport->WorkPos.x + viewport->WorkSize.x * 0.625f,
                               viewport->WorkPos.y + viewport->WorkSize.y * 0.615f};
        const ImVec2 badge_size{std::max(38.0f, ImGui::CalcTextSize(drain_key).x + 16.0f), 36.0f};
        foreground->AddRectFilled(badge_min, badge_min + badge_size,
                                  IM_COL32(12, 12, 12, 225), 6.0f);
        foreground->AddRect(badge_min, badge_min + badge_size,
                            IM_COL32(245, 245, 245, 235), 6.0f, 0, 2.0f);
        const ImVec2 label_size = ImGui::CalcTextSize(drain_key);
        foreground->AddText(
            ImVec2(badge_min.x + (badge_size.x - label_size.x) * 0.5f,
                   badge_min.y + (badge_size.y - label_size.y) * 0.5f),
            IM_COL32(255, 255, 255, 255), drain_key);
    }
    if (g_touchpad_debug_active.load(std::memory_order_relaxed)) {
        // T held: the touchpad (DS4's is about 2:1) low in the middle, the finger on it.
        const float w = std::clamp(viewport->WorkSize.x * 0.17f, 220.0f, 420.0f);
        const float h = w * 0.49f;
        const ImVec2 pad_min{viewport->WorkPos.x + (viewport->WorkSize.x - w) * 0.5f,
                             viewport->WorkPos.y + viewport->WorkSize.y * 0.80f - h};
        const ImVec2 pad_max{pad_min.x + w, pad_min.y + h};
        foreground->AddRectFilled(pad_min, pad_max, IM_COL32(10, 12, 16, 200), 10.0f);
        foreground->AddRect(pad_min, pad_max, IM_COL32(255, 255, 255, 150), 10.0f, 0, 2.0f);
        // Thirds, to place the finger by eye.
        for (int i = 1; i < 3; ++i) {
            const float x = pad_min.x + w * i / 3.0f;
            const float y = pad_min.y + h * i / 3.0f;
            foreground->AddLine({x, pad_min.y + 4.0f}, {x, pad_max.y - 4.0f},
                                IM_COL32(255, 255, 255, 30));
            foreground->AddLine({pad_min.x + 4.0f, y}, {pad_max.x - 4.0f, y},
                                IM_COL32(255, 255, 255, 30));
        }
        const ImVec2 finger{pad_min.x + w * g_touchpad_debug_x.load(std::memory_order_relaxed),
                            pad_min.y + h * g_touchpad_debug_y.load(std::memory_order_relaxed)};
        foreground->AddCircleFilled(finger, 13.0f, IM_COL32(222, 38, 45, 90));
        foreground->AddCircleFilled(finger, 7.0f, IM_COL32(255, 70, 70, 255));
        foreground->AddCircle(finger, 7.0f, IM_COL32(255, 255, 255, 230), 0, 1.5f);
        const char* hint = "Move the mouse to place the finger, click to press, let go of T to lift";
        const ImVec2 hint_size = ImGui::CalcTextSize(hint);
        foreground->AddText({pad_min.x + (w - hint_size.x) * 0.5f, pad_max.y + 6.0f},
                            IM_COL32(235, 235, 235, 230), hint);
    }
    if (g_shake_active.load(std::memory_order_relaxed)) {
        const ImVec2 label_min{viewport->WorkPos.x + viewport->WorkSize.x * 0.5f - 42.0f,
                               viewport->WorkPos.y + 24.0f};
        const ImVec2 label_size{84.0f, 30.0f};
        foreground->AddRectFilled(label_min, label_min + label_size,
                                  IM_COL32(140, 48, 24, 235), 5.0f);
        foreground->AddText(ImVec2(label_min.x + 14.0f, label_min.y + 7.0f),
                            IM_COL32(255, 255, 255, 255), "SHAKING");
    }
    // No marker for graffiti aiming: the game's own nozzle cursor follows the mouse.
}

} // namespace ImGui::KbmHelp
