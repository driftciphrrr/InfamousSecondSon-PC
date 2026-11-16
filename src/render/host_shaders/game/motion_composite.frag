// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#version 450

// Motion blur, step 4 (game ps 0x5acb9dad), made natively: the half-size blurred frame laid
// over the full-size one where things move (alpha blended by the pipeline: SrcAlpha /
// OneMinusSrcAlpha, alpha written 0), fading in between 0.001 and 0.01 of the screen.

layout(set = 0, binding = 0) uniform sampler2D velocity; // Full size, point.
layout(set = 0, binding = 1) uniform sampler2D blurred;  // Half size, bilinear.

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
    const vec2 coord = vec2(uintBitsToFloat(floatBitsToUint(uv.x) & ~1u), uv.y);
    const vec3 c = texture(blurred, coord).rgb;
    const vec2 v = texture(velocity, coord).xy;
    const float edge = clamp(0.5 + length(uv - 0.5), 0.0, 1.0);
    vec2 mv = v * p.f[3] * edge;
    mv *= clamp(0.02 / max(1e-8, length(mv)), 0.0, 1.0);
    const float s = clamp(111.111115 * sqrt(1e-8 + dot(mv, mv)) - 0.11111112, 0.0, 1.0);
    const float alpha = s * s * (3.0 - 2.0 * s);
    const vec4 o = vec4(Keep(c.r), Keep(c.g), Keep(c.b), Keep(alpha));
    const uint map = floatBitsToUint(p.f[2]);
    frag_color = vec4(o[map & 3u], o[(map >> 8) & 3u], o[(map >> 16) & 3u], o[(map >> 24) & 3u]);
}
