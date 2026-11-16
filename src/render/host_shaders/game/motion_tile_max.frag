// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#version 450

// Motion blur, step 2 (game ps 0x57128c6d), made natively: each pixel of the tile buffer
// (48x27 at 1080p) takes the longest velocity of its block of the half-size velocity buffer
// (20x20 there). Ties keep the first found, row by row.

layout(set = 0, binding = 0) uniform sampler2D velocity; // Half size, fetched.

layout(push_constant) uniform Params {
    // [0] the block size in texels (as bits); [1] the export map (4 x 8 bits).
    uint u[2];
} p;

layout(location = 0) out vec4 frag_color;

float Keep(float x) {
    return (isnan(x) || isinf(x)) ? x : clamp(x, -65504.0, 65504.0);
}

void main() {
    const int block = int(p.u[0]);
    const ivec2 origin = ivec2(gl_FragCoord.xy) * block;
    vec2 best = vec2(0.0);
    float best_len2 = 0.0;
    for (int y = 0; y < block; ++y) {
        for (int x = 0; x < block; ++x) {
            const vec2 v = texelFetch(velocity, origin + ivec2(x, y), 0).xy;
            const float len2 = dot(v, v);
            if (len2 > best_len2) {
                best_len2 = len2;
                best = v;
            }
        }
    }
    const vec4 o = vec4(Keep(best.x), Keep(best.y), 0.0, 1.0);
    const uint map = p.u[1];
    frag_color = vec4(o[map & 3u], o[(map >> 8) & 3u], o[(map >> 16) & 3u], o[(map >> 24) & 3u]);
}
