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
    // [3..6] the weights of the 240, 120, 60 and 30 levels; [7] alpha;
    // [8] enhanced (settings.ini effects_quality; 0 the game's).
    float f[9];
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

vec4 SplineWeights(float t) {
    const vec4 n = vec4(1.0, 2.0, 3.0, 4.0) - t;
    const vec4 s = n * n * n;
    const float x = s.x;
    const float y = s.y - 4.0 * s.x;
    const float z = s.z - 4.0 * s.y + 6.0 * s.x;
    return vec4(x, y, z, 6.0 - x - y - z) / 6.0;
}

/// A cubic B-spline by four bilinear taps: no boxes or stars in a wide halo.
vec3 Smooth(sampler2D image, vec2 uv) {
    const vec2 size = vec2(textureSize(image, 0));
    const vec2 x = uv * size - 0.5;
    const vec2 f = fract(x);
    const vec4 wx = SplineWeights(f.x);
    const vec4 wy = SplineWeights(f.y);
    const vec4 c = floor(x).xxyy + vec2(-0.5, 1.5).xyxy;
    const vec4 s = vec4(wx.xz + wx.yw, wy.xz + wy.yw);
    const vec4 o = (c + vec4(wx.yw, wy.yw) / s) / size.xxyy;
    const float sx = s.x / (s.x + s.y);
    const float sy = s.z / (s.z + s.w);
    return mix(mix(textureLod(image, o.yw, 0.0).rgb, textureLod(image, o.xw, 0.0).rgb, sx),
               mix(textureLod(image, o.yz, 0.0).rgb, textureLod(image, o.xz, 0.0).rgb, sx), sy);
}

vec3 SplineFetch(sampler2D image, vec2 uv) {
    const vec2 size = vec2(textureSize(image, 0));
    const vec2 x = uv * size - 0.5;
    const ivec2 i = ivec2(floor(x));
    const vec4 wx = SplineWeights(x.x - float(i.x));
    const vec4 wy = SplineWeights(x.y - float(i.y));
    vec3 sum = vec3(0.0);
    for (int r = 0; r < 4; ++r) {
        for (int k = 0; k < 4; ++k) {
            const ivec2 at = clamp(i + ivec2(k - 1, r - 1), ivec2(0), textureSize(image, 0) - 1);
            sum += wx[k] * wy[r] * texelFetch(image, at, 0).rgb;
        }
    }
    return sum;
}

void main() {
    const vec2 uv = gl_FragCoord.xy * vec2(p.f[0], p.f[1]);
    const vec2 coord = vec2(uintBitsToFloat(floatBitsToUint(uv.x) & ~1u), uv.y);
    vec3 c;
    if (p.f[8] > 0.0) {
        // The same light with a tighter heart and a longer, softer tail.
        c = 1.12 * p.f[3] * Smooth(level240, coord) + 0.95 * p.f[4] * Smooth(level120, coord) +
            0.85 * p.f[5] * SplineFetch(level60, uv) + 1.1 * p.f[6] * SplineFetch(level30, uv);
    } else {
    c = p.f[3] * texture(level240, coord).rgb + p.f[4] * texture(level120, coord).rgb +
                   p.f[5] * Bicubic(level60, uv * vec2(textureSize(level60, 0)) - 0.5) +
                   p.f[6] * Bicubic(level30, uv * vec2(textureSize(level30, 0)) - 0.5);
    }
    const vec4 v = vec4(Keep(c.r), Keep(c.g), Keep(c.b), Keep(p.f[7]));
    const uint map = floatBitsToUint(p.f[2]);
    frag_color = vec4(v[map & 3u], v[(map >> 8) & 3u], v[(map >> 16) & 3u], v[(map >> 24) & 3u]);
}
