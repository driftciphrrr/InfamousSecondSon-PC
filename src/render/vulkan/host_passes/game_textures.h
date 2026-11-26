// SPDX-FileCopyrightText: Copyright 2026 InfamousSecondSon-PC
// SPDX-License-Identifier: GPL-2.0-or-later

// Textures of our own for the game's shaders we rewrote, bound in place of one of the game's.

#pragma once

#include <array>

#include "common/types.h"
#include "render/vulkan/vk_common.h"

namespace Render {
struct Image;
}

namespace Render::Vk {
class Instance;
class Scheduler;
class Runtime;
} // namespace Render::Vk

namespace Render::Vk::GameTextures {

/// The water's pixel shader, whose image 0 (the game's 64x64 waves) is replaced.
constexpr u64 WaterShader = 0x29c851e0;

/// Starts making the waves (a tile of open water, a loop of WaveFrames moments) on a thread.
void StartWaves();

/// Uploads the waves if they aren't yet. Outside a render pass; draw recording thread.
void EnsureWaves(const Instance& instance, Scheduler& scheduler, Runtime& runtime);

/// The waves: a 2D array view, one layer a moment. r, g the slopes along x and y (of variance 1
/// together), b the height (of variance 1), a the slopes' squares summed, so that a mip's
/// a - r^2 - g^2 is the variance it has averaged out. Null until EnsureWaves.
vk::ImageView Waves();

/// The particles' pixel shader (particle_effects.frag).
constexpr u64 SpriteShader = 0x24dad4be;
/// Its sprites' arrays, as it binds them: 512, 256, 128 and 64 texels wide (the materials' kinds).
constexpr u32 SpriteKinds = 4;
constexpr std::array<u32, SpriteKinds> SpriteSizes{512, 256, 128, 64};
constexpr std::array<u32, SpriteKinds> SpriteBindings{2, 3, 4, 1};

/// Keeps our array of 512 wide sprites, bound in place of the game's: its 16 layers, a table of
/// what each sprite shows (SpriteArt) and noise. The game's arrays hold other sprites in another
/// order in each area: each is told by what its small mip holds. Outside a render pass; draw
/// recording thread.
void UpdateSprites(const Instance& instance, Scheduler& scheduler, Runtime& runtime,
                   const std::array<Render::Image*, SpriteKinds>& arrays);

/// Our array; null when the game's arrays aren't as expected.
vk::ImageView Sprites();

} // namespace Render::Vk::GameTextures
