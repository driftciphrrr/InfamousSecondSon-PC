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
    // [25] the enhanced effects' strength (settings.ini effects_quality; 0 the game's picture);
    // [26] how hard it rains, 0..1 (eased).
    float f[27];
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

/// Not the game's: strong coloured light (the powers, neon, fire) kept in range. Past white the
/// game's curve clips each channel by itself, so a glow is a flat disc of one colour. Here its
/// brightness follows a shoulder that ends a little past white, and only the hottest part goes toward white.
/// Colours near grey (sky, lamps, sun) stay as they are.
vec3 Glow(vec3 c) {
    const float peak = max(c.r, max(c.g, c.b));
    if (!(peak > 0.35)) {
        return c;
    }
    const float saturation = 1.0 - min(c.r, min(c.g, c.b)) / peak;
    const float amount = smoothstep(0.6, 0.95, saturation);
    const float over = (peak - 0.35) / 0.65;
    // Doublings, not amounts: white is reached at about 5 times it, so a glow keeps its shape
    // all the way in (the ratio before was at white by 4, and red lit scenes were flat).
    const float to = 0.35 + 0.75 * log2(1.0 + over) / log2(1.0 + 10.0);
    // The weaker channels raised with the heat, as glowing things do: red through orange and
    // yellow to white (green well before blue), violet through lilac, cyan straight to white.
    // Raised all alike, red's hot cores were flat salmon (2026-11-24).
    const float heat = smoothstep(0.2, 3.6, log2(peak));
    const vec3 hue = max(c / peak, 0.02);
    const float red = clamp((hue.r - max(hue.g, hue.b)) * 1.5, 0.0, 1.0);
    const vec3 rise = mix(vec3(0.62), vec3(0.5, 0.82, 0.5), red);
    const vec3 o = to * pow(hue, 1.0 - rise * heat);
    return mix(c, o, amount);
}

/// Not the game's: a little less bloom around lamps, and less again around coloured light, whose
/// haze covered what is behind it.
vec3 Halo(vec3 b) {
    const float peak = max(b.r, max(b.g, b.b));
    const float saturation = 1.0 - min(b.r, min(b.g, b.b)) / max(peak, 1e-5);
    return b * mix(0.95, 0.8, smoothstep(0.6, 0.95, saturation));
}

/// Not the game's: the grade follows the weather. Dry: more colour in the greyer tones, sunlit
/// highlights a little warmer and shadows a little cooler, a gentle S-curve. Rain: cooler and
/// greyer, with softer, lifted shadows, as a wet overcast day looks.
vec3 Weather(vec3 g, float rain) {
    const float l = dot(g, Rec709);
    const float top = max(g.r, max(g.g, g.b));
    const float saturation = (top - min(g.r, min(g.g, g.b))) / max(top, 1e-4);
    // Vibrance: greyer colours gain, strong ones (skin, the powers) keep theirs.
    g = mix(vec3(l), g, 1.0 + 0.30 * (1.0 - 0.75 * rain) * (1.0 - saturation));
    const float high = smoothstep(0.35, 0.9, l);
    const float low = 1.0 - smoothstep(0.04, 0.38, l);
    g *= mix(vec3(1.0), vec3(1.055, 1.0, 0.93), high * (1.0 - rain));
    g *= mix(vec3(1.0), vec3(0.96, 0.995, 1.045), low * (1.0 - 0.4 * rain));
    // Rain: cooler and a little greyer.
    g = mix(g, mix(vec3(l), g, 0.82) * vec3(0.955, 0.99, 1.06), 0.85 * rain);
    g = clamp(g, 0.0, 1.0);
    // Overcast light is soft: in rain the darker tones lift (wet streets and shade would
    // otherwise sink to black), and the S-curve eases instead of deepening.
    // Rain also takes the light down a good deal: a little more exposure brings it back.
    g = min(g * (1.0 + 0.18 * rain), 1.0);
    g = pow(g, vec3(1.0 - 0.30 * rain));
    return mix(g, g * g * (3.0 - 2.0 * g), 0.14 - 0.11 * rain);
}

void main() {
    const vec2 uv = gl_FragCoord.xy * vec2(p.f[0], p.f[1]);
    const vec2 offset = texture(distortion, Coord(uv)).xy * C(8);
    vec2 at = Coord(uv + offset);
    vec3 colour;
    if (p.f[25] > 0.0) {
        // The haze bends more, and splits colours a little where it does.
        at = Coord(uv + offset * 1.5);
        vec3 frame = texture(hdr, at).rgb;
        if (dot(offset, offset) > 1e-8) {
            frame.r = texture(hdr, Coord(uv + offset * 1.46)).r;
            frame.b = texture(hdr, Coord(uv + offset * 1.54)).b;
        }
        colour = Glow(frame * C(0) + Halo(texture(bloom, at).rgb));
    } else {
        colour = texture(hdr, at).rgb * C(0) + texture(bloom, at).rgb;
    }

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
    if (p.f[25] > 0.0 && p.f[26] >= 0.0) {
        graded = Weather(graded, p.f[26]);
    }
    const float graded_luma = dot(graded, Rec709);
    const float dither =
        texture(noise, Coord(uv * vec2(p.f[3], p.f[4]))).x / 255.0 - 0.5 / 255.0;
    // Upscaling and sharpening turn the dither into visible dots: less of it when enhanced.
    const vec3 o = graded + dither * (1.0 - 0.75 * p.f[25]);
    const vec4 v = vec4(Keep(o.r), Keep(o.g), Keep(o.b), Keep(graded_luma));
    const uint map = floatBitsToUint(p.f[2]);
    frag_color = vec4(v[map & 3u], v[(map >> 8) & 3u], v[(map >> 16) & 3u], v[(map >> 24) & 3u]);
}
