// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#version 450

// Bloom's bright pass (game ps 0x87ad72dc, vs 0x102f9b6b), made natively: the full-size frame
// to quarter size, keeping what is over a threshold. Four bilinear taps around the pixel; for
// each, how much of it is sky (depth 0, a 2x2 comparison filtered) picks one of five rows of
// (scale, threshold, knee), and each channel gives x^2 * scale / (knee + x) of x = c - threshold.

layout(set = 0, binding = 0) uniform sampler2DShadow depth; // Compare equal, bilinear.
layout(set = 0, binding = 1) uniform sampler2D hdr;         // Bilinear, clamp.

layout(push_constant) uniform Params {
    // [0..1] 1 / the target's size; [2] the export map (4 x 8 bits);
    // [3..10] the four taps' offsets (UV); [11..25] five rows of scale, threshold, knee.
    // [26] enhanced (settings.ini effects_quality; 0 the game's).
    float f[27];
} p;

layout(location = 0) out vec4 frag_color;

float Keep(float x) {
    return (isnan(x) || isinf(x)) ? x : clamp(x, -65504.0, 65504.0);
}

void main() {
    const vec2 uv = gl_FragCoord.xy * vec2(p.f[0], p.f[1]);
    vec3 sum = vec3(0.0);
    float weights = 0.0;
    for (int i = 0; i < 4; ++i) {
        const vec2 tap = uv + vec2(p.f[3 + 2 * i], p.f[4 + 2 * i]);
        const vec3 c =
            texture(hdr, vec2(uintBitsToFloat(floatBitsToUint(tap.x) & ~1u), tap.y)).rgb;
        const int row = int(4.0 * textureLod(depth, vec3(tap, 0.0), 0.0));
        const float scale = p.f[11 + 3 * row];
        const float threshold = p.f[12 + 3 * row];
        const float knee = p.f[13 + 3 * row];
        const vec3 x = max(vec3(0.0), c - threshold);
        const vec3 bright = x * x * (scale / max(vec3(0.001), knee + x));
        if (p.f[26] > 0.0) {
            // Also halfway to the middle, and a tap much brighter than the others counts less:
            // sparks and glints too small for the pixel don't blink in the halo as they move.
            const vec2 half_tap = uv + 0.5 * (tap - uv);
            const vec3 h = textureLod(hdr, half_tap, 0.0).rgb;
            const vec3 y = max(vec3(0.0), h - threshold);
            const vec3 inner = y * y * (scale / max(vec3(0.001), knee + y));
            const float w0 = 1.0 / (1.0 + 0.35 * max(bright.r, max(bright.g, bright.b)));
            const float w1 = 1.0 / (1.0 + 0.35 * max(inner.r, max(inner.g, inner.b)));
            sum += bright * w0 + inner * w1;
            weights += w0 + w1;
        } else {
            sum += bright;
            weights += 1.0;
        }
    }
    vec3 o = sum / weights;
    if (p.f[26] > 0.0) {
        // Around a hot coloured light the halo is a little nearer white than the light itself, and
        // grows less than it: a flame's is orange, not a red veil over the scene.
        const float peak = max(o.r, max(o.g, o.b));
        if (peak > 1e-4) {
            const vec3 hue = o / peak;
            const float saturation = 1.0 - min(hue.r, min(hue.g, hue.b));
            const vec3 warmer = pow(max(hue, 0.02), vec3(0.72)) * 2.6 * peak / (1.0 + 1.3 * peak);
            o = mix(o, warmer, smoothstep(0.5, 0.9, saturation));
        }
    }
    const vec4 v = vec4(Keep(o.r), Keep(o.g), Keep(o.b), 0.0);
    const uint map = floatBitsToUint(p.f[2]);
    frag_color = vec4(v[map & 3u], v[(map >> 8) & 3u], v[(map >> 16) & 3u], v[(map >> 24) & 3u]);
}
