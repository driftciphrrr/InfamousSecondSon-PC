// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#version 450

// The post chain's copy (game ps 0xbb06bcb3), made natively: one sample of the source at the
// pixel, point or bilinear as the game's sampler is. It halves the bloom chain level by level
// and copies the frame and its luma for the next frame's anti-aliasing.

layout(set = 0, binding = 0) uniform sampler2D src;

layout(push_constant) uniform Params {
    // [0..1] 1 / the target's size; [2] the export map (4 x 8 bits).
    float f[3];
} p;

layout(location = 0) out vec4 frag_color;

float Keep(float x) {
    return (isnan(x) || isinf(x)) ? x : clamp(x, -65504.0, 65504.0);
}

void main() {
    const vec2 uv = gl_FragCoord.xy * vec2(p.f[0], p.f[1]);
    const vec4 c = texture(src, vec2(uintBitsToFloat(floatBitsToUint(uv.x) & ~1u), uv.y));
    const vec4 v = vec4(Keep(c.r), Keep(c.g), Keep(c.b), Keep(c.a));
    const uint map = floatBitsToUint(p.f[2]);
    frag_color = vec4(v[map & 3u], v[(map >> 8) & 3u], v[(map >> 16) & 3u], v[(map >> 24) & 3u]);
}
