// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdlib>
#include <fstream>
#include <string_view>
#include <utility>
#include <fmt/format.h>

#include "app/app_settings.h"
#include "common/auto_quality.h"
#include "common/game_serial.h"
#include "common/logging/log.h"
#include "common/types.h"
#include "common/path_util.h"
#include "core/emulator_settings.h"

#include <thread>

#include <windows.h>
#include <dxgi.h>

namespace App {

namespace {

struct GpuInfo {
    u64 memory_mb = 0; ///< Dedicated memory; 0 if it can't be told.
    std::string name;
};

/// The graphics card with the most dedicated memory.
GpuInfo LargestGpu() {
    GpuInfo largest;
    // dxgi.dll is loaded only for this, so the exe doesn't need it to start.
    const HMODULE dxgi = LoadLibraryW(L"dxgi.dll");
    if (!dxgi) {
        return largest;
    }
    using CreateFactory = HRESULT(WINAPI*)(REFIID, void**);
    const auto create =
        reinterpret_cast<CreateFactory>(GetProcAddress(dxgi, "CreateDXGIFactory1"));
    IDXGIFactory1* factory = nullptr;
    if (create && SUCCEEDED(create(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory)))) {
        IDXGIAdapter1* adapter = nullptr;
        for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i) {
            DXGI_ADAPTER_DESC1 desc{};
            if (SUCCEEDED(adapter->GetDesc1(&desc)) &&
                !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) &&
                (desc.DedicatedVideoMemory >> 20) >= largest.memory_mb) {
                largest.memory_mb = desc.DedicatedVideoMemory >> 20;
                char name[256]{};
                WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name, sizeof(name) - 1,
                                    nullptr, nullptr);
                largest.name = name;
            }
            adapter->Release();
        }
        factory->Release();
    }
    FreeLibrary(dxgi);
    return largest;
}

namespace AutoQuality = Common::AutoQuality;

constexpr QualityPreset LowestPreset{"lowest", "50", "low", "reduced", true, "low", "low", "low"};
/// Lowest and low: the coarse reflection trace and no full-size march (ssr_quality low).
constexpr QualityPreset LowPreset{"low", "67", "medium", "reduced", true, "medium", "medium", "low"};
constexpr QualityPreset MediumPreset{"medium", "85", "medium", "reduced", true};
constexpr QualityPreset HighPreset{"high", "100", "high", "reduced", false};
/// Exactly as on PS4: the game's shadow map, textures, distances and reflections at full size.
constexpr QualityPreset OriginalPreset{"original", "100", "medium", "full", false, "high", "high",
                                       "medium", "original", "off", "original"};
/// Everything past PS4: 8192 sun shadows with every caster, full textures with 16x filtering, the
/// finest reflections. For fast PCs. The game's own detail distances: past them it draws lamps
/// that shine through the fog from where it never shows any (2026-11-24).
constexpr QualityPreset EpicPreset{"epic",   "100",  "epic",  "full",  false,
                                   "epic",   "high", "epic",  "vivid", "medium"};
constexpr std::array<const QualityPreset*, 4> Levels{&LowestPreset, &LowPreset, &MediumPreset,
                                                     &HighPreset};

/// Gameplay frames a session needs before auto moves (~2 min at 45 fps).
constexpr u64 MinMeasuredFrames = 5400;

/// The level quality = auto runs at this start, and what it was decided from.
struct AutoChoice {
    AutoQuality::Record record;
    std::string reason;
};

/// Cards from before 2018 (GTX 9xx/10xx, Polaris RX 4xx/5xx) and entry ones: a GTX 1050 Ti
/// was 95-99% busy at 1440x810 with the low shadows, 29-32 ms a frame with smoke on screen.
bool IsOldOrEntryGpu(std::string_view name) {
    std::string lower;
    for (const char c : name) {
        lower += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    for (const std::string_view tag : {"gtx 9", "gtx 10", "gt 10", "gt 7", "gtx 7", "mx1", "mx2",
                                       "mx3", "mx4", "mx5", "quadro p", "quadro k", "quadro m",
                                       "rx 4", "rx 550", "rx 560", "rx 570", "rx 580", "rx 590",
                                       "r9 ", "r7 ", "vega 8", "vega 11", "radeon(tm) graphics",
                                       "intel"}) {
        if (lower.find(tag) != std::string::npos) {
            return true;
        }
    }
    return false;
}

const AutoChoice& ChooseAutoLevel() {
    static const AutoChoice choice = [] {
        const GpuInfo gpu = LargestGpu();
        // A 4 GB card (GTX 1650) took 15-26 ms a frame at the game's 1080p, and ran short of
        // memory in busy streets; 8 GB ones (RTX 5060) 7-12 ms. Under 2 GB is integrated
        // graphics. Unknown memory counts as a middle card.
        const int start = gpu.memory_mb == 0      ? AutoQuality::Medium
                          : gpu.memory_mb < 2000  ? AutoQuality::Lowest
                          : IsOldOrEntryGpu(gpu.name) && gpu.memory_mb < 7000
                              ? AutoQuality::Lowest
                          : gpu.memory_mb < 5000  ? AutoQuality::Low
                          : gpu.memory_mb < 7000  ? AutoQuality::Medium
                                                  : AutoQuality::High;
        AutoChoice result;
        result.record.gpu = gpu.name.empty() ? "unknown" : gpu.name;
        result.record.level = start;
        result.reason = fmt::format("{} MB of video memory on {}", gpu.memory_mb,
                                    result.record.gpu);
        const auto last = AutoQuality::Load();
        if (!last || last->gpu != result.record.gpu) {
            return result;
        }
        auto& record = result.record;
        record.level = last->level;
        record.ceiling = last->ceiling;
        // Levels saved by builds that started old cards higher come down to their start, once:
        // the ceiling below High marks it done, and steps up from there stay allowed.
        if (IsOldOrEntryGpu(gpu.name) && record.level > start && last->ceiling == AutoQuality::High) {
            record.level = start;
            record.ceiling = AutoQuality::Medium;
            record.moved = 0;
            result.reason = fmt::format("started at the lowest on {}", record.gpu);
            return result;
        }
        if (last->frames < MinMeasuredFrames) {
            result.reason = fmt::format("kept: last session had {} gameplay frames, too few to "
                                        "judge",
                                        last->frames);
            return result;
        }
        const double frames = static_cast<double>(last->frames);
        const double bound = static_cast<double>(last->bound_frames) / frames;
        const double load = last->load_sum / frames;
        // Down when the card held the frame rate back for a good share of play; up only with
        // lots of room, as each step costs ~1.5x the GPU time.
        if (bound > 0.35 && record.level > AutoQuality::Lowest) {
            if (last->moved > 0) {
                // The step up was one too many: don't try it again on this card.
                record.ceiling = record.level - 1;
            }
            --record.level;
            record.moved = -1;
        } else if (bound < 0.05 && load < 0.45 && record.level < record.ceiling) {
            ++record.level;
            record.moved = 1;
        }
        result.reason = fmt::format("{} after a session where the GPU was the limit in {:.0f}% of "
                                    "{} gameplay frames, busy {:.0f}% of the time",
                                    record.moved < 0   ? "stepped down"
                                    : record.moved > 0 ? "stepped up"
                                                       : "kept",
                                    bound * 100.0, last->frames, load * 100.0);
        return result;
    }();
    return choice;
}

std::string Trim(std::string_view text) {
    const auto is_space = [](unsigned char c) { return std::isspace(c) != 0; };
    while (!text.empty() && is_space(text.front())) {
        text.remove_prefix(1);
    }
    while (!text.empty() && is_space(text.back())) {
        text.remove_suffix(1);
    }
    return std::string{text};
}

std::string Lower(std::string text) {
    std::ranges::transform(text, text.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

bool ParseBool(const std::string& text, bool& out) {
    const auto value = Lower(text);
    if (value == "true" || value == "on" || value == "yes" || value == "1") {
        out = true;
        return true;
    }
    if (value == "false" || value == "off" || value == "no" || value == "0") {
        out = false;
        return true;
    }
    return false;
}

bool ParseU32(const std::string& text, u32& out) {
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), out);
    return error == std::errc{} && end == text.data() + text.size();
}

/// Display modes as the file names them, and as the engine does.
constexpr std::array<std::pair<std::string_view, std::string_view>, 2> FullscreenModes = {{
    {"fullscreen", "Fullscreen"},
    {"borderless", "Fullscreen (Borderless)"},
}};

u32 ActiveDisplayRefreshRate() {
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &mode) &&
        mode.dmDisplayFrequency >= 30 && mode.dmDisplayFrequency <= 360) {
        return mode.dmDisplayFrequency;
    }
    return 60;
}

} // Anonymous namespace

GpuSummary MainGpu() {
    static const GpuSummary summary = [] {
        const GpuInfo gpu = LargestGpu();
        GpuSummary s{gpu.name, gpu.memory_mb};
        // RTX 40xx (2x) and 50xx (up to 4x), laptop chips too ("RTX 4060 Laptop GPU").
        const auto rtx = s.name.find("RTX ");
        if (rtx != std::string::npos && rtx + 6 <= s.name.size()) {
            const std::string_view series{s.name.data() + rtx + 4, 2};
            if (series == "40") {
                s.frame_gen_max = 2;
            } else if (series == "50") {
                s.frame_gen_max = 4;
            }
        }
        return s;
    }();
    return summary;
}

std::string ShadowDetailLevel(std::string_view value) {
    const std::string level = Lower(Trim(value));
    if (level == "full") {
        return "high";
    }
    if (level == "reduced") {
        return "medium";
    }
    if (level == "lowest") {
        return "low";
    }
    return level == "low" || level == "medium" || level == "high" || level == "epic" ? level
                                                                                      : "";
}

std::string LodDetailLevel(std::string_view value) {
    const std::string level = Lower(Trim(value));
    return level == "low" || level == "medium" || level == "high" || level == "epic" ? level
                                                                                      : "";
}

std::string TextureDetailLevel(std::string_view value) {
    const std::string level = Lower(Trim(value));
    if (level == "full") {
        return "high";
    }
    return level == "low" || level == "medium" || level == "high" || level == "epic" ? level
                                                                                      : "";
}

std::optional<QualityPreset> PresetFor(std::string_view quality) {
    const auto value = Lower(Trim(quality));
    for (const QualityPreset* preset : Levels) {
        if (value == preset->name) {
            return *preset;
        }
    }
    for (const QualityPreset* preset : {&OriginalPreset, &EpicPreset}) {
        if (value == preset->name) {
            return *preset;
        }
    }
    if (value != "auto" && !value.empty()) {
        return std::nullopt;
    }
    QualityPreset preset = *Levels[ChooseAutoLevel().record.level];
    // Up to 8 threads (4-core laptop chips) the GPU command thread is the limit: fewer far
    // shadow draws (medium leaves out casters under 200 triangles).
    if (std::thread::hardware_concurrency() <= 8 &&
        std::string_view{preset.shadow_detail} != "low") {
        preset.shadow_detail = "medium";
    }
    return preset;
}

std::filesystem::path Settings::FilePath() {
    return Common::FS::GetUserPath(Common::FS::PathType::UserDir) / "settings.ini";
}

void Settings::Load() {
    std::ifstream file{FilePath()};
    if (!file) {
        return;
    }
    loaded = true;
    std::string line;
    while (std::getline(file, line)) {
        const auto text = Trim(line);
        if (text.empty() || text.front() == ';' || text.front() == '#' || text.front() == '[') {
            continue;
        }
        const auto equals = text.find('=');
        if (equals == std::string::npos) {
            continue;
        }
        values[Lower(Trim(std::string_view{text}.substr(0, equals)))] =
            Trim(std::string_view{text}.substr(equals + 1));
    }
}

void Settings::Apply(std::string_view game_id) {
    const bool supported_game = Common::IsInfamousSecondSonTitle(game_id);
    const bool stable_crash_profile = game_id == Common::InfamousSecondSonCusa00004;
    ApplyQualityPreset();
    ApplyDrawThread(supported_game, stable_crash_profile);
    if (!loaded) {
        if (values["fsr"] == "true") {
            EmulatorSettings.SetFsrEnabled(true, true);
            EmulatorSettings.SetRcasEnabled(true, true);
        }
        if (supported_game) {
            const u32 refresh = ActiveDisplayRefreshRate();
            EmulatorSettings.SetVblankFrequency(refresh, true);
            LOG_INFO(Config, "Display-paced game refresh: {} Hz (monitor auto)", refresh);
        }
        Write();
        return;
    }
    // Set as the game's own values, which come before the engine's global ones.
    constexpr bool Specific = true;
    const auto get = [this](const char* key) -> const std::string* {
        const auto it = values.find(key);
        return it != values.end() && !it->second.empty() ? &it->second : nullptr;
    };
    const auto warn = [](const char* key, const std::string& value) {
        LOG_WARNING(Config, "settings.ini: {} = {} isn't valid, left as it was", key, value);
    };

    if (const auto* mode = get("display_mode")) {
        const auto value = Lower(*mode);
        const auto it = std::ranges::find_if(
            FullscreenModes, [&value](const auto& names) { return names.first == value; });
        if (value == "windowed") {
            EmulatorSettings.SetFullScreen(false, Specific);
        } else if (it != FullscreenModes.end()) {
            EmulatorSettings.SetFullScreen(true, Specific);
            EmulatorSettings.SetFullScreenMode(std::string{it->second}, Specific);
        } else {
            warn("display_mode", *mode);
        }
    }
    for (const auto& [key, set] :
         {std::pair{"window_width", &EmulatorSettingsImpl::SetWindowWidth},
          std::pair{"window_height", &EmulatorSettingsImpl::SetWindowHeight},
          std::pair{"fps_limit", &EmulatorSettingsImpl::SetFpsLimit}}) {
        if (const auto* text = get(key)) {
            u32 value{};
            if (ParseU32(*text, value)) {
                (EmulatorSettings.*set)(value, Specific);
            } else {
                warn(key, *text);
            }
        }
    }
    if (const auto* mode = get("present_mode")) {
        const auto value = Lower(*mode);
        if (value == "mailbox" || value == "fifo" || value == "immediate") {
            std::string name = value;
            name.front() = static_cast<char>(std::toupper(name.front()));
            EmulatorSettings.SetPresentMode(name, Specific);
        } else {
            warn("present_mode", *mode);
        }
    }
    for (const auto& [key, set] :
         {std::pair{"show_fps", &EmulatorSettingsImpl::SetShowFpsCounter},
          std::pair{"fsr", &EmulatorSettingsImpl::SetFsrEnabled},
          std::pair{"sharpening", &EmulatorSettingsImpl::SetRcasEnabled},
          std::pair{"hdr", &EmulatorSettingsImpl::SetHdrAllowed}}) {
        if (const auto* text = get(key)) {
            bool value{};
            if (ParseBool(*text, value)) {
                (EmulatorSettings.*set)(value, Specific);
            } else {
                warn(key, *text);
            }
        }
    }
    if (supported_game) {
        u32 vblank_frequency = ActiveDisplayRefreshRate();
        bool valid = true;
        if (const auto* text = get("vblank_frequency")) {
            const auto value = Lower(*text);
            if (value != "auto") {
                u32 explicit_frequency{};
                if (ParseU32(*text, explicit_frequency) && explicit_frequency >= 30 &&
                    explicit_frequency <= 360) {
                    vblank_frequency = explicit_frequency;
                } else {
                    valid = false;
                    warn("vblank_frequency", *text);
                }
            }
        }
        EmulatorSettings.SetVblankFrequency(vblank_frequency, Specific);
        LOG_INFO(Config, "Display-paced game refresh: {} Hz{}", vblank_frequency,
                 valid ? "" : " (invalid setting; using monitor refresh)");
    }
    LOG_INFO(Config, "Settings from {} applied", FilePath().string());
}

namespace {
constexpr std::string_view AdvancedSection = R"(
[Advanced]
; Records draws on a thread of its own, apart from the one reading the game's GPU commands.
; Faster in busy scenes; every quality preset turns it on.
draw_thread = true
)";
} // Anonymous namespace

void Settings::ApplyQualityPreset() {
    // quality = auto (the default), lowest, low, medium or high sets render_resolution,
    // shadow_detail and reflection_detail; custom leaves them as written.
    const auto it = values.find("quality");
    const std::string quality = it != values.end() ? it->second : "auto";
    const auto preset = PresetFor(quality);
    if (!preset) {
        LOG_INFO(Config, "Quality: custom");
        return;
    }
    values["render_resolution"] = preset->render_resolution;
    values["shadow_detail"] = preset->shadow_detail;
    values["reflection_detail"] = preset->reflection_detail;
    values["texture_detail"] = preset->texture_detail;
    values["lod_detail"] = preset->lod_detail;
    values["ssr_quality"] = preset->ssr_quality;
    // Only the presets standing for a look set it; the others leave the player's choice.
    if (std::string_view{preset->name} == "original" || std::string_view{preset->name} == "epic") {
        values["color_grading"] = preset->color_grading;
        values["image_sharpening"] = preset->image_sharpening;
        values["effects_quality"] = preset->effects_quality;
    }
    // Below native the game's frame is softer: FSR upscales it to the window and sharpens it.
    if (preset->fsr) {
        values["fsr"] = "true";
        values["sharpening"] = "true";
    }
    const bool is_auto = Lower(Trim(quality)) == "auto" || Trim(quality).empty();
    if (is_auto) {
        const auto& choice = ChooseAutoLevel();
        AutoQuality::StartSession(choice.record);
        LOG_INFO(Config, "Quality auto: {} ({})", preset->name, choice.reason);
    }
    // Every preset records draws on a thread of their own, with each draw's pipeline found ahead
    // on the GPU command thread: the CPU is the limit on every PC tried (RTX 5060 50-60 fps
    // without, 60-77 with; GTX 1650's i5-11300H ~30 ms a frame on one thread).
    values["draw_thread"] = "true";
    values["front_lookup"] = "true";
    LOG_INFO(Config,
             "Quality: {}{} (render resolution {}%, shadows {}, textures {}, detail {}, reflections {}; "
             "{} CPU threads)",
             preset->name, is_auto ? " (auto)" : "", preset->render_resolution,
             preset->shadow_detail, preset->texture_detail, preset->lod_detail,
             preset->reflection_detail,
             std::thread::hardware_concurrency());
}

void Settings::ApplyDrawThread(bool supported_game, bool stable_crash_profile) {
    // On unless set false: every preset turns it on, and the PCs that need it most (4-core
    // laptops: GTX 1650 with an i5-11300H, its GPU command thread 97-100% busy at 25-40 fps)
    // had it off because the launcher wrote false into custom settings.
    bool draw_thread = true;
    if (const auto it = values.find("draw_thread"); it != values.end()) {
        if (!ParseBool(it->second, draw_thread)) {
            LOG_WARNING(Config, "settings.ini: draw_thread = {} isn't valid, left on",
                        it->second);
            draw_thread = true;
        }
        // draw_thread and front_lookup both false is what launchers before 11-29 saved for
        // anyone who never touched them: taken as the default.
        bool front = true;
        if (!draw_thread && values.contains("front_lookup") &&
            ParseBool(values["front_lookup"], front) && !front) {
            LOG_INFO(Config, "settings.ini: draw_thread and front_lookup both false (the old "
                             "launcher's defaults): both on");
            draw_thread = true;
            values["draw_thread"] = "true";
            values["front_lookup"] = "true";
        }
    } else if (loaded) {
        // Files from before the option get it added.
        std::ofstream{FilePath(), std::ios::app} << AdvancedSection;
    }
    // The draw thread was kept off for CUSA00004 after crash dumps of bad guest memory writes;
    // copies back handed over out of their place (INFAMOUS_ORDERED_READBACK, off since
    // 2026-10-25) gave game threads wrong memory then, so it follows the setting again.
    // The renderer reads this when it starts; one set by hand for testing wins.
    if (!draw_thread && !std::getenv("INFAMOUS_DRAW_PIPE")) {
        _putenv_s("INFAMOUS_DRAW_PIPE", "0");
    }
    // gpu_diagnostics = true marks how far the GPU got in its work, logged if the device is lost.
    // Costs a little on every draw, so it isn't written to the file and stays off unless added.
    bool gpu_diagnostics = false;
    if (const auto it = values.find("gpu_diagnostics"); it != values.end() &&
                                                        ParseBool(it->second, gpu_diagnostics) &&
                                                        gpu_diagnostics) {
        _putenv_s("INFAMOUS_GPU_DIAG", "1");
    }
    // skip_vertex_shaders = 0xdd6806a1, ... leaves out every draw with one of these vertex
    // shaders: for telling whether a GPU hang comes from that draw (GTX 1650 device lost at the
    // Betty fire scene, 2026-10-26, hung in VS 0xdd6806a1). Only read if added.
    if (const auto it = values.find("skip_vertex_shaders");
        it != values.end() && !it->second.empty()) {
        _putenv_s("INFAMOUS_SKIP_VS", it->second.c_str());
    }
    // host_passes = post_blur,... (or all) makes those game passes natively; host_pass_probe =
    // <ps hash>[@<rt0 address>] fills that pass's target with magenta (pass_replace.h).
    // color_grading = original | vivid | cinematic and image_sharpening = off | low | medium |
    // high: the look of the displayed frame (HostPasses::PostProcessingPass).
    for (const auto& [key, env] : {std::pair{"color_grading", "INFAMOUS_COLOR_GRADING"},
                                   std::pair{"image_sharpening", "INFAMOUS_SHARPENING"}}) {
        if (const auto it = values.find(key); it != values.end() && !std::getenv(env)) {
            _putenv_s(env, Lower(Trim(it->second)).c_str());
        }
    }
    // ssr_quality = off | low | medium | high | epic: the reflections' trace, made natively
    // (PassReplace RunSsrTrace, the same as the game's at medium), so its quality can change.
    // The native trace is added to host_passes for that.
    {
        const auto it = values.find("ssr_quality");
        const std::string level = it != values.end() ? Lower(Trim(it->second)) : "medium";
        if (level != "off" && level != "low" && level != "medium" && level != "high" &&
            level != "epic") {
            LOG_WARNING(Config, "settings.ini: ssr_quality = {} isn't valid (off, low, medium, "
                                "high or epic), left medium",
                        level);
        } else if (!std::getenv("INFAMOUS_SSR_QUALITY")) {
            _putenv_s("INFAMOUS_SSR_QUALITY", level.c_str());
        }
        auto& passes = values["host_passes"];
        if (passes != "all" && ("," + passes + ",").find(",ssr_trace,") == std::string::npos) {
            passes = passes.empty() ? "ssr_trace" : passes + ",ssr_trace";
        }
    }
    // effects_quality = original | enhanced (the default): the powers' smoke, fire and glow
    // (docs/native/effects.md). The native tone mapping is added to host_passes for the glow.
    {
        const auto it = values.find("effects_quality");
        // The sprites cost about twice as much enhanced: off by default on the low presets.
        const auto q = values.find("quality");
        const auto preset = PresetFor(q != values.end() ? q->second : "auto");
        const bool low = preset && (std::string_view{preset->name} == "lowest" ||
                                    std::string_view{preset->name} == "low");
        std::string level = it != values.end() ? Lower(Trim(it->second))
                            : low              ? "original"
                                               : "enhanced";
        if (const char* env = std::getenv("INFAMOUS_EFFECTS"); env && *env) {
            level = env;
        } else {
            if (level != "original" && level != "enhanced" && level != "native") {
                LOG_WARNING(Config, "settings.ini: effects_quality = {} isn't valid (original or "
                                    "enhanced), left enhanced",
                            level);
                level = "enhanced";
            }
            _putenv_s("INFAMOUS_EFFECTS", level.c_str());
        }
        auto& passes = values["host_passes"];
        for (const std::string pass : {"tonemap", "bloom_bright", "bloom_combine", "sun_shafts", "rain", "water", "sprites",
                                       "volumetric", "scene_fog", "tiled_lighting", "ssr_mirror"}) {
            if (level == "enhanced" && passes != "all" &&
                ("," + passes + ",").find("," + pass + ",") == std::string::npos) {
                passes = passes.empty() ? pass : passes + "," + pass;
            }
        }
    }
    for (const auto& [key, env] : {std::pair{"host_passes", "INFAMOUS_HOST_PASSES"},
                                   std::pair{"host_pass_probe", "INFAMOUS_HOST_PASS_PROBE"}}) {
        if (const auto it = values.find(key);
            it != values.end() && !it->second.empty() && !std::getenv(env)) {
            _putenv_s(env, it->second.c_str());
        }
    }
    // gpu_profile = true times every draw and dispatch on the GPU and logs the costliest shaders
    // every 10 s. Slows the GPU while on, so like gpu_diagnostics it is only read if added.
    // gpu_profile = sampled times one frame in 500 only (a slightly slower frame every few
    // seconds), to find what costs in a scene while playing normally.
    bool gpu_profile = false;
    if (const auto it = values.find("gpu_profile"); it != values.end()) {
        const char* value = nullptr;
        if (it->second == "sampled") {
            value = "2";
        } else if (ParseBool(it->second, gpu_profile) && gpu_profile) {
            value = "1";
        }
        if (value) {
            _putenv_s("INFAMOUS_GPU_PROFILE", value);
        }
    }
    // generic_compute = false builds the game's compute shaders in game again,
    // async_readback = true copies GPU-written memory back on a queue of its own, and
    // record_thread = false makes the Vulkan calls on the GPU command thread again: for telling
    // whether a problem comes from one of them. buffer_windows = false keeps all of a huge buffer a
    // draw binds in VRAM again, not only the part it reads. hot_pages = false protects memory the
    // game rewrites every frame again after each upload even while the host GPU has room. prefetch_readbacks = false
    // copies GPU-written memory back only when the game touches it, and unordered_dispatch =
    // false keeps every barrier between dispatches: for telling whether a glitch comes from them.
    // front_lookup = true (with draw_thread) finds each draw's pipeline on the GPU command
    // thread, ahead of the draw recording thread, which then only binds and records.
    // early_idle = true (with draw_thread) lets the GPU command thread start on the next frame
    // while the draw recording thread still makes this one's draws and flip.
    for (const auto& [key, env, default_on] :
         {std::tuple{"generic_compute", "INFAMOUS_GENERIC_COMPUTE", true},
          std::tuple{"async_readback", "INFAMOUS_ASYNC_READBACK", false},
          std::tuple{"record_thread", "INFAMOUS_RECORD_THREAD", true},
          std::tuple{"buffer_windows", "INFAMOUS_BUFFER_WINDOWS", true},
          std::tuple{"hot_pages", "INFAMOUS_HOT_PAGES", true},
          std::tuple{"prefetch_readbacks", "INFAMOUS_PREFETCH_READBACKS", true},
          // On: between small dispatches only (vk_rasterizer IsUnorderedDispatch); 73-86 fps
          // with DLSS off on an RTX 5060, lighting intact (2026-10-25).
          std::tuple{"unordered_dispatch", "INFAMOUS_UNORDERED_DISPATCH", true},
          // On unless set false: custom quality skips the presets that turn it on, and without
          // it the draw workers stay off (tester's RX 9060 PC, 11-16: city 60-90 fps with the
          // draw recording thread 98% busy and the GPU 55%).
          std::tuple{"front_lookup", "INFAMOUS_FRONT_LOOKUP", true},
          std::tuple{"early_idle", "INFAMOUS_EARLY_IDLE", false},
          std::tuple{"mouse_aim", "INFAMOUS_MOUSE_AIM", true},
          std::tuple{"key_icons", "INFAMOUS_TEX_REPLACE", true},
          // particle_late_read = false: the game reads its particle results mid-frame again
          // (slower; for telling whether a particle glitch comes from reading them a frame late).
          std::tuple{"particle_late_read", "INFAMOUS_PARTICLE_LATE_READ", true},
          std::tuple{"exposure_stale_read", "INFAMOUS_EXPOSURE_STALE_READ", true},
          // game_shaders = false: the game's own shaders instead of our rewrites of them
          // (particle and debris lighting), for telling whether a glitch comes from ours.
          std::tuple{"game_shaders", "INFAMOUS_GAME_SHADERS", true},
          // feedback_keep = false puts a barrier before every draw that samples its own render
          // target again (be0b4385 skips it when the game flushed nothing in between; suspect
          // for black, mirror-like road and roof surfaces in the rain, 11-11).
          std::tuple{"feedback_keep", "INFAMOUS_FEEDBACK_KEEP", true},
          // run_depth_writable = false: runs of draws begin in the depth layout stage B left
          // (read-only depth stopped the workers at every depth-writing draw).
          std::tuple{"run_depth_writable", "INFAMOUS_RUN_DEPTH_WRITABLE", true},
          // upscalers = false: DLSS and FSR 3 left out entirely (no hooks into the game's
          // anti-aliasing or its jitter), for telling a problem from them.
          std::tuple{"upscalers", "INFAMOUS_UPSCALERS", true},
          // heap_write_block = false: a game write into its frame heap or particle arena opens
          // only its page, not its 64 KB block (more write faults).
          std::tuple{"heap_write_block", "INFAMOUS_HEAP_WRITE_BLOCK", true},
          // static_cpu_patch = false: the AMD-only instructions too short to patch trap again
          // (slower on Intel; for telling whether a crash comes from relocating them).
          std::tuple{"static_cpu_patch", "INFAMOUS_STATIC_CPU_PATCH", true},
          // multi_draw = false makes runs of draws that only differ in their index range one by
          // one again (for telling whether a rendering problem comes from batching them).
          std::tuple{"multi_draw", "INFAMOUS_MULTI_DRAW", true},
          // position_guard = false leaves the character skinning shader's far-off vertices as
          // they are (Shader::PositionGuard; the Betty fire scene hung a GTX 1650 without it).
          std::tuple{"position_guard", "INFAMOUS_POSITION_GUARD", true},
          // hud_full_size = false draws the HUD and text at the render size again while DLSS
          // upscales (scaled up with the frame, softer).
          std::tuple{"hud_full_size", "INFAMOUS_HUD_FULL_SIZE", true},
          // dev_keys = true binds the developer tools' keys (frame capture, texture dumps, the
          // debugger's windows); players never need them.
          std::tuple{"dev_keys", "INFAMOUS_DEV_KEYS", false},
          // debug_profiler = true samples where the busiest threads spend their time, for the log.
          std::tuple{"debug_profiler", "INFAMOUS_SAMPLER", false}}) {
        bool enabled = default_on;
        if (const auto it = values.find(key);
            it != values.end() && ParseBool(it->second, enabled) && enabled != default_on) {
            _putenv_s(env, enabled ? "1" : "0");
        }
    }
    // ab_test = <feature> (for example feedback_keep) turns that feature off in every other
    // 10 s window of the run (common/ab_test.h), so a glitch that comes and goes with it shows.
    if (const auto it = values.find("ab_test"); it != values.end() && !it->second.empty() &&
                                                !std::getenv("INFAMOUS_AB")) {
        _putenv_s("INFAMOUS_AB", it->second.c_str());
    }
    // early_idle = true written by hand overrides it (the CUSA00223 copy runs with it on; the
    // GTX 1650 PC's crash of 10-26 was the CPU patches' race, fixed since).
    bool early_idle_asked = false;
    if (const auto it = values.find("early_idle"); it != values.end()) {
        ParseBool(it->second, early_idle_asked);
    }
    if (stable_crash_profile && !early_idle_asked) {
        // The latest game-thread dump was a guest null read while early idle was enabled. Do not
        // let this title advance before the draw-recording thread has drained.
        _putenv_s("INFAMOUS_EARLY_IDLE", "0");
        LOG_WARNING(Config,
                    "Disabling early-idle overlap for this title after a guest null-pointer crash "
                    "while it was enabled");
    }
    // draw_workers = 1 to 3 (with draw_thread and front_lookup) makes runs of similar draws on
    // that many more threads; 0 leaves every draw to the draw thread. auto (the default): 1 on
    // 8 hardware threads or fewer, 3 otherwise (RTX 5060 PC +14-18% with 3; on 4 cores 1 gave
    // +6%, 2 nothing).
    if (!std::getenv("INFAMOUS_DRAW_WORKERS")) {
        const auto it = values.find("draw_workers");
        std::string value = it != values.end() ? Lower(it->second) : "auto";
        if (value == "auto") {
            // 5 on 16+ threads (11-09: with 3 the draw thread still made 31% of each run itself,
            // 2.8 ms a frame, the thread that sets the frame rate, with the PC 44% busy).
            // 6 and 7 can be set by hand: 7 on the efficiency cores was no faster than 5 (11-12
            // 16:54 A/B, fps x draws the same; stage B's part -0.2 ms, uploads for parts +0.2).
            const u32 threads = std::thread::hardware_concurrency();
            value = threads <= 8 ? "1" : threads < 16 ? "3" : "5";
        }
        if (value.size() == 1 && value[0] >= '1' && value[0] <= '7') {
            _putenv_s("INFAMOUS_DRAW_WORKERS", value.c_str());
        } else if (value != "0") {
            LOG_WARNING(Config,
                        "settings.ini: draw_workers = {} isn't valid (auto or 0 to 7), left 0",
                        value);
        }
    }
    // dlss = dlaa (default; anti-aliasing at the game's resolution), quality, balanced,
    // performance or ultra_performance (the game renders smaller and DLSS upscales to the
    // window), or false. Needs NVIDIA's DLLs in dlss\ next to the exe and an RTX GPU.
    if (const auto it = values.find("dlss"); it != values.end()) {
        const auto value = Lower(it->second);
        const char* env = nullptr;
        bool flag{};
        if (ParseBool(value, flag)) {
            env = flag ? "dlaa" : "0";
        } else if (value == "dlaa" || value == "quality" || value == "balanced" ||
                   value == "performance" || value == "ultra_performance") {
            env = value.c_str();
        } else {
            LOG_WARNING(Config,
                        "settings.ini: dlss = {} isn't valid (dlaa, quality, balanced, "
                        "performance, ultra_performance or false), left dlaa",
                        it->second);
        }
        if (env && !std::getenv("INFAMOUS_DLSS")) {
            _putenv_s("INFAMOUS_DLSS", env);
        }
    } else if (!std::getenv("INFAMOUS_DLSS")) {
        // Not set yet: Quality, the most frames for nearly the same picture (the game renders
        // two thirds of the window per side). Without an RTX card it does nothing.
        _putenv_s("INFAMOUS_DLSS", "quality");
    }
    // DLSS needs an RTX card. Elsewhere (a GTX 1650, AMD, Intel) the DLSS modes' smaller render
    // size would only be stretched, the HUD with it: off, so render_resolution decides instead.
    if (const std::string gpu = MainGpu().name;
        !gpu.empty() && gpu.find("RTX") == std::string::npos) {
        _putenv_s("INFAMOUS_DLSS", "0");
        _putenv_s("INFAMOUS_DLSS_UNSUPPORTED", "1"); // PC settings says why its DLSS rows are gone.
    }
    // dlss_fg = off (default), 2x, 3x or 4x: DLSS Frame Generation (RTX 40/50, needs its DLLs in
    // dlss\), loaded whenever it can run so it switches on while playing; never keeps it out.
    // reflex = on (default), off or boost: NVIDIA Reflex. Both switch while playing in PC
    // settings.
    for (const auto& [key, env, valid] :
         {std::tuple{"dlss_fg", "INFAMOUS_DLSS_FG",
                     std::array<const char*, 6>{"off", "off", "2x", "3x", "4x", "never"}},
          // dlss_jitter = halton (default), flipped, flip_x, flip_y or game: DLSS's jitter.
          std::tuple{"dlss_jitter", "INFAMOUS_DLSS_JITTER",
                     std::array<const char*, 6>{"halton", "halton", "flipped", "flip_x", "flip_y", "game"}},
          std::tuple{"reflex", "INFAMOUS_REFLEX",
                     std::array<const char*, 6>{"off", "off", "on", "boost", "on", "on"}},
          // dlss_preset = auto (default: NVIDIA's transformer model for the mode), k, m, l, j, or e
          // (the older CNN model: much lighter on the GPU, a little softer).
          std::tuple{"dlss_preset", "INFAMOUS_DLSS_PRESET",
                     std::array<const char*, 6>{"auto", "k", "m", "l", "j", "e"}},
          // dlss_lod_bias = off (default) or on: scene textures as sharp as the upscaled output.
          // Experimental: with it the GPU device was lost at world load on 2K first starts (11-08).
          std::tuple{"dlss_lod_bias", "INFAMOUS_DLSS_LOD_BIAS",
                     std::array<const char*, 6>{"on", "on", "off", "on", "off", "on"}},
          // dlss_sharpness = off (default), low, medium or high: sharpening of DLSS's picture.
          std::tuple{"dlss_sharpness", "INFAMOUS_DLSS_SHARPNESS",
                     std::array<const char*, 6>{"off", "off", "low", "medium", "high", "off"}}}) {
        if (const auto it = values.find(key); it != values.end()) {
            auto value = Lower(it->second);
            // Older settings files ask for the game's own two positions, which DLSS upscales to a
            // visible pattern of dots (every third pixel): the game's only by environment now.
            if (std::string_view{key} == "dlss_jitter" && value == "game") {
                value = "halton";
            }
            if (std::ranges::find(valid, value) != valid.end() && !std::getenv(env)) {
                _putenv_s(env, value.c_str());
            } else if (std::ranges::find(valid, value) == valid.end()) {
                LOG_WARNING(Config, "settings.ini: {} = {} isn't valid, left as default", key,
                            it->second);
            }
        }
    }
    // frames_in_flight = 0 (default), 1 or 2: frames the game may build ahead of the GPU command
    // thread (AmdGpu::Liverpool::FramesInFlight). 0 is the wait for the GPU at every frame: 1
    // measured no gain (2026-11-09) and is a suspect for effects coming out partly missing.
    {
        const auto it = values.find("frames_in_flight");
        const std::string value = it != values.end() ? Lower(it->second) : "0";
        if (value == "0" || value == "1" || value == "2") {
            if (!std::getenv("INFAMOUS_FRAMES_IN_FLIGHT")) {
                _putenv_s("INFAMOUS_FRAMES_IN_FLIGHT", value.c_str());
            }
        } else {
            LOG_WARNING(Config, "settings.ini: frames_in_flight = {} isn't valid (0, 1 or 2), "
                                "left at 0", it->second);
            _putenv_s("INFAMOUS_FRAMES_IN_FLIGHT", "0");
        }
    }
    // Frame generation's plugin only on cards that have it (RTX 40 / 50): on others its device
    // extensions and queues are better not asked for at all.
    if (MainGpu().frame_gen_max == 0) {
        _putenv_s("INFAMOUS_DLSS_FG", "never");
    }
    // fsr3 = off (default), native (anti-aliasing at the game's resolution), quality, balanced or
    // performance: AMD FSR (4 where the GPU has it, else 3.1) in DLSS's place, on any GPU
    // (render/vulkan/vk_fsr3.h). Needs amd_fidelityfx_loader_vk.dll and its effect DLLs next to
    // the exe. It takes the DLSS path (the game's resolve, render
    // size and HUD layer), and FSR 1 off as FSR 3 upscales already. Both upscalers load at start
    // whatever these say; PC settings switches between them while playing. If both are set FSR 3
    // wins, and only one upscaler's frame generation can be on.
    // fsr3_fg = off (default) or on: FSR frame generation, a generated frame between each two.
    if (const auto it = values.find("fsr3"); it != values.end()) {
        const auto value = Lower(it->second);
        bool flag{};
        const bool off = value == "off" || (ParseBool(value, flag) && !flag);
        const char* mode = value == "native" || value == "true" ? "dlaa"
                           : value == "quality" || value == "balanced" || value == "performance"
                               ? value.c_str()
                               : nullptr;
        if (!off && !mode) {
            LOG_WARNING(Config,
                        "settings.ini: fsr3 = {} isn't valid (off, native, quality, balanced or "
                        "performance), left off",
                        it->second);
        }
        if (!off && mode) {
            _putenv_s("INFAMOUS_UPSCALER", "fsr3");
            _putenv_s("INFAMOUS_DLSS", mode);
            EmulatorSettings.SetFsrEnabled(false, true);
            EmulatorSettings.SetRcasEnabled(false, true);
            if (const auto fg = values.find("fsr3_fg"); fg != values.end()) {
                bool on{};
                if (ParseBool(Lower(fg->second), on) || Lower(fg->second) == "on") {
                    on = on || Lower(fg->second) == "on";
                    _putenv_s("INFAMOUS_FSR3_FG", on ? "1" : "0");
                }
            }
            LOG_INFO(Config, "FSR 3: {} (frame generation {})", value,
                     std::getenv("INFAMOUS_FSR3_FG") &&
                             std::getenv("INFAMOUS_FSR3_FG")[0] == '1'
                         ? "on"
                         : "off");
        }
    }
    // DLSS frame generation only with DLSS on at start (still loaded unless never, for PC settings).
    {
        const char* dlss_fg = std::getenv("INFAMOUS_DLSS_FG");
        const char* upscaler = std::getenv("INFAMOUS_UPSCALER");
        const char* dlss = std::getenv("INFAMOUS_DLSS");
        if (dlss_fg && std::string_view{dlss_fg} != "never" &&
            ((upscaler && std::string_view{upscaler} == "fsr3") || (dlss && dlss[0] == '0'))) {
            _putenv_s("INFAMOUS_DLSS_FG", "off");
        }
    }
    // controller_speaker_volume = percent (default 25) for the sounds a PS4 plays on the
    // controller's own speaker (ringtone, spray-can rattle), which come out of the PC's speakers.
    if (const auto it = values.find("controller_speaker_volume"); it != values.end()) {
        u32 percent{};
        if (ParseU32(it->second, percent) && percent <= 200) {
            _putenv_s("INFAMOUS_PADSPK_VOLUME", it->second.c_str());
        } else {
            LOG_WARNING(Config, "settings.ini: controller_speaker_volume = {} isn't valid, left 25",
                        it->second);
        }
    }
    // ui_trace = true records the game's menu scripts while the pause menu shows (diagnostic:
    // log/ui_trace_N.bin, docs/RE_UI.md). It costs frames in script-heavy scenes.
    if (const auto it = values.find("ui_trace"); it != values.end() && Lower(it->second) == "true") {
        _putenv_s("INFAMOUS_UI_TRACE", "1");
    }
    // mouse_aim = false makes the mouse tilt the right stick again instead of turning the camera
    // 1:1; mouse_aim_sensitivity is how far it turns, in degrees per 100 pixels (5.12 default).
    if (const auto it = values.find("mouse_aim_sensitivity"); it != values.end()) {
        char* end = nullptr;
        const float degrees = std::strtof(it->second.c_str(), &end);
        if (end != it->second.c_str() && degrees > 0.0f) {
            _putenv_s("INFAMOUS_MOUSE_AIM_SENS", it->second.c_str());
        } else {
            LOG_WARNING(Config, "settings.ini: mouse_aim_sensitivity = {} isn't valid, left 5.12",
                        it->second);
        }
    }
    // shadow_detail = low | medium | high | epic: the sun shadow map's resolution (1024, the
    // game's 2048, 4096, 8192 on the host: Render::SunShadowScale), the spot lights' map (four
    // layers: 1024, 2048, 2048, 4096: Render::SpotShadowScale) and the small opaque casters left
    // out of the sun's far cascade, the biggest share of draws in city views from up high (under
    // 200 | 200 | 50 triangles; epic draws them all). Values of builds before 11-22 (full,
    // reduced, lowest) are taken as the nearest level (ShadowDetailLevel).
    if (const auto it = values.find("shadow_detail"); it != values.end()) {
        const std::string level = ShadowDetailLevel(it->second);
        const auto set = [&](const char* resolution, const char* spot, const char* triangles) {
            if (!std::getenv("INFAMOUS_SHADOW_RES")) {
                _putenv_s("INFAMOUS_SHADOW_RES", resolution);
            }
            if (spot && !std::getenv("INFAMOUS_SPOT_SHADOW_RES")) {
                _putenv_s("INFAMOUS_SPOT_SHADOW_RES", spot);
            }
            if (triangles && !std::getenv("INFAMOUS_SHADOW_CULL")) {
                _putenv_s("INFAMOUS_SHADOW_CULL", triangles);
            }
        };
        if (level == "low") {
            // 200 as medium: at 800, buildings' shadows popped in and out as they moved between
            // detail levels across the count (11-22). Low saves through the smaller maps instead.
            // The sun's map stays the game's 2048: the game moves it in steps of one of its 2048
            // texels, half a texel at 1024, so every step shifted the shadow edges (11-22).
            set("2048", "1024", "200"); // as PC settings' live change (pc_settings_layer.cpp)
        } else if (level == "medium") {
            set("2048", nullptr, "200");
        } else if (level == "high") {
            set("4096", nullptr, "50");
        } else if (level == "epic") {
            // 8192 sun (256 MB) and 4096 spot lights (256 MB): for 8 GB graphics cards and up.
            set("8192", "4096", nullptr);
        } else {
            LOG_WARNING(Config, "settings.ini: shadow_detail = {} isn't valid (low, medium, "
                                "high or epic), left as the game draws it",
                        it->second);
        }
        if (!level.empty()) {
            const char* spot = std::getenv("INFAMOUS_SPOT_SHADOW_RES");
            LOG_INFO(Config, "Shadows: {} (sun shadow map {}, spot lights {}, far casters under "
                             "{} triangles left out)",
                     level, std::getenv("INFAMOUS_SHADOW_RES"), spot ? spot : "2048",
                     std::getenv("INFAMOUS_SHADOW_CULL") ? std::getenv("INFAMOUS_SHADOW_CULL")
                                                         : "0");
        }
    }
    // lod_detail = low | medium | high | epic: how far away the game keeps its detailed models,
    // lights and small objects before switching to simpler ones or fading them out (x0.8, x0.9,
    // the game's own, x1.25: MemoryPatcher LodScale). Higher means less pop-in but more draws.
    if (const auto it = values.find("lod_detail"); it != values.end()) {
        const std::string level = LodDetailLevel(it->second);
        // Low and medium only a little nearer: x0.5 looked far too bare (11-22).
        const char* scale = level == "low"      ? "0.8"
                            : level == "medium" ? "0.9"
                            : level == "high"   ? "1.0"
                            : level == "epic"   ? "1.25"
                                                : nullptr;
        if (!scale) {
            LOG_WARNING(Config, "settings.ini: lod_detail = {} isn't valid (low, medium, high "
                                "or epic), left high",
                        it->second);
        } else if (!std::getenv("INFAMOUS_LOD_SCALE")) {
            _putenv_s("INFAMOUS_LOD_SCALE", scale);
        }
    }
    // feedback_layout = off goes back to switching targets the game samples while drawing to
    // them between layouts, on GPUs without per-draw feedback loops (AMD): on (the default)
    // builds every pipeline for feedback loops instead. For comparing on a Radeon.
    if (const auto it = values.find("feedback_layout");
        it != values.end() && Lower(it->second) == "off" &&
        !std::getenv("INFAMOUS_FEEDBACK_LAYOUT_ALONE")) {
        _putenv_s("INFAMOUS_FEEDBACK_LAYOUT_ALONE", "0");
    }
    // texture_detail = low | medium samples the game's large textures from two | one mip levels
    // down (a quarter | half the size each side): less texture bandwidth on slower graphics
    // cards, softer surfaces up close. high keeps them as the game draws them; epic adds 16x
    // anisotropic filtering (Render::TextureQuality). Builds before 11-22 wrote full or low.
    if (const auto it = values.find("texture_detail"); it != values.end()) {
        const std::string level = TextureDetailLevel(it->second);
        if (level.empty()) {
            LOG_WARNING(Config, "settings.ini: texture_detail = {} isn't valid (low, medium, "
                                "high or epic), left high",
                        it->second);
        } else if (!std::getenv("INFAMOUS_TEXTURE_QUALITY")) {
            _putenv_s("INFAMOUS_TEXTURE_QUALITY", level.c_str());
        }
    }
    // reflection_detail = reduced leaves objects under 200 triangles out of the low-resolution
    // reflection the water and glass show; full (the default) draws them all.
    if (const auto it = values.find("reflection_detail"); it != values.end()) {
        if (it->second == "reduced") {
            _putenv_s("INFAMOUS_REFLECTION_CULL", "200");
        } else if (it->second != "full") {
            LOG_WARNING(Config,
                        "settings.ini: reflection_detail = {} isn't valid (full or reduced), "
                        "left full",
                        it->second);
        }
    }
    // smoke_shading = fast (the default) shades smoke and fire without per-sample shading
    // (Shader::PerPixel; same picture, 5-12 ms a frame less with smoke on screen); full keeps it.
    if (const auto it = values.find("smoke_shading"); it != values.end()) {
        if (it->second == "full") {
            _putenv_s("INFAMOUS_SMOKE_PER_PIXEL", "0");
        } else if (it->second != "fast") {
            LOG_WARNING(Config,
                        "settings.ini: smoke_shading = {} isn't valid (fast or full), left fast",
                        it->second);
        }
    }
    // render_resolution = 50 to 99 renders that percent of the game's 1920x1080 per side, scaled
    // up by the game, for GPUs that can't keep up; 100 (the default) is native. Not with DLSS on.
    if (const auto it = values.find("render_resolution"); it != values.end()) {
        u32 percent{};
        if (ParseU32(it->second, percent) && percent >= 50 && percent <= 100) {
            if (percent < 100) {
                _putenv_s("INFAMOUS_RENDER_SCALE", it->second.c_str());
            }
        } else {
            LOG_WARNING(Config,
                        "settings.ini: render_resolution = {} isn't valid (50 to 100), left 100",
                        it->second);
        }
    }
    // descriptor_skip = false binds every draw's textures and buffers again even when the same
    // as the draw before, for telling whether a rendering problem comes from skipping them.
    bool descriptor_skip = true;
    if (const auto it = values.find("descriptor_skip");
        it != values.end() && ParseBool(it->second, descriptor_skip) && !descriptor_skip) {
        _putenv_s("INFAMOUS_DESCRIPTOR_SKIP", "0");
    }
    // dump_textures = true writes each texture the game loads to textures\dump\, to make
    // replacements from (textures\replace\). Not written to the file either.
    bool dump_textures = false;
    if (const auto it = values.find("dump_textures"); it != values.end() &&
                                                      ParseBool(it->second, dump_textures) &&
                                                      dump_textures) {
        _putenv_s("INFAMOUS_DUMP_TEXTURES", "1");
    }
    // shader_fixes = all (default), none, mad or rsq picks which GCN float rules the shader
    // recompiler follows (legacy multiply-add, legacy/clamped reciprocals), for telling whether
    // an effect that looks wrong comes from one. Other choices keep shaders in a cache of their own.
    if (const auto it = values.find("shader_fixes"); it != values.end()) {
        const auto& value = it->second;
        const char* bits = value == "none" ? "0"
                           : value == "mad" ? "1"
                           : value == "rsq" ? "2"
                           : value == "all" ? "3"
                                            : nullptr;
        if (!bits) {
            LOG_WARNING(Config, "settings.ini: shader_fixes = {} isn't valid, left at all", value);
        } else {
            _putenv_s("INFAMOUS_SHADER_FIXES", bits);
        }
    }
}

void Settings::Write() const {
    const auto display_mode = [] {
        if (!EmulatorSettings.IsFullScreen()) {
            return std::string_view{"Windowed"};
        }
        return EmulatorSettings.GetFullScreenMode() == "Fullscreen"
                   ? std::string_view{"Fullscreen"}
                   : std::string_view{"Borderless"};
    }();
    std::ofstream file{FilePath()};
    if (!file) {
        return;
    }
    file << fmt::format(
        R"(; inFAMOUS Second Son (PC) settings.
; Changes take effect the next time the game starts.

[Display]
; Windowed, Borderless (fullscreen window, recommended) or Fullscreen (exclusive).
display_mode = {}
; Size of the window when windowed.
window_width = {}
window_height = {}
; Mailbox: no tearing, low latency (recommended). Fifo: classic vsync. Immediate: may tear.
present_mode = {}
; auto follows the active display's refresh rate, or set a fixed rate from 30 to 360.
vblank_frequency = auto
; Frame rate cap, with frames paced evenly. 0 for none. A cap that divides the display's refresh
; rate paces best: on a 180 Hz display 30, 45, 60 or 90; on 144 Hz 36, 48 or 72; on 60 Hz 30 or 60.
fps_limit = {}
show_fps = {}

[Graphics]
; AMD FSR 1 upscaling of the game's picture to the window, and its sharpening pass.
fsr = {}
sharpening = {}
; HDR output, on displays that support it.
hdr = {}
)",
        display_mode, EmulatorSettings.GetWindowWidth(), EmulatorSettings.GetWindowHeight(),
        EmulatorSettings.GetPresentMode(), EmulatorSettings.GetFpsLimit(),
        EmulatorSettings.IsShowFpsCounter(), EmulatorSettings.IsFsrEnabled(),
        EmulatorSettings.IsRcasEnabled(), EmulatorSettings.IsHdrAllowed());
    file << AdvancedSection;
    LOG_INFO(Config, "Wrote {} with the settings in effect", FilePath().string());
}

} // namespace App
