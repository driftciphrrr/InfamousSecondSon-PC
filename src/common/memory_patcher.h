// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#if defined(WIN32)
#define EXPORT __declspec(dllexport)
#else
#define EXPORT __attribute__((visibility("default")))
#endif

namespace MemoryPatcher {

extern EXPORT uintptr_t g_eboot_address;
extern uint64_t g_eboot_image_size;
/// Counts the particle updates with an impossible count (ApplyParticleCountGuard); null: not applied.
extern const volatile uint32_t* g_particle_counts_refused;
extern std::string g_eboot_name;
extern std::string g_game_serial;
extern std::string patch_file;

enum PatchMask : uint8_t {
    None,
    Mask,
    Mask_Jump32,
};

struct patchInfo {
    std::string gameSerial;
    std::string modNameStr;
    std::string offsetStr;
    std::string valueStr;
    std::string targetStr;
    std::string sizeStr;
    bool isOffset;
    bool littleEndian;
    PatchMask patchMask;
    int maskOffset;
};

std::string convertValueToHex(const std::string type, const std::string valueStr);

void OnGameLoaded();
/// inFAMOUS: DLSS upscaling mode (quality ... ultra_performance) while playing: the game's render
/// size changes at its next frame. False when the game's size code wasn't found.
bool SetDlssModeLive(std::string_view mode);
/// Without DLSS: the game renders `percent` (50-100) of 1920x1080 from its next frame.
bool SetRenderScaleLive(int percent);
/// inFAMOUS: settings.ini lod_detail while playing: the game's model and light distances times
/// `scale` (0.25-4) from its next camera update. False when the game's code wasn't patched.
bool SetLodScaleLive(float scale);
/// inFAMOUS: the width DLSS really outputs (the presenter's frame). The DLSS render size is a
/// share of it rather than of the configured window width, which a resized or maximized window
/// doesn't follow (854x480 into a 1920x1080 frame is a ratio no DLSS mode takes: a black
/// picture). Re-patches the render size when it changes; false when nothing was rewritten.
bool RefitDlssRenderSize(unsigned int output_width);
void AddPatchToQueue(const patchInfo& patchToAdd);

void PatchMemory(const patchInfo& patch);

static std::vector<int32_t> PatternToByte(const std::string& pattern);
uintptr_t PatternScan(const std::string& signature);

} // namespace MemoryPatcher