// SPDX-FileCopyrightText: Copyright 2026 InfamousSecondSon-PC
// SPDX-License-Identifier: GPL-2.0-or-later

// Draws the sparks of sparks.comp: a quad each, drawn out along the way it moved.
#version 460

struct Spark {
    vec4 place;
    vec4 speed;
    vec4 colour;
};

layout(set = 0, binding = 0, std430) readonly buffer Sparks { Spark sparks[]; };
layout(set = 0, binding = 1, std430) readonly buffer View { float view[]; };

// sparks.comp's block.
layout(push_constant) uniform Params {
    float time;
    float dt;
    uint mode;
    uint base;
    uint view_at;
    uint particles_at;
    uint list_at;
    uint materials_at;
    uint args_at;
    uint per_particle;
    uint seed;
    uint export_map;
    float depth_bias;
    float depth_scale;
    vec2 target;
    vec4 sun;
} p;

layout(location = 0) out vec2 across;     // Across and along, in widths, 0 at the middle.
layout(location = 1) flat out vec3 colour;
layout(location = 2) flat out vec4 shape; // x kind, y half the streak's line in widths.

float V(uint i) {
    return view[p.view_at + i];
}
vec4 Clip(vec3 w) {
    return vec4(V(0u), V(1u), V(2u), V(3u)) * w.x + vec4(V(4u), V(5u), V(6u), V(7u)) * w.y +
           vec4(V(8u), V(9u), V(10u), V(11u)) * w.z + vec4(V(12u), V(13u), V(14u), V(15u));
}

/// A flame's colour by how hot it is, 0..1.
vec3 Flame(float heat) {
    const vec3 a = mix(vec3(1.0, 0.075, 0.008), vec3(1.0, 0.27, 0.035), smoothstep(0.0, 0.4, heat));
    const vec3 b = mix(a, vec3(1.0, 0.56, 0.16), smoothstep(0.35, 0.7, heat));
    return mix(b, vec3(1.0, 0.86, 0.56), smoothstep(0.7, 1.0, heat));
}

void main() {
    gl_Position = vec4(2.0, 2.0, 2.0, 1.0);
    across = vec2(0.0);
    colour = vec3(0.0);
    shape = vec4(0.0);
    const Spark s = sparks[gl_VertexIndex / 6];
    if (s.place.w <= 0.0) {
        return;
    }
    const uint corner = uint(gl_VertexIndex % 6);
    const uint kind = min(uint(s.colour.w), 3u);
    const float own = fract(s.colour.w);
    const float left = clamp(s.place.w / max(s.speed.w, 1e-3), 0.0, 1.0);

    // Half its width, and the seconds it is drawn out over.
    const float sizes[4] = float[](0.65, 0.5, 0.45, 0.6);
    const float trails[4] = float[](0.020, 0.022, 0.012, 0.016);
    const float radius = sizes[kind] * (0.6 + 0.9 * own * own);
    const vec3 at = s.place.xyz;
    const vec4 c0 = Clip(at);
    const vec4 c1 = Clip(at - s.speed.xyz * trails[kind]);
    if (c0.w < 15.0 || c1.w < 15.0) {
        return;
    }
    const vec2 half_target = 0.5 * p.target;
    const vec2 s0 = c0.xy / c0.w * half_target;
    const vec2 s1 = c1.xy / c1.w * half_target;
    // World units to pixels, by the matrix's own scale across the screen.
    const float per_unit = length(vec3(V(0u), V(4u), V(8u))) * half_target.x / c0.w;
    // At least about a pixel: thinner it would shimmer, so dimmer in place of thinner.
    const float least = 0.75 * p.target.y / 1080.0 + 0.1;
    float pixels = radius * per_unit;
    float dim = min(pixels / least, 1.0);
    dim *= dim;
    // Nor larger than a spark looks: what is at the lens fades.
    pixels = clamp(pixels, least, 4.5 * p.target.y / 720.0);
    dim *= smoothstep(60.0, 260.0, c0.w);
    vec2 along = s0 - s1;
    const float run = length(along);
    along = run > 0.01 ? along / run : vec2(1.0, 0.0);
    const vec2 side = vec2(-along.y, along.x);
    const vec2 corners[6] =
        vec2[](vec2(-1, -1), vec2(1, -1), vec2(1, 1), vec2(-1, -1), vec2(1, 1), vec2(-1, 1));
    const vec2 q = corners[corner];
    const float reach = 2.2; // Room for the soft edge.
    const vec2 end = q.y > 0.0 ? s0 : s1;
    const vec2 place = end + (side * q.x + along * q.y) * pixels * reach;
    const float half_line = run / (2.0 * pixels);
    gl_Position = vec4(place / half_target * c0.w, c0.z, c0.w);
    across = vec2(q.x * reach, q.y * (reach + half_line));
    shape = vec4(float(kind), half_line, 0.0, 0.0);

    vec3 c = s.colour.rgb;
    if (kind == 0u) {
        const float heat = left * left * (0.75 + 0.35 * own);
        const float flicker = 0.7 + 0.45 * sin(p.time * (14.0 + 17.0 * own) + own * 50.0);
        c = Flame(heat) * (0.25 + 3.6 * heat) * flicker * smoothstep(0.0, 0.12, left);
    } else if (kind == 1u) {
        c = mix(c, vec3(1.0, 0.9, 0.75), 0.65 * left) * 7.0 * left;
    } else if (kind == 2u) {
        const float twinkle = 0.65 + 0.6 * sin(p.time * (19.0 + 23.0 * own) + own * 80.0);
        c = mix(c, vec3(1.0), 0.20 * twinkle) * 2.2 * twinkle * smoothstep(0.0, 0.35, left);
    } else {
        c *= 0.35 * smoothstep(0.0, 0.2, left);
    }
    // A longer streak spreads the same light.
    colour = max(c, vec3(0.0)) * dim * smoothstep(7000.0, 4000.0, c0.w) / (1.0 + 0.25 * half_line);
}
