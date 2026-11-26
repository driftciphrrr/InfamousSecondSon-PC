// SPDX-FileCopyrightText: Copyright 2026 InfamousSecondSon-PC
// SPDX-License-Identifier: GPL-2.0-or-later

// The sparks of sparks.comp, added to the scene before the game's sprites are laid over it.
#version 460

layout(set = 0, binding = 6) uniform sampler2D scene_depth;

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

layout(location = 0) in vec2 across;
layout(location = 1) flat in vec3 colour;
layout(location = 2) flat in vec4 shape;

layout(location = 0) out vec4 frag_color;

void main() {
    const float there = texelFetch(scene_depth, ivec2(gl_FragCoord.xy), 0).x;
    const float front = 1.0 / (p.depth_scale * there + p.depth_bias) -
                        1.0 / (p.depth_scale * gl_FragCoord.z + p.depth_bias);
    if (front <= 0.0) {
        discard;
    }
    // A capsule: the distance to the streak's line.
    const float over = max(abs(across.y) - shape.y, 0.0);
    const float d2 = across.x * across.x + over * over;
    float light = (exp(-d2 * 2.2) + 0.35 * exp(-d2 * 0.8)) * smoothstep(4.8, 3.2, d2);
    // Brightest at its head.
    light *= mix(1.0, smoothstep(-1.2, 1.0, across.y / (shape.y + 1.0)), min(shape.y, 1.0));
    const vec4 v = vec4(colour * light * clamp(front * 0.25, 0.0, 1.0), 0.0);
    const uint map = p.export_map;
    frag_color = vec4(v[map & 3u], v[(map >> 8) & 3u], v[(map >> 16) & 3u], v[(map >> 24) & 3u]);
}
