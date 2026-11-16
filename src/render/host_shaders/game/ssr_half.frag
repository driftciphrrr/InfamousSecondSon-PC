// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#version 450

// The reflections' half-size frame (game ps 0xc0edcaf3, P444), made natively: each pixel the
// 2x2 of the lit frame below it, weighted by depth (sky pixels, depth under 1e-5, left out; the
// others by how near their linear depth is to the top-left one's). Alpha: the top-left depth,
// negative unless stencil bit 5 is set.

layout(set = 0, binding = 0) uniform sampler2D depth;
layout(set = 0, binding = 1) uniform usampler2D stencil;
layout(set = 0, binding = 2) uniform sampler2D frame;

layout(push_constant) uniform Params {
    // [0] the export map; [1] bias, [2] scale of the linear depth (constants 0, 1).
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

float Valid(float d) {
    return (-1e-5 < -d) ? 0.0 : 1.0;
}

void main() {
    const int x0 = int(2.0 * gl_FragCoord.x + -1.0);
    const int y0 = int(2.0 * gl_FragCoord.y + -1.0);
    const float bias = p.f[1];
    const float scale = p.f[2];
    const float d00 = texelFetch(depth, ivec2(x0, y0), 0).x;
    const float d10 = texelFetch(depth, ivec2(x0 + 1, y0), 0).x;
    const float d01 = texelFetch(depth, ivec2(x0, y0 + 1), 0).x;
    const float d11 = texelFetch(depth, ivec2(x0 + 1, y0 + 1), 0).x;
    const vec4 c00 = texelFetch(frame, ivec2(x0, y0), 0);
    const vec4 c10 = texelFetch(frame, ivec2(x0 + 1, y0), 0);
    const vec4 c01 = texelFetch(frame, ivec2(x0, y0 + 1), 0);
    const vec4 c11 = texelFetch(frame, ivec2(x0 + 1, y0 + 1), 0);

    precise float l00 = d00 * scale + bias;
    const float base = 1.0 / l00;
    precise float l10 = scale * d10 + bias;
    precise float l01 = scale * d01 + bias;
    precise float l11 = scale * d11 + bias;
    precise float t10 = 0.01 * abs((1.0 / l10) - base);
    precise float t01 = 0.01 * abs((1.0 / l01) - base);
    precise float t11 = 0.01 * abs((1.0 / l11) - base);
    const float v10 = Valid(d10);
    const float v01 = Valid(d01);
    const float v11 = Valid(d11);
    const float w00 = Valid(d00);
    precise float w10 = clamp(t10, 0.0, 1.0) * -v10 + v10;
    precise float w01 = clamp(t01, 0.0, 1.0) * -v01 + v01;
    precise float w11 = clamp(t11, 0.0, 1.0) * -v11 + v11;

    precise vec3 sum = c00.xyz * w00;
    sum = w10 * c10.xyz + sum;
    sum = w01 * c01.xyz + sum;
    sum = w11 * c11.xyz + sum;
    precise float weights = ((w00 + w10) + w01) + w11;
    const float inv = 1.0 / (1e-5 + weights);
    const bool flag = (texelFetch(stencil, ivec2(x0, y0), 0).x & 32u) != 0u;
    Export(vec4(inv * sum, flag ? d00 : -d00));
}
