// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#version 450

// The post chain's half-size blur (game ps 0x6ad2f056), made natively: 7 point samples along
// one axis, each weighted by its alpha, normalised by the weights taken; alpha is the centre's.
// One draw blurs across, the next down (the step comes from the game's constants).

layout(set = 0, binding = 0) uniform sampler2D src;

layout(push_constant) uniform Params {
    vec2 step;      // One texel along the axis, in UV.
    vec2 inv_size;  // 1 / the target's size.
    uvec4 export_map; // The colour buffer's export swizzle (CompMapping::Map).
} p;

layout(location = 0) out vec4 frag_color;

const float W[4] = float[](0.22508351504802704, 0.11098164319992065,
                           0.013303729705512524, 0.00038770999526605010);

float Keep(float x) {
    // As the game's export: finite values clamped to half range, NaN/Inf passed through.
    return (isnan(x) || isinf(x)) ? x : clamp(x, -65504.0, 65504.0);
}

void main() {
    const vec2 uv = gl_FragCoord.xy * p.inv_size;
    const vec4 c = texture(src, uv);
    vec3 sum = c.rgb * (W[0] * c.a);
    float weight = W[0] * c.a;
    for (int i = 1; i < 4; ++i) {
        const vec4 a = texture(src, uv - p.step * float(i));
        const vec4 b = texture(src, uv + p.step * float(i));
        sum += a.rgb * (W[i] * a.a) + b.rgb * (W[i] * b.a);
        weight += W[i] * (a.a + b.a);
    }
    const vec3 rgb = sum * (1.0 / max(1e-6, weight));
    const vec4 v = vec4(Keep(rgb.r), Keep(rgb.g), Keep(rgb.b), Keep(c.a));
    frag_color = vec4(v[p.export_map.x], v[p.export_map.y], v[p.export_map.z], v[p.export_map.w]);
}
