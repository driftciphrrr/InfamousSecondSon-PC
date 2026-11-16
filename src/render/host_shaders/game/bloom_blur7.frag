// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#version 450

// The bloom chain's blur (game ps 0x6d29fb0f, vs 0xf836f715), made natively: 7 bilinear taps
// at offsets from the pixel, each scaled by its weight, all four channels summed. The offsets
// and weights are the game's (its vertex shader's constants); one draw blurs across, the next
// down, at each size of the chain (480x270 to 60x33) and into some R8 targets too.

layout(set = 0, binding = 0) uniform sampler2D src;

layout(push_constant) uniform Params {
    // [0..1] 1 / the target's size; [2] the export map (4 x 8 bits, CompMapping::Map);
    // [4 + 3i ..] tap i: offset x, offset y (UV), weight.
    float f[28];
} p;

layout(location = 0) out vec4 frag_color;

float Keep(float x) {
    // As the game's export: finite values clamped to half range, NaN/Inf passed through.
    return (isnan(x) || isinf(x)) ? x : clamp(x, -65504.0, 65504.0);
}

void main() {
    const vec2 uv = gl_FragCoord.xy * vec2(p.f[0], p.f[1]);
    vec4 sum = vec4(0.0);
    for (int i = 0; i < 7; ++i) {
        const vec2 offset = vec2(p.f[4 + 3 * i], p.f[5 + 3 * i]);
        sum += texture(src, uv + offset) * p.f[6 + 3 * i];
    }
    const vec4 v = vec4(Keep(sum.r), Keep(sum.g), Keep(sum.b), Keep(sum.a));
    const uint map = floatBitsToUint(p.f[2]);
    frag_color = vec4(v[map & 3u], v[(map >> 8) & 3u], v[(map >> 16) & 3u], v[(map >> 24) & 3u]);
}
