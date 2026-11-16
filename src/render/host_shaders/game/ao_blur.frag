// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#version 450

// The ambient occlusion's depth-aware blur (game ps 0x4b2aa69c, P424 and P425: one direction
// each, from the constants), made natively. Five taps of the occlusion along the direction:
// the centre at weight 1, the near pair at 0.6 and the far pair at 0.1, each weight lowered by
// its tap's linear depth's difference from the centre's, relative to the centre's.

layout(set = 0, binding = 0) uniform sampler2D lin_depth; // R32: 1 / depth (linear_depth).
layout(set = 0, binding = 1) uniform sampler2D occlusion;

layout(push_constant) uniform Params {
    // [0..1] 1 / the target's size; [2..3] near tap offset, [4..5] far tap offset (constants
    // 16-19); [6] the depth difference's scale (constant 20).
    float f[7];
} p;

layout(location = 0) out vec4 frag_color;

vec2 Snap(vec2 uv) {
    return vec2(uintBitsToFloat(floatBitsToUint(uv.x) & ~1u), uv.y);
}

float Keep(float x) {
    return (isnan(x) || isinf(x)) ? x : clamp(x, -65504.0, 65504.0);
}

void main() {
    const vec2 uv = gl_FragCoord.xy * vec2(p.f[0], p.f[1]);
    const vec2 near_off = vec2(p.f[2], p.f[3]);
    const vec2 far_off = vec2(p.f[4], p.f[5]);
    const float k = p.f[6];

    const vec2 uv_far_lo = Snap(uv - far_off);
    const vec2 uv_near_lo = Snap(uv - near_off);
    const vec2 uv_mid = Snap(uv);
    const vec2 uv_near_hi = Snap(uv + near_off);
    const vec2 uv_far_hi = Snap(uv + far_off);

    const float d0 = texture(lin_depth, uv_mid).x;
    const float inv_d0 = 1.0 / d0;
    precise float t;

    t = texture(lin_depth, uv_far_lo).x - d0;
    precise float w_far_lo = 0.1 * -clamp(k * abs(t) * inv_d0, 0.0, 1.0) + 0.1;
    t = texture(lin_depth, uv_near_lo).x - d0;
    precise float w_near_lo = 0.6 * -clamp(k * abs(t) * inv_d0, 0.0, 1.0) + 0.6;
    t = texture(lin_depth, uv_near_hi).x - d0;
    precise float w_near_hi = 0.6 * -clamp(k * abs(t) * inv_d0, 0.0, 1.0) + 0.6;
    t = texture(lin_depth, uv_far_hi).x - d0;
    precise float w_far_hi = 0.1 * -clamp(k * abs(t) * inv_d0, 0.0, 1.0) + 0.1;

    precise float weights = 1.0 + (((w_far_lo + w_near_lo) + w_near_hi) + w_far_hi);
    precise float sum = w_far_lo * texture(occlusion, uv_far_lo).x + texture(occlusion, uv_mid).x;
    sum = w_near_lo * texture(occlusion, uv_near_lo).x + sum;
    sum = w_near_hi * texture(occlusion, uv_near_hi).x + sum;
    sum = w_far_hi * texture(occlusion, uv_far_hi).x + sum;
    frag_color = vec4(Keep((1.0 / weights) * sum));
}
