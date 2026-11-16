// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#version 450

// The post chain's distance blur composite (game ps 0xf47f183e), made natively: the half-size
// blurred frame is laid over the full-size one, more the further the depth (alpha blended by
// the pipeline: SrcAlpha / OneMinusSrcAlpha, alpha written 0).

layout(set = 0, binding = 0) uniform sampler2D depth_tex; // Point sampled.
layout(set = 0, binding = 1) uniform sampler2D blurred;   // Bilinear, half size.

layout(push_constant) uniform Params {
    // [0..1] 1 / the target's size; [2] the export map (4 x 8 bits, CompMapping::Map);
    // [3..7] the game's constants c0, c1, c2, c4, c5.
    float f[8];
} p;

layout(location = 0) out vec4 frag_color;

float Keep(float x) {
    return (isnan(x) || isinf(x)) ? x : clamp(x, -65504.0, 65504.0);
}

void main() {
    const vec2 uv = gl_FragCoord.xy * vec2(p.f[0], p.f[1]);
    const vec3 colour = textureLod(blurred, uv, 0.0).rgb;
    const float depth = textureLod(depth_tex, uv, 0.0).r;
    const float c0 = p.f[3], c1 = p.f[4], c2 = p.f[5], c4 = p.f[6], c5 = p.f[7];
    // c1 / (c5 d + c4) is the distance; the blur fades in from c0 on, up to c2.
    const float t = clamp(-c0 * c1 + c1 * (1.0 / (c5 * depth + c4)), 0.0, 1.0);
    const vec4 v = vec4(Keep(colour.r), Keep(colour.g), Keep(colour.b), Keep(c2 * t));
    const uint map = floatBitsToUint(p.f[2]);
    frag_color = vec4(v[map & 3u], v[(map >> 8) & 3u], v[(map >> 16) & 3u], v[(map >> 24) & 3u]);
}
