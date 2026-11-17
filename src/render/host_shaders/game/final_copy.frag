// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#version 450

// The picture's bilinear scale to the output (game ps 0x529286b5, P525), made natively:
// through linear light and back with the sRGB curves, alpha 1. docs/native/anti_aliasing.md.

layout(set = 0, binding = 0) uniform sampler2D picture;

layout(push_constant) uniform Params {
    // [0..1] 1 / the target's size; [2] the export map.
    float f[3];
} p;

layout(location = 0) out vec4 frag_color;

float Keep(float x) {
    return (isnan(x) || isinf(x)) ? x : clamp(x, -65504.0, 65504.0);
}

float ToLinear(float c) {
    precise float scaled = (c + 0.054999999701976776123046875) * 0.947867333889007568359375;
    precise float dark = c * 0.077399380505084991455078125;
    return c > 0.040449999272823333740234375 ? pow(scaled, 2.400000095367431640625) : dark;
}

float ToSrgb(float c) {
    precise float dark = 12.9200000762939453125 * c;
    precise float e = 0.4166666567325592041015625 * log2(abs(c));
    return 0.003130800090730190277099609375 >= c
               ? dark
               : fma(1.05499994754791259765625, exp2(e), -0.054999999701976776123046875);
}

void main() {
    const vec2 uv = gl_FragCoord.xy * vec2(p.f[0], p.f[1]);
    const vec3 c =
        texture(picture, vec2(uintBitsToFloat(floatBitsToUint(uv.x) & 0xfffffffeu), uv.y)).xyz;
    // The game's shader exports R, G, B, 1; the export map puts them in the target's order.
    const vec4 o = vec4(Keep(ToSrgb(ToLinear(c.x))), Keep(ToSrgb(ToLinear(c.y))),
                        Keep(ToSrgb(ToLinear(c.z))), 1.0);
    const uint map = floatBitsToUint(p.f[2]);
    frag_color = vec4(o[map & 3u], o[(map >> 8) & 3u], o[(map >> 16) & 3u], o[(map >> 24) & 3u]);
}
