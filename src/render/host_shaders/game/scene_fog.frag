// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#version 450

// The fog over the full-size scene (game ps 0xf3ce73fa, P468), made natively. As the fog over
// the quarter-size transparents (quarter_fog.frag), with the distance straight along the ray and
// light scattered toward the sun added to the sky cube's colour: a phase function of the angle to
// the sun, let through by the sun shafts' occlusion (P457) near the camera. Enhanced, the light is
// let through by the sun's own shadows along the ray (volumetric.frag), and the mist there laid
// over it. docs/native/fog.md.

layout(set = 0, binding = 0) uniform sampler2D depth;
// The sun shafts' occlusion, an R8 image at an eighth of the size.
layout(set = 0, binding = 1) uniform sampler2D shafts;
layout(set = 0, binding = 2) uniform sampler2DArray sky;
// A copy of the target as the draw found it.
layout(set = 0, binding = 3) uniform sampler2D before;
// The sun's light in the air at half size (volumetric.frag), when [39] is set.
layout(set = 0, binding = 4) uniform sampler2D volume;

layout(push_constant) uniform Params {
    // [0..1] 1 / the target's size; [2] the export map; [3..27] the pixel shader's buffer 0,
    // dwords 0-24; [28..29] buffer 1, dwords 0, 1; [30..38] the vertex shader's ray from the clip
    // position, its dwords 32-34, 36-38, 40-42.
    // [39] 0: the game's fog; else the volume's light in it, 1 / (this) the size of the volume's
    // texels in this target's.
    float f[40];
} p;

layout(location = 0) out vec4 frag_color;

float Keep(float x) {
    return (isnan(x) || isinf(x)) ? x : clamp(x, -65504.0, 65504.0);
}

float A(uint i) {
    return p.f[3u + i];
}

/// The volume here: 4x4 of its texels, those at about this distance.
vec3 Volume(vec2 uv, float distance) {
    const vec2 size = vec2(textureSize(volume, 0));
    const vec2 at = uv * size - 0.5;
    const ivec2 base = ivec2(floor(at)) - 1;
    const vec2 f = at - floor(at);
    vec3 sum = vec3(0.0);
    float weights = 0.0;
    const vec4 wx = vec4(1.0 - f.x, 1.0, 1.0, f.x);
    const vec4 wy = vec4(1.0 - f.y, 1.0, 1.0, f.y);
    for (int y = 0; y < 4; ++y) {
        for (int x = 0; x < 4; ++x) {
            const vec4 v = texelFetch(volume, clamp(base + ivec2(x, y), ivec2(0), ivec2(size) - 1), 0);
            // Past the volume's reach every distance is as good as another.
            const float a = min(v.a, 19000.0);
            const float b = min(distance, 19000.0);
            const float w = wx[x] * wy[y] / (0.02 + abs(a - b) / max(min(a, b), 50.0));
            sum += v.rgb * w;
            weights += w;
        }
    }
    return sum / max(weights, 1e-6);
}

float DepthFog(float e, float ez) {
    if (abs(ez) > 9.9999997473787516355514526367188e-05) {
        const float hgt = ez * e + A(9u);
        return A(11u) * ((A(12u) + sqrt(hgt * hgt + A(10u))) / ez) + A(7u) * e;
    }
    return A(8u) * e;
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
        if (t == 0.0 && p.f[39] == 0.0) {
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
    const vec3 sunlight = light;
    vec3 air = vec3(1.0, 0.0, 0.0);
    if (p.f[39] != 0.0) {
        air = Volume(uv, open ? 4.0e6 : len);
        // The share of the fog's light that comes from the shadow map's reach; what lies behind
        // it is in the sun but for what the shafts say.
        const float all_fog = open ? 1.0 : 1.0 - exp(-max(DepthFog(max(0.0, len - A(2u)), ez), 0.0));
        const float near_fog = 1.0 - exp(-max(DepthFog(max(0.0, min(len, 19000.0) - A(2u)), ez), 0.0));
        const float share = clamp(near_fog / max(all_fog, 1e-5), 0.0, 1.0);
        // Held back near by: the game has none of it where the shafts see no sun on screen.
        light *= mix(1.0, 0.7 * air.x, share);
    } else if (!open) {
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
    if (col.x == 0.0 && col.y == 0.0 && col.z == 0.0 && amount == 0.0 && p.f[39] == 0.0) {
        discard;
    }
    const vec3 b = texture(before, vec2(u, uv.y)).xyz;
    vec3 r = vec3(amount * (col.x - b.x) + b.x, amount * (col.y - b.y) + b.y,
                          amount * (col.z - b.z) + b.z);
    if (p.f[39] != 0.0) {
        // The mist, nearer than the fog: lit as it is close by, the sun's part through the shadows.
        const float near_scale = mix(A(4u), A(5u), 0.35);
        r = r * (1.0 - air.z) + near_scale * (cube.rgb * air.z + 1.5 * sunlight * air.y);
    }
    const vec4 o = vec4(Keep(r.x), Keep(r.y), Keep(r.z), Keep(r.z)); // As exported, before the map.
    const uint map = floatBitsToUint(p.f[2]);
    frag_color = vec4(o[map & 3u], o[(map >> 8) & 3u], o[(map >> 16) & 3u], o[(map >> 24) & 3u]);
}
