// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

// The launcher: one borderless window before the game starts, over the game's own key art
// (sce_sys\pic0) drifting behind rising embers, with the settings of settings.ini as glass cards,
// sliding selectors and switches, and Play. It edits the file in place so its comments and any
// option it doesn't show stay as they were. Drawn with Dear ImGui on an SDL renderer (the
// engine's big picture backends); everything is torn down before the game opens its own window.

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <SDL3/SDL.h>
#include <fmt/format.h>
#include <imgui.h>
#include <imgui_internal.h>
#include <stb_image.h>

#include "app/app_settings.h"
#include "app/game_folder.h"
#include "app/launcher.h"
#include "common/logging/log.h"
#include "common/path_util.h"
#include "imgui/launcher_backend/imgui_impl_sdl3_launcher.h"
#include "imgui/launcher_backend/imgui_impl_sdlrenderer3.h"

#include <windows.h>
#include <shellapi.h>

namespace App {

namespace {

std::string Trim(std::string_view text) {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r')) {
        text.remove_prefix(1);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r')) {
        text.remove_suffix(1);
    }
    return std::string{text};
}

std::string Lower(std::string text) {
    for (char& c : text) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return text;
}

/// settings.ini as lines: values read and set in place, comments kept.
class IniFile {
public:
    void Load(const std::filesystem::path& path) {
        lines.clear();
        std::ifstream file{path};
        std::string line;
        while (std::getline(file, line)) {
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            lines.push_back(line);
        }
    }

    bool Save(const std::filesystem::path& path) const {
        std::ofstream file{path, std::ios::trunc};
        if (!file) {
            return false;
        }
        for (const auto& line : lines) {
            file << line << '\n';
        }
        return static_cast<bool>(file);
    }

    std::optional<std::string> Get(std::string_view key) const {
        for (const auto& line : lines) {
            if (const auto value = ValueOf(line, key)) {
                return value;
            }
        }
        return std::nullopt;
    }

    /// Replaces the key's line, or adds it at the end of its section (made if missing), with the
    /// help as a comment above it.
    void Set(std::string_view section, std::string_view key, std::string_view value,
             std::string_view help) {
        const std::string text = fmt::format("{} = {}", key, value);
        for (auto& line : lines) {
            if (ValueOf(line, key)) {
                line = text;
                return;
            }
        }
        const std::string header = fmt::format("[{}]", section);
        auto it = std::ranges::find_if(lines, [&](const std::string& line) {
            return Lower(Trim(line)) == Lower(header);
        });
        std::vector<std::string> add;
        if (!help.empty()) {
            add.push_back(fmt::format("; {}", help));
        }
        add.push_back(text);
        if (it == lines.end()) {
            if (!lines.empty() && !Trim(lines.back()).empty()) {
                lines.emplace_back();
            }
            lines.push_back(header);
            lines.insert(lines.end(), add.begin(), add.end());
            return;
        }
        // After the section's last non-empty line.
        auto end = std::next(it);
        auto last = it;
        for (; end != lines.end(); ++end) {
            const auto t = Trim(*end);
            if (!t.empty() && t.front() == '[') {
                break;
            }
            if (!t.empty()) {
                last = end;
            }
        }
        lines.insert(std::next(last), add.begin(), add.end());
    }

private:
    static std::optional<std::string> ValueOf(const std::string& line, std::string_view key) {
        const auto t = Trim(line);
        if (t.empty() || t.front() == ';' || t.front() == '#' || t.front() == '[') {
            return std::nullopt;
        }
        const auto eq = t.find('=');
        if (eq == std::string::npos || Lower(Trim(std::string_view{t}.substr(0, eq))) != key) {
            return std::nullopt;
        }
        return Trim(std::string_view{t}.substr(eq + 1));
    }

    std::vector<std::string> lines;
};

// ---- Look ----

constexpr float Pi = 3.14159265f;

constexpr ImU32 Rgba(int r, int g, int b, int a = 255) {
    return IM_COL32(r, g, b, a);
}
constexpr ImVec4 Vec(int r, int g, int b, int a = 255) {
    return ImVec4(r / 255.0f, g / 255.0f, b / 255.0f, a / 255.0f);
}
/// Delsin's red, and the ember orange it burns into.
constexpr ImU32 Accent = Rgba(232, 40, 48);
constexpr ImU32 AccentHot = Rgba(255, 78, 64);
constexpr ImU32 Ember = Rgba(255, 140, 48);
constexpr ImU32 TextDim = Rgba(158, 160, 170);
constexpr ImU32 TextBright = Rgba(244, 244, 247);

/// The whole page's opacity (intro, page changes): every colour drawn by hand goes through it.
float g_alpha = 1.0f;

ImU32 A(ImU32 c, float extra = 1.0f) {
    const unsigned a = (c >> IM_COL32_A_SHIFT) & 0xFF;
    const unsigned scaled = static_cast<unsigned>(std::clamp(a * g_alpha * extra, 0.0f, 255.0f));
    return (c & ~IM_COL32_A_MASK) | (scaled << IM_COL32_A_SHIFT);
}

ImU32 Mix(ImU32 a, ImU32 b, float t) {
    const ImVec4 x = ImGui::ColorConvertU32ToFloat4(a);
    const ImVec4 y = ImGui::ColorConvertU32ToFloat4(b);
    return ImGui::ColorConvertFloat4ToU32({x.x + (y.x - x.x) * t, x.y + (y.y - x.y) * t,
                                           x.z + (y.z - x.z) * t, x.w + (y.w - x.w) * t});
}

float Ease(float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    return 1.0f - (1.0f - t) * (1.0f - t) * (1.0f - t);
}

/// An eased value kept per id, moving toward target.
float Animate(ImGuiID id, float target, float speed = 14.0f) {
    ImGuiStorage* storage = ImGui::GetStateStorage();
    float v = storage->GetFloat(id, target);
    v += (target - v) * std::min(1.0f, ImGui::GetIO().DeltaTime * speed);
    storage->SetFloat(id, v);
    return v;
}

/// A filled rounded rectangle with a linear gradient from c0 at p0 to c1 at p1.
void GradientRect(ImDrawList* draw, ImVec2 a, ImVec2 b, ImU32 c0, ImU32 c1, float rounding,
                  ImVec2 p0, ImVec2 p1) {
    // ImGui's own shading keeps each vertex's alpha: here the colours' alpha is blended too, times
    // the vertex's (the anti-aliased edge's fade).
    const int start = draw->VtxBuffer.Size;
    draw->AddRectFilled(a, b, IM_COL32_WHITE, rounding);
    const ImVec2 d{p1.x - p0.x, p1.y - p0.y};
    const float len2 = std::max(d.x * d.x + d.y * d.y, 1e-6f);
    const ImVec4 x = ImGui::ColorConvertU32ToFloat4(c0);
    const ImVec4 y = ImGui::ColorConvertU32ToFloat4(c1);
    for (int i = start; i < draw->VtxBuffer.Size; ++i) {
        ImDrawVert& v = draw->VtxBuffer[i];
        const float t =
            std::clamp(((v.pos.x - p0.x) * d.x + (v.pos.y - p0.y) * d.y) / len2, 0.0f, 1.0f);
        const float edge = ((v.col >> IM_COL32_A_SHIFT) & 0xFF) / 255.0f;
        v.col = ImGui::ColorConvertFloat4ToU32({x.x + (y.x - x.x) * t, x.y + (y.y - x.y) * t,
                                                x.z + (y.z - x.z) * t,
                                                (x.w + (y.w - x.w) * t) * edge});
    }
}

/// A soft glow around a rounded rectangle: layers growing out and fading.
void Glow(ImDrawList* draw, ImVec2 a, ImVec2 b, ImU32 color, float strength, float rounding,
          float s) {
    for (int g = 6; g >= 1; --g) {
        const float grow = g * 3.0f * s;
        const float alpha = strength * (1.0f - g / 7.0f) * 0.22f;
        draw->AddRectFilled({a.x - grow, a.y - grow}, {b.x + grow, b.y + grow},
                            A(color, alpha), rounding + grow);
    }
}

/// A glass card: dark see-through fill, a faint light edge brighter at the top.
void Glass(ImDrawList* draw, ImVec2 a, ImVec2 b, float rounding, float s, float strength = 1.0f) {
    GradientRect(draw, a, b, A(Rgba(28, 28, 36, 200), strength), A(Rgba(12, 12, 16, 215), strength),
                 rounding, a, {a.x, b.y});
    draw->AddRect(a, b, A(Rgba(255, 255, 255, 26), strength), rounding, 0, 1.0f * s);
    draw->AddLine({a.x + rounding, a.y + 0.5f}, {b.x - rounding, a.y + 0.5f},
                  A(Rgba(255, 255, 255, 46), strength), 1.0f * s);
}

struct Fonts {
    ImFont* body{};
    ImFont* bold{};
    ImFont* title{};
};

ImFont* LoadFont(ImGuiIO& io, std::initializer_list<const char*> files, float size) {
    wchar_t windir[MAX_PATH];
    const UINT n = GetWindowsDirectoryW(windir, MAX_PATH);
    const std::filesystem::path fonts =
        n ? std::filesystem::path{windir} / "Fonts" : std::filesystem::path{"C:/Windows/Fonts"};
    for (const char* file : files) {
        std::error_code ec;
        const auto path = fonts / file;
        if (std::filesystem::is_regular_file(path, ec)) {
            ImFontConfig config;
            config.OversampleH = 2;
            if (ImFont* font = io.Fonts->AddFontFromFileTTF(Common::FS::PathToUTF8String(path).c_str(),
                                                            size, &config)) {
                return font;
            }
        }
    }
    return nullptr;
}

/// A picture file as a texture, or null.
SDL_Texture* LoadTexture(SDL_Renderer* renderer, const std::filesystem::path& path, int& width,
                         int& height) {
    std::ifstream file{path, std::ios::binary};
    if (!file) {
        return nullptr;
    }
    const std::vector<unsigned char> bytes{std::istreambuf_iterator<char>{file}, {}};
    int channels = 0;
    unsigned char* pixels = stbi_load_from_memory(bytes.data(), static_cast<int>(bytes.size()),
                                                  &width, &height, &channels, 4);
    if (!pixels) {
        return nullptr;
    }
    SDL_Texture* texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA32,
                                             SDL_TEXTUREACCESS_STATIC, width, height);
    if (texture) {
        SDL_UpdateTexture(texture, nullptr, pixels, width * 4);
        SDL_SetTextureScaleMode(texture, SDL_SCALEMODE_LINEAR);
    }
    stbi_image_free(pixels);
    return texture;
}

// ---- Embers and smoke ----

/// Sparks rising off the bottom of the window, and slow smoke, as Delsin's powers leave them.
class Embers {
public:
    void Update(float dt, ImVec2 size, float s) {
        if (sparks.empty()) {
            sparks.resize(90);
            for (auto& p : sparks) {
                Spawn(p, size, s, true);
            }
            smoke.resize(9);
            for (auto& m : smoke) {
                m.x = Rand(0.0f, size.x);
                m.y = Rand(size.y * 0.35f, size.y * 1.1f);
                m.r = Rand(120.0f, 260.0f) * s;
                m.vx = Rand(-8.0f, 8.0f) * s;
                m.vy = -Rand(6.0f, 16.0f) * s;
                m.phase = Rand(0.0f, 6.0f);
            }
        }
        for (auto& p : sparks) {
            p.life += dt;
            p.x += (p.vx + std::sin(p.life * p.wobble + p.phase) * 18.0f * s) * dt;
            p.y += p.vy * dt;
            if (p.life > p.span || p.y < -20.0f) {
                Spawn(p, size, s, false);
            }
        }
        for (auto& m : smoke) {
            m.x += m.vx * dt;
            m.y += m.vy * dt;
            m.phase += dt * 0.3f;
            if (m.y + m.r < -40.0f) {
                m.y = size.y + m.r;
                m.x = Rand(0.0f, size.x);
            }
        }
    }

    void Draw(ImDrawList* draw, ImVec2 o) const {
        for (const auto& m : smoke) {
            // Layered discs: a soft puff, darker than the art.
            for (int k = 0; k < 5; ++k) {
                const float r = m.r * (1.0f - k * 0.16f);
                const float wob = std::sin(m.phase + k) * m.r * 0.05f;
                draw->AddCircleFilled({o.x + m.x + wob, o.y + m.y}, r, A(Rgba(6, 4, 8, 14)), 40);
            }
        }
        for (const auto& p : sparks) {
            const float t = p.life / p.span;
            const float fade = std::sin(t * Pi) * (0.7f + 0.3f * std::sin(p.life * 23.0f + p.phase));
            const ImU32 core = Mix(Rgba(255, 220, 160), Ember, t);
            const ImVec2 at{o.x + p.x, o.y + p.y};
            draw->AddCircleFilled(at, p.size * 3.2f, A(Rgba(255, 70, 40, 34), fade), 12);
            draw->AddCircleFilled(at, p.size, A(core, fade), 8);
        }
    }

private:
    struct Spark {
        float x, y, vx, vy, life, span, size, wobble, phase;
    };
    struct Puff {
        float x, y, r, vx, vy, phase;
    };

    float Rand(float a, float b) {
        return std::uniform_real_distribution<float>{a, b}(rng);
    }

    void Spawn(Spark& p, ImVec2 size, float s, bool anywhere) {
        p.x = Rand(-20.0f, size.x + 20.0f);
        p.y = anywhere ? Rand(0.0f, size.y) : size.y + Rand(0.0f, 40.0f);
        p.vx = Rand(-14.0f, 14.0f) * s;
        p.vy = -Rand(28.0f, 90.0f) * s;
        p.life = anywhere ? Rand(0.0f, 4.0f) : 0.0f;
        p.span = Rand(4.0f, 9.0f);
        p.size = Rand(0.8f, 2.4f) * s;
        p.wobble = Rand(0.6f, 2.0f);
        p.phase = Rand(0.0f, 6.28f);
    }

    std::mt19937 rng{1234u};
    std::vector<Spark> sparks;
    std::vector<Puff> smoke;
};

// ---- Widgets ----

/// One row's label (and help under it).
void RowLabel(const Fonts& fonts, float s, const char* label, const char* help, float wrap) {
    ImGui::PushFont(fonts.bold, 17.0f * s);
    ImGui::TextUnformatted(label);
    ImGui::PopFont();
    if (help && *help) {
        ImGui::PushFont(fonts.body, 13.5f * s);
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(TextDim));
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + wrap);
        ImGui::TextUnformatted(help);
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
        ImGui::PopFont();
    }
}

/// Choices on a dark track with a red pill sliding to the chosen one; wraps onto more lines when
/// they don't fit `width`. Items from `enabled_count` on are greyed out. Returns the index clicked,
/// else -1.
int Segmented(const char* id, const std::vector<std::string>& names, int current, float s,
              float width, int enabled_count = 1 << 20) {
    int clicked = -1;
    ImGui::PushID(id);
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const float h = 34.0f * s;
    const float pad = 15.0f * s;
    const float gap = 4.0f * s;
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    // Lay out: item rects, wrapping.
    std::vector<ImRect> rects;
    float x = 0.0f, y = 0.0f, line_w = 0.0f, max_w = 0.0f;
    for (const auto& name : names) {
        const float w = ImGui::CalcTextSize(name.c_str()).x + pad * 2;
        if (x > 0.0f && x + w > width) {
            max_w = std::max(max_w, line_w);
            x = 0.0f;
            y += h + 6.0f * s;
        }
        rects.emplace_back(ImVec2{origin.x + x, origin.y + y}, ImVec2{origin.x + x + w, origin.y + y + h});
        x += w + gap;
        line_w = x - gap;
    }
    max_w = std::max(max_w, line_w);
    // Tracks behind each line.
    for (float ly = 0.0f; ly <= y; ly += h + 6.0f * s) {
        float right = origin.x;
        for (const auto& r : rects) {
            if (std::abs(r.Min.y - (origin.y + ly)) < 1.0f) {
                right = r.Max.x;
            }
        }
        draw->AddRectFilled({origin.x - 3.0f * s, origin.y + ly - 3.0f * s},
                            {right + 3.0f * s, origin.y + ly + h + 3.0f * s},
                            A(Rgba(0, 0, 0, 120)), 9.0f * s);
        draw->AddRect({origin.x - 3.0f * s, origin.y + ly - 3.0f * s},
                      {right + 3.0f * s, origin.y + ly + h + 3.0f * s},
                      A(Rgba(255, 255, 255, 18)), 9.0f * s, 0, 1.0f * s);
    }
    // The pill, eased to the chosen item.
    if (current >= 0 && current < static_cast<int>(rects.size())) {
        const ImGuiID key = ImGui::GetID("pill");
        const ImRect& target = rects[current];
        const float px = Animate(key, target.Min.x - origin.x, 16.0f);
        const float py = Animate(key + 1, target.Min.y - origin.y, 16.0f);
        const float pw = Animate(key + 2, target.GetWidth(), 16.0f);
        const ImVec2 a{origin.x + px, origin.y + py};
        const ImVec2 b{a.x + pw, a.y + h};
        Glow(draw, a, b, Accent, 0.6f, 7.0f * s, s);
        GradientRect(draw, a, b, A(AccentHot), A(Rgba(186, 22, 34)), 7.0f * s, a, {a.x, b.y});
        draw->AddLine({a.x + 6.0f * s, a.y + 1.0f}, {b.x - 6.0f * s, a.y + 1.0f},
                      A(Rgba(255, 255, 255, 90)), 1.0f);
    }
    for (size_t i = 0; i < rects.size(); ++i) {
        const ImRect& r = rects[i];
        const bool enabled = static_cast<int>(i) < enabled_count;
        ImGui::SetCursorScreenPos(r.Min);
        ImGui::PushID(static_cast<int>(i));
        const bool pressed = ImGui::InvisibleButton("seg", r.GetSize()) && enabled;
        const bool hovered = ImGui::IsItemHovered() && enabled;
        ImGui::PopID();
        const bool on = static_cast<int>(i) == current;
        if (hovered && !on) {
            draw->AddRectFilled(r.Min, r.Max, A(Rgba(255, 255, 255, 22)), 7.0f * s);
        }
        const ImVec2 text = ImGui::CalcTextSize(names[i].c_str());
        const ImU32 color = !enabled ? Rgba(255, 255, 255, 60)
                            : on     ? TextBright
                            : hovered ? Rgba(235, 235, 240)
                                      : Rgba(190, 190, 198);
        draw->AddText({r.Min.x + (r.GetWidth() - text.x) * 0.5f, r.Min.y + (h - text.y) * 0.5f},
                      A(color), names[i].c_str());
        if (pressed) {
            clicked = static_cast<int>(i);
        }
    }
    ImGui::SetCursorScreenPos(origin);
    ImGui::Dummy({max_w, y + h});
    ImGui::PopID();
    return clicked;
}

/// A sliding switch; true when flipped.
bool Toggle(const char* id, bool& value, float s, bool enabled = true) {
    const float h = 26.0f * s;
    const float w = 50.0f * s;
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const bool pressed = ImGui::InvisibleButton(id, {w, h}) && enabled;
    if (pressed) {
        value = !value;
    }
    const bool hovered = ImGui::IsItemHovered() && enabled;
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const float t = Animate(ImGui::GetItemID(), value ? 1.0f : 0.0f);
    const ImVec2 end{pos.x + w, pos.y + h};
    if (t > 0.01f) {
        Glow(draw, pos, end, Accent, 0.5f * t, h * 0.5f, s);
    }
    const ImU32 off_col = hovered ? Rgba(255, 255, 255, 54) : Rgba(255, 255, 255, 30);
    const ImU32 on_col = hovered ? AccentHot : Accent;
    draw->AddRectFilled(pos, end, A(Mix(off_col, on_col, t), enabled ? 1.0f : 0.4f), h * 0.5f);
    draw->AddRect(pos, end, A(Rgba(255, 255, 255, 30)), h * 0.5f, 0, 1.0f * s);
    const float r = h * 0.5f - 3.0f * s;
    const ImVec2 knob{pos.x + h * 0.5f + t * (w - h), pos.y + h * 0.5f};
    draw->AddCircleFilled({knob.x, knob.y + 1.5f * s}, r, A(Rgba(0, 0, 0, 70)));
    draw->AddCircleFilled(knob, r, A(Rgba(255, 255, 255), enabled ? 1.0f : 0.5f));
    return pressed;
}

/// A slider: a thin track, filled in red up to a glowing knob.
bool Slider(const char* id, float& value, float min, float max, const char* format, float s) {
    const float w = 300.0f * s;
    const float h = 28.0f * s;
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton(id, {w, h});
    const bool active = ImGui::IsItemActive();
    const bool hovered = ImGui::IsItemHovered();
    bool changed = false;
    if (active) {
        const float t = std::clamp((ImGui::GetIO().MousePos.x - pos.x) / w, 0.0f, 1.0f);
        const float next = min + (max - min) * t;
        if (next != value) {
            value = next;
            changed = true;
        }
    }
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const float t = std::clamp((value - min) / (max - min), 0.0f, 1.0f);
    const float cy = pos.y + h * 0.5f;
    draw->AddRectFilled({pos.x, cy - 2.5f * s}, {pos.x + w, cy + 2.5f * s},
                        A(Rgba(255, 255, 255, 30)), 3.0f * s);
    GradientRect(draw, {pos.x, cy - 2.5f * s}, {pos.x + w * t, cy + 2.5f * s}, A(Rgba(170, 20, 30)),
                 A(AccentHot), 3.0f * s, {pos.x, cy}, {pos.x + w, cy});
    const ImVec2 knob{pos.x + w * t, cy};
    const float r = (active || hovered ? 9.0f : 7.5f) * s;
    draw->AddCircleFilled(knob, r + 5.0f * s, A(Rgba(255, 60, 50, 50)));
    draw->AddCircleFilled(knob, r, A(Rgba(255, 255, 255)));
    char text[32];
    std::snprintf(text, sizeof(text), format, value);
    ImGui::SameLine(0.0f, 14.0f * s);
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (h - ImGui::GetTextLineHeight()) * 0.5f);
    ImGui::TextUnformatted(text);
    return changed;
}

/// A small rounded tag ("DLSS 4", "RTX").
float Chip(ImDrawList* draw, ImVec2 pos, const char* text, ImU32 color, float s) {
    const ImVec2 size = ImGui::CalcTextSize(text);
    const ImVec2 end{pos.x + size.x + 18.0f * s, pos.y + size.y + 8.0f * s};
    draw->AddRectFilled(pos, end, A(color, 0.22f), 20.0f * s);
    draw->AddRect(pos, end, A(color, 0.75f), 20.0f * s, 0, 1.0f * s);
    draw->AddText({pos.x + 9.0f * s, pos.y + 4.0f * s}, A(TextBright), text);
    return end.x - pos.x;
}

// ---- Settings ----

enum class Kind { Choice, Bool, Float };

struct Option {
    const char* section;
    const char* key;
    const char* label;
    const char* help;
    Kind kind;
    std::vector<std::string> values; ///< As written to the file (Choice).
    std::vector<std::string> names;  ///< As shown (Choice).
    std::string fallback;            ///< When the file doesn't have it.
    float min{}, max{};
    const char* format{};
};

struct Page {
    const char* name;
    std::vector<Option> options;
};

std::vector<Page> MakePages(int refresh) {
    static std::string fps_help;
    fps_help = refresh > 0
                   ? fmt::format("Frames are paced evenly. Caps that divide {} Hz pace best.",
                                 refresh)
                   : std::string{"Frames are paced evenly."};
    return {
        {"DISPLAY",
         {
             {"Display", "display_mode", "Display mode",
              "Borderless is a fullscreen window: instant alt-tab.", Kind::Choice,
              {"Windowed", "Borderless", "Fullscreen"},
              {"Windowed", "Borderless", "Fullscreen"},
              "Borderless"},
             {"Display", "present_mode", "V-sync",
              "Mailbox: no tearing, low latency. Fifo: classic vsync. Immediate: may tear.",
              Kind::Choice,
              {"Mailbox", "Fifo", "Immediate"},
              {"Mailbox", "Fifo", "Immediate"},
              "Mailbox"},
             {"Display", "fps_limit", "Frame rate cap", fps_help.c_str(), Kind::Choice,
              {"0", "30", "45", "60", "90", "120", "144"},
              {"None", "30", "45", "60", "90", "120", "144"},
              "0"},
             {"Display", "show_fps", "FPS counter", "Frame rate in the corner while playing.",
              Kind::Bool, {}, {}, "false"},
         }},
        {"GRAPHICS",
         {
             {"Graphics", "quality", "Quality preset",
              "Auto picks from your graphics card and processor, then steps up or down by how "
              "the last session ran.",
              Kind::Choice,
              {"auto", "lowest", "low", "medium", "high", "original", "epic", "custom"},
              {"Auto", "Lowest", "Low", "Medium", "High", "Original (PS4)", "Epic", "Custom"},
              "auto"},
             {"Advanced", "frames_in_flight", "Frames in flight",
              "The game builds the next frame while the last one is still being turned into "
              "GPU work, instead of each waiting for the other. May help on weak CPUs.",
              Kind::Choice,
              {"0", "1", "2"},
              {"Off", "1", "2"},
              "0"},
             {"Graphics", "render_resolution", "Render resolution",
              "Share of 1080p the game draws without DLSS. Lower: much faster on slower "
              "graphics cards, softer picture (FSR sharpens it back).",
              Kind::Choice,
              {"100", "85", "75", "67", "50"},
              {"Native", "85%", "75%", "67%", "50%"},
              "100"},
             {"Graphics", "fsr", "AMD FSR 1", "Upscaling when DLSS is off.", Kind::Bool, {}, {},
              "false"},
             {"Graphics", "sharpening", "Sharpening", "FSR's sharpening pass.", Kind::Bool, {},
              {}, "false"},
             {"Graphics", "hdr", "HDR", "On displays that support it.", Kind::Bool, {}, {},
              "false"},
             {"Graphics", "shadow_detail", "Shadow quality",
              "Low: 1024 lamp shadows, small far objects cast none. Medium: as "
              "on PS4 (2048). High: 4096 sun, crisp. Epic: 8192 sun and 4096 lamps, every "
              "object casts a shadow (8 GB graphics card).",
              Kind::Choice,
              {"low", "medium", "high", "epic"},
              {"Low", "Medium", "High", "Epic"},
              "medium"},
             {"Graphics", "texture_detail", "Texture quality",
              "Low: the largest textures at 256, others at 512, 2x filtering. Medium: textures of 1024 and "
              "more at half size, 4x. High: as on PS4. Epic: AI-enlarged textures (from 5 GB of video "
              "memory), 16x anisotropic and trilinear filtering everywhere.",
              Kind::Choice,
              {"low", "medium", "high", "epic"},
              {"Low", "Medium", "High", "Epic"},
              "high"},
             {"Graphics", "lod_detail", "Level of detail",
              "How far buildings, props and lights keep their detailed models: a little nearer "
              "(low, medium), as on PS4 (high) or a quarter farther (epic: less pop-in, more "
              "CPU work, and lamps shine through fog from farther away).",
              Kind::Choice,
              {"low", "medium", "high", "epic"},
              {"Low", "Medium", "High", "Epic"},
              "high"},
             {"Graphics", "ssr_quality", "Reflection quality",
              "Screen-space reflections on wet streets, water and glass: off, low, medium (as "
              "on PS4), high (finer, further) or epic (finest, furthest).",
              Kind::Choice,
              {"off", "low", "medium", "high", "epic"},
              {"Off", "Low", "Medium", "High", "Epic"},
              "medium"},
             {"Graphics", "color_grading", "Colour grading",
              "Original: the game's colours. Vivid: richer colour and a little more contrast. "
              "Cinematic: deeper contrast, cool shadows and warm highlights.",
              Kind::Choice,
              {"original", "vivid", "cinematic"},
              {"Original", "Vivid", "Cinematic"},
              "original"},
             {"Graphics", "image_sharpening", "Image sharpening",
              "Sharpens fine detail in the final picture: textures and edges look crisper. Higher "
              "is stronger.",
              Kind::Choice,
              {"off", "low", "medium", "high"},
              {"Off", "Low", "Medium", "High"},
              "off"},
             {"Graphics", "effects_quality", "Power effects",
              "Enhanced: the native effects. Flames that rise, coloured by their heat; smoke with "
              "relief; moving neon, video and embers; softer bloom; finer sun shafts. "
              "Original: as on PS4.",
              Kind::Choice,
              {"original", "enhanced"},
              {"Original", "Enhanced"},
              "enhanced"},
             {"Graphics", "reflection_detail", "Reflections",
              "Small objects left out of water and glass reflections at reduced.", Kind::Choice,
              {"full", "reduced"},
              {"Full", "Reduced"},
              "full"},
         }},
        {"UPSCALING",
         {
             {"Advanced", "fsr3", "AMD FSR",
              "Upscaling and anti-aliasing in DLSS's place: FSR 4 on Radeon RX 9000 with a current "
              "driver, FSR 3.1 on any other card. Native draws every pixel, Quality two thirds "
              "per side, Balanced 58%, Performance half.",
              Kind::Choice,
              {"off", "native", "quality", "balanced", "performance"},
              {"Off", "Native", "Quality", "Balanced", "Performance"},
              "off"},
             {"Advanced", "fsr3_fg", "FSR frame generation",
              "AMD FSR makes a frame between each two of the game's: about twice the frames "
              "shown, on any graphics card. Best from 50 fps up. Also in PC settings while "
              "playing.",
              Kind::Bool, {}, {}, "false"},
             {"Advanced", "dlss", "NVIDIA DLSS",
              "The render resolution: DLAA draws every pixel, Quality two thirds of them per "
              "side, Balanced 58%, Performance half, and DLSS rebuilds the rest. Page Up "
              "switches it in game.",
              Kind::Choice,
              {"false", "dlaa", "quality", "balanced", "performance"},
              {"Off", "DLAA", "Quality", "Balanced", "Performance"},
              "quality"},
             {"Advanced", "dlss_fg", "Frame generation",
              "DLSS makes extra frames between the game's own: 2x doubles the frame rate. RTX "
              "40 and 50 series; 3x and 4x on RTX 50. Also in PC settings while playing.",
              Kind::Choice,
              {"off", "2x", "3x", "4x"},
              {"Off", "2x", "3x", "4x"},
              "off"},
             {"Advanced", "reflex", "NVIDIA Reflex",
              "Keeps the frames queued to the GPU short: less input lag. Frame generation "
              "turns it on.",
              Kind::Choice,
              {"off", "on", "boost"},
              {"Off", "On", "On + Boost"},
              "on"},
         }},
        {"CONTROLS",
         {
             {"Controls", "mouse_aim", "Mouse aim",
              "The mouse turns the camera 1:1, like a PC game.", Kind::Bool, {}, {}, "true"},
             {"Controls", "mouse_aim_sensitivity", "Mouse sensitivity",
              "Degrees the camera turns per 100 pixels.", Kind::Float, {}, {}, "5.12", 1.0f,
              15.0f, "%.2f"},
             {"Controls", "key_icons", "Keyboard prompts",
              "Key and mouse icons in place of PlayStation buttons (PS icons come back when a "
              "controller is used).",
              Kind::Bool, {}, {}, "true"},
             {"Controls", "controller_speaker_volume", "Controller speaker volume",
              "Sounds a PS4 plays on the controller (phone, spray can), in percent.", Kind::Float,
              {}, {}, "25", 0.0f, 100.0f, "%.0f %%"},
         }},
        {"ADVANCED",
         {
             {"Advanced", "draw_thread", "Draw thread",
              "Records draws on a thread of its own. Faster in busy scenes.", Kind::Bool, {}, {},
              "false"},
             {"Advanced", "front_lookup", "Pipeline lookup ahead",
              "With the draw thread: finds each draw's pipeline ahead of it.", Kind::Bool, {}, {},
              "false"},
             {"Advanced", "draw_workers", "Draw workers",
              "With the draw thread and lookup ahead: more threads share runs of similar draws "
              "(Auto: 1 on 4-core processors, 3 to 7 on more).",
              Kind::Choice,
              {"auto", "0", "1", "2", "3", "4", "5", "6", "7"},
              {"Auto", "Off", "1", "2", "3", "4", "5", "6", "7"},
              "auto"},
             {"Advanced", "early_idle", "Overlap frames",
              "With the draw thread: starts the next frame while this one is still recorded.",
              Kind::Bool, {}, {}, "false"},
             {"Advanced", "gpu_diagnostics", "GPU diagnostics",
              "Logs where the GPU was if it hangs. Costs a little speed.", Kind::Bool, {}, {},
              "false"},
         }},
    };
}

bool ParseBoolText(std::string text) {
    text = Lower(Trim(text));
    return text == "true" || text == "on" || text == "yes" || text == "1";
}

std::string PlayTime(std::string_view game_id) {
    std::ifstream file{Common::FS::GetUserPath(Common::FS::PathType::SystemDir) / "play_time.txt"};
    std::string line;
    while (std::getline(file, line)) {
        const auto at = line.find(game_id);
        if (at == std::string::npos) {
            continue;
        }
        // "CUSAxxxxx 15:15:55" style: hours and minutes.
        int h = 0, m = 0;
        const auto rest = line.substr(at + game_id.size());
        if (std::sscanf(rest.c_str(), " %d:%d", &h, &m) == 2) {
            return fmt::format("{}h {:02}m played", h, m);
        }
    }
    return {};
}

std::string LastSaved(std::string_view game_id) {
    std::error_code ec;
    const auto dir = Common::FS::GetUserPath(Common::FS::PathType::HomeDir) / "1000" /
                     "savedata" / std::string{game_id};
    std::filesystem::file_time_type newest{};
    for (const auto& entry : std::filesystem::recursive_directory_iterator(dir, ec)) {
        if (entry.is_regular_file(ec)) {
            newest = std::max(newest, entry.last_write_time(ec));
        }
    }
    if (newest == std::filesystem::file_time_type{}) {
        return {};
    }
    const auto sys = std::chrono::clock_cast<std::chrono::system_clock>(newest);
    const auto days =
        std::chrono::floor<std::chrono::days>(std::chrono::system_clock::now()) -
        std::chrono::floor<std::chrono::days>(sys);
    const auto n = days.count();
    return n <= 0 ? "Last saved today" : n == 1 ? "Last saved yesterday"
                                                : fmt::format("Last saved {} days ago", n);
}

std::filesystem::path DlssDir() {
    wchar_t exe[MAX_PATH];
    const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (n != 0 && n < MAX_PATH) {
        return std::filesystem::path{exe}.parent_path() / "dlss";
    }
    return {};
}

bool HasFile(const std::filesystem::path& dir, const char* name) {
    std::error_code ec;
    return !dir.empty() && std::filesystem::is_regular_file(dir / name, ec);
}

/// "NVIDIA GeForce RTX 5060 Laptop GPU" -> "RTX 5060 Laptop".
std::string ShortGpuName(std::string name) {
    for (const char* drop : {"NVIDIA ", "GeForce ", "AMD ", "Radeon(TM) ", "Intel(R) ", " GPU"}) {
        if (const auto at = name.find(drop); at != std::string::npos) {
            name.erase(at, std::strlen(drop));
        }
    }
    return name.empty() ? std::string{"Unknown GPU"} : name;
}

/// Windows 11 rounds the borderless window's corners like its own.
void RoundCorners(SDL_Window* window) {
    const HWND hwnd = static_cast<HWND>(SDL_GetPointerProperty(
        SDL_GetWindowProperties(window), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
    const HMODULE dwm = LoadLibraryW(L"dwmapi.dll");
    if (!hwnd || !dwm) {
        return;
    }
    using SetAttribute = HRESULT(WINAPI*)(HWND, DWORD, LPCVOID, DWORD);
    if (const auto set = reinterpret_cast<SetAttribute>(
            GetProcAddress(dwm, "DwmSetWindowAttribute"))) {
        const int round = 2;          // DWMWCP_ROUND
        set(hwnd, 33, &round, sizeof(round)); // DWMWA_WINDOW_CORNER_PREFERENCE
    }
}

/// The top strip drags the borderless window, except the buttons at its right.
float g_drag_height = 40.0f;
float g_buttons_width = 110.0f;

SDL_HitTestResult SDLCALL HitTest(SDL_Window* window, const SDL_Point* point, void*) {
    int w = 0, h = 0;
    SDL_GetWindowSize(window, &w, &h);
    if (point->y < g_drag_height && point->x < w - g_buttons_width) {
        return SDL_HITTEST_DRAGGABLE;
    }
    return SDL_HITTEST_NORMAL;
}

} // Anonymous namespace

bool LauncherWanted() {
    if (std::getenv("INFAMOUS_TEST_SCRIPT") || std::getenv("INFAMOUS_NO_LAUNCHER")) {
        return false;
    }
    IniFile ini;
    ini.Load(Settings::FilePath());
    const auto value = ini.Get("show_launcher");
    return !value || ParseBoolText(*value);
}

bool RunLauncher(const std::filesystem::path& game_folder) {
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        LOG_ERROR(Frontend, "Launcher: SDL video failed ({}), starting the game", SDL_GetError());
        return true;
    }
    const SDL_DisplayID display = SDL_GetPrimaryDisplay();
    float s = SDL_GetDisplayContentScale(display);
    if (!(s > 0.5f && s < 4.0f)) {
        s = 1.0f;
    }
    int refresh = 0;
    std::set<std::pair<int, int>> sizes;
    int desktop_w = 1920, desktop_h = 1080;
    if (const SDL_DisplayMode* desktop = SDL_GetDesktopDisplayMode(display)) {
        refresh = static_cast<int>(std::lround(desktop->refresh_rate));
        desktop_w = desktop->w;
        desktop_h = desktop->h;
    }
    // Logical size 1280x720, about 70% of the screen (never over 90%).
    const float fill = std::min(desktop_w * 0.7f / 1280.0f, desktop_h * 0.7f / 720.0f);
    const float fit = std::min({std::max(s, fill), desktop_w * 0.9f / 1280.0f,
                                desktop_h * 0.9f / 720.0f});
    s = std::max(0.6f, fit);
    SDL_Window* window =
        SDL_CreateWindow(AppName, static_cast<int>(1280 * s), static_cast<int>(720 * s),
                         SDL_WINDOW_HIDDEN | SDL_WINDOW_BORDERLESS);
    if (!window) {
        LOG_ERROR(Frontend, "Launcher: no window ({}), starting the game", SDL_GetError());
        SDL_Quit();
        return true;
    }
    g_drag_height = 40.0f * s;
    g_buttons_width = 110.0f * s;
    SDL_SetWindowHitTest(window, HitTest, nullptr);
    RoundCorners(window);
    // SDL's first choice, then each other one in turn: a driver that fails one (an old or
    // broken Direct3D 11 driver) still gets the launcher.
    SDL_Renderer* renderer = nullptr;
    for (const char* driver : {static_cast<const char*>(nullptr), "direct3d11", "direct3d12",
                               "opengl", "vulkan", "software"}) {
        renderer = SDL_CreateRenderer(window, driver);
        if (renderer) {
            LOG_INFO(Frontend, "Launcher: drawn with {}", SDL_GetRendererName(renderer));
            break;
        }
        LOG_WARNING(Frontend, "Launcher: renderer {} failed ({})", driver ? driver : "default",
                    SDL_GetError());
    }
    if (!renderer) {
        SDL_DestroyWindow(window);
        SDL_Quit();
        return true;
    }
    SDL_SetRenderVSync(renderer, 1);
    {
        int count = 0;
        if (SDL_DisplayMode** modes = SDL_GetFullscreenDisplayModes(display, &count)) {
            for (int i = 0; i < count; ++i) {
                if (modes[i]->w >= 1280 && modes[i]->h >= 720) {
                    sizes.emplace(modes[i]->w, modes[i]->h);
                }
            }
            SDL_free(modes);
        }
        sizes.emplace(1280, 720);
        sizes.emplace(1920, 1080);
        sizes.emplace(desktop_w, desktop_h);
    }

    // Art: the game's own key art.
    int art_w = 0, art_h = 0;
    SDL_Texture* art = LoadTexture(renderer, game_folder / "sce_sys" / "pic0.png", art_w, art_h);
    if (!art) {
        art = LoadTexture(renderer, game_folder / "sce_sys" / "pic1.png", art_w, art_h);
    }

    IMGUI_CHECKVERSION();
    ImGuiContext* context = ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    Fonts fonts;
    fonts.body = LoadFont(io, {"segoeui.ttf", "arial.ttf"}, 18.0f * s);
    fonts.bold = LoadFont(io, {"seguisb.ttf", "segoeuib.ttf", "arialbd.ttf"}, 18.0f * s);
    fonts.title = LoadFont(io, {"bahnschrift.ttf", "impact.ttf", "segoeuib.ttf"}, 64.0f * s);
    if (!fonts.body) {
        fonts.body = io.Fonts->AddFontDefault();
    }
    if (!fonts.bold) {
        fonts.bold = fonts.body;
    }
    if (!fonts.title) {
        fonts.title = fonts.bold;
    }
    io.FontDefault = fonts.body;
    ImGuiStyle& style = ImGui::GetStyle();
    ImGui::StyleColorsDark(&style);
    style.WindowBorderSize = 0.0f;
    style.ChildBorderSize = 0.0f;
    style.PopupBorderSize = 1.0f;
    style.FrameRounding = 8.0f * s;
    style.GrabRounding = 8.0f * s;
    style.GrabMinSize = 14.0f * s;
    style.FramePadding = {12.0f * s, 7.0f * s};
    style.ItemSpacing = {10.0f * s, 8.0f * s};
    style.ScrollbarSize = 6.0f * s;
    style.ScrollbarRounding = 4.0f * s;
    style.PopupRounding = 10.0f * s;
    style.Colors[ImGuiCol_PopupBg] = Vec(18, 18, 24, 248);
    style.Colors[ImGuiCol_Border] = Vec(255, 255, 255, 30);
    style.Colors[ImGuiCol_Header] = ImGui::ColorConvertU32ToFloat4(Accent);
    style.Colors[ImGuiCol_HeaderHovered] = ImGui::ColorConvertU32ToFloat4(AccentHot);
    style.Colors[ImGuiCol_HeaderActive] = ImGui::ColorConvertU32ToFloat4(AccentHot);
    style.Colors[ImGuiCol_FrameBg] = Vec(0, 0, 0, 120);
    style.Colors[ImGuiCol_FrameBgHovered] = Vec(255, 255, 255, 30);
    style.Colors[ImGuiCol_Button] = Vec(255, 255, 255, 18);
    style.Colors[ImGuiCol_ButtonHovered] = Vec(255, 255, 255, 46);
    style.Colors[ImGuiCol_ScrollbarBg] = Vec(0, 0, 0, 0);
    style.Colors[ImGuiCol_ScrollbarGrab] = Vec(255, 255, 255, 40);
    style.Colors[ImGuiCol_ScrollbarGrabHovered] = Vec(255, 255, 255, 70);

    ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
    ImGui_ImplSDLRenderer3_Init(renderer);

    IniFile ini;
    const auto ini_path = Settings::FilePath();
    ini.Load(ini_path);
    auto pages = MakePages(refresh);
    const std::filesystem::path dlss_dir = DlssDir();
    const bool dlss_files = HasFile(dlss_dir, "sl.interposer.dll");
    const GpuSummary gpu = MainGpu();
    // 4 GB cards (GTX 1650, RX 6500 XT ...): the game's own effects and the coarse reflections
    // unless chosen otherwise. Enhanced effects and the full-size reflection march each cost
    // more than such a card has spare at 1080p.
    if (gpu.memory_mb > 0 && gpu.memory_mb < 5000) {
        for (auto& p : pages) {
            for (auto& o : p.options) {
                if (std::string_view{o.key} == "effects_quality") {
                    o.fallback = "original";
                } else if (std::string_view{o.key} == "ssr_quality") {
                    o.fallback = "low";
                }
            }
        }
    }
    const bool rtx = gpu.name.find("RTX") != std::string::npos;
    const bool dlss_usable = dlss_files && rtx;
    const int fg_max = dlss_usable && HasFile(dlss_dir, "sl.dlss_g.dll") &&
                               HasFile(dlss_dir, "nvngx_dlssg.dll")
                           ? gpu.frame_gen_max
                           : 0;
    const bool reflex_usable =
        dlss_usable && HasFile(dlss_dir, "sl.reflex.dll") && HasFile(dlss_dir, "sl.pcl.dll");
    const std::string gpu_short = ShortGpuName(gpu.name);
    const std::string game_id = GameIdForFolder(game_folder).value_or(GameId);
    const std::string play_time = PlayTime(game_id);
    const std::string last_saved = LastSaved(game_id);
    std::string resolution = fmt::format("{}x{}", ini.Get("window_width").value_or("1920"),
                                         ini.Get("window_height").value_or("1080"));
    bool show_launcher = true;
    if (const auto v = ini.Get("show_launcher")) {
        show_launcher = ParseBoolText(*v);
    }
    const auto get = [&](const Option& o) {
        std::string value = ini.Get(o.key).value_or(o.fallback);
        // Levels written by builds before 11-22 (full, reduced, lowest) shown as they apply.
        const std::string_view key{o.key};
        if (key == "shadow_detail" || key == "texture_detail" || key == "lod_detail") {
            const std::string level = key == "shadow_detail"    ? ShadowDetailLevel(value)
                                      : key == "texture_detail" ? TextureDetailLevel(value)
                                                                : LodDetailLevel(value);
            value = level.empty() ? std::string{o.fallback} : level;
        }
        return value;
    };
    const auto find_option = [&](std::string_view key) -> const Option* {
        for (const auto& p : pages) {
            for (const auto& o : p.options) {
                if (std::string_view{o.key} == key) {
                    return &o;
                }
            }
        }
        return nullptr;
    };
    const auto dlss_mode = [&]() -> std::string {
        const Option* o = find_option("dlss");
        std::string v = Lower(o ? get(*o) : std::string{"quality"});
        if (v == "true" || v == "1" || v == "on") {
            v = "dlaa";
        } else if (v == "ultra_performance") {
            v = "performance";
        } else if (v == "0" || v == "off") {
            v = "false";
        }
        return v;
    };
    // FSR 3 (app_settings.cpp fsr3) takes DLSS's place when on: any GPU, AMD's DLL by the exe.
    const bool fsr3_files = HasFile(dlss_dir.parent_path(), "amd_fidelityfx_loader_vk.dll");
    const auto fsr3_mode = [&]() -> std::string {
        const Option* o = find_option("fsr3");
        std::string v = Lower(o ? get(*o) : std::string{"off"});
        if (v == "true" || v == "1" || v == "on") {
            v = "native";
        } else if (v == "false" || v == "0") {
            v = "off";
        }
        return v;
    };
    const auto fsr3_running = [&] { return fsr3_files && fsr3_mode() != "off"; };
    const auto dlss_running = [&] {
        return dlss_usable && dlss_mode() != "false" && !fsr3_running();
    };
    const auto upscaler_running = [&] { return dlss_running() || fsr3_running(); };
    // A quality preset writes the settings it stands for, so the rows below show them; changing
    // one of those by hand makes the preset custom. FSR isn't turned on under DLSS, which
    // upscales by itself.
    const auto write_preset = [&](const QualityPreset& preset) {
        for (const auto& [key, value] :
             {std::pair{"render_resolution", preset.render_resolution},
              std::pair{"shadow_detail", preset.shadow_detail},
              std::pair{"reflection_detail", preset.reflection_detail},
              std::pair{"texture_detail", preset.texture_detail},
              std::pair{"lod_detail", preset.lod_detail},
              std::pair{"ssr_quality", preset.ssr_quality},
              std::pair{"color_grading", preset.color_grading},
              std::pair{"image_sharpening", preset.image_sharpening},
              std::pair{"effects_quality", preset.effects_quality}}) {
            if (const Option* o = find_option(key)) {
                ini.Set(o->section, o->key, value, o->help);
            }
        }
        if (preset.fsr && !upscaler_running()) {
            for (const char* key : {"fsr", "sharpening"}) {
                if (const Option* o = find_option(key)) {
                    ini.Set(o->section, o->key, "true", o->help);
                }
            }
        }
    };
    const auto set = [&](const Option& o, const std::string& value) {
        ini.Set(o.section, o.key, value, o.help);
        const std::string_view key{o.key};
        if (key == "quality") {
            if (const auto preset = PresetFor(value)) {
                write_preset(*preset);
            }
        } else if (key == "render_resolution" || key == "shadow_detail" ||
                   key == "reflection_detail" || key == "texture_detail" ||
                   key == "lod_detail" || key == "ssr_quality" || key == "color_grading" ||
                   key == "image_sharpening" || key == "effects_quality") {
            if (const Option* q = find_option("quality")) {
                ini.Set(q->section, q->key, "custom", q->help);
            }
        } else if (key == "dlss_fg" && value != "off") {
            // Frame generation needs Reflex: shown as on.
            if (const Option* r = find_option("reflex"); r && Lower(get(*r)) == "off") {
                ini.Set(r->section, r->key, "on", r->help);
            }
        }
    };
    if (const auto preset = PresetFor(ini.Get("quality").value_or("auto"))) {
        write_preset(*preset);
    }
    // Rows that don't apply on this PC are left out of the page.
    const auto row_shown = [&](const Option& o) {
        const std::string_view key{o.key};
        if (key == "render_resolution" || key == "fsr" || key == "sharpening") {
            return !upscaler_running();
        }
        // FSR 3 on hides DLSS's rows, which it stands in for.
        if (key == "dlss") {
            return !fsr3_running();
        }
        if (key == "fsr3") {
            return fsr3_files;
        }
        if (key == "fsr3_fg") {
            return fsr3_running();
        }
        if (key == "dlss_fg") {
            return fg_max > 0 && dlss_running();
        }
        if (key == "reflex") {
            return reflex_usable && dlss_running();
        }
        return true;
    };

    int page = 0; // 0 = Play, then the settings pages.
    if (const char* v = std::getenv("INFAMOUS_LAUNCHER_PAGE")) {
        page = std::clamp(std::atoi(v), 0, 5);
    }
    int shown_page = page;
    float page_t = 1.0f; // Since the page changed, 0..1.
    bool play = false;
    bool quit = false;
    float play_hover = 0.0f;
    float launch_t = -1.0f; // Play pressed: a short flash before the window goes.
    bool shown = false;
    Embers embers;
    const auto start = std::chrono::steady_clock::now();

    while (!quit && (!play || launch_t < 0.28f)) {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            ImGui_ImplSDL3_ProcessEvent(&event);
            if (event.type == SDL_EVENT_QUIT ||
                event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) {
                quit = true;
            }
        }
        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();
        const float time =
            std::chrono::duration<float>(std::chrono::steady_clock::now() - start).count();
        const float dt = std::min(io.DeltaTime, 0.05f);
        const float intro = Ease(time / 0.55f);
        if (play) {
            launch_t += dt;
        }
        if (page != shown_page) {
            shown_page = page;
            page_t = 0.0f;
        }
        page_t = std::min(1.0f, page_t + dt / 0.28f);

        const ImGuiViewport* vp = ImGui::GetMainViewport();
        const ImVec2 o = vp->Pos;
        const ImVec2 size = vp->Size;
        const ImVec2 mouse = io.MousePos;
        // Outside the window ImGui has no mouse position (-FLT_MAX): the art rests centred.
        const bool mouse_in = ImGui::IsMousePosValid(&mouse);
        const ImVec2 parallax{
            mouse_in ? std::clamp((mouse.x - o.x - size.x * 0.5f) / size.x, -0.5f, 0.5f) : 0.0f,
            mouse_in ? std::clamp((mouse.y - o.y - size.y * 0.5f) / size.y, -0.5f, 0.5f) : 0.0f};
        static ImVec2 eased_parallax{0, 0};
        eased_parallax.x += (parallax.x - eased_parallax.x) * std::min(1.0f, dt * 3.0f);
        eased_parallax.y += (parallax.y - eased_parallax.y) * std::min(1.0f, dt * 3.0f);

        // ---- Background: the art breathing and following the mouse a little, embers, shade.
        g_alpha = 1.0f;
        ImDrawList* bg = ImGui::GetBackgroundDrawList();
        bg->AddRectFilled(o, {o.x + size.x, o.y + size.y}, Rgba(6, 6, 9));
        if (art) {
            const float zoom = 1.10f + 0.03f * std::sin(time * 0.12f) + 0.04f * (1.0f - intro);
            const float scale = std::max(size.x / art_w, size.y / art_h) * zoom;
            const float w = art_w * scale, h = art_h * scale;
            const ImVec2 p{o.x + (size.x - w) * (0.62f - eased_parallax.x * 0.08f),
                           o.y + (size.y - h) * (0.5f - eased_parallax.y * 0.12f)};
            bg->AddImage(reinterpret_cast<ImTextureID>(art), p, {p.x + w, p.y + h}, {0, 0},
                         {1, 1}, IM_COL32(255, 255, 255, static_cast<int>(235 * intro)));
        }
        // Cool shade over the art, darkest on the left behind the panel; red heat at the bottom.
        const float panel_w = 780.0f * s;
        bg->AddRectFilledMultiColor(o, {o.x + panel_w, o.y + size.y}, Rgba(5, 5, 8, 240),
                                    Rgba(5, 5, 8, 190), Rgba(5, 5, 8, 190), Rgba(5, 5, 8, 240));
        bg->AddRectFilledMultiColor({o.x + panel_w, o.y},
                                    {o.x + panel_w + 360.0f * s, o.y + size.y}, Rgba(5, 5, 8, 190),
                                    Rgba(5, 5, 8, 0), Rgba(5, 5, 8, 0), Rgba(5, 5, 8, 190));
        bg->AddRectFilledMultiColor({o.x, o.y + size.y - 240.0f * s},
                                    {o.x + size.x, o.y + size.y}, Rgba(120, 8, 16, 0),
                                    Rgba(120, 8, 16, 0), Rgba(170, 18, 22, 95),
                                    Rgba(170, 18, 22, 95));
        bg->AddRectFilledMultiColor(o, {o.x + size.x, o.y + 110.0f * s}, Rgba(0, 0, 0, 170),
                                    Rgba(0, 0, 0, 170), Rgba(0, 0, 0, 0), Rgba(0, 0, 0, 0));
        embers.Update(dt, size, s);
        g_alpha = intro;
        embers.Draw(bg, o);
        g_alpha = 1.0f;

        ImGui::SetNextWindowPos(o);
        ImGui::SetNextWindowSize(size);
        ImGui::PushStyleColor(ImGuiCol_WindowBg, Vec(0, 0, 0, 0));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {56.0f * s, 34.0f * s});
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, intro);
        ImGui::Begin("launcher", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                         ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus |
                         ImGuiWindowFlags_NoScrollWithMouse);
        ImDrawList* draw = ImGui::GetWindowDrawList();
        g_alpha = intro;

        // ---- Window buttons (the window has no frame of its own).
        {
            const float bw = 46.0f * s, bh = 32.0f * s;
            const std::array<const char*, 2> ids{"min", "close"};
            for (int i = 0; i < 2; ++i) {
                const ImVec2 p{o.x + size.x - bw * (2 - i), o.y};
                ImGui::SetCursorScreenPos(p);
                const bool pressed = ImGui::InvisibleButton(ids[i], {bw, bh});
                const bool hovered = ImGui::IsItemHovered();
                if (hovered) {
                    draw->AddRectFilled(p, {p.x + bw, p.y + bh},
                                        A(i == 1 ? Rgba(232, 17, 35) : Rgba(255, 255, 255, 30)));
                }
                const ImVec2 c{p.x + bw * 0.5f, p.y + bh * 0.5f};
                const float k = 5.0f * s;
                const ImU32 col = A(hovered ? TextBright : Rgba(200, 200, 205));
                if (i == 0) {
                    draw->AddLine({c.x - k, c.y}, {c.x + k, c.y}, col, 1.2f * s);
                } else {
                    draw->AddLine({c.x - k, c.y - k}, {c.x + k, c.y + k}, col, 1.2f * s);
                    draw->AddLine({c.x - k, c.y + k}, {c.x + k, c.y - k}, col, 1.2f * s);
                }
                if (pressed) {
                    if (i == 0) {
                        SDL_MinimizeWindow(window);
                    } else {
                        quit = true;
                    }
                }
            }
            ImGui::SetCursorPos({56.0f * s, 34.0f * s});
        }

        // ---- Title: a glitch of red and cyan behind the white, the underline burning in.
        const float slide = (1.0f - intro) * -24.0f * s;
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + slide);
        ImGui::PushFont(fonts.bold, 15.0f * s);
        {
            const ImVec2 p = ImGui::GetCursorScreenPos();
            const char* small = "i n F A M O U S";
            ImGui::Dummy(ImGui::CalcTextSize(small));
            draw->AddText(p, A(Accent), small);
            const float tx = p.x + ImGui::CalcTextSize(small).x + 14.0f * s;
            ImGui::PopFont();
            ImGui::PushFont(fonts.bold, 12.0f * s);
            Chip(draw, {tx, p.y - 2.0f * s}, "PC EDITION", Ember, s);
        }
        ImGui::PopFont();
        ImGui::PushFont(fonts.title, 66.0f * s);
        {
            const char* title = "SECOND SON";
            const ImVec2 p = ImGui::GetCursorScreenPos();
            const ImVec2 ts = ImGui::CalcTextSize(title);
            ImGui::Dummy(ts);
            const float jitter = std::sin(time * 1.7f) > 0.97f ? 3.0f * s : 1.2f * s;
            draw->AddText({p.x - jitter, p.y}, A(Rgba(255, 30, 50, 120)), title);
            draw->AddText({p.x + jitter, p.y}, A(Rgba(40, 220, 255, 70)), title);
            draw->AddText(p, A(TextBright), title);
            const float line_w = ts.x * Ease((time - 0.2f) / 0.9f);
            GradientRect(draw, {p.x, p.y + ts.y + 2.0f * s}, {p.x + line_w, p.y + ts.y + 6.0f * s},
                         A(Accent), A(Ember, 0.0f), 2.0f * s, {p.x, 0}, {p.x + ts.x, 0});
        }
        ImGui::PopFont();
        ImGui::Dummy({0, 16.0f * s});

        // ---- Tabs: pills with a red bar sliding under the chosen one.
        ImGui::PushFont(fonts.bold, 15.0f * s);
        {
            const std::array<const char*, 6> tabs{"PLAY",         pages[0].name, pages[1].name,
                                                  pages[2].name, pages[3].name, pages[4].name};
            std::array<ImRect, 6> rects{};
            for (int i = 0; i < static_cast<int>(tabs.size()); ++i) {
                if (i != 0) {
                    ImGui::SameLine(0.0f, 8.0f * s);
                }
                const ImVec2 text = ImGui::CalcTextSize(tabs[i]);
                const ImVec2 box{text.x + 26.0f * s, text.y + 16.0f * s};
                const ImVec2 pos = ImGui::GetCursorScreenPos();
                ImGui::PushID(i);
                if (ImGui::InvisibleButton("tab", box)) {
                    page = i;
                }
                const bool hovered = ImGui::IsItemHovered();
                ImGui::PopID();
                rects[i] = ImRect{pos, {pos.x + box.x, pos.y + box.y}};
                const bool on = page == i;
                const float hover = Animate(ImGui::GetID(tabs[i]), hovered || on ? 1.0f : 0.0f);
                if (hover > 0.01f) {
                    draw->AddRectFilled(rects[i].Min, rects[i].Max,
                                        A(Rgba(255, 255, 255, on ? 20 : 14), hover), 8.0f * s);
                }
                draw->AddText({pos.x + 13.0f * s, pos.y + 8.0f * s},
                              A(Mix(TextDim, TextBright, hover)), tabs[i]);
            }
            const ImRect& target = rects[page];
            const ImGuiID key = ImGui::GetID("tab_bar");
            const float bx = Animate(key, target.Min.x, 16.0f);
            const float bw = Animate(key + 1, target.GetWidth(), 16.0f);
            const float by = target.Max.y + 3.0f * s;
            Glow(draw, {bx + 10.0f * s, by}, {bx + bw - 10.0f * s, by + 3.0f * s}, Accent, 0.6f,
                 2.0f * s, s);
            GradientRect(draw, {bx + 10.0f * s, by}, {bx + bw - 10.0f * s, by + 3.0f * s},
                         A(Accent), A(Ember), 2.0f * s, {bx, by}, {bx + bw, by});
        }
        ImGui::PopFont();
        ImGui::Dummy({0, 14.0f * s});

        // ---- The page, sliding in.
        const float page_ease = Ease(page_t);
        const float footer_h = 58.0f * s;
        const float content_h = ImGui::GetContentRegionAvail().y - footer_h;
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (1.0f - page_ease) * 26.0f * s + slide);
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, intro * page_ease);
        g_alpha = intro * page_ease;
        ImGui::BeginChild("content", {panel_w - 56.0f * s, content_h}, ImGuiChildFlags_None,
                          ImGuiWindowFlags_NoBackground);
        draw = ImGui::GetWindowDrawList();
        if (page == 0) {
            const auto value_name = [&](int p, const char* key) -> std::string {
                for (const auto& option : pages[p].options) {
                    if (std::string_view{option.key} != key) {
                        continue;
                    }
                    const auto v = std::string_view{key} == "dlss"   ? dlss_mode()
                                   : std::string_view{key} == "fsr3" ? fsr3_mode()
                                                                     : Lower(get(option));
                    for (size_t i = 0; i < option.values.size(); ++i) {
                        if (Lower(option.values[i]) == v) {
                            return option.names[i];
                        }
                    }
                    return ParseBoolText(v) ? "On" : "Off";
                }
                return {};
            };
            ImGui::Dummy({0, 4.0f * s});
            // Cards: what this PC runs, at a glance.
            std::string fg_value =
                fg_max == 0 ? std::string{"Not on this GPU"} : value_name(2, "dlss_fg");
            std::string fg_sub =
                fg_max ? fmt::format("Up to {}x", fg_max) : std::string{"RTX 40 / 50"};
            std::string upscaling;
            std::string upscaling_sub = dlss_usable ? "NVIDIA DLSS" : "Render resolution";
            if (fsr3_running()) {
                // AMD's loader runs FSR 4 on RDNA 4 (Radeon RX 9000), FSR 3.1 on others.
                const bool fsr4 = gpu.name.find("RX 9") != std::string::npos;
                upscaling = (fsr4 ? "FSR 4 " : "FSR 3.1 ") + value_name(2, "fsr3");
                upscaling_sub = "AMD FSR";
                fg_value = value_name(2, "fsr3_fg") == "On" ? "2x" : "Off";
                fg_sub = "AMD FSR";
            } else if (dlss_usable) {
                upscaling = dlss_mode() == "false" ? "Off" : "DLSS " + value_name(2, "dlss");
            } else {
                const Option* rr = find_option("render_resolution");
                const std::string pct = rr ? get(*rr) : std::string{"100"};
                upscaling = pct == "100" ? std::string{"Native 1080p"} : pct + "% + FSR";
            }
            const std::string vram =
                gpu.memory_mb ? fmt::format("{:.0f} GB VRAM", gpu.memory_mb / 1024.0) : "";
            struct Card {
                const char* label;
                std::string value;
                std::string sub;
            };
            const std::array<Card, 4> cards{{
                {"GRAPHICS CARD", gpu_short, vram},
                {"UPSCALING", upscaling, upscaling_sub},
                {"FRAME GEN", fg_value, fg_sub},
                {"DISPLAY", value_name(0, "display_mode"),
                 "Cap " + value_name(0, "fps_limit")},
            }};
            const float card_w = (panel_w - 56.0f * s - 3 * 12.0f * s) / 4.0f;
            const ImVec2 box{card_w, 92.0f * s};
            for (size_t i = 0; i < cards.size(); ++i) {
                if (i != 0) {
                    ImGui::SameLine(0.0f, 12.0f * s);
                }
                const ImVec2 pos = ImGui::GetCursorScreenPos();
                ImGui::PushID(static_cast<int>(i));
                ImGui::InvisibleButton("card", box);
                const float hover = Animate(ImGui::GetItemID(), ImGui::IsItemHovered() ? 1.0f : 0.0f);
                ImGui::PopID();
                // Each card rises in a beat after the one before it.
                const float rise = (1.0f - Ease((time - 0.15f - i * 0.07f) / 0.5f)) * 14.0f * s -
                                   hover * 3.0f * s;
                const ImVec2 a{pos.x, pos.y + rise};
                const ImVec2 b{a.x + box.x, a.y + box.y};
                if (hover > 0.01f) {
                    Glow(draw, a, b, Accent, 0.35f * hover, 12.0f * s, s);
                }
                Glass(draw, a, b, 12.0f * s, s);
                GradientRect(draw, {a.x + 14.0f * s, a.y + 14.0f * s},
                             {a.x + 14.0f * s + 22.0f * s, a.y + 17.0f * s}, A(Accent), A(Ember),
                             1.5f * s, {a.x, 0}, {a.x + 36.0f * s, 0});
                ImGui::PushFont(fonts.bold, 11.5f * s);
                draw->AddText({a.x + 14.0f * s, a.y + 24.0f * s}, A(TextDim), cards[i].label);
                ImGui::PopFont();
                ImGui::PushFont(fonts.bold, 18.0f * s);
                draw->PushClipRect(a, {b.x - 8.0f * s, b.y}, true);
                draw->AddText({a.x + 14.0f * s, a.y + 42.0f * s}, A(TextBright),
                              cards[i].value.c_str());
                draw->PopClipRect();
                ImGui::PopFont();
                ImGui::PushFont(fonts.body, 13.0f * s);
                draw->AddText({a.x + 14.0f * s, a.y + 66.0f * s}, A(TextDim),
                              cards[i].sub.c_str());
                ImGui::PopFont();
            }
            ImGui::Dummy({0, 16.0f * s});
            if (!play_time.empty() || !last_saved.empty()) {
                ImGui::PushFont(fonts.body, 15.0f * s);
                ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(TextDim));
                if (!play_time.empty() && !last_saved.empty()) {
                    ImGui::Text("%s   \xC2\xB7   %s", play_time.c_str(), last_saved.c_str());
                } else {
                    ImGui::TextUnformatted(play_time.empty() ? last_saved.c_str()
                                                             : play_time.c_str());
                }
                ImGui::PopStyleColor();
                ImGui::PopFont();
            }
            ImGui::Dummy({0, 22.0f * s});

            // PLAY: a red bar that glows, breathes, and has light sweeping over it.
            const ImVec2 pos = ImGui::GetCursorScreenPos();
            const ImVec2 play_box{340.0f * s, 70.0f * s};
            if (ImGui::InvisibleButton("play", play_box) && !play) {
                play = true;
                launch_t = 0.0f;
            }
            const bool hovered = ImGui::IsItemHovered();
            const bool held = ImGui::IsItemActive();
            play_hover += ((hovered ? 1.0f : 0.0f) - play_hover) * std::min(1.0f, dt * 10.0f);
            const float pulse = 0.5f + 0.5f * std::sin(time * 2.6f);
            const float lift = play_hover * 2.0f * s - (held ? 1.5f * s : 0.0f);
            const ImVec2 a{pos.x, pos.y - lift};
            const ImVec2 b{a.x + play_box.x, a.y + play_box.y};
            const float r = 12.0f * s;
            Glow(draw, a, b, Accent, 0.55f + 0.25f * pulse + 0.5f * play_hover, r, s * 1.6f);
            GradientRect(draw, a, b, A(Mix(Rgba(250, 66, 60), Rgba(255, 96, 70), play_hover)),
                         A(Mix(Rgba(176, 16, 30), Rgba(206, 26, 36), play_hover)), r, a,
                         {b.x, b.y});
            draw->AddRect(a, b, A(Rgba(255, 255, 255, 60 + static_cast<int>(60 * play_hover))), r,
                          0, 1.2f * s);
            // The sweep: a slanted band of light crossing every few seconds.
            {
                const float cycle = std::fmod(time, 3.2f) / 1.1f;
                if (cycle < 1.0f) {
                    const float x = a.x - 80.0f * s + (play_box.x + 160.0f * s) * Ease(cycle);
                    draw->PushClipRect(a, b, true);
                    const float k = 34.0f * s;
                    draw->AddQuadFilled({x, a.y}, {x + k, a.y}, {x + k - 30.0f * s, b.y},
                                        {x - 30.0f * s, b.y}, A(Rgba(255, 255, 255, 46)));
                    draw->PopClipRect();
                }
            }
            ImGui::PushFont(fonts.title, 36.0f * s);
            const char* label = "PLAY";
            const ImVec2 text = ImGui::CalcTextSize(label);
            const float arrow = 22.0f * s;
            const float total = text.x + 16.0f * s + arrow;
            const ImVec2 tp{a.x + (play_box.x - total) * 0.5f, a.y + (play_box.y - text.y) * 0.5f};
            draw->AddText({tp.x + 1.0f * s, tp.y + 2.0f * s}, A(Rgba(80, 0, 8, 120)), label);
            draw->AddText(tp, A(Rgba(255, 255, 255)), label);
            ImGui::PopFont();
            {
                const float nudge = play_hover * 5.0f * s;
                const ImVec2 c{tp.x + text.x + 16.0f * s + nudge, a.y + play_box.y * 0.5f};
                draw->AddTriangleFilled({c.x, c.y - arrow * 0.45f}, {c.x, c.y + arrow * 0.45f},
                                        {c.x + arrow * 0.7f, c.y}, A(Rgba(255, 255, 255)));
            }
            ImGui::Dummy({0, 12.0f * s});
            ImGui::PushFont(fonts.bold, 12.0f * s);
            {
                ImVec2 p = ImGui::GetCursorScreenPos();
                p.x += Chip(draw, p, "ENTER", Rgba(255, 255, 255), s) + 8.0f * s;
                ImGui::PushFont(fonts.body, 14.0f * s);
                draw->AddText({p.x, p.y + 3.0f * s}, A(TextDim), "play");
                p.x += ImGui::CalcTextSize("play").x + 22.0f * s;
                ImGui::PopFont();
                p.x += Chip(draw, p, "ESC", Rgba(255, 255, 255), s) + 8.0f * s;
                ImGui::PushFont(fonts.body, 14.0f * s);
                draw->AddText({p.x, p.y + 3.0f * s}, A(TextDim), "quit");
                ImGui::PopFont();
                ImGui::Dummy({10.0f, 26.0f * s});
            }
            ImGui::PopFont();
        } else {
            auto& options = pages[page - 1].options;
            const float row_w = panel_w - 64.0f * s;
            const float split = 300.0f * s;
            const float control_w = row_w - split - 22.0f * s;
            for (auto& option : options) {
                if (!row_shown(option)) {
                    continue;
                }
                ImGui::PushID(option.key);
                const ImVec2 row_min = ImGui::GetCursorScreenPos();
                // The card is drawn under the row once its height is known (channel 0).
                draw->ChannelsSplit(2);
                draw->ChannelsSetCurrent(1);
                const float row_y = ImGui::GetCursorPosY();
                ImGui::SetCursorPos({ImGui::GetCursorPosX() + 18.0f * s, row_y + 14.0f * s});
                const std::string_view key{option.key};
                const char* help = option.help;
                if (key == "dlss" && !dlss_files) {
                    help = "NVIDIA's DLLs aren't in the dlss folder next to the game.";
                } else if (key == "dlss" && !rtx) {
                    help = "Needs an NVIDIA RTX graphics card. Render resolution and FSR do the "
                           "same job here.";
                }
                ImGui::BeginGroup();
                RowLabel(fonts, s, option.label, help, split - 40.0f * s);
                ImGui::EndGroup();
                const float after_label = ImGui::GetCursorPosY();
                ImGui::SetCursorPos({split, row_y + 16.0f * s});
                ImGui::BeginGroup();
                ImGui::PushFont(fonts.bold, 14.0f * s);
                const std::string current = key == "dlss"   ? dlss_mode()
                                            : key == "fsr3" ? fsr3_mode()
                                                            : get(option);
                switch (option.kind) {
                case Kind::Choice: {
                    int index = -1;
                    for (size_t i = 0; i < option.values.size(); ++i) {
                        if (Lower(option.values[i]) == Lower(current)) {
                            index = static_cast<int>(i);
                        }
                    }
                    int enabled = static_cast<int>(option.values.size());
                    if (key == "dlss" && !dlss_usable) {
                        enabled = 0;
                    } else if (key == "dlss_fg") {
                        enabled = fg_max; // Off + 2x .. its max.
                    }
                    const int c = Segmented("c", option.names, index, s, control_w, enabled);
                    if (c >= 0) {
                        set(option, option.values[c]);
                    }
                    break;
                }
                case Kind::Bool: {
                    bool value = ParseBoolText(current);
                    if (Toggle("t", value, s)) {
                        set(option, value ? "true" : "false");
                    }
                    break;
                }
                case Kind::Float: {
                    float value = std::strtof(current.c_str(), nullptr);
                    if (Slider("##f", value, option.min, option.max, option.format, s)) {
                        set(option, std::string_view{option.format} == "%.2f"
                                        ? fmt::format("{:.2f}", value)
                                        : fmt::format("{:.0f}", value));
                    }
                    break;
                }
                }
                // The window size, under the display mode when windowed.
                if (key == "display_mode" && Lower(current) == "windowed") {
                    ImGui::Dummy({0, 2.0f * s});
                    ImGui::SetNextItemWidth(200.0f * s);
                    if (ImGui::BeginCombo("##size", resolution.c_str())) {
                        for (auto it = sizes.rbegin(); it != sizes.rend(); ++it) {
                            const auto name = fmt::format("{}x{}", it->first, it->second);
                            if (ImGui::Selectable(name.c_str(), name == resolution)) {
                                resolution = name;
                                ini.Set("Display", "window_width", std::to_string(it->first),
                                        "Size of the window when windowed.");
                                ini.Set("Display", "window_height", std::to_string(it->second),
                                        "");
                            }
                        }
                        ImGui::EndCombo();
                    }
                }
                ImGui::PopFont();
                ImGui::EndGroup();
                const float after_control = ImGui::GetCursorPosY();
                const float row_end = std::max(after_label, after_control) + 10.0f * s;
                // The card: lights up under the pointer, a red edge growing in.
                draw->ChannelsSetCurrent(0);
                const ImVec2 a = row_min;
                const ImVec2 b{row_min.x + row_w, row_min.y + (row_end - row_y)};
                const bool hovered = ImGui::IsMouseHoveringRect(a, b);
                const float hover = Animate(ImGui::GetID("hover"), hovered ? 1.0f : 0.0f);
                Glass(draw, a, b, 12.0f * s, s, 0.55f + 0.45f * hover);
                if (hover > 0.01f) {
                    const float bar = (b.y - a.y - 24.0f * s) * Ease(hover);
                    const float mid = (a.y + b.y) * 0.5f;
                    GradientRect(draw, {a.x + 1.0f * s, mid - bar * 0.5f},
                                 {a.x + 4.0f * s, mid + bar * 0.5f}, A(AccentHot), A(Ember), 2.0f * s,
                                 {0, mid - bar * 0.5f}, {0, mid + bar * 0.5f});
                }
                draw->ChannelsMerge();
                ImGui::SetCursorPosY(row_end + 10.0f * s);
                ImGui::Dummy({0.0f, 0.0f});
                ImGui::PopID();
            }
            if (page == 3 && std::ranges::none_of(options, row_shown)) {
                ImGui::PushFont(fonts.body, 13.5f * s);
                ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(TextDim));
                ImGui::TextWrapped("AMD FSR needs amd_fidelityfx_loader_vk.dll and its two effect "
                                   "DLLs next to the exe; NVIDIA DLSS needs an RTX card and the "
                                   "dlss folder. Keep the whole build folder together.");
                ImGui::PopStyleColor();
                ImGui::PopFont();
            }
            if (page == 5) {
                ImGui::PushFont(fonts.body, 13.5f * s);
                ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(TextDim));
                ImGui::TextWrapped("Every option is also in %s.",
                                   Common::FS::PathToUTF8String(ini_path).c_str());
                ImGui::PopStyleColor();
                ImGui::PopFont();
            }
            ImGui::Dummy({0, 8.0f * s});
        }
        ImGui::EndChild();
        ImGui::PopStyleVar();
        draw = ImGui::GetWindowDrawList();
        g_alpha = intro;

        // ---- Footer: a glass strip along the bottom.
        {
            const ImVec2 a{o.x + 40.0f * s, o.y + size.y - footer_h + 4.0f * s};
            const ImVec2 b{o.x + panel_w - 16.0f * s, o.y + size.y - 12.0f * s};
            Glass(draw, a, b, 12.0f * s, s, 0.8f);
            ImGui::SetCursorScreenPos({a.x + 14.0f * s, a.y + (b.y - a.y - 26.0f * s) * 0.5f});
            ImGui::PushFont(fonts.body, 14.0f * s);
            if (Toggle("show", show_launcher, s)) {
                ini.Set("Launcher", "show_launcher", show_launcher ? "true" : "false",
                        "This window before the game. Off: the game starts at once (delete the "
                        "line to see it again).");
            }
            ImGui::SameLine(0.0f, 10.0f * s);
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted("Show at start");
            ImGui::SameLine(0.0f, 26.0f * s);
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(TextDim));
            ImGui::PushStyleColor(ImGuiCol_Button, Vec(255, 255, 255, 0));
            if (ImGui::SmallButton("Game data folder")) {
                ShellExecuteW(nullptr, L"open",
                              Common::FS::GetUserPath(Common::FS::PathType::UserDir).c_str(),
                              nullptr, nullptr, SW_SHOWNORMAL);
            }
            ImGui::SameLine(0.0f, 10.0f * s);
            if (ImGui::SmallButton("Quit")) {
                quit = true;
            }
            ImGui::PopStyleColor(2);
            ImGui::PopFont();
        }

        if (!ImGui::IsAnyItemActive() && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup)) {
            if (ImGui::IsKeyPressed(ImGuiKey_Enter) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter)) {
                if (!play) {
                    play = true;
                    launch_t = 0.0f;
                }
            } else if (ImGui::IsKeyPressed(ImGuiKey_Escape)) {
                // A settings page goes back to Play first.
                if (page != 0) {
                    page = 0;
                } else {
                    quit = true;
                }
            } else if (ImGui::IsKeyPressed(ImGuiKey_Tab)) {
                page = (page + (io.KeyShift ? 5 : 1)) % 6;
            }
        }

        ImGui::End();
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor();

        // Play: the window flashes red-white and goes.
        if (play && launch_t >= 0.0f) {
            const float f = std::sin(std::min(1.0f, launch_t / 0.28f) * Pi * 0.5f);
            ImGui::GetForegroundDrawList()->AddRectFilled(
                o, {o.x + size.x, o.y + size.y}, IM_COL32(8, 4, 6, static_cast<int>(255 * f)));
        }

        ImGui::Render();
        SDL_SetRenderDrawColor(renderer, 6, 6, 9, 255);
        SDL_RenderClear(renderer);
        ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);
        SDL_RenderPresent(renderer);
        if (!shown) {
            // Shown once the first frame is drawn: no white flash.
            SDL_ShowWindow(window);
            SDL_RaiseWindow(window);
            shown = true;
        }
    }

    if (!ini.Save(ini_path)) {
        LOG_ERROR(Frontend, "Launcher: couldn't write {}",
                  Common::FS::PathToUTF8String(ini_path));
    }
    ImGui_ImplSDLRenderer3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext(context);
    if (art) {
        SDL_DestroyTexture(art);
    }
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return play && !quit;
}

} // namespace App
