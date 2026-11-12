// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <string>
#include <unordered_map>
#include <imgui.h>

/// The look shared by the port's own screens (PC settings, save / load, the FPS readout): the
/// game's gold and near-black, with a glass panel, a glowing gold edge and corner brackets.
namespace ImGui::GameStyle {

constexpr ImU32 Gold = IM_COL32(244, 182, 24, 255);
constexpr ImU32 White = IM_COL32(238, 238, 238, 255);
constexpr ImU32 Grey = IM_COL32(150, 150, 150, 255);

inline ImU32 WithAlpha(ImU32 colour, float alpha) {
    const auto a = static_cast<ImU32>(std::clamp(alpha, 0.0f, 1.0f) *
                                      ((colour >> IM_COL32_A_SHIFT) & 0xFF));
    return (colour & ~IM_COL32_A_MASK) | (a << IM_COL32_A_SHIFT);
}

/// Darkens what is behind, more at the edges than in the middle.
inline void Backdrop(ImDrawList* list, ImVec2 min, ImVec2 max, float alpha = 1.0f) {
    const ImU32 edge = IM_COL32(0, 0, 0, static_cast<int>(215 * alpha));
    const ImU32 middle = IM_COL32(0, 0, 0, static_cast<int>(130 * alpha));
    const float mid_y = (min.y + max.y) * 0.5f;
    list->AddRectFilledMultiColor(min, {max.x, mid_y}, edge, edge, middle, middle);
    list->AddRectFilledMultiColor({min.x, mid_y}, max, middle, middle, edge, edge);
}

/// Gold L-shaped brackets on the four corners.
inline void CornerBrackets(ImDrawList* list, ImVec2 min, ImVec2 max, float s, ImU32 colour = Gold) {
    const float len = 22.0f * s, t = std::max(2.0f, 2.5f * s);
    const auto bracket = [&](ImVec2 p, float dx, float dy) {
        list->AddRectFilled({std::min(p.x, p.x + dx * len), std::min(p.y, p.y + dy * t)},
                            {std::max(p.x, p.x + dx * len), std::max(p.y, p.y + dy * t)}, colour);
        list->AddRectFilled({std::min(p.x, p.x + dx * t), std::min(p.y, p.y + dy * len)},
                            {std::max(p.x, p.x + dx * t), std::max(p.y, p.y + dy * len)}, colour);
    };
    bracket(min, 1, 1);
    bracket({max.x, min.y}, -1, 1);
    bracket({min.x, max.y}, 1, -1);
    bracket(max, -1, -1);
}

/// Dark glass with a lighter top, a thin border, a glowing gold top edge and corner brackets.
inline void Panel(ImDrawList* list, ImVec2 min, ImVec2 max, float s) {
    // Soft shadow around it.
    for (int i = 1; i <= 4; ++i) {
        const float g = 6.0f * s * i;
        list->AddRect({min.x - g, min.y - g}, {max.x + g, max.y + g},
                      IM_COL32(0, 0, 0, 40 - i * 8), 0.0f, 0, 6.0f * s);
    }
    list->AddRectFilledMultiColor(min, max, IM_COL32(34, 34, 38, 238), IM_COL32(34, 34, 38, 238),
                                  IM_COL32(10, 10, 12, 245), IM_COL32(10, 10, 12, 245));
    list->AddRect(min, max, IM_COL32(255, 255, 255, 40), 0.0f, 0, std::max(1.0f, s));
    // The gold edge, with a glow fading down from it.
    list->AddRectFilled(min, {max.x, min.y + 3.0f * s}, Gold);
    list->AddRectFilledMultiColor({min.x, min.y + 3.0f * s}, {max.x, min.y + 40.0f * s},
                                  WithAlpha(Gold, 0.18f), WithAlpha(Gold, 0.18f),
                                  WithAlpha(Gold, 0.0f), WithAlpha(Gold, 0.0f));
    CornerBrackets(list, {min.x - 6.0f * s, min.y - 6.0f * s}, {max.x + 6.0f * s, max.y + 6.0f * s},
                   s);
}

/// Hover easing per item: 0..1, rising and falling over ~0.12 s, for highlights that slide in.
inline float Ease(ImGuiID id, bool on) {
    static std::unordered_map<ImGuiID, float> values;
    float& v = values[id];
    const float step = ImGui::GetIO().DeltaTime / 0.12f;
    v = std::clamp(v + (on ? step : -step), 0.0f, 1.0f);
    return v * v * (3.0f - 2.0f * v);
}

/// A selected row: gold wash fading to the right and a gold bar that grows in on the left.
inline void RowHighlight(ImDrawList* list, ImVec2 min, ImVec2 max, float t, float s) {
    if (t <= 0.0f) {
        return;
    }
    list->AddRectFilledMultiColor(min, max, WithAlpha(Gold, 0.30f * t), WithAlpha(Gold, 0.0f),
                                  WithAlpha(Gold, 0.0f), WithAlpha(Gold, 0.30f * t));
    const float bar = (max.y - min.y) * t;
    const float mid = (min.y + max.y) * 0.5f;
    list->AddRectFilled({min.x, mid - bar * 0.5f}, {min.x + 4.0f * s, mid + bar * 0.5f}, Gold);
}

/// Text with a soft glow behind it.
inline void GlowText(ImDrawList* list, ImFont* font, float size, ImVec2 pos, ImU32 colour,
                     const char* text, float glow = 0.35f) {
    const ImU32 halo = WithAlpha(colour, glow * 0.25f);
    const float r = std::max(1.0f, size * 0.04f);
    for (const ImVec2 d : {ImVec2{-r, 0}, ImVec2{r, 0}, ImVec2{0, -r}, ImVec2{0, r}}) {
        list->AddText(font, size, {pos.x + d.x, pos.y + d.y}, halo, text);
    }
    list->AddText(font, size, pos, colour, text);
}

/// A key or mouse button in a small outlined box, as hint chips in the bottom bar.
inline float KeyChip(ImDrawList* list, ImFont* font, float size, ImVec2 pos, const char* key,
                     const char* action, float s) {
    const ImVec2 key_size = font->CalcTextSizeA(size * 0.8f, FLT_MAX, 0.0f, key);
    const float pad = 7.0f * s;
    const ImVec2 box_min = pos;
    const ImVec2 box_max{pos.x + key_size.x + pad * 2, pos.y + size + 4.0f * s};
    list->AddRect(box_min, box_max, WithAlpha(White, 0.8f), 3.0f * s, 0, std::max(1.0f, s));
    list->AddText(font, size * 0.8f,
                  {box_min.x + pad, box_min.y + (box_max.y - box_min.y - key_size.y) * 0.5f},
                  White, key);
    const float x = box_max.x + 8.0f * s;
    list->AddText(font, size, {x, pos.y + 2.0f * s}, Grey, action);
    return x + font->CalcTextSizeA(size, FLT_MAX, 0.0f, action).x + 28.0f * s;
}

/// Text cut to fit `max_width`, with "..." when cut.
inline std::string FitText(ImFont* font, float size, const std::string& text, float max_width) {
    if (font->CalcTextSizeA(size, FLT_MAX, 0.0f, text.c_str()).x <= max_width) {
        return text;
    }
    std::string cut = text;
    while (!cut.empty() &&
           font->CalcTextSizeA(size, FLT_MAX, 0.0f, (cut + "...").c_str()).x > max_width) {
        cut.pop_back();
    }
    return cut + "...";
}

/// Where a notice card stands on the screen.
enum class ToastPlace { TopRight, BottomRight, TopLeft, BottomLeft, TopCenter, BottomCenter };

/// A notice card (a screenshot saved, a trophy, a message): dark glass with a gold edge, a
/// picture on the left, a gold title and a line of text, sliding in from its side of the screen
/// and fading out. `age` is how long it has shown, `remaining` how long it has left (seconds).
/// `picture_aspect` is the picture's width over its height; `badge` sits on its corner.
inline void Toast(ImFont* font, ToastPlace place, float age, float remaining, ImTextureID picture,
                  float picture_aspect, ImTextureID badge, const std::string& title,
                  const std::string& body) {
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImDrawList* list = ImGui::GetForegroundDrawList(const_cast<ImGuiViewport*>(viewport));
    const ImVec2 display = viewport->Size;
    const float s = display.y / 1080.0f;
    const float h = 96.0f * s, w = 460.0f * s, pad = 14.0f * s, margin = 28.0f * s;
    const float pic_h = h - pad * 2.0f;
    const float pic_w = picture ? pic_h * std::clamp(picture_aspect, 1.0f, 16.0f / 9.0f) : 0.0f;

    // In over 0.35 s (eased), out over the last 0.4 s.
    const float in = std::clamp(age / 0.35f, 0.0f, 1.0f);
    const float ease = 1.0f - (1.0f - in) * (1.0f - in) * (1.0f - in);
    const float alpha = std::min(ease, std::clamp(remaining / 0.4f, 0.0f, 1.0f));
    if (alpha <= 0.0f) {
        return;
    }
    const bool right = place == ToastPlace::TopRight || place == ToastPlace::BottomRight;
    const bool left = place == ToastPlace::TopLeft || place == ToastPlace::BottomLeft;
    const bool top = place == ToastPlace::TopRight || place == ToastPlace::TopLeft ||
                     place == ToastPlace::TopCenter;
    // Top-right ones sit under the frame rate readout.
    float x = right ? display.x - w - margin : left ? margin : (display.x - w) * 0.5f;
    float y = top ? (right ? 120.0f * s : margin) : display.y - h - margin;
    const float travel = 1.0f - ease;
    if (right) {
        x += (w + margin) * travel;
    } else if (left) {
        x -= (w + margin) * travel;
    } else {
        y += (top ? -1.0f : 1.0f) * (h + margin) * travel;
    }
    x += viewport->Pos.x;
    y += viewport->Pos.y;
    const ImVec2 min{x, y}, max{x + w, y + h};
    const auto a = [alpha](ImU32 c, float extra = 1.0f) { return WithAlpha(c, alpha * extra); };

    for (int i = 1; i <= 3; ++i) {
        const float g = 5.0f * s * static_cast<float>(i);
        list->AddRect({min.x - g, min.y - g}, {max.x + g, max.y + g},
                      a(IM_COL32(0, 0, 0, 44 - i * 12)), 6.0f * s, 0, 5.0f * s);
    }
    list->AddRectFilledMultiColor(min, max, a(IM_COL32(34, 34, 38, 240)),
                                  a(IM_COL32(34, 34, 38, 240)), a(IM_COL32(10, 10, 12, 246)),
                                  a(IM_COL32(10, 10, 12, 246)));
    list->AddRectFilledMultiColor(min, {max.x, min.y + h * 0.5f}, a(Gold, 0.10f), a(Gold, 0.0f),
                                  a(Gold, 0.0f), a(Gold, 0.10f));
    list->AddRect(min, max, a(IM_COL32(255, 255, 255, 38)), 0.0f, 0, std::max(1.0f, s));
    list->AddRectFilled(min, {min.x + 4.0f * s, max.y}, a(Gold));

    float text_x = min.x + pad + 6.0f * s;
    if (picture) {
        const ImVec2 p0{text_x, min.y + pad};
        const ImVec2 p1{p0.x + pic_w, p0.y + pic_h};
        list->AddRectFilled(p0, p1, a(IM_COL32(0, 0, 0, 255)));
        list->AddImage(picture, p0, p1, {0, 0}, {1, 1}, a(IM_COL32(255, 255, 255, 255)));
        list->AddRect(p0, p1, a(IM_COL32(255, 255, 255, 60)), 0.0f, 0, std::max(1.0f, s));
        if (badge) {
            const float b = 30.0f * s;
            list->AddImage(badge, {p1.x - b * 0.7f, p1.y - b * 0.7f},
                           {p1.x + b * 0.3f, p1.y + b * 0.3f}, {0, 0}, {1, 1},
                           a(IM_COL32(255, 255, 255, 255)));
        }
        text_x = p1.x + pad;
    }
    const float text_w = max.x - pad - text_x;
    const float title_size = 24.0f * s, body_size = 19.0f * s;
    const std::string title_fit = FitText(font, title_size, title, text_w);
    const std::string body_fit = FitText(font, body_size, body, text_w);
    const float block = title_size + (body.empty() ? 0.0f : 4.0f * s + body_size);
    const float ty = min.y + (h - block) * 0.5f;
    GlowText(list, font, title_size, {text_x, ty}, a(Gold), title_fit.c_str(), 0.3f);
    if (!body.empty()) {
        list->AddText(font, body_size, {text_x, ty + title_size + 4.0f * s},
                      a(IM_COL32(220, 220, 224, 255)), body_fit.c_str());
    }
}

} // namespace ImGui::GameStyle
