// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#version 450

// Bloom's bright pass (game ps 0x87ad72dc, vs 0x102f9b6b), made natively: the full-size frame
// to quarter size, keeping what is over a threshold. Four bilinear taps around the pixel; for
// each, how much of it is sky (depth 0, a 2x2 comparison filtered) picks one of five rows of
// (scale, threshold, knee), and each channel gives x^2 * scale / (knee + x) of x = c - threshold.

layout(set = 0, binding = 0) uniform sampler2DShadow depth; // Compare equal, bilinear.
layout(set = 0, binding = 1) uniform sampler2D hdr;         // Bilinear, clamp.

layout(push_constant) uniform Params {
    // [0..1] 1 / the target's size; [2] the export map (4 x 8 bits);
    // [3..10] the four taps' offsets (UV); [11..25] five rows of scale, threshold, knee.
    float f[26];
} p;

layout(location = 0) out vec4 frag_color;

float Keep(float x) {
    return (isnan(x) || isinf(x)) ? x : clamp(x, -65504.0, 65504.0);
}

void main() {
    const vec2 uv = gl_FragCoord.xy * vec2(p.f[0], p.f[1]);
    vec3 sum = vec3(0.0);
    for (int i = 0; i < 4; ++i) {
        const vec2 tap = uv + vec2(p.f[3 + 2 * i], p.f[4 + 2 * i]);
        const vec3 c =
            texture(hdr, vec2(uintBitsToFloat(floatBitsToUint(tap.x) & ~1u), tap.y)).rgb;
        const int row = int(4.0 * textureLod(depth, vec3(tap, 0.0), 0.0));
        const float scale = p.f[11 + 3 * row];
        const float threshold = p.f[12 + 3 * row];
        const float knee = p.f[13 + 3 * row];
        const vec3 x = max(vec3(0.0), c - threshold);
        sum += x * x * (scale / max(vec3(0.001), knee + x));
    }
    const vec3 o = 0.25 * sum;
    const vec4 v = vec4(Keep(o.r), Keep(o.g), Keep(o.b), 0.0);
    const uint map = floatBitsToUint(p.f[2]);
    frag_color = vec4(v[map & 3u], v[(map >> 8) & 3u], v[(map >> 16) & 3u], v[(map >> 24) & 3u]);
}
