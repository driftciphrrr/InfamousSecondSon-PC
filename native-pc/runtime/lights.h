#pragma once

// Deferred point / spot lights for the game's tiled lighting CS, built as the
// game builds them (RESEARCH_NOTES "Lights"):
//   0x19a4d0  places a light block with its instance matrix,
//   0x16c430  fills one 0xb0-byte shading record and one 0x50-byte cull
//             record (bounding sphere + four screen-space planes),
//   0x16df30  appends the terminator light and the CS loop counts,
//   0x16a4e0  builds the per-tile frustum planes of the CS constant block.
// Everything is camera-relative tile space (cm, z up), the frame of the
// CS's position reconstruction.

#include <array>
#include <cstdint>
#include <vector>

#include "xpps.h"

namespace lights {

constexpr int kFullDwords = 0xb0 / 4;
constexpr int kCullDwords = 0x50 / 4;
constexpr int kMaxLights = 2000;          // 0x16de60
constexpr int kMaxColumns = 0xc9;         // tile planes at cb0+0x120
constexpr int kMaxRows = 0x81;            // tile planes at cb0+0xdb0
constexpr std::uint32_t kCb0Bytes = 0x15c0;

struct View {
    std::array<float, 3> camera{};        // tile space
    std::array<float, 3> side{};          // camera matrix row 1 (view+0x110): an axis normal to forward
    // Pixel (x, y), raw depth d -> camera-relative homogeneous position:
    // p = x * screen[0] + y * screen[1] + d * screen[2] + screen[3].
    std::array<std::array<float, 4>, 4> screen{};
    float lod_scale = 1.0f;               // 0x16c430's xmm0 argument (view-distance fade scale)
};

struct Records {
    std::vector<std::uint32_t> full;      // kFullDwords per light, terminator last
    std::vector<std::uint32_t> cull;      // kCullDwords per light
    std::uint32_t count = 0;              // lights before the terminator
};

// Lights of the pack's root instance table (xpps::Pack::lights). Signal
// lamps are kept only while their stoplight shows them (`phases`, from
// xpps::StoplightPhases).
void Build(const xpps::Pack& pack, const View& view, Records& out,
           const std::vector<std::int32_t>* phases = nullptr);

// The same for several packs (world mode): Begin, then Add each pack with
// its tile's origin in the shared tile space (cm), then Finish (terminator).
void Begin(Records& out);
void Add(const xpps::Pack& pack, const View& view, Records& out, const std::vector<std::int32_t>* phases,
         const std::array<float, 3>& origin = {0, 0, 0});
void Finish(const View& view, Records& out);

// 0x16a4e0 for a width x height viewport of 16-pixel tiles: writes the
// column planes (cb0+0x120) and row planes (cb0+0xdb0) into `cb0`.
void TilePlanes(const View& view, unsigned width, unsigned height, std::uint32_t* cb0);

}  // namespace lights
