// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#version 450

// Motion blur, step 1 (game ps 0xa0b195ed), made natively: the full-size motion vectors to a
// half-size velocity buffer, scaled by the game's strength, stronger toward the edges of the
// screen and no longer than 0.02 of it.

layout(set = 0, binding = 0) uniform sampler2D velocity; // Full size, bilinear.

layout(push_constant) uniform Params {
    // [0..1] 1 / the target's size; [2] the export map (4 x 8 bits); [3] the strength.
    float f[4];
} p;

layout(location = 0) out vec4 frag_color;

float Keep(float x) {
    return (isnan(x) || isinf(x)) ? x : clamp(x, -65504.0, 65504.0);
}

void main() {
    const vec2 uv = gl_FragCoord.xy * vec2(p.f[0], p.f[1]);
    const vec2 v = textureLod(velocity, uv, 0.0).xy;
    const float edge = clamp(0.5 + length(uv - 0.5), 0.0, 1.0);
    vec2 mv = v * p.f[3] * edge;
    mv *= clamp(0.02 / max(1e-8, length(mv)), 0.0, 1.0);
    const vec4 o = vec4(Keep(mv.x), Keep(mv.y), 0.0, 1.0);
    const uint map = floatBitsToUint(p.f[2]);
    frag_color = vec4(o[map & 3u], o[(map >> 8) & 3u], o[(map >> 16) & 3u], o[(map >> 24) & 3u]);
}
