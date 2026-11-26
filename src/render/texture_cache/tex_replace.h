// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <vector>
#include "common/types.h"

namespace Render {

struct ImageInfo;

/// Ported from axylpup's inFAMOUS Second Son build (tex_replace).
/// INFAMOUS_TEX_REPLACE=0 turns it off (settings.ini key_icons = false): pictures copied over parts of a game
/// texture right after the emulator uploads it - e.g. keyboard / mouse icons over the PS4 button glyphs.
/// Only the listed rectangles are replaced; the rest of the texture stays the game's own data.
/// Manifest: <exe dir>/tex_replace/replacements.txt (folder: INFAMOUS_TEX_REPLACE_DIR), one line per
/// picture: `<texture key, 16 hex digits> <texture width> <texture height> <x> <y> <png> [noflip]`.
/// The key is XXH3-64 of the texture's guest bytes; x / y = top-left corner in the upright picture.
/// By default the picture is stored upside down in the texture (rows y -> height - y - h), as the
/// game's UI atlas is (inferred from the font table, scratch/glyphs-20261018); `noflip` keeps rows.
namespace TexReplace {

struct Patch {
    u32 x;
    u32 y; ///< first texture row in memory order
    u32 width;
    u32 height;
    std::vector<u8> rgba; ///< rows in memory order, 4 bytes per pixel
};

/// Which pictures go over the glyphs: keyboard / mouse, or Xbox buttons. A PlayStation pad shows
/// the game's own glyphs (no pictures).
enum class GlyphSet : u8 { KeyboardMouse = 0, Xbox = 1 };
constexpr size_t NumGlyphSets = 2;

/// The device whose buttons the prompts show: the one used last.
enum class InputDevice : u8 { KeyboardMouse = 0, PlayStation = 1, Xbox = 2 };

struct Target {
    u64 key;
    u32 width;
    u32 height;
    std::array<std::vector<Patch>, NumGlyphSets> sets; ///< manifest sections [kbm] / [xbox]
};

/// True when the flag is set and the manifest gave at least one usable picture.
bool Enabled();

/// The target for this image, or nullptr. Cheap unless the image is a single-mip 2D 32-bit
/// texture with the width / height of some target; then hashes its guest bytes.
const Target* Find(const ImageInfo& info);

/// Whether the image's Vulkan format stores blue first (the pictures are RGBA).
bool SwapRedBlue(const ImageInfo& info);

/// Device switch (INFAMOUS_TEX_REPLACE_AUTO, on unless set to 0): the prompts follow the device used
/// last - a key or mouse click: keyboard / mouse pictures; an Xbox (or other non-PlayStation) pad's
/// button or a stick / trigger pushed firmly: Xbox pictures; a PlayStation pad: the game's own.
/// A switch invalidates the matched textures' guest memory as a CPU write would (any thread may
/// call it), so the next use re-uploads them. `what` names the device for the log.
bool AutoSwitch();
void NoteInputDevice(InputDevice device, const char* what = nullptr);
InputDevice ActiveDevice();
/// Keyboard / mouse used last (the key pictures show).
bool PicturesActive();
/// The patches to apply now for this target, or nullptr for the game's own glyphs.
const std::vector<Patch>* ActivePatches(const Target& target);
/// Remembers a texture that differs per device (a shipped keyboard prompt), so a switch
/// re-uploads it as well.
void RememberSwitchable(VAddr address, u32 size);

/// Graffiti is on: its "Spray" tag, which the game draws as L2 or R2, shows the R2 picture for
/// both (R2 sprays; elsewhere the L2 tag is the aim prompt).
void SetSpraying(bool spraying);
bool Spraying();

} // namespace TexReplace
} // namespace Render
