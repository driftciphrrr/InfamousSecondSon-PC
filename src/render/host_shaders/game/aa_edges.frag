// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#version 450

// The anti-aliasing's edge detection (game ps 0xabc3c768, P514's first draw), made natively. A
// pixel has an edge on its left (top) where its colour differs from that neighbour's by 0.1 or
// more in some channel, unless a difference at least twice as large lies around it (right,
// below, two to the left, two above). Pixels without an edge are left as they were.
// docs/native/anti_aliasing.md.

// The tonemapped picture, point sampled.
layout(set = 0, binding = 0) uniform sampler2D colour;

layout(push_constant) uniform Params {
    // [0..1] 1 / the target's size; [2] the export map; [3..4] the texel step the vertex shader
    // gets from its buffer (dwords 16, 17).
    float f[5];
} p;

layout(location = 0) out vec4 frag_color;

float Keep(float x) {
    return (isnan(x) || isinf(x)) ? x : clamp(x, -65504.0, 65504.0);
}

// As the game's texcoord on the sample 0 lane: its lowest bit cleared.
float Lane(float x) {
    return uintBitsToFloat(floatBitsToUint(x) & 0xfffffffeu);
}

vec3 At(float x, float y) {
    return texture(colour, vec2(Lane(x), y)).xyz;
}

// The largest difference over the three channels, as the game's shader takes it.
float Delta(vec3 c, vec3 n) {
    precise float dr = c.x - n.x;
    precise float dg = c.y - n.y;
    precise float db = c.z - n.z;
    return max(abs(db), max(abs(dr), abs(dg)));
}

void main() {
    const vec2 uv = gl_FragCoord.xy * vec2(p.f[0], p.f[1]);
    const float dx = p.f[3];
    const float dy = p.f[4];
    // The neighbours' texcoords, as the vertex shader makes them.
    precise float left_x = (-1.0) * dx + uv.x;
    precise float top_y = uv.y - dy;
    precise float right_x = dx + uv.x;
    precise float below_y = dy + uv.y;
    precise float left2_x = (-2.0) * dx + uv.x;
    precise float top2_y = (-2.0) * dy + uv.y;

    const vec3 here = At(uv.x, uv.y);
    const float d_left = Delta(here, At(left_x, uv.y));
    const float d_top = Delta(here, At(uv.x, top_y));
    const float e_left = float(0.100000001490116119384765625 <= d_left);
    const float e_top = float(0.100000001490116119384765625 <= d_top);
    if (e_left == -e_top) {
        discard;
    }
    const vec3 right = At(right_x, uv.y);
    const vec3 below = At(uv.x, below_y);
    const vec3 left2 = At(left2_x, uv.y);
    const vec3 top2 = At(uv.x, top2_y);
    precise float r0 = here.x - right.x;
    precise float r1 = here.y - right.y;
    precise float r2 = here.z - right.z;
    precise float b0 = here.x - below.x;
    precise float b1 = here.y - below.y;
    precise float b2 = here.z - below.z;
    precise float l0 = here.x - left2.x;
    precise float l1 = here.y - left2.y;
    precise float l2 = here.z - left2.z;
    precise float t0 = here.x - top2.x;
    precise float t1 = here.y - top2.y;
    precise float t2 = here.z - top2.z;
    // In the game's order (the same value in any order but for NaNs).
    float m = max(max(abs(r0), abs(r1)), abs(r2));
    m = max(max(max(m, abs(b0)), abs(b1)), abs(b2));
    m = max(max(max(m, abs(l0)), abs(l1)), abs(l2));
    m = max(max(m, abs(t0)), abs(t1));
    const float most = max(d_top, max(max(abs(t2), m), d_left));
    precise float twice_left = 2.0 * d_left;
    precise float twice_top = 2.0 * d_top;
    precise float edge_left = e_left * float(twice_left >= most);
    precise float edge_top = e_top * float(twice_top >= most);
    // The game's shader exports left, top, 0, 0; the export map puts them in the target's order.
    const vec4 o = vec4(Keep(edge_left), Keep(edge_top), 0.0, 0.0);
    const uint map = floatBitsToUint(p.f[2]);
    frag_color = vec4(o[map & 3u], o[(map >> 8) & 3u], o[(map >> 16) & 3u], o[(map >> 24) & 3u]);
}
