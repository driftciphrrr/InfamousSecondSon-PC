// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#version 450

// The camera's motion vectors from the depth (game ps 0x2bb2320e, P478), made natively: each
// pixel's texcoord and depth through the 3x4 matrix of the game's buffer, the texcoord minus
// the projected position.

layout(set = 0, binding = 0) uniform sampler2D depth; // point

layout(push_constant) uniform Params {
    // [0..1] 1 / the target's size; [2..13] the matrix's rows (buffer 0, dwords 0-11).
    float f[14];
} p;

layout(location = 0) out vec4 frag_color;

float Keep(float x) {
    return (isnan(x) || isinf(x)) ? x : clamp(x, -65504.0, 65504.0);
}

float M(uint i) {
    return p.f[2u + i];
}

void main() {
    const vec2 uv = gl_FragCoord.xy * vec2(p.f[0], p.f[1]);
    const float u = uv.x;
    const float v = uv.y;
    const float d = textureLod(depth, uv, 0.0).x;
    precise float x = M(3u) + (M(2u) * d + (M(1u) * v + M(0u) * u));
    precise float y = M(7u) + (M(6u) * d + (M(5u) * v + M(4u) * u));
    precise float w = M(10u) * d + (M(9u) * v + (M(8u) * u + M(11u)));
    const float inv = 1.0 / w;
    precise float mx = x * (-inv) + u;
    precise float my = y * (-inv) + v;
    frag_color = vec4(Keep(mx), Keep(my), 0.0, 0.0);
}
