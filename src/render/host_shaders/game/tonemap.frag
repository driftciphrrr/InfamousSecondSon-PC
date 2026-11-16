// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#version 450

// The game's tone mapping (game ps 0x46335d73), made natively: the HDR frame to 8-bit colour.
//   1. Heat-haze distortion: the coordinates moved by a half-size offset map.
//   2. Exposure: frame * exposure + bloom.
//   3. Saturation about Rec.709 luma, floored at a share of it.
//   4. A two-piece power curve on luma (toe below a threshold, shoulder above).
//   5. Vignette.
//   6. A filmic curve per channel (a ratio of polynomials, clamped to 0..1).
//   7. Colour grading through a 3D LUT, optionally blended toward a second one.
//   8. Dither; alpha is the graded luma, for the anti-aliasing after.

layout(set = 0, binding = 0) uniform sampler2D distortion; // Half size. Bilinear, clamp.
layout(set = 0, binding = 1) uniform sampler2D hdr;        // Full size.
layout(set = 0, binding = 2) uniform sampler2D bloom;      // Half size.
layout(set = 0, binding = 3) uniform sampler3D lut;
layout(set = 0, binding = 4) uniform sampler3D lut_blend;
layout(set = 0, binding = 5) uniform sampler2D noise;      // Point, wrap.

layout(push_constant) uniform Params {
    // [0..1] 1 / the target's size; [2] the export map (4 x 8 bits); [3..4] noise UV scale;
    // [5..24] the game's constants c0..c19:
    //   c0 exposure, c1 toe/shoulder threshold, c2/c3 toe exponent/scale, c4/c5 shoulder
    //   exponent/scale, c6 saturation, c7 floor, c8 distortion, c10 LUT blend,
    //   c12/c13 LUT scale/offset, c14/c15 second LUT's, c16..c19 vignette.
    float f[25];
} p;

layout(location = 0) out vec4 frag_color;

const vec3 Rec709 = vec3(0.2126, 0.7152, 0.0722);

float C(int i) {
    return p.f[5 + i];
}

float Keep(float x) {
    return (isnan(x) || isinf(x)) ? x : clamp(x, -65504.0, 65504.0);
}

vec2 Coord(vec2 uv) {
    return vec2(uintBitsToFloat(floatBitsToUint(uv.x) & ~1u), uv.y);
}

vec3 Filmic(vec3 x) {
    const vec3 num = ((8.468 * x * x + x - 0.002957) * x + 0.0001004) * x - 1.274e-7;
    const vec3 den = x * (((8.3604 * x + 1.8227) * x + 0.2189) * x - 0.002117) + 3.673e-5;
    return clamp(num / den, 0.0, 1.0);
}

void main() {
    const vec2 uv = gl_FragCoord.xy * vec2(p.f[0], p.f[1]);
    const vec2 offset = texture(distortion, Coord(uv)).xy * C(8);
    const vec2 at = Coord(uv + offset);
    const vec3 colour = texture(hdr, at).rgb * C(0) + texture(bloom, at).rgb;

    const float luma = dot(colour, Rec709);
    vec3 c = max(colour + C(6) * (luma - colour), vec3(C(7) * luma));
    if (C(1) > luma) {
        c *= C(3) * exp2(C(2) * log2(abs(luma))) / luma;
    } else {
        c *= C(5) * exp2(C(4) * log2(abs(luma))) / luma;
    }

    const float t = clamp(C(18) * length((uv - 0.5) * vec2(C(16), C(17))) + C(19), 0.0, 1.0);
    c *= t * t * (1.0 - t) + t;

    const vec3 tone = Filmic(max(c, 0.0));
    vec3 graded = texture(lut, tone * C(12) + C(13)).rgb;
    if (C(10) > 0.0) {
        graded = mix(graded, texture(lut_blend, tone * C(14) + C(15)).rgb, C(10));
    }
    const float graded_luma = dot(graded, Rec709);
    const float dither =
        texture(noise, Coord(uv * vec2(p.f[3], p.f[4]))).x / 255.0 - 0.5 / 255.0;
    const vec3 o = graded + dither;
    const vec4 v = vec4(Keep(o.r), Keep(o.g), Keep(o.b), Keep(graded_luma));
    const uint map = floatBitsToUint(p.f[2]);
    frag_color = vec4(v[map & 3u], v[(map >> 8) & 3u], v[(map >> 16) & 3u], v[(map >> 24) & 3u]);
}
