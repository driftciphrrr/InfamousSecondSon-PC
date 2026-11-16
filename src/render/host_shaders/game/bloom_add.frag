// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#version 450

// Bloom onto the frame (game ps 0xa291d5b2), made natively: the blurred bloom times the lens
// dirt texture, scaled by the bloom strength and a radial mask, added to the full-size frame
// (the pipeline blends One + One, alpha written 0).

layout(set = 0, binding = 0) uniform sampler2D dirt;  // Bilinear, clamp, mipmapped.
layout(set = 0, binding = 1) uniform sampler2D bloom; // Bilinear, transparent black border.

layout(push_constant) uniform Params {
    // [0..1] 1 / the target's size; [2] the export map (4 x 8 bits);
    // [3] strength (c0); [4..5] mask scale (c4, c5); [6..7] mask slope and offset (c6, c7).
    float f[8];
} p;

layout(location = 0) out vec4 frag_color;

float Keep(float x) {
    return (isnan(x) || isinf(x)) ? x : clamp(x, -65504.0, 65504.0);
}

void main() {
    const vec2 uv = gl_FragCoord.xy * vec2(p.f[0], p.f[1]);
    const vec2 coord = vec2(uintBitsToFloat(floatBitsToUint(uv.x) & ~1u), uv.y);
    const vec3 d = texture(dirt, coord).rgb;
    const vec3 b = texture(bloom, coord).rgb;
    const float mask = p.f[3] * clamp(p.f[6] * length((uv - 0.5) * vec2(p.f[4], p.f[5])) + p.f[7], 0.0, 1.0);
    const vec3 c = d * b * mask;
    const vec4 v = vec4(Keep(c.r), Keep(c.g), Keep(c.b), 0.0);
    const uint map = floatBitsToUint(p.f[2]);
    frag_color = vec4(v[map & 3u], v[(map >> 8) & 3u], v[(map >> 16) & 3u], v[(map >> 24) & 3u]);
}
