#pragma once

// The game's cascaded sun shadows, set up as the engine does each frame
// (RESEARCH_NOTES "Sun shadow mask"):
// - 0x43b7b0: cascade count, split distances (manager +0x240c: 910 and
//   3000, scaled by 0.9 / the camera's FOV bucket), each cascade's depth
//   range (+0x80) and view-distance slice (+0x70);
// - 0x441080: the fit. Light basis from the sun's forward axis, size from
//   the slice's longest diagonal, 8-texel padding, offsets snapped to the
//   2048 map, depth over the slice's extent along the light;
// - 0x43e3e0: the resolve program's constant block (cb6) for a cascade.
// Everything is in tile space (cm, z up).

#include <array>
#include <vector>

namespace sun_shadows {

using Vec3 = std::array<float, 3>;
using Mat4 = std::array<std::array<float, 4>, 4>;  // row-vector: out = [p, 1] * M

struct Inputs {
    Vec3 cam_pos{}, forward{}, right{}, up{};
    float fov = 0.9f;     // full vertical FOV, radians (view +0x598)
    float aspect = 1.0f;  // view +0x59c
    float z_near = 1.0f, z_far = 1.0f;  // view +0x584 / +0x588
    Vec3 sun_dir{0, 0, -1};             // the sun's +0x160 row (light travel direction)
    float shadow_distance = 0.0f;       // sun +0x368; <= 0 uses the engine default (20000)
};

constexpr int kMapSize = 2048;   // 0xdf9d2c / 0xdf9d38
constexpr int kSlots = 4;        // 0xda08c4[quality] + 4 (0xdf9d24)
constexpr int kCb6Bytes = 0x330;

struct Cascade {
    int index = 0;          // slot in the manager (1..3: slot 0 is the special mode)
    bool last = false;      // drawn with the resolve's last-cascade pass
    Mat4 clip{};            // tile -> shadow clip (view +0x430..+0x46f)
    Mat4 texture{};         // tile -> shadow texture (view +0x750..+0x78f)
    std::array<float, kCb6Bytes / 4> cb6{};
};

// The live cascades for this frame (empty when there is no sun).
std::vector<Cascade> Compute(const Inputs& in);

}  // namespace sun_shadows
