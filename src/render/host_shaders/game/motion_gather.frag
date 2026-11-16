// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#version 450

// Motion blur, step 3 (game ps 0xae9a2520), made natively: a reconstruction filter (in the
// manner of McGuire et al. 2012). Seven taps along a line through the pixel, jittered by a
// noise texture; even taps follow the pixel's own velocity, odd ones its tile's longest. Each
// tap is weighted by a soft depth test and by cone and cylinder falloffs of the two velocities,
// so moving things blur over still ones and not the other way round. The game runs it twice.

layout(set = 0, binding = 0) uniform sampler2D tile_max; // Point, clamp.
layout(set = 0, binding = 1) uniform sampler2D colour;   // Bilinear, clamp.
layout(set = 0, binding = 2) uniform sampler2D velocity; // Point, clamp.
layout(set = 0, binding = 3) uniform sampler2D noise;    // Point, wrap.
layout(set = 0, binding = 4) uniform sampler2D depth;    // Point, clamp.
layout(set = 0, binding = 5) uniform sampler2D colour_point; // The colour, point (the still case).

layout(push_constant) uniform Params {
    // [0..1] 1 / the target's size; [2] the export map (4 x 8 bits);
    // [3..4] noise UV scale; [5..6] depth to distance: z = d * f[6] + f[5].
    float f[7];
} p;

layout(location = 0) out vec4 frag_color;

const float Taps = 7.0;

float Keep(float x) {
    return (isnan(x) || isinf(x)) ? x : clamp(x, -65504.0, 65504.0);
}

// The game's sample coordinates drop the lowest bit of x.
vec2 Coord(vec2 uv) {
    return vec2(uintBitsToFloat(floatBitsToUint(uv.x) & ~1u), uv.y);
}

float Distance(vec2 uv) {
    return textureLod(depth, Coord(uv), 0.0).x * p.f[6] + p.f[5];
}

// 1 inside the velocity's reach, falling to 0 just past it.
float Cylinder(float dist, float inv_len) {
    const float s = clamp(10.0 * dist * inv_len - 9.5, 0.0, 1.0);
    return 1.0 + s * s * (2.0 * s - 3.0);
}

float Cone(float dist, float inv_len) {
    return clamp(1.0 - dist * inv_len, 0.0, 1.0);
}

void Export(vec4 v) {
    const uint map = floatBitsToUint(p.f[2]);
    frag_color = vec4(v[map & 3u], v[(map >> 8) & 3u], v[(map >> 16) & 3u], v[(map >> 24) & 3u]);
}

void main() {
    const vec2 uv = gl_FragCoord.xy * vec2(p.f[0], p.f[1]);
    const vec2 vmax = texture(tile_max, Coord(uv)).xy;
    if (sqrt(1e-8 + dot(vmax, vmax)) < 0.001) {
        // Nothing near moves: the pixel as it is, alpha 0.
        const vec3 c = texture(colour_point, Coord(uv)).rgb;
        Export(vec4(Keep(c.r), Keep(c.g), Keep(c.b), 0.0));
        return;
    }
    const vec2 vc = texture(velocity, Coord(uv)).xy;
    const float inv_c = inversesqrt(1e-8 + dot(vc, vc));
    const float jitter =
        0.5 * texture(noise, Coord(uv * vec2(p.f[3], p.f[4]))).x - 0.25;
    const float inv_zc = 1.0 / Distance(uv);

    vec3 sum = vec3(0.0);
    float weight = 0.0;
    for (int k = 0; k < 7; ++k) {
        const vec2 v_line = (k & 1) == 0 ? vc : vmax;
        const vec2 pos = uv - 0.5 * v_line + (jitter + float(k)) / Taps * v_line;
        const float dist = length(pos - uv);
        const vec2 vs = texture(velocity, Coord(pos)).xy;
        const float inv_s = inversesqrt(1e-8 + dot(vs, vs));
        // > 0: the tap is behind the pixel.
        const float behind = inv_zc - 1.0 / Distance(pos);
        const float w = clamp(1.0 + behind, 0.0, 1.0) * Cone(dist, inv_s) +
                        clamp(1.0 - behind, 0.0, 1.0) * Cone(dist, inv_c) +
                        2.0 * Cylinder(dist, inv_s) * Cylinder(dist, inv_c);
        sum += texture(colour, Coord(pos)).rgb * w;
        weight += w;
    }
    const vec3 c = sum * (1.0 / max(1e-8, weight));
    Export(vec4(Keep(c.r), Keep(c.g), Keep(c.b), 1.0));
}
