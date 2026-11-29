// SPDX-FileCopyrightText: Copyright 2026 InfamousSecondSon-PC
// SPDX-License-Identifier: GPL-2.0-or-later

// The sun's light in the air, marched along each view ray at half size through the game's far sun
// shadow map (what is left in it after the cascades' masks: the particles read it too), for the
// fog over the scene (scene_fog.frag). Also a thin low mist of our own, in drifting banks.
// docs/native/fog.md.
#version 450

layout(set = 0, binding = 0) uniform sampler2D depth;
layout(set = 0, binding = 1) uniform sampler2DShadow sun_map;

layout(push_constant) uniform Params {
    // [0..1] 1 / this target's size; [2..10] the ray from the clip position, one unit of depth
    // long; [11..12] 1 / depth's bias and scale; [13..24] the shadow map's place from the camera:
    // its x, y and depth (4 each: x, y, z, 1); [25] seconds; [26..28] the camera; [29] the mist's
    // extinction a cm; [30] how hard it rains (0..1).
    float f[31];
} p;

// r the share of the way the sun reaches, g the mist's light from the sun (extinction and the way
// back counted), b from all around, a the distance.
layout(location = 0) out vec4 o;

const float kReach = 19000.0; // The shadow map's own fade is from 180 to 200 m.
const int kSteps = 18;

vec3 V(uint i) {
    return vec3(p.f[i], p.f[i + 1u], p.f[i + 2u]);
}

const uvec3 kMul = uvec3(1597334673u, 3812015801u, 2798796415u);

/// The lattice hash of a corner from its coordinates already multiplied (q = corner * kMul):
/// the same values as hashing the corner itself, as the multiplication wraps.
float Mixed(uvec3 q) {
    uint n = (q.x ^ q.y ^ q.z) * 1597334673u;
    n ^= n >> 15;
    n *= 2246822519u;
    n ^= n >> 13;
    return float(n & 0xffffffu) * (1.0 / 16777215.0);
}

float Noise(vec3 at) {
    const vec3 i = floor(at);
    const vec3 f = at - i;
    const vec3 u = f * f * (3.0 - 2.0 * f);
    // One multiplication for the cell; its corners add the multipliers (was three a corner).
    const uvec3 q = uvec3(ivec3(i)) * kMul;
    const uvec3 qx = q + uvec3(kMul.x, 0u, 0u);
    const uint qy = q.y + kMul.y;
    const uint qz = q.z + kMul.z;
    const vec4 near = vec4(Mixed(q), Mixed(qx), Mixed(uvec3(q.x, qy, q.z)),
                           Mixed(uvec3(qx.x, qy, q.z)));
    const vec4 far = vec4(Mixed(uvec3(q.xy, qz)), Mixed(uvec3(qx.xy, qz)),
                          Mixed(uvec3(q.x, qy, qz)), Mixed(uvec3(qx.x, qy, qz)));
    const vec4 z = mix(near, far, u.z);
    const vec2 y = mix(z.xy, z.zw, u.y);
    return mix(y.x, y.y, u.x);
}

void main() {
    const vec2 uv = gl_FragCoord.xy * vec2(p.f[0], p.f[1]);
    const float cx = 2.0 * uv.x - 1.0;
    const float cy = 1.0 - 2.0 * uv.y;
    const vec3 ray = V(2u) * cx + V(5u) * cy + V(8u);
    const float d = textureLod(depth, uv, 0.0).x;
    const float there = 1.0 / (p.f[12] * d + p.f[11]);
    const float unit = length(ray);
    const float distance = min(there * unit, 4.0e6);
    const float reach = min(distance, kReach);
    const vec3 dir = ray / unit;
    const vec3 camera = V(26u);
    const float time = p.f[25];

    // A pattern that repeats every 4x4 pixels, averaged out by the fog's 4x4 filter.
    const uvec2 q = uvec2(gl_FragCoord.xy) & 3u;
    const uint b = ((q.x ^ q.y) & 1u) << 3 | (q.y & 1u) << 2 | ((q.x ^ q.y) & 2u) | ((q.y & 2u) >> 1);
    const float jitter = (float(b) + 0.5) / 16.0;

    const vec4 mx = vec4(p.f[13], p.f[14], p.f[15], p.f[16]);
    const vec4 my = vec4(p.f[17], p.f[18], p.f[19], p.f[20]);
    const vec4 mz = vec4(p.f[21], p.f[22], p.f[23], p.f[24]);
    float lit = 0.0;
    float through = 1.0;
    float from_sun = 0.0;
    float from_all = 0.0;
    float t0 = 0.0;
    float banks = 0.5;
    for (int i = 0; i < kSteps; ++i) {
        const float s1 = float(i + 1) / float(kSteps);
        const float t1 = reach * s1 * sqrt(s1);
        const float step_by = t1 - t0;
        const vec3 at = dir * (t0 + jitter * step_by);
        const vec4 h = vec4(at, 1.0);
        const vec3 place = vec3(dot(mx, h), dot(my, h), dot(mz, h));
        float sun = 1.0;
        if (all(greaterThan(place.xy, vec2(0.0))) && all(lessThan(place.xy, vec2(1.0)))) {
            sun = textureLod(sun_map, place, 0.0);
        }
        const float away = t0 + 0.5 * step_by;
        sun = mix(sun, 1.0, smoothstep(0.85 * kReach, kReach, away));
        lit += sun * step_by;

        const vec3 world = at + camera;
        // Banks, larger ones drifting with smaller ones rolling through them. Found at every
        // other step and kept for the next (half the noise's cost, the march's largest): the
        // banks are tens of metres across, and the 4x4 filter averages what this changes.
        if ((i & 1) == 0) {
            const vec3 wind = time * vec3(62.0, 34.0, 0.0);
            const vec3 mid = camera + dir * (t0 + step_by);
            banks = Noise((mid - wind) * vec3(0.00045, 0.00045, 0.0011));
            banks = 0.62 * banks +
                    0.38 * (away < 9000.0 ? Noise((mid - 1.7 * wind + vec3(0, 0, 20.0 * time)) *
                                                  vec3(0.0016, 0.0016, 0.0026))
                                          : 0.5);
        }
        const float low = exp(-max(world.z, 0.0) * (1.0 / 4200.0));
        // Rain fills the air: thicker, and more even than the banks of a dry day.
        const float rain = p.f[30];
        const float bank = mix(0.25 + 1.9 * smoothstep(0.30, 0.78, banks), 0.9 + 0.6 * banks, 0.6 * rain);
        const float density = p.f[29] * (1.0 + 2.2 * rain) * (0.22 + 0.78 * low) * bank;
        // Thin right at the camera: a bank crossing it would flash.
        const float took = 1.0 - exp(-density * step_by * smoothstep(0.0, 900.0, away));
        from_sun += through * took * sun;
        from_all += through * took;
        through *= 1.0 - took;
        t0 = t1;
    }
    o = vec4(lit / max(reach, 1.0), from_sun, from_all, distance);
}
