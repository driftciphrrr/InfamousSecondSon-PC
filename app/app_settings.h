// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace App {

/// The graphics settings a quality preset stands for.
struct QualityPreset {
    const char* name; ///< lowest, low, medium or high
    const char* render_resolution;
    const char* shadow_detail; ///< ShadowDetailLevel
    const char* reflection_detail;
    /// Turns FSR upscaling and its sharpening on (presets below native resolution); never off.
    bool fsr;
    /// low, medium, high or epic (TextureDetailLevel).
    const char* texture_detail = "high";
    /// low, medium, high or epic (LodDetailLevel).
    const char* lod_detail = "high";
    /// off, low, medium, high or epic (ssr_quality).
    const char* ssr_quality = "medium";
    /// original, vivid or cinematic (color_grading).
    const char* color_grading = "original";
    /// off, low, medium or high (image_sharpening).
    const char* image_sharpening = "off";
    /// original or enhanced (effects_quality).
    const char* effects_quality = "enhanced";
};

/// settings.ini shadow_detail as a level: low, medium, high or epic (the sun shadow map at 1024,
/// 2048, 4096 or 8192, with fewer small far casters below epic). Builds before 11-22 wrote full,
/// reduced, low or lowest, taken as high, medium, low and low. "" if it isn't one.
std::string ShadowDetailLevel(std::string_view value);
/// settings.ini texture_detail as a level: low, medium (large textures two / one mip levels
/// down), high (the game's) or epic (with 16x anisotropic filtering); full of older builds is
/// high. "" if it isn't one.
std::string TextureDetailLevel(std::string_view value);
/// settings.ini lod_detail as a level: low, medium, high (the game's) or epic: the distance
/// models, lights and small objects keep their detail at (x0.5, x0.75, x1, x2). "" if it isn't one.
std::string LodDetailLevel(std::string_view value);

/// What settings.ini quality = auto | lowest | low | medium | high means; auto starts from the
/// graphics card's memory and the processor's threads, then steps by how busy the card was in
/// the last session's gameplay (common/auto_quality.h). Nothing for custom (each as written).
std::optional<QualityPreset> PresetFor(std::string_view quality);

/// The graphics card the game runs on (the one with the most memory), for the launcher.
struct GpuSummary {
    std::string name;
    unsigned long long memory_mb{};
    /// Frames shown per rendered frame with DLSS Frame Generation: 0 = none (not RTX 40/50).
    int frame_gen_max{};
};
GpuSummary MainGpu();

/// The app's own settings, in settings.ini in the app's data folder: the display and graphics
/// options a PC game has. They are put over the engine's settings when the game starts. The file
/// is written with the settings in effect the first time, so every option is listed in it.
class Settings {
public:
    /// Reads settings.ini, if there is one.
    void Load();

    /// Puts the settings from the file over the engine's, or writes the file from the engine's
    /// when there is none yet. Called once the engine has loaded its own.
    void Apply(std::string_view game_id = {});

    static std::filesystem::path FilePath();

private:
    void Write() const;
    /// Puts the quality preset's graphics settings over the ones in the file.
    void ApplyQualityPreset();
    /// Turns the draw recording thread on or off, as draw_thread says.
    void ApplyDrawThread(bool supported_game, bool stable_crash_profile);

    /// Key to value, as written in the file.
    std::map<std::string, std::string> values;
    bool loaded{};
};

} // namespace App
