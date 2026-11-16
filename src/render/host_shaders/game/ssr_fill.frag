// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#version 450

// The reflections' hole fill (game ps 0xdac9874d, P448), made natively: the average of the
// traced reflections two texels each way along the row and column, weighted by each one's
// alpha and by how much farther its surface is than this pixel's; mixed with this pixel's own
// reflection by its alpha (times 10).

layout(set = 0, binding = 0) uniform sampler2D quarter_frame; // a: signed depth (ssr_quarter).
layout(set = 0, binding = 1) uniform sampler2D traced;        // a: confidence (P446).

layout(push_constant) uniform Params {
    // [0] the export map; [1] bias, [2] scale of the linear depth (constants 13, 14).
    float f[3];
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

float Lin(ivec2 at) {
    precise float l = p.f[2] * abs(texelFetch(quarter_frame, at, 0).w) + p.f[1];
    return 1.0 / l;
}

void main() {
    const ivec2 c = ivec2(int(-0.5 + gl_FragCoord.x), int(-0.5 + gl_FragCoord.y));
    precise float l0 = abs(texelFetch(quarter_frame, c, 0).w) * p.f[2] + p.f[1];
    const float base = 1.0 / l0;
    const ivec2 taps[8] = ivec2[](ivec2(-2, 0), ivec2(-1, 0), ivec2(1, 0), ivec2(2, 0),
                                  ivec2(0, -2), ivec2(0, -1), ivec2(0, 1), ivec2(0, 2));
    precise vec4 sum = vec4(0.0);
    precise float weights = 0.0;
    for (int i = 0; i < 8; ++i) {
        const ivec2 at = c + taps[i];
        const vec4 r = texelFetch(traced, at, 0);
        precise float k = clamp(0.005 * (Lin(at) - base) + -1.0, 0.0, 1.0);
        precise float w = r.w * k;
        sum = w * r + sum;
        weights = w + weights;
    }
    const float inv = 1.0 / max(1e-5, weights);
    const vec4 own = texelFetch(traced, c, 0);
    const float t = clamp(10.0 * own.w, 0.0, 1.0);
    precise vec4 avg = inv * sum;
    precise vec4 v = t * (-inv * sum + own) + avg;
    Export(v);
}
