// SPDX-License-Identifier: GPL-2.0-or-later

#include "imgui/pc_settings_layer.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cfloat>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <initializer_list>
#include <functional>
#include <map>
#include <mutex>
#include <memory>
#include <string>
#include <string_view>
#include <vector>
#include <filesystem>
#include <SDL3/SDL_filesystem.h>
#include <SDL3/SDL_init.h>
#include <SDL3/SDL_video.h>
#include <fmt/format.h>
#include <imgui.h>

#include "common/elf_info.h"
#include "common/game_serial.h"
#include "common/memory_patcher.h"
#include "common/path_util.h"
#include "core/devtools/layer.h"
#include "core/emulator_settings.h"
#include "core/game_ui.h"
#include "core/mouse_aim.h"
#include "core/libraries/pad/pad.h"
#include "imgui/game_menu_mouse.h"
#include "imgui/game_style.h"
#include "imgui/imgui_layer.h"
#include "imgui/renderer/imgui_core.h"
#include "imgui_internal.h"
#include "input/input_handler.h"
#include "render/game_menu.h"
#include "render/menu_probe.h"
#include "render/vulkan/vk_dlss.h"
#include "render/vulkan/vk_fsr3.h"
#include "render/vulkan/vk_presenter.h"
#include "render/vulkan/vk_rasterizer.h"
#include "render/vulkan/host_passes/pass_replace.h"
#include "render/vulkan/host_passes/pp_pass.h"
#include "render/texture_cache/image_info.h"
#include "render/texture_cache/sampler.h"

extern std::unique_ptr<Render::Vk::Presenter> presenter;

namespace ImGui::PcSettings {

namespace {

// The game's menu colours, measured on its 1920x1080 pause screen, and the port's ember accent.
constexpr ImU32 Gold = IM_COL32(244, 182, 24, 255);
constexpr ImU32 GoldHot = IM_COL32(255, 214, 92, 255);
constexpr ImU32 Ember = IM_COL32(255, 112, 40, 255);
constexpr ImU32 White = IM_COL32(240, 240, 244, 255);
constexpr ImU32 Grey = IM_COL32(150, 152, 160, 255);
constexpr ImU32 Ink = IM_COL32(14, 14, 18, 255);
constexpr float BarTop = 988.0f; ///< The bottom prompt bar ("Spc Details", "[G] Options ...").
constexpr float BarBottom = 1046.0f;
constexpr float BarRightEdge = 1530.0f; ///< Just left of the "[G] Options and Saves" box.

std::atomic<bool> g_open{false};
std::atomic<bool> g_prompt_hovered{false};

/// The page's categories, as tabs.
enum Tab : int { TabDisplay, TabGraphics, TabDlss, TabControls, TabCount };
constexpr std::array<const char*, TabCount> TabNames{"DISPLAY", "GRAPHICS", "DLSS / FSR",
                                                     "CONTROLS"};

/// One line of the page: a setting with its choices as written to settings.ini and as shown.
struct Row {
    int tab;
    const char* section;
    const char* key;
    const char* label;
    const char* help; ///< Shown in the side card while the row is picked.
    std::vector<std::string> values;
    std::vector<std::string> names;
    bool live; ///< takes effect at once; else on the next start
    int index = 0;
    int loaded = 0;
};

std::vector<Row> g_rows;
int g_tab = TabDisplay;
int g_selected = 0; ///< Index into g_rows, always a row of g_tab.
bool g_dragging_sensitivity = false;
/// The page's fade in (0..1) and the time it has been open.
float g_fade = 0.0f;
float g_time = 0.0f;
/// Frame times (ms) for the side card's graph.
std::array<float, 120> g_frame_ms{};
int g_frame_at = 0;

/// Every colour drawn goes through the page's fade.
ImU32 C(ImU32 colour, float extra = 1.0f) {
    return GameStyle::WithAlpha(colour, g_fade * extra);
}

ImU32 Mix(ImU32 a, ImU32 b, float t) {
    const ImVec4 x = ImGui::ColorConvertU32ToFloat4(a);
    const ImVec4 y = ImGui::ColorConvertU32ToFloat4(b);
    return ImGui::ColorConvertFloat4ToU32({x.x + (y.x - x.x) * t, x.y + (y.y - x.y) * t,
                                           x.z + (y.z - x.z) * t, x.w + (y.w - x.w) * t});
}

/// An eased value kept per id, moving toward target.
float Animate(ImGuiID id, float target, float speed = 16.0f) {
    ImGuiStorage* storage = ImGui::GetStateStorage();
    float v = storage->GetFloat(id, target);
    v += (target - v) * std::min(1.0f, ImGui::GetIO().DeltaTime * speed);
    storage->SetFloat(id, v);
    return v;
}

std::filesystem::path SettingsPath() {
    return Common::FS::GetUserPath(Common::FS::PathType::UserDir) / "settings.ini";
}

std::string Trim(std::string_view text) {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) {
        text.remove_prefix(1);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r')) {
        text.remove_suffix(1);
    }
    return std::string{text};
}

std::map<std::string, std::string> ReadSettings() {
    std::map<std::string, std::string> values;
    std::ifstream file{SettingsPath()};
    std::string line;
    while (std::getline(file, line)) {
        const auto text = Trim(line);
        const auto equals = text.find('=');
        if (text.empty() || text.front() == ';' || text.front() == '[' ||
            equals == std::string::npos) {
            continue;
        }
        values[Trim(std::string_view{text}.substr(0, equals))] =
            Trim(std::string_view{text}.substr(equals + 1));
    }
    return values;
}

/// Sets key = value in settings.ini, in the line already there or added to its section.
void WriteSetting(const char* section, const std::string& key, const std::string& value) {
    std::vector<std::string> lines;
    {
        std::ifstream file{SettingsPath()};
        std::string line;
        while (std::getline(file, line)) {
            lines.push_back(line);
        }
    }
    bool done = false;
    for (auto& line : lines) {
        const auto text = Trim(line);
        const auto equals = text.find('=');
        if (!text.empty() && text.front() != ';' && equals != std::string::npos &&
            Trim(std::string_view{text}.substr(0, equals)) == key) {
            line = key + " = " + value;
            done = true;
        }
    }
    if (!done) {
        const std::string header = fmt::format("[{}]", section);
        auto it = std::ranges::find_if(lines, [&](const auto& l) { return Trim(l) == header; });
        if (it == lines.end()) {
            lines.push_back(header);
            lines.push_back(key + " = " + value);
        } else {
            lines.insert(it + 1, key + " = " + value);
        }
    }
    std::ofstream file{SettingsPath(), std::ios::trunc};
    for (const auto& line : lines) {
        file << line << '\n';
    }
}

bool DlssRunning() {
    return Render::Vk::Dlss::Enabled() && Render::Vk::Dlss::g_ready.load(std::memory_order_relaxed);
}

/// The AMD upscaler running, as AMD's loader named it ("FSR 4.0.2", "FSR 3.1.5"): FSR 4 or the
/// FSR 3.1 fallback. "AMD FSR" until its first upscale.
std::string FsrName() {
    std::string name = Render::Vk::Fsr3::ProviderName();
    return name.empty() ? std::string{"AMD FSR"} : name;
}

/// AMD's FSR loader DLL is next to the exe (render/vulkan/vk_fsr3.h).
bool Fsr3Files() {
    static const bool present = [] {
        const char* dir = SDL_GetBasePath(); // The exe's folder.
        std::error_code ec;
        return dir && std::filesystem::is_regular_file(
                          std::filesystem::u8path(dir) / "amd_fidelityfx_loader_vk.dll", ec);
    }();
    return present;
}

/// No RTX card: the app turned DLSS off at start (app_settings.cpp).
bool DlssUnsupported() {
    const char* v = std::getenv("INFAMOUS_DLSS_UNSUPPORTED");
    return v && v[0] == '1';
}

void BuildRows() {
    const auto settings = ReadSettings();
    const auto get = [&](const char* key, const char* fallback) {
        const auto it = settings.find(key);
        return it != settings.end() && !it->second.empty() ? it->second : std::string{fallback};
    };
    const auto lower = [](std::string text) {
        std::ranges::transform(text, text.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
        return text;
    };
    const auto bool_text = [](bool on) { return std::string{on ? "true" : "false"}; };
    using Render::Vk::Dlss::FrameGenMaxFrames;
    namespace Dlss = Render::Vk::Dlss;
    namespace Fsr3 = Render::Vk::Fsr3;
    // What this PC has is fixed once the device exists, so the rows are too: the game's page is
    // made of them once. Rows that don't apply just now are locked (LockReason), not taken away.
    const bool has_dlss = Dlss::StreamlineReady();
    const bool has_fsr3 = Fsr3::Ready();
    const bool user_on = Dlss::g_user_on.load(std::memory_order_relaxed);
    g_rows = {
        {TabDisplay, "Display", "display_mode", "Display Mode",
         "Borderless fills the screen as a window: instant Alt+Tab, no mode switch. Fullscreen "
         "takes the display exclusively. Windowed keeps the window size from settings.ini.",
         {"windowed", "borderless", "fullscreen"}, {"Windowed", "Borderless", "Fullscreen"},
         true},
        {TabDisplay, "Display", "present_mode", "V-Sync",
         "Fast: no tearing, low latency. On: classic vsync. Off: may tear.",
         {"Mailbox", "Fifo", "Immediate"}, {"Fast", "On", "Off"}, true},
        {TabDisplay, "Display", "fps_limit", "Frame Rate Limit",
         "Caps the game's frame rate with even frame pacing. A cap that divides the display's "
         "refresh rate paces best (60 or 90 on a 180 Hz screen, 72 on 144 Hz).",
         {"30", "45", "60", "72", "90", "120", "144", "0"},
         {"30", "45", "60", "72", "90", "120", "144", "Unlimited"}, true},
        {TabDisplay, "Display", "show_fps", "FPS Counter",
         "Shows frames per second and frame time in the top right corner.", {"false", "true"},
         {"Off", "On"}, true},
        {TabGraphics, "Graphics", "render_resolution", "Render Resolution",
         "The share of 1920x1080 the game draws, scaled up to the window. Lower it on slower "
         "graphics cards. DLSS and FSR set it themselves.",
         {"50", "67", "75", "85", "100"}, {"50%", "67%", "75%", "85%", "100%"}, true},
        {TabGraphics, "Graphics", "fsr", "AMD FSR 1 Upscaling",
         "AMD FidelityFX Super Resolution 1 scales the game's picture to the window.",
         {"false", "true"}, {"Off", "On"}, true},
        {TabGraphics, "Graphics", "sharpening", "FSR 1 Sharpening",
         "FSR 1's contrast adaptive sharpening pass.", {"false", "true"}, {"Off", "On"}, true},
        {TabGraphics, "Graphics", "quality", "Graphics Preset",
         "Original: exactly as on PS4. Epic: everything past it (8192 shadows from every object, "
         "full textures with 16x filtering, the finest reflections); "
         "for fast PCs. Changing any setting below makes it Custom.",
         {"custom", "original", "epic"}, {"Custom", "Original (PS4)", "Epic"}, true},
        {TabGraphics, "Graphics", "shadow_detail", "Shadow Quality",
         "Sharpness of sun and lamp shadows. Low: lamps at 1024, small objects far away cast "
         "none. Medium: as on PS4 (2048). High: 4096 sun, crisp edges. Epic: 8192 sun and 4096 "
         "lamps, every object casts a shadow; needs a graphics card with 8 GB.",
         {"low", "medium", "high", "epic"}, {"Low", "Medium", "High", "Epic"}, true},
        {TabGraphics, "Graphics", "texture_detail", "Texture Quality",
         "Low: the largest textures at 256, others at 512, 2x filtering. Medium: textures of 1024 and more at "
         "half size, 4x filtering. High: as on PS4. Epic: AI-enlarged textures (from 5 GB of video memory), 16x "
         "anisotropic and trilinear filtering on every surface. Changes at once, after a short hitch; what is no "
         "longer used is given back within seconds.",
         {"low", "medium", "high", "epic"}, {"Low", "Medium", "High", "Epic"}, true},
        {TabGraphics, "Graphics", "lod_detail", "Level of Detail",
         "How far away buildings, props and lights keep their detailed models: a little nearer "
         "(Low, Medium), as on PS4 (High) or a quarter farther (Epic: less pop-in, more CPU work, and "
         "lamps shine through fog from farther away).",
         {"low", "medium", "high", "epic"}, {"Low", "Medium", "High", "Epic"}, true},
        {TabGraphics, "Graphics", "ssr_quality", "Reflection Quality",
         "Screen-space reflections on wet streets, water and glass. Off, Low (shorter, coarser), "
         "Medium (as on PS4), High (finer, reaching further) or Epic (finest and furthest, "
         "sharpest edges).",
         {"off", "low", "medium", "high", "epic"}, {"Off", "Low", "Medium", "High", "Epic"}, true},
        {TabGraphics, "Graphics", "color_grading", "Colour Grading",
         "Original: the game's colours. Vivid: richer colour and a little more contrast. "
         "Cinematic: deeper contrast, cool shadows and warm highlights.",
         {"original", "vivid", "cinematic"}, {"Original", "Vivid", "Cinematic"}, true},
        {TabGraphics, "Graphics", "image_sharpening", "Image Sharpening",
         "Sharpens fine detail in the final picture, so textures and edges look crisper.",
         {"off", "low", "medium", "high"}, {"Off", "Low", "Medium", "High"}, true},
        {TabGraphics, "Graphics", "effects_quality", "Power Effects",
         "Enhanced: the native effects. Flames that rise and lick, coloured by their heat; smoke with "
         "relief that turns over; moving neon, video and embers; softer bloom that doesn't flood "
         "the scene; finer sun shafts. Original: as on PS4.",
         {"original", "enhanced"}, {"Original", "Enhanced"}, false},
        {TabGraphics, "Graphics", "reflection_detail", "Reflections",
         "Small objects left out of water and glass reflections at Reduced.",
         {"full", "reduced"}, {"Full", "Reduced"}, true},
    };
    if (has_dlss) {
        g_rows.push_back({TabDlss, "Advanced", "dlss", "NVIDIA DLSS",
                          "Upscaling and anti-aliasing on the RTX card's Tensor cores. DLAA "
                          "renders the whole screen; Quality 67%, Balanced 58%, Performance 50% "
                          "per side. Not with FSR.",
                          {"false", "dlaa", "quality", "balanced", "performance"},
                          {"Off", "DLAA", "Quality", "Balanced", "Performance"}, true});
        g_rows.push_back({TabDlss, "Advanced", "dlss_preset", "DLSS Model",
                          "Auto lets NVIDIA pick (the transformer model K for DLAA, Quality and "
                          "Balanced, M for Performance). K: best detail and stability. M: close "
                          "to K, but the heaviest on the GPU (about twice K's cost at 1440p). L: "
                          "sharpest at very low render sizes. J: a little less ghosting, a little "
                          "more flicker than K. E: the older model, by far the lightest (most fps), "
                          "a little softer.",
                          {"auto", "k", "m", "l", "j", "e"}, {"Auto", "K", "M", "L", "J", "E (light)"}, true});
        if (Dlss::FrameGenAvailable()) {
            // Only what this card can make: 3x and 4x are RTX 50's.
            Row fg{TabDlss, "Advanced", "dlss_fg", "DLSS Frame Generation",
                   "With DLSS on: generates frames between the game's own for a smoother picture. "
                   "Best with a base frame rate of 50 or more.",
                   {"off", "2x"}, {"Off", "2x"}, true};
            if (FrameGenMaxFrames() >= 2) {
                fg.values.emplace_back("3x");
                fg.names.emplace_back("3x");
            }
            if (FrameGenMaxFrames() >= 3) {
                fg.values.emplace_back("4x");
                fg.names.emplace_back("4x");
            }
            g_rows.push_back(std::move(fg));
        }
        if (Dlss::ReflexAvailable()) {
            g_rows.push_back({TabDlss, "Advanced", "reflex", "NVIDIA Reflex",
                              "Cuts input latency by keeping the CPU just ahead of the GPU. Boost "
                              "also keeps the GPU clocks up. Not with FSR.",
                              {"off", "on", "boost"}, {"Off", "On", "Boost"}, true});
        }
    }
    if (has_fsr3) {
        g_rows.push_back({TabDlss, "Advanced", "fsr3", "AMD FSR",
                          "AMD's upscaling and anti-aliasing: FSR 4 on Radeon RX 9000 with a "
                          "current driver, FSR 3.1 on any other card. Native renders the whole "
                          "screen; Quality 67%, Balanced 58%, Performance 50% per side. Not with "
                          "DLSS.",
                          {"off", "native", "quality", "balanced", "performance"},
                          {"Off", "Native", "Quality", "Balanced", "Performance"}, true});
        // Kept when it failed this session (its swapchain once couldn't be made): the row used
        // to vanish from the menu then, and come back next launch (ROG Ally, 11-21).
        if (Fsr3::FrameGenSupported()) {
            g_rows.push_back({TabDlss, "Advanced", "fsr3_fg", "FSR Frame Generation",
                              "With AMD FSR on: a generated frame between each two of the game's, "
                              "about twice the frames shown. Best from 50 fps up.",
                              {"false", "true"}, {"Off", "On"}, true});
        }
    }
    if (has_dlss || has_fsr3) {
        g_rows.push_back({TabDlss, "Advanced", "dlss_sharpness", "Sharpness",
                          "Contrast adaptive sharpening of the upscaler's picture, kept off the "
                          "HUD. Low restores crispness without halos.",
                          {"off", "low", "medium", "high"}, {"Off", "Low", "Medium", "High"},
                          true});
    }
    g_rows.push_back({TabControls, "Advanced", "mouse_aim", "Mouse Aim",
                      "1:1 mouse aiming straight into the camera, past the stick's curve, "
                      "acceleration and aim assist.",
                      {"false", "true"}, {"Off", "On"}, true});
    g_rows.push_back({TabControls, "Advanced", "mouse_aim_sensitivity", "Mouse Sensitivity",
                      "Degrees turned per 100 pixels of mouse movement. Drag the bar, or A / D "
                      "for 10% steps.",
                      {}, {}, true});
    const std::map<std::string, std::string> current{
        {"display_mode", lower(get("display_mode", "borderless"))},
        {"present_mode", get("present_mode", EmulatorSettings.GetPresentMode().c_str())},
        {"fps_limit", get("fps_limit", std::to_string(EmulatorSettings.GetFpsLimit()).c_str())},
        {"show_fps", bool_text(EmulatorSettings.IsShowFpsCounter())},
        {"quality", lower(get("quality", "auto"))},
        {"render_resolution", get("render_resolution", "100")},
        // What runs now: settings.ini only says which mode each comes back in.
        {"dlss", [&] {
             if (!has_dlss || Fsr3::Active() || !user_on) {
                 return std::string{"false"};
             }
             const std::string mode = lower(get("dlss", "dlaa"));
             return mode == "false" || mode == "true" ? std::string{"dlaa"}
                    : mode == "ultra_performance"     ? std::string{"performance"}
                                                      : mode;
         }()},
        {"dlss_preset", lower(get("dlss_preset", "auto"))},
        {"dlss_sharpness", lower(get("dlss_sharpness", "off"))},
        {"dlss_fg", std::array{"off", "2x", "3x", "4x"}[std::min<u32>(
                        Dlss::g_fg_frames.load(std::memory_order_relaxed), 3)]},
        {"reflex", lower(get("reflex", "on"))},
        {"fsr", bool_text(EmulatorSettings.IsFsrEnabled())},
        {"sharpening", bool_text(EmulatorSettings.IsRcasEnabled())},
        // As App::ShadowDetailLevel / TextureDetailLevel: values of builds before 11-22 too.
        {"shadow_detail", [&] {
             const std::string v = lower(get("shadow_detail", "medium"));
             return v == "full"                     ? std::string{"high"}
                    : v == "reduced"                ? std::string{"medium"}
                    : v == "lowest"                 ? std::string{"low"}
                                                    : v;
         }()},
        {"texture_detail", [&] {
             const std::string v = lower(get("texture_detail", "high"));
             return v == "full" ? std::string{"high"} : v;
         }()},
        {"lod_detail", lower(get("lod_detail", "high"))},
        {"ssr_quality", lower(get("ssr_quality", "medium"))},
        {"color_grading", lower(get("color_grading", "original"))},
        {"image_sharpening", lower(get("image_sharpening", "off"))},
        {"effects_quality", lower(get("effects_quality", "enhanced"))},
        {"reflection_detail", lower(get("reflection_detail", "full"))},
        {"mouse_aim", bool_text(::Core::MouseAim::Enabled())},
        {"fsr3", [&] {
             if (!Fsr3::Active() || !user_on) {
                 return std::string{"off"};
             }
             const std::string mode = lower(get("fsr3", "native"));
             return mode == "quality" || mode == "balanced" || mode == "performance"
                        ? mode
                        : std::string{"native"};
         }()},
        {"fsr3_fg", bool_text(Fsr3::g_fg_user.load(std::memory_order_relaxed))},
    };
    for (auto& row : g_rows) {
        if (row.values.empty()) {
            continue;
        }
        const auto it = current.find(row.key);
        if (it == current.end()) {
            continue;
        }
        const auto found = std::ranges::find(row.values, it->second);
        row.index = found != row.values.end()
                        ? static_cast<int>(found - row.values.begin())
                        : 0;
        row.loaded = row.index;
    }
}

Row* FindRow(std::string_view key);
void ForceRow(std::string_view key, int index);

/// The DLSS mode to apply again once the window has its new size ("" for none).
std::string g_dlss_mode_after_resize;

/// On SDL's main thread: the window to the display mode in EmulatorSettings.
void ApplyDisplayMode(void*) {
    int count = 0;
    SDL_Window** windows = SDL_GetWindows(&count);
    if (!windows || count == 0) {
        SDL_free(windows);
        return;
    }
    SDL_Window* window = windows[0];
    SDL_free(windows);
    if (EmulatorSettings.IsFullScreen()) {
        const SDL_DisplayMode* mode =
            EmulatorSettings.GetFullScreenMode() == "Fullscreen"
                ? SDL_GetDesktopDisplayMode(SDL_GetDisplayForWindow(window))
                : nullptr;
        SDL_SetWindowFullscreenMode(window, mode);
        SDL_SetWindowFullscreen(window, true);
    } else {
        SDL_SetWindowFullscreen(window, false);
        SDL_SetWindowSize(window, static_cast<int>(EmulatorSettings.GetWindowWidth()),
                          static_cast<int>(EmulatorSettings.GetWindowHeight()));
        SDL_SetWindowPosition(window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
    }
    SDL_SyncWindow(window);
    // DLSS's render size follows the window (memory_patcher RenderSizeFor).
    if (!g_dlss_mode_after_resize.empty()) {
        MemoryPatcher::SetDlssModeLive(g_dlss_mode_after_resize);
    }
}
/// The upscaler while playing: DLSS or FSR 3 in this render mode, or (no mode) neither, the game's
/// own anti-aliasing at Render Resolution's share of 1080p.
void SetUpscaler(bool fsr3, const std::string& mode) {
    namespace Dlss = Render::Vk::Dlss;
    if (mode.empty()) {
        Dlss::g_user_on.store(false, std::memory_order_relaxed);
        Render::Vk::Fsr3::SetActive(false);
        const Row* resolution = FindRow("render_resolution");
        MemoryPatcher::SetRenderScaleLive(
            resolution ? std::atoi(resolution->values[resolution->index].c_str()) : 100);
        return;
    }
    Render::Vk::Fsr3::SetActive(fsr3);
    if (MemoryPatcher::SetDlssModeLive(mode)) {
        Dlss::g_live_mode.store(static_cast<u8>(Dlss::ModeFromName(mode)),
                                std::memory_order_relaxed);
    }
    Dlss::g_history_reset.store(true, std::memory_order_relaxed);
    Dlss::g_user_on.store(true, std::memory_order_relaxed);
}


/// Render size changes wait for the pause menu to close (ApplyPendingUpscaler).
std::mutex g_pending_mutex;
std::function<void()> g_pending_upscaler;
void ApplyUpscalerChange(std::function<void()> change) {
    if (Render::GameMenu::game_paused.load(std::memory_order_relaxed)) {
        std::scoped_lock lock{g_pending_mutex};
        g_pending_upscaler = std::move(change);
        return;
    }
    change();
}

void ApplyLive(const Row& row) {
    const std::string_view key{row.key};
    const bool on = row.values[row.index] == "true";
    if (key == "display_mode") {
        const std::string& mode = row.values[row.index];
        EmulatorSettings.SetFullScreen(mode != "windowed", true);
        if (mode != "windowed") {
            EmulatorSettings.SetFullScreenMode(mode == "fullscreen" ? "Fullscreen" : "Borderless",
                                               true);
        }
        // The upscaler's render size follows the window.
        const Row* dlss = FindRow("dlss");
        const Row* fsr3 = FindRow("fsr3");
        g_dlss_mode_after_resize.clear();
        if (dlss && dlss->values[dlss->index] != "false") {
            g_dlss_mode_after_resize = dlss->values[dlss->index];
        } else if (fsr3 && fsr3->values[fsr3->index] != "off") {
            g_dlss_mode_after_resize =
                fsr3->values[fsr3->index] == "native" ? "dlaa" : fsr3->values[fsr3->index];
        }
        SDL_RunOnMainThread(ApplyDisplayMode, nullptr, false);
    } else if (key == "fps_limit") {
        EmulatorSettings.SetFpsLimit(static_cast<u32>(std::atoi(row.values[row.index].c_str())),
                                     true);
    } else if (key == "quality") {
        // A preset sets the rows it stands for, each applied as if picked by hand.
        const std::string& preset = row.values[row.index];
        if (preset == "custom") {
            return;
        }
        const bool epic = preset == "epic";
        const auto set = [](std::string_view row_key, std::string_view value) {
            if (const Row* r = FindRow(row_key)) {
                const auto it = std::ranges::find(r->values, value);
                if (it != r->values.end()) {
                    ForceRow(row_key, static_cast<int>(it - r->values.begin()));
                }
            }
        };
        set("shadow_detail", epic ? "epic" : "medium");
        set("texture_detail", epic ? "epic" : "high");
        set("lod_detail", "high");
        set("ssr_quality", epic ? "epic" : "medium");
        set("reflection_detail", "full");
        set("color_grading", epic ? "vivid" : "original");
        set("image_sharpening", epic ? "medium" : "off");
        set("effects_quality", epic ? "enhanced" : "original");
    } else if (key == "texture_detail") {
        const std::string& level = row.values[row.index];
        Render::RequestTextureQuality(level == "low"      ? Render::TextureQualityLevel::Low
                                      : level == "medium" ? Render::TextureQualityLevel::Medium
                                      : level == "epic"   ? Render::TextureQualityLevel::Epic
                                                          : Render::TextureQualityLevel::High);
    } else if (key == "shadow_detail") {
        // As App::Settings: the maps' sizes and the far casters left out.
        const std::string& level = row.values[row.index];
        const bool low = level == "low", medium = level == "medium", epic = level == "epic";
        Render::RequestShadowSizes(low || medium ? 2048 : epic ? 8192 : 4096,
                                   low ? 1024 : epic ? 4096 : 2048);
        Render::Vk::g_shadow_cull.store(low || medium ? 200 : epic ? 0 : 50,
                                        std::memory_order_relaxed);
    } else if (key == "color_grading") {
        Render::Vk::HostPasses::g_color_grading.store(row.index, std::memory_order_relaxed);
    } else if (key == "image_sharpening") {
        Render::Vk::HostPasses::g_image_sharpening.store(row.index, std::memory_order_relaxed);
    } else if (key == "ssr_quality") {
        Render::Vk::PassReplace::g_ssr_quality.store(
            Render::Vk::PassReplace::SsrQualityFromName(row.values[row.index]),
            std::memory_order_relaxed);
    } else if (key == "lod_detail") {
        const std::string& level = row.values[row.index];
        MemoryPatcher::SetLodScaleLive(level == "low"      ? 0.8f
                                       : level == "medium" ? 0.9f
                                       : level == "epic"   ? 1.25f
                                                           : 1.0f);
    } else if (key == "render_resolution") {
        const int percent = std::atoi(row.values[row.index].c_str());
        ApplyUpscalerChange([percent] { MemoryPatcher::SetRenderScaleLive(percent); });
    } else if (key == "show_fps") {
        EmulatorSettings.SetShowFpsCounter(on, true);
        Overlay::SetSimpleFps(on);
    } else if (key == "dlss") {
        // Any mode, DLAA included: the game's render size changes from its next frame.
        const std::string& mode = row.values[row.index];
        ApplyUpscalerChange([mode = mode == "false" ? std::string{} : mode] {
            SetUpscaler(false, mode);
        });
    } else if (key == "dlss_preset") {
        Render::Vk::Dlss::g_preset.store(Render::Vk::Dlss::PresetFromName(row.values[row.index]),
                                     std::memory_order_relaxed);
    } else if (key == "dlss_sharpness") {
        Render::Vk::Dlss::g_sharpness.store(Render::Vk::Dlss::SharpnessFromName(row.values[row.index]),
                                        std::memory_order_relaxed);
    } else if (key == "dlss_jitter") {
        // Row order game, halton, flipped, flip_x, flip_y -> Render::Vk::Dlss::g_jitter_mode 0..4.
        Render::Vk::Dlss::g_jitter_mode.store(static_cast<u8>(std::clamp(row.index, 0, 4)),
                                          std::memory_order_relaxed);
    } else if (key == "dlss_fg") {
        // Index = frames generated per rendered frame (off, 2x = 1, 3x = 2, 4x = 3).
        Render::Vk::Dlss::g_fg_frames.store(static_cast<u32>(row.index), std::memory_order_relaxed);
    } else if (key == "reflex") {
        Render::Vk::Dlss::g_reflex_mode.store(static_cast<u32>(row.index), std::memory_order_relaxed);
    } else if (key == "fsr3") {
        // FSR 3 runs in DLSS's place: the same render size switch.
        const std::string& mode = row.values[row.index];
        ApplyUpscalerChange(
            [mode = mode == "off" ? std::string{} : mode == "native" ? "dlaa" : mode] {
                SetUpscaler(true, mode);
            });
    } else if (key == "fsr3_fg") {
        // The presenter gives or takes FFX's swapchain next frame (Swapchain::ApplyLiveChanges).
        Render::Vk::Fsr3::g_fg_user.store(on, std::memory_order_relaxed);
    } else if (key == "present_mode") {
        EmulatorSettings.SetPresentMode(row.values[row.index], true);
        Render::Vk::Dlss::g_present_mode_changed.store(true, std::memory_order_relaxed);
    } else if (key == "mouse_aim") {
        ::Core::MouseAim::SetEnabled(on);
    } else if (key == "reflection_detail") {
        Render::Vk::g_reflection_cull.store(row.values[row.index] == "reduced" ? 200u : 0u,
                                            std::memory_order_relaxed);
    } else if (key == "fsr") {
        EmulatorSettings.SetFsrEnabled(on, true);
        if (presenter) {
            presenter->GetFsrSettingsRef().enable = on;
        }
    } else if (key == "sharpening") {
        EmulatorSettings.SetRcasEnabled(on, true);
        if (presenter) {
            presenter->GetFsrSettingsRef().use_rcas = on;
        }
    }
}

Row* FindRow(std::string_view key) {
    for (auto& other : g_rows) {
        if (std::string_view{other.key} == key) {
            return &other;
        }
    }
    return nullptr;
}

/// Why a row can't be changed just now, as shown in its place; null if it can. One upscaler at a
/// time, frame generation only of the one on, as games do.
const char* LockReason(std::string_view key) {
    const auto value = [](std::string_view name) -> std::string_view {
        const Row* row = FindRow(name);
        return row && !row->values.empty() ? std::string_view{row->values[row->index]}
                                           : std::string_view{};
    };
    const bool dlss = !value("dlss").empty() && value("dlss") != "false";
    const bool fsr3 = !value("fsr3").empty() && value("fsr3") != "off";
    if (key == "dlss") {
        return fsr3 ? "Turn FSR off first" : nullptr;
    }
    if (key == "fsr3") {
        return dlss ? "Turn DLSS off first" : nullptr;
    }
    if (key == "dlss_preset" || key == "dlss_fg") {
        return dlss ? nullptr : "Needs DLSS";
    }
    if (key == "fsr3_fg") {
        if (!Render::Vk::Fsr3::FrameGenAvailable()) {
            return "Failed this session (restart)";
        }
        return fsr3 ? nullptr : "Needs FSR";
    }
    if (key == "reflex") {
        return fsr3 ? "Not with FSR" : nullptr;
    }
    if (key == "dlss_sharpness") {
        return dlss || fsr3 ? nullptr : "Needs DLSS or FSR";
    }
    if (key == "render_resolution") {
        return dlss || fsr3 ? "Set by the upscaler" : nullptr;
    }
    if (key == "fsr") {
        return dlss || fsr3 ? "Not with DLSS or FSR" : nullptr;
    }
    if (key == "sharpening") {
        return value("fsr") == "true" ? nullptr : "Needs FSR 1";
    }
    return nullptr;
}

/// A rule moves another row: saved and applied as if picked, whatever locks it.
void ForceRow(std::string_view key, int index) {
    Row* row = FindRow(key);
    if (!row || row->values.empty() || row->index == index) {
        return;
    }
    row->index = index;
    WriteSetting(row->section, row->key, row->values[index]);
    if (row->live) {
        ApplyLive(*row);
    }
}

void Change(Row& row, int step) {
    if (row.values.empty() || LockReason(row.key)) {
        return;
    }
    const int count = static_cast<int>(row.values.size());
    row.index = ((row.index + step) % count + count) % count;
    WriteSetting(row.section, row.key, row.values[row.index]);
    if (row.live) {
        ApplyLive(row);
    }
    const std::string_view key{row.key};
    const std::string_view value{row.values[row.index]};
    // An upscaler off takes its frame generation with it; one on takes FSR 1's place.
    if (key == "dlss" || key == "fsr3") {
        if (value == "false" || value == "off") {
            ForceRow(key == "dlss" ? "dlss_fg" : "fsr3_fg", 0);
        } else {
            ForceRow("fsr", 0);
            ForceRow("sharpening", 0);
        }
    } else if (key == "fsr" && value == "false") {
        ForceRow("sharpening", 0);
    }
    // Picking a resolution or detail level by hand makes the preset custom, as in the launcher.
    if (key == "render_resolution" || key == "shadow_detail" || key == "texture_detail" ||
        key == "lod_detail" || key == "ssr_quality" || key == "reflection_detail" ||
        key == "color_grading" || key == "image_sharpening" || key == "effects_quality") {
        WriteSetting("Graphics", "quality", "custom");
        if (Row* preset = FindRow("quality")) {
            preset->index = 0;
        }
    }
}

void SetIndex(Row& row, int index) {
    if (index != row.index) {
        Change(row, index - row.index);
    }
}

/// The rows of the current tab, as indices into g_rows.
std::vector<int> TabRows(int tab) {
    std::vector<int> rows;
    for (int i = 0; i < static_cast<int>(g_rows.size()); ++i) {
        if (g_rows[i].tab == tab) {
            rows.push_back(i);
        }
    }
    return rows;
}

void SelectTab(int tab) {
    g_tab = (tab % TabCount + TabCount) % TabCount;
    const auto rows = TabRows(g_tab);
    g_selected = rows.empty() ? -1 : rows.front();
}

void Open() {
    BuildRows();
    SelectTab(g_tab);
    g_fade = 0.0f;
    g_time = 0.0f;
    g_open.store(true, std::memory_order_relaxed);
    ImGui::Core::AcquireGamepadInputCapture();
}

void Close() {
    g_open.store(false, std::memory_order_relaxed);
    g_dragging_sensitivity = false;
    ImGui::Core::ReleaseGamepadInputCapture();
}

/// Where the game's 1920x1080 frame sits in the window, as scale and offset.
struct Frame {
    float scale;
    ImVec2 origin;
    ImVec2 operator()(float x, float y) const {
        return {origin.x + x * scale, origin.y + y * scale};
    }
};

Frame GameFrame(const ImGuiViewport* viewport) {
    const float scale = std::min(viewport->Size.x / 1920.0f, viewport->Size.y / 1080.0f);
    return {scale, ImVec2{viewport->Pos.x + (viewport->Size.x - 1920.0f * scale) * 0.5f,
                          viewport->Pos.y + (viewport->Size.y - 1080.0f * scale) * 0.5f}};
}

/// The "[P] PC Settings" prompt as one of the game's own prompt boxes ("[E] Back"): its dark box
/// and plain grey text, on the row of the game's boxes and just left of them. Returns whether it
/// was clicked.
bool GamePrompt(ImDrawList* list, const Frame& f, bool* out_hovered) {
    using Probe = Render::MenuProbe::Zone;
    // The Options page has "[E] Back" on a row of its own; the pause screen's bottom bar ends in
    // "[G] Options and Saves".
    float right = BarRightEdge, top = BarTop, bottom = BarBottom;
    if (const auto layout = Render::MenuProbe::Latest()) {
        for (const Probe zone : {Probe::Back, Probe::OptionsAndSaves}) {
            if (layout->zones[static_cast<int>(zone)]) {
                const auto& r = Render::MenuProbe::ZoneRects[static_cast<int>(zone)];
                right = static_cast<float>(r.x0) - 10.0f;
                top = static_cast<float>(r.y0);
                bottom = static_cast<float>(r.y1);
                break;
            }
        }
    }
    constexpr const char* Text = "[P] PC Settings";
    ImFont* font = ImGui::Core::GetGameMenuFont();
    const float size = 27.0f * f.scale;
    const ImVec2 text_size = font->CalcTextSizeA(size, FLT_MAX, 0.0f, Text);
    const float pad = 22.0f * f.scale;
    const ImVec2 max = f(right, bottom);
    const ImVec2 min{max.x - text_size.x - 2 * pad, f(0, top).y};
    const bool hovered = ImGui::IsMouseHoveringRect(min, max, false);
    // Measured on the game's "[E] Back" box (user screenshot 2026-11-01).
    list->AddRectFilled(min, max, IM_COL32(22, 17, 20, 222));
    list->AddText(font, size, ImVec2{min.x + pad, min.y + (max.y - min.y - text_size.y) * 0.5f},
                  hovered ? IM_COL32(236, 236, 236, 255) : IM_COL32(166, 166, 166, 255), Text);
    if (out_hovered) {
        *out_hovered = hovered;
    }
    return hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left);
}

/// Sparks drifting up behind the page, as the launcher's embers.
void DrawEmbers(ImDrawList* list, const Frame& f) {
    struct Spark {
        float x, y, speed, size, phase;
    };
    static std::array<Spark, 48> sparks = [] {
        std::array<Spark, 48> s{};
        u32 seed = 0x9e3779b9u;
        const auto next = [&seed] {
            seed ^= seed << 13;
            seed ^= seed >> 17;
            seed ^= seed << 5;
            return (seed & 0xffff) / 65535.0f;
        };
        for (auto& spark : s) {
            spark = {next() * 1920.0f, next() * 1080.0f, 18.0f + next() * 46.0f,
                     1.2f + next() * 2.6f, next() * 6.28f};
        }
        return s;
    }();
    const float dt = ImGui::GetIO().DeltaTime;
    for (auto& spark : sparks) {
        spark.y -= spark.speed * dt;
        spark.x += std::sin(g_time * 0.8f + spark.phase) * 8.0f * dt;
        if (spark.y < -10.0f) {
            spark.y = 1090.0f;
        }
        const float flicker = 0.45f + 0.55f * std::sin(g_time * 3.0f + spark.phase * 3.0f);
        const float fade = std::clamp(spark.y / 1080.0f, 0.0f, 1.0f);
        const ImU32 colour = Mix(Ember, GoldHot, 0.5f + 0.5f * std::sin(spark.phase));
        list->AddCircleFilled(f(spark.x, spark.y), spark.size * f.scale * 2.4f,
                              C(colour, 0.06f * flicker * fade));
        list->AddCircleFilled(f(spark.x, spark.y), spark.size * f.scale,
                              C(colour, 0.55f * flicker * fade));
    }
}

/// A rounded glass card: dark see-through fill, lighter at the top, a faint edge.
void Glass(ImDrawList* list, ImVec2 min, ImVec2 max, float s) {
    const float r = 12.0f * s;
    for (int i = 1; i <= 5; ++i) {
        const float g = 5.0f * s * i;
        list->AddRectFilled({min.x - g, min.y - g + 6.0f * s}, {max.x + g, max.y + g + 6.0f * s},
                            C(IM_COL32(0, 0, 0, 22)), r + g);
    }
    list->AddRectFilled(min, max, C(IM_COL32(16, 16, 22, 214)), r);
    list->AddRectFilledMultiColor(min, {max.x, min.y + 120.0f * s}, C(IM_COL32(255, 255, 255, 14)),
                                  C(IM_COL32(255, 255, 255, 14)), C(IM_COL32(255, 255, 255, 0)),
                                  C(IM_COL32(255, 255, 255, 0)));
    list->AddRect(min, max, C(IM_COL32(255, 255, 255, 30)), r, 0, std::max(1.0f, s));
    list->AddLine({min.x + r, min.y + 0.5f}, {max.x - r, min.y + 0.5f},
                  C(IM_COL32(255, 255, 255, 60)), std::max(1.0f, s));
}

/// A small rounded tag, as "RESTART" or "LIVE".
float Tag(ImDrawList* list, ImFont* font, ImVec2 pos, const char* text, ImU32 colour, float s) {
    const float size = 15.0f * s;
    const ImVec2 t = font->CalcTextSizeA(size, FLT_MAX, 0.0f, text);
    const ImVec2 max{pos.x + t.x + 14.0f * s, pos.y + t.y + 6.0f * s};
    list->AddRectFilled(pos, max, C(colour, 0.16f), 4.0f * s);
    list->AddRect(pos, max, C(colour, 0.7f), 4.0f * s, 0, std::max(1.0f, s));
    list->AddText(font, size, {pos.x + 7.0f * s, pos.y + 3.0f * s}, C(colour), text);
    return max.x;
}

/// A switch: a pill with a knob sliding to the right when on.
void DrawSwitch(ImDrawList* list, ImVec2 min, ImVec2 max, float on, bool hot) {
    const float r = (max.y - min.y) * 0.5f;
    list->AddRectFilled(min, max, C(Mix(IM_COL32(60, 62, 70, 255), Gold, on)), r);
    if (hot) {
        list->AddRect(min, max, C(GoldHot, 0.8f), r, 0, 1.5f);
    }
    const float knob_x = min.x + r + (max.x - min.x - 2 * r) * on;
    list->AddCircleFilled({knob_x, min.y + r}, r * 0.78f, C(White));
}

void DrawSparkline(ImDrawList* list, ImVec2 min, ImVec2 max, float s) {
    // 0..33 ms on the height; the newest sample on the right.
    constexpr float Top = 33.3f;
    const int n = static_cast<int>(g_frame_ms.size());
    std::array<ImVec2, 120> points{};
    for (int i = 0; i < n; ++i) {
        const float ms = g_frame_ms[(g_frame_at + i) % n];
        const float t = std::clamp(ms / Top, 0.0f, 1.0f);
        points[i] = {min.x + (max.x - min.x) * i / (n - 1), max.y - (max.y - min.y) * t};
    }
    for (int i = 0; i + 1 < n; ++i) {
        list->AddQuadFilled({points[i].x, max.y}, points[i], points[i + 1],
                            {points[i + 1].x, max.y}, C(Gold, 0.10f));
    }
    // The 60 fps line.
    const float y60 = max.y - (max.y - min.y) * (16.7f / Top);
    list->AddLine({min.x, y60}, {max.x, y60}, C(IM_COL32(255, 255, 255, 40)), std::max(1.0f, s));
    list->AddPolyline(points.data(), n, C(GoldHot), 0, std::max(1.5f, 2.0f * s));
}

void DrawPage(const ImGuiViewport* viewport) {
    const Frame f = GameFrame(viewport);
    ImDrawList* list = ImGui::GetForegroundDrawList(const_cast<ImGuiViewport*>(viewport));
    ImFont* font = ImGui::Core::GetGameMenuFont();
    const float s = f.scale;
    const auto& io = ImGui::GetIO();
    const bool mouse_moved = io.MouseDelta.x != 0 || io.MouseDelta.y != 0;
    g_time += io.DeltaTime;
    g_fade = std::min(1.0f, g_fade + io.DeltaTime / 0.22f);
    const float intro = 1.0f - (1.0f - g_fade) * (1.0f - g_fade) * (1.0f - g_fade);
    const float slide = (1.0f - intro) * 36.0f; // the cards rise into place
    g_frame_ms[g_frame_at] = io.DeltaTime * 1000.0f;
    g_frame_at = (g_frame_at + 1) % static_cast<int>(g_frame_ms.size());

    // The game stays behind, darkened, with a warm light from the top left and sparks.
    list->AddRectFilled(viewport->Pos, viewport->Pos + viewport->Size,
                        C(IM_COL32(4, 4, 8, 170)));
    GameStyle::Backdrop(list, viewport->Pos, viewport->Pos + viewport->Size, 0.8f * g_fade);
    list->AddRectFilledMultiColor(viewport->Pos, viewport->Pos + viewport->Size,
                                  C(Gold, 0.10f), C(Gold, 0.0f), C(Gold, 0.0f), C(Gold, 0.02f));
    DrawEmbers(list, f);

    // Title: a small line over big glowing gold, a bar sweeping out under it.
    list->AddText(font, 20.0f * s, f(122, 70 + slide * 0.5f), C(Grey),
                  "INFAMOUS SECOND SON  /  PC");
    GameStyle::GlowText(list, font, 78.0f * s, f(118, 92 + slide * 0.5f), C(Gold), "SETTINGS",
                        0.5f);
    {
        const float width = 560.0f * intro;
        const ImVec2 a = f(122, 178), b = f(122 + width, 182);
        list->AddRectFilledMultiColor(a, b, C(Gold), C(Gold, 0.0f), C(Gold, 0.0f), C(Gold));
    }

    // Tabs, with a gold bar that slides to the picked one.
    {
        float x = 122.0f;
        std::array<std::pair<float, float>, TabCount> spans{};
        for (int t = 0; t < TabCount; ++t) {
            const float w = font->CalcTextSizeA(26.0f, FLT_MAX, 0.0f, TabNames[t]).x;
            spans[t] = {x, w};
            const ImVec2 min = f(x - 14.0f, 196), max = f(x + w + 14.0f, 244);
            const bool hovered = ImGui::IsMouseHoveringRect(min, max, false);
            if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                SelectTab(t);
            }
            const float on = Animate(ImHashStr(TabNames[t]), t == g_tab ? 1.0f : 0.0f);
            if (on > 0.01f) {
                list->AddRectFilled(min, max, C(Gold, 0.10f * on), 6.0f * s);
            }
            const ImU32 colour = Mix(hovered ? IM_COL32(210, 210, 216, 255) : Grey, White, on);
            list->AddText(font, 26.0f * s, f(x, 206), C(colour), TabNames[t]);
            x += w + 52.0f;
        }
        const float bar_x = Animate(ImHashStr("##tab_bar_x"), spans[g_tab].first, 18.0f);
        const float bar_w = Animate(ImHashStr("##tab_bar_w"), spans[g_tab].second, 18.0f);
        list->AddRectFilled(f(bar_x, 240), f(bar_x + bar_w, 244), C(Gold), 2.0f * s);
        list->AddRectFilled(f(bar_x - 6, 238), f(bar_x + bar_w + 6, 246), C(Gold, 0.18f),
                            4.0f * s);
        list->AddLine(f(122, 246), f(1180, 246), C(IM_COL32(255, 255, 255, 26)),
                      std::max(1.0f, s));
    }

    // The settings card.
    const ImVec2 card_min = f(120, 270 + slide), card_max = f(1180, 930 + slide);
    Glass(list, card_min, card_max, s);
    const auto rows = TabRows(g_tab);
    bool restart_pending = false;
    for (const auto& row : g_rows) {
        restart_pending |= !row.values.empty() && !row.live && row.index != row.loaded;
    }
    if (rows.empty() && g_tab == TabGraphics) {
        // An upscaler runs: its rows are the graphics settings.
        list->AddText(font, 26.0f * s, f(160, 300 + slide), C(White, 0.85f),
                      "The picture settings are on the DLSS / FSR tab while an upscaler runs.");
    } else if (rows.empty()) {
        // The DLSS / FSR tab: no RTX card and no FSR DLLs.
        const char* lines[] = {"NVIDIA DLSS needs a GeForce RTX graphics card, and AMD FSR its",
                               "amd_fidelityfx_*_vk.dll files next to the game. This PC renders with",
                               "Render Resolution and AMD FSR 1 instead (Graphics tab)."};
        float y = 300.0f;
        for (const char* line : lines) {
            list->AddText(font, 26.0f * s, f(160, y + slide), C(White, 0.85f), line);
            y += 38.0f;
        }
    }
    const float row_h = 72.0f;
    float y = 290.0f + slide;
    for (const int i : rows) {
        Row& row = g_rows[i];
        const ImVec2 row_min = f(136, y), row_max = f(1164, y + row_h - 6);
        const bool hovered = ImGui::IsMouseHoveringRect(row_min, row_max, false);
        if (hovered && mouse_moved && !g_dragging_sensitivity) {
            g_selected = i;
        }
        const bool selected = g_selected == i;
        const float sel = Animate(ImHashStr(row.key) ^ 0x51u, selected ? 1.0f : 0.0f, 20.0f);
        if (sel > 0.01f) {
            list->AddRectFilled(row_min, row_max, C(IM_COL32(255, 255, 255, 16), sel), 8.0f * s);
            list->AddRectFilledMultiColor(row_min, {row_min.x + 420.0f * s, row_max.y},
                                          C(Gold, 0.16f * sel), C(Gold, 0.0f), C(Gold, 0.0f),
                                          C(Gold, 0.16f * sel));
            const float bar = (row_max.y - row_min.y - 16.0f * s) * sel;
            const float mid = (row_min.y + row_max.y) * 0.5f;
            list->AddRectFilled({row_min.x, mid - bar * 0.5f}, {row_min.x + 4.0f * s, mid + bar * 0.5f},
                                C(Gold), 2.0f * s);
        } else {
            list->AddLine({row_min.x + 16.0f * s, row_max.y + 3.0f * s},
                          {row_max.x - 16.0f * s, row_max.y + 3.0f * s},
                          C(IM_COL32(255, 255, 255, 14)), std::max(1.0f, s));
        }
        const float label_size = 28.0f * s;
        const float text_y = (row_min.y + row_max.y) * 0.5f - label_size * 0.5f;
        list->AddText(font, label_size, {row_min.x + 30.0f * s, text_y},
                      C(Mix(IM_COL32(214, 214, 220, 255), GoldHot, sel)), row.label);
        const bool pending = !row.values.empty() && !row.live && row.index != row.loaded;
        {
            const float label_w = font->CalcTextSizeA(label_size, FLT_MAX, 0.0f, row.label).x;
            const ImVec2 tag_pos{row_min.x + 30.0f * s + label_w + 14.0f * s,
                                 (row_min.y + row_max.y) * 0.5f - 11.0f * s};
            if (pending) {
                Tag(list, font, tag_pos, "RESTART", Ember, s);
            } else if (row.live && selected && !row.values.empty()) {
                Tag(list, font, tag_pos, "LIVE", IM_COL32(110, 220, 140, 255), s);
            }
        }

        // The value, right of the row: a switch, a slider, segments or a spinner.
        const float value_left = row_max.x - 480.0f * s;
        const float value_right = row_max.x - 24.0f * s;
        const float mid_y = (row_min.y + row_max.y) * 0.5f;
        if (std::string_view{row.key} == "mouse_aim_sensitivity") {
            // A bar to drag, on a log scale so small values are as easy to set as large ones.
            constexpr float Min = 0.25f, Max = 100.0f;
            const ImVec2 bar_min{value_left + 10.0f * s, mid_y - 4.0f * s};
            const ImVec2 bar_max{value_right - 96.0f * s, mid_y + 4.0f * s};
            const float current = Input::GetInfamousMouseSensitivity();
            const float t = std::clamp(std::log(current / Min) / std::log(Max / Min), 0.0f, 1.0f);
            if (hovered && ImGui::IsMouseHoveringRect({bar_min.x - 12.0f * s, row_min.y},
                                                      {bar_max.x + 12.0f * s, row_max.y}, false) &&
                ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                g_dragging_sensitivity = true;
                g_selected = i;
            }
            if (g_dragging_sensitivity) {
                const float drag_t =
                    std::clamp((io.MousePos.x - bar_min.x) / (bar_max.x - bar_min.x), 0.0f, 1.0f);
                const float value = Min * std::pow(Max / Min, drag_t);
                const bool released = !ImGui::IsMouseDown(ImGuiMouseButton_Left);
                Input::SetInfamousMouseSensitivity(value, released);
                if (released) {
                    g_dragging_sensitivity = false;
                }
            }
            const float r = 4.0f * s;
            list->AddRectFilled(bar_min, bar_max, C(IM_COL32(60, 62, 70, 255)), r);
            const float knob_x = bar_min.x + (bar_max.x - bar_min.x) * t;
            list->AddRectFilledMultiColor(bar_min, {knob_x, bar_max.y}, C(Ember), C(Gold), C(Gold),
                                          C(Ember));
            list->AddCircleFilled({knob_x, mid_y}, 13.0f * s, C(Gold, 0.25f));
            list->AddCircleFilled({knob_x, mid_y}, 9.0f * s, C(White));
            const std::string value = fmt::format("{:.2f}", current);
            const ImVec2 value_size = font->CalcTextSizeA(26.0f * s, FLT_MAX, 0.0f, value.c_str());
            list->AddText(font, 26.0f * s, {value_right - value_size.x, mid_y - value_size.y * 0.5f},
                          C(selected ? White : Grey), value.c_str());
            y += row_h;
            continue;
        }
        const bool is_switch =
            row.values.size() == 2 && row.values[0] == "false" && row.values[1] == "true";
        if (is_switch) {
            const float on = Animate(ImHashStr(row.key) ^ 0x5717u, row.index == 1 ? 1.0f : 0.0f,
                                     18.0f);
            const ImVec2 sw_min{value_right - 74.0f * s, mid_y - 17.0f * s};
            const ImVec2 sw_max{value_right, mid_y + 17.0f * s};
            DrawSwitch(list, sw_min, sw_max, on, selected);
            const char* text = row.index == 1 ? "On" : "Off";
            const ImVec2 size = font->CalcTextSizeA(24.0f * s, FLT_MAX, 0.0f, text);
            list->AddText(font, 24.0f * s, {sw_min.x - 16.0f * s - size.x, mid_y - size.y * 0.5f},
                          C(row.index == 1 ? GoldHot : Grey), text);
            if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                g_selected = i;
                Change(row, 1);
            } else if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
                g_selected = i;
                Change(row, -1);
            }
            y += row_h;
            continue;
        }
        // Segments when every choice fits side by side, else a spinner.
        const float seg_size = 22.0f * s;
        const float seg_pad = 16.0f * s;
        float total = 0.0f;
        for (const auto& name : row.names) {
            total += font->CalcTextSizeA(seg_size, FLT_MAX, 0.0f, name.c_str()).x + 2 * seg_pad;
        }
        const float available = value_right - value_left;
        if (total <= available) {
            const float h = 40.0f * s;
            const ImVec2 box_min{value_right - total, mid_y - h * 0.5f};
            const ImVec2 box_max{value_right, mid_y + h * 0.5f};
            list->AddRectFilled(box_min, box_max, C(IM_COL32(0, 0, 0, 120)), h * 0.5f);
            list->AddRect(box_min, box_max, C(IM_COL32(255, 255, 255, 30)), h * 0.5f, 0,
                          std::max(1.0f, s));
            // The picked segment's fill slides between choices.
            std::vector<std::pair<float, float>> segs;
            float x = box_min.x;
            for (const auto& name : row.names) {
                const float w =
                    font->CalcTextSizeA(seg_size, FLT_MAX, 0.0f, name.c_str()).x + 2 * seg_pad;
                segs.emplace_back(x, w);
                x += w;
            }
            const auto& [px, pw] = segs[row.index];
            const float fill_x =
                Animate(ImHashStr(row.key) ^ 0x5e6u, (px - box_min.x) / s, 20.0f) * s + box_min.x;
            const float fill_w = Animate(ImHashStr(row.key) ^ 0x5e7u, pw / s, 20.0f) * s;
            list->AddRectFilled({fill_x + 3.0f * s, box_min.y + 3.0f * s},
                                {fill_x + fill_w - 3.0f * s, box_max.y - 3.0f * s},
                                C(selected ? Gold : IM_COL32(190, 146, 30, 255)), h * 0.5f);
            for (size_t k = 0; k < segs.size(); ++k) {
                const auto& [sx, sw] = segs[k];
                const ImVec2 a{sx, box_min.y}, b{sx + sw, box_max.y};
                const bool over = ImGui::IsMouseHoveringRect(a, b, false);
                const ImVec2 size =
                    font->CalcTextSizeA(seg_size, FLT_MAX, 0.0f, row.names[k].c_str());
                const bool picked = static_cast<int>(k) == row.index;
                list->AddText(font, seg_size,
                              {sx + (sw - size.x) * 0.5f, mid_y - size.y * 0.5f},
                              C(picked ? Ink : (over ? White : Grey)), row.names[k].c_str());
                if (over && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                    g_selected = i;
                    SetIndex(row, static_cast<int>(k));
                }
            }
            if (hovered && !ImGui::IsMouseHoveringRect(box_min, box_max, false)) {
                if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                    g_selected = i;
                    Change(row, 1);
                } else if (ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
                    g_selected = i;
                    Change(row, -1);
                }
            } else if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
                g_selected = i;
                Change(row, -1);
            }
        } else {
            // < value >, both arrows clickable; a click elsewhere on the row steps forward.
            const float arrow = 44.0f * s;
            const ImVec2 left_min{value_left + 60.0f * s, row_min.y};
            const ImVec2 left_max{left_min.x + arrow, row_max.y};
            const ImVec2 right_min{value_right - arrow, row_min.y};
            const ImVec2 right_max{value_right, row_max.y};
            const bool over_left = ImGui::IsMouseHoveringRect(left_min, left_max, false);
            const bool over_right = ImGui::IsMouseHoveringRect(right_min, right_max, false);
            const auto chevron = [&](ImVec2 min, ImVec2 max, bool left, bool over) {
                const ImVec2 c{(min.x + max.x) * 0.5f, mid_y};
                const float r = (over ? 15.0f : 13.0f) * s;
                list->AddCircleFilled(c, r, C(over ? Gold : IM_COL32(255, 255, 255, 18)));
                const float d = 4.5f * s;
                const ImU32 col = C(over ? Ink : (selected ? White : Grey));
                if (left) {
                    list->AddTriangleFilled({c.x - d, c.y}, {c.x + d * 0.7f, c.y - d * 1.2f},
                                            {c.x + d * 0.7f, c.y + d * 1.2f}, col);
                } else {
                    list->AddTriangleFilled({c.x + d, c.y}, {c.x - d * 0.7f, c.y - d * 1.2f},
                                            {c.x - d * 0.7f, c.y + d * 1.2f}, col);
                }
            };
            chevron(left_min, left_max, true, over_left);
            chevron(right_min, right_max, false, over_right);
            const std::string& value = row.names[row.index];
            const ImVec2 size = font->CalcTextSizeA(26.0f * s, FLT_MAX, 0.0f, value.c_str());
            list->AddText(font, 26.0f * s,
                          {(left_max.x + right_min.x - size.x) * 0.5f, mid_y - size.y * 0.5f},
                          C(selected ? White : IM_COL32(200, 200, 206, 255)), value.c_str());
            // Dots under the value: where it is among the choices.
            const int count = static_cast<int>(row.values.size());
            const float dots_w = (count - 1) * 12.0f * s;
            const float dots_x = (left_max.x + right_min.x) * 0.5f - dots_w * 0.5f;
            for (int k = 0; k < count; ++k) {
                list->AddCircleFilled({dots_x + k * 12.0f * s, mid_y + 20.0f * s},
                                      (k == row.index ? 3.0f : 2.0f) * s,
                                      C(k == row.index ? Gold : IM_COL32(255, 255, 255, 50)));
            }
            // Anywhere on the value's left half steps back, its right half forward (not only
            // the arrows); the setting's name steps forward.
            const float mouse_x = ImGui::GetIO().MousePos.x;
            const bool back = over_left || (mouse_x >= left_min.x &&
                                            mouse_x < (left_max.x + right_min.x) * 0.5f);
            if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                g_selected = i;
                Change(row, back ? -1 : 1);
            } else if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
                g_selected = i;
                Change(row, -1);
            }
        }
        y += row_h;
    }

    // The side card: what the picked setting does, and how the game runs right now.
    const ImVec2 info_min = f(1220, 270 + slide * 1.4f), info_max = f(1800, 930 + slide * 1.4f);
    Glass(list, info_min, info_max, s);
    {
        const float x = 1252.0f;
        float iy = 296.0f + slide * 1.4f;
        if (g_selected >= 0 && g_selected < static_cast<int>(g_rows.size()) &&
            g_rows[g_selected].tab == g_tab) {
            const Row& row = g_rows[g_selected];
            GameStyle::GlowText(list, font, 34.0f * s, f(x, iy), C(GoldHot), row.label, 0.3f);
            iy += 52.0f;
            list->AddText(font, 22.0f * s, f(x, iy), C(IM_COL32(220, 220, 226, 255)), row.help,
                          nullptr, 516.0f * s);
            iy += 22.0f;
            const char* when = row.values.empty() || row.live ? "Takes effect at once"
                                                              : "Takes effect at the next start";
            list->AddText(font, 18.0f * s, f(x, 600 + slide * 1.4f),
                          C(row.values.empty() || row.live ? IM_COL32(110, 220, 140, 255) : Ember),
                          when);
        }
        // Live numbers.
        const float base = 640.0f + slide * 1.4f;
        list->AddLine(f(x, base), f(1768, base), C(IM_COL32(255, 255, 255, 30)),
                      std::max(1.0f, s));
        list->AddText(font, 18.0f * s, f(x, base + 14), C(Grey), "RIGHT NOW");
        const float fps = io.Framerate * static_cast<float>(std::max<u32>(
                                             1, Render::Vk::Dlss::g_frames_shown_per_frame.load(
                                                    std::memory_order_relaxed)));
        const std::string fps_text = fmt::format("{:.0f}", fps);
        GameStyle::GlowText(list, font, 64.0f * s, f(x, base + 36), C(White), fps_text.c_str(),
                            0.25f);
        const float fps_w = font->CalcTextSizeA(64.0f * s, FLT_MAX, 0.0f, fps_text.c_str()).x;
        list->AddText(font, 22.0f * s, {f(x, 0).x + fps_w + 10.0f * s, f(0, base + 72).y},
                      C(Grey), fmt::format("FPS   {:.1f} ms", 1000.0f / std::max(1.0f, io.Framerate))
                                   .c_str());
        DrawSparkline(list, f(x, base + 116), f(1768, base + 190), s);
        std::string render_line;
        if (DlssRunning() && Render::Vk::Dlss::g_user_on.load(std::memory_order_relaxed)) {
            const u64 out = Render::Vk::Dlss::g_window_extent.load(std::memory_order_relaxed);
            const bool fsr3_runs = Render::Vk::Fsr3::Active();
            const Row* mode = FindRow(fsr3_runs ? "fsr3" : "dlss");
            render_line = fmt::format(
                "{} {}  {}x{} > {}x{}", fsr3_runs ? FsrName() : std::string{"DLSS"},
                mode ? mode->names[mode->index] : "",
                Render::Vk::Dlss::g_render_width.load(std::memory_order_relaxed),
                Render::Vk::Dlss::g_render_height.load(std::memory_order_relaxed), out >> 32,
                out & 0xffffffffu);
            const u32 shown =
                Render::Vk::Dlss::g_frames_shown_per_frame.load(std::memory_order_relaxed);
            if (shown > 1) {
                render_line += fmt::format("  /  Frame Gen {}x", shown);
            }
        } else {
            render_line = DlssUnsupported() ? "Native render  /  AMD FSR available"
                                            : "DLSS off  /  the game's own anti-aliasing";
        }
        list->AddText(font, 20.0f * s, f(x, base + 206), C(IM_COL32(210, 210, 216, 255)),
                      render_line.c_str());
    }

    // Bottom bar: the keys, and the restart note when a change waits for one.
    {
        const ImVec2 bar_min = f(120, 962), bar_max = f(1800, 1012);
        list->AddRectFilledMultiColor(bar_min, bar_max, C(IM_COL32(8, 8, 10, 200)),
                                      C(IM_COL32(8, 8, 10, 120)), C(IM_COL32(8, 8, 10, 120)),
                                      C(IM_COL32(8, 8, 10, 200)));
        list->AddRectFilled(bar_min, {bar_min.x + 3.0f * s, bar_max.y}, C(Gold));
        float x = bar_min.x + 20.0f * s;
        const float by = bar_min.y + 12.0f * s;
        const float size = 20.0f * s;
        x = GameStyle::KeyChip(list, font, size, {x, by}, "W/S", "Select", s);
        x = GameStyle::KeyChip(list, font, size, {x, by}, "A/D", "Change", s);
        x = GameStyle::KeyChip(list, font, size, {x, by}, "TAB", "Category", s);
        x = GameStyle::KeyChip(list, font, size, {x, by}, "CLICK", "Pick", s);
        const ImVec2 back_min{x, bar_min.y + 8.0f * s};
        const float back_end = GameStyle::KeyChip(list, font, size, {x, by}, "ESC", "Back", s);
        if (ImGui::IsMouseHoveringRect(back_min, {back_end, bar_max.y - 8.0f * s}, false) &&
            ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            Close();
        }
        if (restart_pending) {
            const char* note = "Some changes take effect the next time the game starts";
            const ImVec2 size_note = font->CalcTextSizeA(20.0f * s, FLT_MAX, 0.0f, note);
            const float pulse = 0.6f + 0.4f * std::sin(g_time * 4.0f);
            list->AddText(font, 20.0f * s,
                          {bar_max.x - 20.0f * s - size_note.x, by + 2.0f * s}, C(Ember, pulse),
                          note);
        }
    }
}

bool Pressed(std::initializer_list<ImGuiKey> keys) {
    return std::ranges::any_of(keys, [](ImGuiKey key) { return ImGui::IsKeyPressed(key, true); });
}

void HandleKeys() {
    if (Pressed({ImGuiKey_E, ImGuiKey_Escape, ImGuiKey_P, ImGuiKey_GamepadFaceRight})) {
        Close();
        return;
    }
    const bool shift = ImGui::GetIO().KeyShift;
    if (ImGui::IsKeyPressed(ImGuiKey_Tab, true)) {
        SelectTab(g_tab + (shift ? -1 : 1));
    }
    if (Pressed({ImGuiKey_GamepadL1, ImGuiKey_LeftBracket, ImGuiKey_Q})) {
        SelectTab(g_tab - 1);
    }
    if (Pressed({ImGuiKey_GamepadR1, ImGuiKey_RightBracket})) {
        SelectTab(g_tab + 1);
    }
    for (int t = 0; t < TabCount; ++t) {
        if (ImGui::IsKeyPressed(static_cast<ImGuiKey>(ImGuiKey_1 + t), false)) {
            SelectTab(t);
        }
    }
    const auto rows = TabRows(g_tab);
    if (rows.empty()) {
        return;
    }
    auto at = std::ranges::find(rows, g_selected);
    int pos = at == rows.end() ? 0 : static_cast<int>(at - rows.begin());
    const int count = static_cast<int>(rows.size());
    if (Pressed({ImGuiKey_W, ImGuiKey_UpArrow, ImGuiKey_Keypad8, ImGuiKey_GamepadDpadUp})) {
        pos = (pos - 1 + count) % count;
    }
    if (Pressed({ImGuiKey_S, ImGuiKey_DownArrow, ImGuiKey_Keypad2, ImGuiKey_GamepadDpadDown})) {
        pos = (pos + 1) % count;
    }
    g_selected = rows[pos];
    auto& row = g_rows[g_selected];
    const bool sensitivity = std::string_view{row.key} == "mouse_aim_sensitivity";
    const auto adjust_sensitivity = [](float factor) {
        const float value =
            std::clamp(Input::GetInfamousMouseSensitivity() * factor, 0.25f, 100.0f);
        Input::SetInfamousMouseSensitivity(value, true);
    };
    if (Pressed({ImGuiKey_A, ImGuiKey_LeftArrow, ImGuiKey_Keypad4, ImGuiKey_GamepadDpadLeft})) {
        sensitivity ? adjust_sensitivity(1.0f / 1.1f) : Change(row, -1);
    }
    if (Pressed({ImGuiKey_D, ImGuiKey_RightArrow, ImGuiKey_Keypad6, ImGuiKey_GamepadDpadRight,
                 ImGuiKey_Space, ImGuiKey_Enter, ImGuiKey_GamepadFaceDown})) {
        sensitivity ? adjust_sensitivity(1.1f) : Change(row, 1);
    }
}

class PcSettingsLayer final : public ImGui::Layer {
public:
    void Draw() override {
        if (!Common::IsInfamousSecondSonTitle(Common::ElfInfo::Instance().GameSerial())) {
            return;
        }
        ImGuiViewport* viewport = ImGui::GetMainViewport();
        if (!g_open.load(std::memory_order_relaxed)) {
            // Only on the game's Options page (its list rows and "[E] Back" show), where the
            // game's own settings are.
            // With the game's own PC Settings page: the prompt is on the pause screen, by
            // "[G] Options and Saves", and opens the game's Options page in PC mode. Without it:
            // this overlay, from the Options page.
            using Zone = Render::MenuProbe::Zone;
            const auto layout = Render::MenuProbe::Latest();
            const bool native = ::Core::GameUi::OptionsRowsReady();
            const bool options_page = layout && layout->items.size() >= 4 &&
                                      layout->zones[static_cast<int>(Zone::Back)];
            // The game's menu hook knows the pause screen for sure; the pixel probe missed its
            // prompt box at 2560x1440 (11-12: P did nothing).
            const bool pause_screen =
                ::Core::GameUi::OnPauseHub() ||
                (layout && layout->zones[static_cast<int>(Zone::OptionsAndSaves)] &&
                 !options_page);
            if (!Render::GameMenu::Visible()) {
                g_prompt_hovered.store(false, std::memory_order_relaxed);
                return;
            }
            // 11-12: at 2560x1440 the pixel probe never saw the pause screen's boxes, so P
            // did nothing. Now it works on every game menu page (pause screen, Options, title):
            // its box sits top left, under the "RMB" page box, clear of the FPS counter.
            const Frame hf = GameFrame(viewport);
            ImFont* font = ImGui::Core::GetGameMenuFont();
            ImDrawList* fg = ImGui::GetForegroundDrawList(viewport);
            bool hovered = false;
            float hint_y = 110.0f;
            const auto hint = [&](const char* text) {
                const float size = 24.0f * hf.scale;
                const ImVec2 ts = font->CalcTextSizeA(size, FLT_MAX, 0.0f, text);
                const float pad = 18.0f * hf.scale;
                const ImVec2 min = hf(24, hint_y);
                const ImVec2 max{min.x + ts.x + 2 * pad, hf(0, hint_y + 50).y};
                hint_y += 60.0f;
                const bool over = ImGui::IsMouseHoveringRect(min, max, false);
                hovered |= over;
                fg->AddRectFilled(min, max, IM_COL32(22, 17, 20, 222));
                fg->AddText(font, size, {min.x + pad, min.y + (max.y - min.y - ts.y) * 0.5f},
                            over ? IM_COL32(236, 236, 236, 255) : IM_COL32(166, 166, 166, 255),
                            text);
                return over && ImGui::IsMouseClicked(ImGuiMouseButton_Left);
            };
            // The game's own pause screen bar says "[P] PC Settings" there (Core::GameUi).
            const bool native_route = native && pause_screen;
            const bool p_clicked = !(native_route && ::Core::GameUi::PcPromptInGame()) &&
                                   !::Core::GameUi::PcPageShown() && hint("[P] PC Settings");
            g_prompt_hovered.store(hovered, std::memory_order_relaxed);
            if ((p_clicked || ImGui::IsKeyPressed(ImGuiKey_P, false)) &&
                !::Core::GameUi::PcPageShown()) {
                g_prompt_hovered.store(false, std::memory_order_relaxed);
                if (native_route) {
                    ::Core::GameUi::RequestPcPage();
                    ImGui::GameMenuMouse::Tap(static_cast<u32>(
                        Libraries::Pad::OrbisPadButtonDataOffset::Triangle));
                } else {
                    Open();
                }
            }
            return;
        }
        g_prompt_hovered.store(false, std::memory_order_relaxed);
        // An invisible window over everything, focused, so the game gets no input meanwhile.
        ImGui::SetNextWindowPos(viewport->Pos);
        ImGui::SetNextWindowSize(viewport->Size);
        ImGui::SetNextWindowFocus();
        constexpr ImGuiWindowFlags flags =
            ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground |
            ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove |
            ImGuiWindowFlags_NoNav;
        if (ImGui::Begin("##infamous_pc_settings", nullptr, flags)) {
            ImGui::SetNextFrameWantCaptureKeyboard(true);
            ImGui::SetNextFrameWantCaptureMouse(true);
            // The wheel moves the selection.
            if (const float wheel = ImGui::GetIO().MouseWheel; wheel != 0.0f) {
                const auto rows = TabRows(g_tab);
                if (!rows.empty()) {
                    auto at = std::ranges::find(rows, g_selected);
                    int pos = at == rows.end() ? 0 : static_cast<int>(at - rows.begin());
                    pos = std::clamp(pos + (wheel > 0 ? -1 : 1), 0,
                                     static_cast<int>(rows.size()) - 1);
                    g_selected = rows[pos];
                }
            }
            HandleKeys();
            if (g_open.load(std::memory_order_relaxed)) {
                DrawPage(viewport);
            }
        }
        ImGui::End();
    }

    bool ShouldKeepDrawing() override {
        return g_open.load(std::memory_order_relaxed) || Render::GameMenu::Visible();
    }
};

PcSettingsLayer g_layer;

} // namespace

void Register() {
    ImGui::Layer::AddLayer(&g_layer);
}

void Unregister() {
    ImGui::Layer::RemoveLayer(&g_layer);
}

bool IsOpen() {
    return g_open.load(std::memory_order_relaxed);
}

bool PromptHovered() {
    return g_prompt_hovered.load(std::memory_order_relaxed);
}

std::vector<GameRow> GameRows() {
    BuildRows();
    std::vector<GameRow> rows;
    for (const auto& row : g_rows) {
        if (!row.values.empty()) {
            const char* const locked = LockReason(row.key);
            rows.push_back({row.tab, row.key, row.label, row.names, row.index, row.live,
                             locked ? locked : ""});
        }
    }
    return rows;
}

const std::vector<std::string>& GameGroups() {
    static const std::vector<std::string> groups{"PC DISPLAY", "PC GRAPHICS", "DLSS / FSR",
                                                 "PC CONTROLS"};
    return groups;
}

void SetGameRow(const std::string& key, int index) {
    if (Row* row = FindRow(key); row && index >= 0 &&
                                 index < static_cast<int>(row->values.size())) {
        SetIndex(*row, index);
    }
}

void ApplyPendingUpscaler() {
    std::function<void()> change;
    {
        std::scoped_lock lock{g_pending_mutex};
        change.swap(g_pending_upscaler);
    }
    if (change) {
        change();
    }
}

} // namespace ImGui::PcSettings
