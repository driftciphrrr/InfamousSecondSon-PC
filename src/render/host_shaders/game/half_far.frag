// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#version 450

// The half-size scene for the depth of field (game ps 0x3bc5b0b1, P480), made natively: each
// pixel averages its 2x2 full-size texels, each weighted by how far it lies (a ramp of the
// linear depth from the game's buffer), and keeps the weights' sum in alpha.

layout(set = 0, binding = 0) uniform sampler2D depth;
layout(set = 0, binding = 1) uniform sampler2D scene;

layout(push_constant) uniform Params {
    // [0] the export map; [1..4] buffer 0, dwords 0, 1, 4, 5.
    float f[5];
} p;

layout(location = 0) out vec4 frag_color;

float Keep(float x) {
    return (isnan(x) || isinf(x)) ? x : clamp(x, -65504.0, 65504.0);
}

float Weight(ivec2 at, float start) {
    precise float lin = p.f[4] * texelFetch(depth, at, 0).x + p.f[3];
    precise float w = p.f[2] * (1.0 / lin) + (-start);
    return clamp(w, 0.0, 1.0);
}

void main() {
    precise float fy = 2.0 * gl_FragCoord.y;
    precise float fx = 2.0 * gl_FragCoord.x;
    const int y = int(fy);
    const int x = int(fx);
    precise float start = p.f[1] * p.f[2];
    const ivec2 a = ivec2(x, y);
    const ivec2 b = ivec2(x - 1, y);
    const ivec2 c = ivec2(x, y - 1);
    const ivec2 d = ivec2(x - 1, y - 1);
    const float wa = Weight(a, start);
    const float wb = Weight(b, start);
    const float wc = Weight(c, start);
    const float wd = Weight(d, start);
    const vec3 ca = texelFetch(scene, a, 0).xyz;
    const vec3 cb = texelFetch(scene, b, 0).xyz;
    const vec3 cc = texelFetch(scene, c, 0).xyz;
    const vec3 cd = texelFetch(scene, d, 0).xyz;
    precise float total = 9.9999997473787516355514526367188e-05 + (((wa + wb) + wc) + wd);
    const float inv = 1.0 / total;
    precise float r = inv * (wd * cd.x + (wc * cc.x + (wb * cb.x + ca.x * wa)));
    precise float g = inv * (wd * cd.y + (wc * cc.y + (wb * cb.y + ca.y * wa)));
    precise float bl = inv * (wd * cd.z + (wc * cc.z + (wb * cb.z + ca.z * wa)));
    // The game's shader exports R, G, B, the weights' sum; the export map orders them.
    const vec4 o = vec4(Keep(r), Keep(g), Keep(bl), Keep(total));
    const uint map = floatBitsToUint(p.f[0]);
    frag_color = vec4(o[map & 3u], o[(map >> 8) & 3u], o[(map >> 16) & 3u], o[(map >> 24) & 3u]);
}
