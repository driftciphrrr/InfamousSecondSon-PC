// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#version 450

// The reflections' quarter-size frame (game ps 0x1bb30935, P445), made natively: a bilinear 2x2
// of the half-size frame whose side weights are lowered by linear depth difference from the
// nearest texel's (sky texels, |depth| under 1e-5, left out). Alpha: the nearest texel's.

layout(set = 0, binding = 0) uniform sampler2D half_frame; // a: signed depth (ssr_half).

layout(push_constant) uniform Params {
    // [0] the export map; [1] bias, [2] scale of the linear depth (constants 0, 1); [3] the
    // source's size over the target's (constant 4).
    float f[4];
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
    return (-1e-5 < -abs(d)) ? 0.0 : 1.0;
}

void main() {
    precise float px = p.f[3] * gl_FragCoord.x + -0.5;
    precise float py = p.f[3] * gl_FragCoord.y + -0.5;
    const int x0 = int(px);
    const int y0 = int(py);
    const float fx = fract(px);
    const float fy = fract(py);
    const float bias = p.f[1];
    const float scale = p.f[2];
    const vec4 c00 = texelFetch(half_frame, ivec2(x0, y0), 0);
    const vec4 c10 = texelFetch(half_frame, ivec2(x0 + 1, y0), 0);
    const vec4 c01 = texelFetch(half_frame, ivec2(x0, y0 + 1), 0);
    const vec4 c11 = texelFetch(half_frame, ivec2(x0 + 1, y0 + 1), 0);

    precise float b00 = (1.0 - fy) * (1.0 - fx);
    precise float b10 = (1.0 - fy) * fx;
    precise float b01 = fy * (1.0 - fx);
    precise float b11 = fy * fx;
    precise float l00 = abs(c00.w) * scale + bias;
    const float base = 1.0 / l00;
    precise float l10 = scale * abs(c10.w) + bias;
    precise float l01 = scale * abs(c01.w) + bias;
    precise float l11 = scale * abs(c11.w) + bias;
    precise float w00 = b00 * Valid(c00.w);
    precise float w10 = Valid(c10.w) * (clamp(0.01 * abs((1.0 / l10) - base), 0.0, 1.0) * -b10 + b10);
    precise float w01 = (clamp(0.01 * abs((1.0 / l01) - base), 0.0, 1.0) * -b01 + b01) * Valid(c01.w);
    precise float w11 = (clamp(0.01 * abs((1.0 / l11) - base), 0.0, 1.0) * -b11 + b11) * Valid(c11.w);

    precise vec3 sum = c00.xyz * w00;
    sum = w10 * c10.xyz + sum;
    sum = w01 * c01.xyz + sum;
    sum = w11 * c11.xyz + sum;
    precise float weights = ((w10 + w00) + w01) + w11;
    const float inv = 1.0 / (1e-5 + weights);
    Export(vec4(inv * sum, c00.w));
}
