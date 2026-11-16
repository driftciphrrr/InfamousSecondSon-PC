// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#version 450

// The half-size linear depth (game ps 0xc5589edb, P422), made natively: one point sample of the
// full-size depth per pixel, 1 / (scale * depth + bias), into an R32 target the ambient
// occlusion reads. Its vertex shader (0xe7376f3c) shifts the texcoords by an offset.

layout(set = 0, binding = 0) uniform sampler2D depth; // Point, clamp.

layout(push_constant) uniform Params {
    // [0..1] 1 / the target's size; [2..3] the vertex shader's texcoord offset;
    // [4] bias, [5] scale (the pixel shader's constants 0 and 1).
    float f[6];
} p;

layout(location = 0) out vec4 frag_color;

float Keep(float x) {
    return (isnan(x) || isinf(x)) ? x : clamp(x, -65504.0, 65504.0);
}

void main() {
    const vec2 uv = gl_FragCoord.xy * vec2(p.f[0], p.f[1]) - vec2(p.f[2], p.f[3]);
    const float d = texture(depth, vec2(uintBitsToFloat(floatBitsToUint(uv.x) & ~1u), uv.y)).x;
    precise float lin = p.f[5] * d;
    lin = lin + p.f[4];
    frag_color = vec4(Keep(1.0 / lin));
}
