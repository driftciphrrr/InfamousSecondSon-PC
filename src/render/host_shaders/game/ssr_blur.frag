// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#version 450

// The reflections' blur (game ps 0xd5da1f3b, P449 and P450: one direction each, from the
// constants), made natively: nine point taps, one texel step apart, of a Gaussian.

layout(set = 0, binding = 0) uniform sampler2D src;

layout(push_constant) uniform Params {
    // [0] the export map; [1..2] 1 / the target's size; [3..4] the step (constants 18, 19).
    float f[5];
} p;
#define MAP 0

layout(location = 0) out vec4 frag_color;

float Keep(float x) {
    return (isnan(x) || isinf(x)) ? x : clamp(x, -65504.0, 65504.0);
}

/// Writes v through the colour buffer's export swizzle.
void Export(vec4 v) {
    const uint map = floatBitsToUint(p.f[MAP]);
    const vec4 k = vec4(Keep(v.x), Keep(v.y), Keep(v.z), Keep(v.w));
    frag_color = vec4(k[map & 3u], k[(map >> 8) & 3u], k[(map >> 16) & 3u], k[(map >> 24) & 3u]);
}

vec4 At(vec2 uv) {
    return textureLod(src, uv, 0.0);
}

void main() {
    const vec2 uv = gl_FragCoord.xy * vec2(p.f[1], p.f[2]);
    const vec2 s = vec2(p.f[3], p.f[4]);
    precise vec4 sum = 0.07105 * At(uv);
    sum = At(s * -3.0 + uv) * 0.00962 + sum;
    sum = At(-2.0 * s + uv) * 0.02921 + sum;
    sum = At(uv - s) * 0.0569 + sum;
    sum = At(s + uv) * 0.0569 + sum;
    sum = At(2.0 * s + uv) * 0.02921 + sum;
    sum = At(s * 3.0 + uv) * 0.00962 + sum;
    sum = (At(-4.0 * s + uv) + At(4.0 * s + uv)) * 0.00203 + sum;
    Export(3.7513602 * sum);
}
