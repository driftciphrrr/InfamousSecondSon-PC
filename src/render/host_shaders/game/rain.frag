// SPDX-FileCopyrightText: Copyright 2026 InfamousSecondSon-PC
// SPDX-License-Identifier: GPL-2.0-or-later

// Rain falling between the camera and the scene: sheets of streaks on cylinders around the
// camera, each behind the depth or under a roof (the game's rain map) left out. Laid over the
// scene before the motion vectors are made. The game's own drops (sprites of the particle draw)
// are only near the camera; this fills the distance. docs/native/effects.md.
#version 450

layout(set = 0, binding = 0) uniform sampler2D depth;
layout(set = 0, binding = 1) uniform sampler2DShadow rain_map;
layout(set = 0, binding = 2) uniform sampler2DArray sky;

layout(push_constant) uniform Params {
    // [0..1] 1 / the target's size; [2..4] the ray at the top left corner, one unit of depth long,
    // [5..7] what it changes by across and [8..10] down the screen; [11..12] 1 / depth's bias and
    // scale; [13..15] the rain map's scale, [16..18] and offset, from the camera; [19] strength;
    // [20] seconds; [21..23] the camera; [24] the export map.
    float f[25];
} p;

layout(location = 0) out vec4 frag_color;

vec3 V(uint i) {
    return vec3(p.f[i], p.f[i + 1u], p.f[i + 2u]);
}

float Hash(vec2 at) {
    uvec2 q = uvec2(ivec2(at)) * uvec2(1597334673u, 3812015801u);
    uint n = (q.x ^ q.y) * 1597334673u;
    n ^= n >> 15;
    n *= 2246822519u;
    n ^= n >> 13;
    return float(n & 0xffffffu) * (1.0 / 16777215.0);
}

vec3 Sky(vec3 n) {
    const vec3 a = abs(n);
    const bool z = a.z >= a.x && a.z >= a.y;
    const bool y = a.y >= a.x;
    const float ma = 0.5 / max(z ? a.z : (y ? a.y : a.x), 1e-6);
    const float s = z ? (n.z < 0.0 ? -n.x : n.x) : (y ? n.x : (n.x < 0.0 ? n.z : -n.z));
    const float t = z ? -n.y : (y ? (n.y < 0.0 ? -n.z : n.z) : -n.y);
    const float face = z ? (n.z < 0.0 ? 5.0 : 4.0) : (y ? (n.y < 0.0 ? 3.0 : 2.0) : float(n.x < 0.0));
    return textureLod(sky, vec3(s * ma + 0.5, t * ma + 0.5, face), 0.0).rgb;
}

void main() {
    const vec2 uv = gl_FragCoord.xy * vec2(p.f[0], p.f[1]);
    const vec3 ray = V(2u) + V(5u) * uv.x + V(8u) * uv.y;
    const float level = length(ray.xy);
    const float len = length(ray);
    // Nearly straight up or down the sheets have no width.
    const float steep = smoothstep(0.25, 0.5, level / len);
    const float there = 1.0 / (p.f[12] * textureLod(depth, uv, 0.0).x + p.f[11]);
    const float pixel_angle = length(V(5u)) * p.f[0];
    const float time = p.f[20];
    const float strength = p.f[19];

    float sum = 0.0;
    const int kSheets = 7;
    float radius = 130.0;
    for (int i = 0; i < kSheets; ++i, radius *= 1.75) {
        const float t = radius / max(level, 1e-4);
        if (t >= there) {
            break;
        }
        const vec3 at = ray * t;
        const float id = float(i);
        // Blown a little aside, one way for the whole world.
        const float height = at.z + p.f[23];
        const vec2 blown = at.xy - vec2(0.055, -0.03) * at.z;
        // As wide as a pixel at least, the dimmer for it.
        const float pixel = pixel_angle * t;
        const float thin = 0.09 + 0.05 * id;
        const float width = max(thin, 0.55 * pixel);
        const float cell = 5.0 + 2.5 * id + 3.0 * pixel;
        const float across = atan(blown.y, blown.x) * radius / cell + 37.0 * id;
        const float column = floor(across);
        const float h0 = Hash(vec2(column, id * 13.0 + 1.0));
        const float h1 = Hash(vec2(column, id * 13.0 + 2.0));
        const float fall = 820.0 + 160.0 * h0;
        const float period = 190.0 + 130.0 * h1;
        const float along = (height + time * fall) / period + h0 * 19.0;
        const float row = floor(along);
        const vec2 key = vec2(column + row * 71.0, row + id * 907.0);
        if (Hash(key) > 0.55 * strength) {
            continue;
        }
        const float f = along - row;
        // As long as it falls while the shutter is open.
        const float streak = (18.0 + 24.0 * Hash(key + 5.0) + 2.0 * pixel) / period;
        const float tail = smoothstep(0.0, 0.2 * streak, f) * (1.0 - smoothstep(0.35 * streak, streak, f));
        const float x = (across - column - 0.25 - 0.5 * Hash(key + 9.0)) * cell / width;
        const float line = exp(-x * x * 1.4) * tail;
        if (line < 0.01) {
            continue;
        }
        // Under a roof, or passing into what is behind it.
        const vec3 m = at * V(13u) + V(16u);
        float open = 1.0;
        if (all(greaterThan(m.xy, vec2(0.0))) && all(lessThan(m.xy, vec2(1.0)))) {
            open = textureLod(rain_map, vec3(m.xy, m.z), 0.0);
        }
        open *= clamp((there - t) / (0.05 * t + 5.0), 0.0, 1.0);
        sum += line * open * min(1.0, thin / width + 0.12) * (0.65 + 0.35 * Hash(key + 3.0)) *
               (1.0 - 0.07 * id);
    }
    const float cover = min(sum * 0.10, 0.16) * steep;
    if (cover < 0.0015) {
        discard;
    }
    // A drop shows the sky, upside down.
    const vec3 light = Sky(normalize(vec3(ray.xy, 0.5 * level + abs(ray.z)))) * 0.85;
    const vec4 o = vec4(light, 0.0);
    const uint map = floatBitsToUint(p.f[24]);
    frag_color = vec4(o[map & 3u], o[(map >> 8) & 3u], o[(map >> 16) & 3u], cover);
}
