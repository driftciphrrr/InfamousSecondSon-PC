// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#version 450

// The fog over the full-size scene (game ps 0xf3ce73fa, P468), made natively. As the fog over
// the quarter-size transparents (quarter_fog.frag), with the distance straight along the ray and
// light scattered toward the sun added to the sky cube's colour: a phase function of the angle to
// the sun, let through by the sun shafts' occlusion (P457) near the camera. docs/native/fog.md.

layout(set = 0, binding = 0) uniform sampler2D depth;
// The sun shafts' occlusion, an R8 image at an eighth of the size.
layout(set = 0, binding = 1) uniform sampler2D shafts;
layout(set = 0, binding = 2) uniform sampler2DArray sky;
// A copy of the target as the draw found it.
layout(set = 0, binding = 3) uniform sampler2D before;

layout(push_constant) uniform Params {
    // [0..1] 1 / the target's size; [2] the export map; [3..27] the pixel shader's buffer 0,
    // dwords 0-24; [28..29] buffer 1, dwords 0, 1; [30..38] the vertex shader's ray from the clip
    // position, its dwords 32-34, 36-38, 40-42.
    float f[39];
} p;

layout(location = 0) out vec4 frag_color;

float Keep(float x) {
    return (isnan(x) || isinf(x)) ? x : clamp(x, -65504.0, 65504.0);
}

float A(uint i) {
    return p.f[3u + i];
}

void main() {
    const vec2 uv = gl_FragCoord.xy * vec2(p.f[0], p.f[1]);
    // As the game's texcoord on the sample 0 lane: its lowest bit cleared (not for the shafts).
    const float u = uintBitsToFloat(floatBitsToUint(uv.x) & 0xfffffffeu);
    const float d = texture(depth, vec2(u, uv.y)).x;
    const float cx = 2.0 * uv.x - 1.0;
    const float cy = 1.0 - 2.0 * uv.y;
    precise float rx = p.f[30] * cx + (p.f[33] * cy + p.f[36]);
    precise float ry = p.f[31] * cx + (p.f[34] * cy + p.f[37]);
    precise float rz = p.f[32] * cx + (p.f[35] * cy + p.f[38]);
    precise float len2 = rz * rz + (ry * ry + rx * rx);
    const float inv = inversesqrt(len2);
    precise float ez = rz * inv;
    const bool open = d == 0.0;

    float t = 0.0;
    if (open) {
        precise float h = A(18u) * ez + A(19u);
        t = clamp(h, 0.0, 1.0);
        if (t == 0.0) {
            discard;
        }
    }

    precise float ex = rx * inv;
    precise float ey = ry * inv;
    // Toward the sun: (1 + g^2 + 2g cos)^-1.5, for the light scattered toward the camera.
    precise float cosine = A(22u) * ez + (A(21u) * ey + A(20u) * ex);
    const float g = A(16u);
    precise float hg = 1.0 + (2.0 * (g * cosine) + g * g);
    const float phase = exp2(-1.5 * log2(abs(hg)));
    precise float lin = p.f[29] * d + p.f[28];
    precise float len = (1.0 / lin) * sqrt(len2);
    precise vec3 light = vec3(A(13u) * phase, A(14u) * phase, A(15u) * phase);
    if (!open) {
        // Let through by the shafts' occlusion near the camera, all of it from a distance on.
        const float shaft = textureLod(shafts, uv, 0.0).x;
        const float k = A(24u);
        precise float near = -A(23u) * k + k * len;
        const float far = clamp(near, 0.0, 1.0);
        precise float through = far * -shaft + (shaft + far);
        light = vec3(light.x * through, light.y * through, light.z * through);
    }

    // The sky cube's face and texel toward (ex, ey, ez), picked as the game's shader does.
    const float m = ez;
    const float ax = abs(ex);
    const float ay = abs(ey);
    const float az = abs(m);
    const bool zmajor = az >= ax && az >= ay;
    const bool ymajor = ay >= ax;
    const float ma = 1.0 / abs(zmajor ? m * 2.0 : (ymajor ? ey * 2.0 : ex * 2.0));
    const float s = zmajor ? (m < 0.0 ? -ex : ex) : (ymajor ? ex : (ex < 0.0 ? m : -m));
    const float tc = zmajor ? -ey : (ymajor ? (ey < 0.0 ? -m : m) : -ey);
    const float face = zmajor ? (m < 0.0 ? 5.0 : 4.0) : (ymajor ? (ey < 0.0 ? 3.0 : 2.0) : float(ex < 0.0));
    precise float sx = fma(s, ma, 1.5) - 1.0;
    precise float sy = fma(tc, ma, 1.5) - 1.0;
    const vec4 cube = textureLod(sky, vec3(sx, sy, fma(floor(face / 8.0), -2.0, face)), 0.0);

    precise float e0 = -A(3u) * max(0.0, len - A(6u));
    precise float scale = (A(4u) - A(5u)) * exp2(1.44269502162933349609375 * e0) + A(5u);
    precise vec3 col = vec3((cube.x + light.x) * scale, (cube.y + light.y) * scale,
                            (cube.z + light.z) * scale);

    float amount;
    if (!open) {
        const float e = max(0.0, len - A(2u));
        float depth_fog;
        if (abs(ez) > 9.9999997473787516355514526367188e-05) {
            precise float hgt = ez * e + A(9u);
            precise float root = A(12u) + sqrt(hgt * hgt + A(10u));
            precise float slope = (1.0 / ez) * root;
            precise float sum = A(11u) * slope + A(7u) * e;
            depth_fog = sum;
        } else {
            precise float flat_fog = A(8u) * e;
            depth_fog = flat_fog;
        }
        precise float a = (A(0u) - A(1u)) * exp2(-1.44269502162933349609375 * depth_fog) + A(1u);
        amount = a;
    } else {
        precise float a = A(17u) * (t * t) * fma(-2.0, t, 3.0);
        amount = a;
    }
    if (col.x == 0.0 && col.y == 0.0 && col.z == 0.0 && amount == 0.0) {
        discard;
    }
    const vec3 b = texture(before, vec2(u, uv.y)).xyz;
    precise vec3 r = vec3(amount * (col.x - b.x) + b.x, amount * (col.y - b.y) + b.y,
                          amount * (col.z - b.z) + b.z);
    const vec4 o = vec4(Keep(r.z), Keep(r.y), Keep(r.x), Keep(r.z));
    const uint map = floatBitsToUint(p.f[2]);
    frag_color = vec4(o[map & 3u], o[(map >> 8) & 3u], o[(map >> 16) & 3u], o[(map >> 24) & 3u]);
}
