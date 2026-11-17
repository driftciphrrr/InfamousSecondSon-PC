// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#version 450

// The anti-aliasing's blend with the neighbours (game ps 0x947b9a11, P515), made natively. The
// edge weights P514 left at this pixel and the next pixel right and below say how far toward
// which neighbours to blend; the two colours fetched there are mixed in linear light, and the
// motion vectors with them, whose length goes to the second target. Without any weight the
// pixel is kept as it was. docs/native/anti_aliasing.md.

// The weights (bilinear), the motion vectors (point, bilinear), the colour (point, bilinear):
// the game's three samplers.
layout(set = 0, binding = 0) uniform sampler2D weights;
layout(set = 0, binding = 1) uniform sampler2D motion_point;
layout(set = 0, binding = 2) uniform sampler2D motion_linear;
layout(set = 0, binding = 3) uniform sampler2D colour_point;
layout(set = 0, binding = 4) uniform sampler2D colour_linear;

layout(push_constant) uniform Params {
    // [0..1] 1 / the target's size; [2] target 0's export map; [3] target 1's; [4..5] the
    // texel step the game's buffer gives (dwords 16, 17).
    float f[6];
} p;

layout(location = 0) out vec4 frag_color0;
layout(location = 1) out vec4 frag_color1;

float Keep(float x) {
    return (isnan(x) || isinf(x)) ? x : clamp(x, -65504.0, 65504.0);
}

// As the game's texcoord on the sample 0 lane: its lowest bit cleared.
float Lane(float x) {
    return uintBitsToFloat(floatBitsToUint(x) & 0xfffffffeu);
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

vec4 Mapped(vec4 o, uint map) {
    return vec4(o[map & 3u], o[(map >> 8) & 3u], o[(map >> 16) & 3u], o[(map >> 24) & 3u]);
}

void main() {
    const vec2 uv = gl_FragCoord.xy * vec2(p.f[0], p.f[1]);
    const float step_x = p.f[4];
    const float step_y = p.f[5];
    precise float right_x = step_x + uv.x;
    precise float below_y = step_y + uv.y;
    const vec4 here = texture(weights, vec2(Lane(uv.x), uv.y));
    const float right = texture(weights, vec2(Lane(right_x), uv.y)).w;
    const float below = texture(weights, vec2(Lane(uv.x), below_y)).y;
    precise float sum = ((here.x + right) + below) + here.z;

    float r, g, b, len;
    if (9.9999997473787516355514526367188e-06 > sum) {
        const vec2 m = textureLod(motion_point, uv, 0.0).xy;
        const vec3 c = textureLod(colour_point, uv, 0.0).xyz;
        precise float len2 = m.y * m.y + m.x * m.x;
        len = sqrt(len2);
        r = c.x;
        g = c.y;
        b = c.z;
    } else {
        const bool across = max(right, here.z) > max(here.x, below);
        const float w_ahead = across ? right : below;
        const float w_behind = across ? here.z : here.x;
        precise float ax = step_x * (across ? right : 0.0) + uv.x;
        precise float ay = step_y * (across ? 0.0 : below) + uv.y;
        precise float bx = (-step_x) * (across ? here.z : 0.0) + uv.x;
        precise float by = (-step_y) * (across ? 0.0 : here.x) + uv.y;
        const vec3 ca = textureLod(colour_linear, vec2(ax, ay), 0.0).xyz;
        const vec3 cb = textureLod(colour_linear, vec2(bx, by), 0.0).xyz;
        const vec2 ma = textureLod(motion_linear, vec2(ax, ay), 0.0).xy;
        const vec2 mb = textureLod(motion_linear, vec2(bx, by), 0.0).xy;
        precise float total = w_ahead + w_behind;
        const float inv = 1.0 / total;
        precise float ka = inv * w_ahead;
        precise float kb = inv * w_behind;
        precise float lr = kb * ToLinear(cb.x) + ToLinear(ca.x) * ka;
        precise float lg = kb * ToLinear(cb.y) + ToLinear(ca.y) * ka;
        precise float lb = kb * ToLinear(cb.z) + ToLinear(ca.z) * ka;
        precise float mx = kb * mb.x + ma.x * ka;
        precise float my = kb * mb.y + ma.y * ka;
        precise float len2 = my * my + mx * mx;
        len = sqrt(len2);
        r = ToSrgb(lr);
        g = ToSrgb(lg);
        b = ToSrgb(lb);
    }
    // The game's shader exports R, G, B, length and length, length; the export maps put them in
    // the targets' order. (The emulator's translation of it, which the decompiled shader comes
    // from, has target 0's B, G, R, A swizzle built in: B, G, R, length.)
    frag_color0 = Mapped(vec4(Keep(r), Keep(g), Keep(b), Keep(len)), floatBitsToUint(p.f[2]));
    frag_color1 = Mapped(vec4(Keep(len), Keep(len), 0.0, 0.0), floatBitsToUint(p.f[3]));
}
