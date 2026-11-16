// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#version 450

// Bloom's combine (game ps 0xeadaa935), made natively: the four blurred levels of the chain
// summed into the quarter-size bloom with the game's weights; the two larger bilinear, the two
// smallest upsampled by a Catmull-Rom bicubic. The pipeline blends src + dst * src alpha.

layout(set = 0, binding = 0) uniform sampler2D level60;  // Fetched (the 4th level, 60x33).
layout(set = 0, binding = 1) uniform sampler2D level240; // Bilinear, clamp.
layout(set = 0, binding = 2) uniform sampler2D level120; // Bilinear, clamp.
layout(set = 0, binding = 3) uniform sampler2D level30;  // Fetched (the 5th level, 30x16).

layout(push_constant) uniform Params {
    // [0..1] 1 / the target's size; [2] the export map (4 x 8 bits);
    // [3..6] the weights of the 240, 120, 60 and 30 levels; [7] alpha.
    float f[8];
} p;

layout(location = 0) out vec4 frag_color;

float Keep(float x) {
    return (isnan(x) || isinf(x)) ? x : clamp(x, -65504.0, 65504.0);
}

// Outside the image reads 0, as on the GPU the game was made for.
vec3 Fetch(sampler2D image, ivec2 at) {
    const ivec2 size = textureSize(image, 0);
    if (any(lessThan(at, ivec2(0))) || any(greaterThanEqual(at, size))) {
        return vec3(0.0);
    }
    return texelFetch(image, at, 0).rgb;
}

vec3 CatmullRom(vec3 p0, vec3 p1, vec3 p2, vec3 p3, float t) {
    return p1 + 0.5 * t *
                    ((p2 - p0) + t * ((2.0 * p0 - 5.0 * p1 + 4.0 * p2 - p3) +
                                      t * (3.0 * (p1 - p2) + p3 - p0)));
}

// Bicubic at texel coordinate x (pixel centres at whole numbers); the base texel is x truncated
// toward zero, as the game's.
vec3 Bicubic(sampler2D image, vec2 x) {
    const ivec2 i = ivec2(x);
    const vec2 t = x - vec2(i);
    vec3 rows[4];
    for (int r = 0; r < 4; ++r) {
        const int y = i.y - 1 + r;
        rows[r] = CatmullRom(Fetch(image, ivec2(i.x - 1, y)), Fetch(image, ivec2(i.x, y)),
                             Fetch(image, ivec2(i.x + 1, y)), Fetch(image, ivec2(i.x + 2, y)), t.x);
    }
    return CatmullRom(rows[0], rows[1], rows[2], rows[3], t.y);
}

void main() {
    const vec2 uv = gl_FragCoord.xy * vec2(p.f[0], p.f[1]);
    const vec2 coord = vec2(uintBitsToFloat(floatBitsToUint(uv.x) & ~1u), uv.y);
    const vec3 c = p.f[3] * texture(level240, coord).rgb + p.f[4] * texture(level120, coord).rgb +
                   p.f[5] * Bicubic(level60, uv * vec2(textureSize(level60, 0)) - 0.5) +
                   p.f[6] * Bicubic(level30, uv * vec2(textureSize(level30, 0)) - 0.5);
    const vec4 v = vec4(Keep(c.r), Keep(c.g), Keep(c.b), Keep(p.f[7]));
    const uint map = floatBitsToUint(p.f[2]);
    frag_color = vec4(v[map & 3u], v[(map >> 8) & 3u], v[(map >> 16) & 3u], v[(map >> 24) & 3u]);
}
