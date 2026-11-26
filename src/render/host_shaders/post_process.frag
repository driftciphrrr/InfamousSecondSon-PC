// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#version 450

layout (location = 0) in vec2 uv;
layout (location = 0) out vec4 color;

layout (binding = 0) uniform sampler2D texSampler;

layout (push_constant) uniform settings {
    float gamma;
    bool hdr;
    bool srgb_input;
    float saturation; // 1 = the game's
    float vibrance;   // 0 = none
    float contrast;   // 0 = none: an S-curve's share
    float split_tone; // 0 = none: cool shadows, warm highlights
    float sharpen;    // 0 = none
} pp;

const float cutoff = 0.0031308, a = 1.055, b = 0.055, d = 12.92;
vec3 gamma(vec3 rgb) {
    return mix(
        a * pow(rgb, vec3(1.0 / (2.4 + 1.0 - pp.gamma))) - b,
        d * rgb / pp.gamma,
        lessThan(rgb, vec3(cutoff))
    );
}

// Exact inverse of gamma() at unit gamma, for buffers that are sRGB encoded but must be sampled
// through a UNORM view because Vulkan has no sRGB variant of the 10-bit format.
vec3 degamma(vec3 rgb) {
    return mix(
        pow(max(rgb + b, 0.0) / a, vec3(2.4)),
        rgb / d,
        lessThan(rgb, vec3(d * cutoff))
    );
}

vec3 Fetch(vec2 at) {
    vec3 c = texture(texSampler, at).rgb;
    return pp.srgb_input ? degamma(c) : c;
}

float Luma(vec3 c) {
    return dot(c, vec3(0.2126, 0.7152, 0.0722));
}

/// Edge-aware sharpening: the centre pushed away from its four neighbours, less where the area
/// already has strong contrast (no halos on edges) and none on flat areas' noise floor.
vec3 Sharpen(vec3 c) {
    const vec2 texel = 1.0 / vec2(textureSize(texSampler, 0));
    const vec3 n = Fetch(uv + vec2(0.0, -texel.y));
    const vec3 s = Fetch(uv + vec2(0.0, texel.y));
    const vec3 e = Fetch(uv + vec2(texel.x, 0.0));
    const vec3 w = Fetch(uv + vec2(-texel.x, 0.0));
    const vec3 mn = min(c, min(min(n, s), min(e, w)));
    const vec3 mx = max(c, max(max(n, s), max(e, w)));
    // How much room each channel has before it would clip, over its local range.
    const vec3 room = clamp(min(mn, 1.0 - mx) / max(mx, vec3(1e-4)), 0.0, 1.0);
    // The game's dither (a level or two of 255, spread by the upscaling) isn't detail: with it
    // sharpened too, dark flat walls came out as a mesh of dots. Judged as displayed.
    const float contrast = sqrt(Luma(mx)) - sqrt(Luma(mn));
    const float detail = smoothstep(0.02, 0.09, contrast);
    const vec3 amount = sqrt(room) * -mix(0.1, 0.165, pp.sharpen) * detail;
    // At most a little past the neighbours: single pixels don't turn black or white.
    const vec3 over = 0.15 * (mx - mn);
    return clamp((c + (n + s + e + w) * amount) / (1.0 + 4.0 * amount), max(mn - over, 0.0),
                 min(mx + over, 1.0));
}

/// Colour grading on the display-encoded colour.
vec3 Grade(vec3 c) {
    float l = Luma(c);
    c = mix(vec3(l), c, pp.saturation);
    const float chroma = max(c.r, max(c.g, c.b)) - min(c.r, min(c.g, c.b));
    c = mix(vec3(l), c, 1.0 + pp.vibrance * (1.0 - chroma));
    c = clamp(c, 0.0, 1.0);
    c = mix(c, c * c * (3.0 - 2.0 * c), pp.contrast);
    l = Luma(c);
    c += pp.split_tone * (vec3(-0.015, 0.0, 0.02) * (1.0 - l) + vec3(0.02, 0.008, -0.015) * l);
    return clamp(c, 0.0, 1.0);
}

void main() {
    vec4 color_linear = texture(texSampler, uv);
    if (pp.hdr) {
        color = color_linear;
    } else {
        if (pp.srgb_input) color_linear.rgb = degamma(color_linear.rgb);
        if (pp.sharpen > 0.0) {
            color_linear.rgb = Sharpen(clamp(color_linear.rgb, 0.0, 1.0));
        }
        vec3 display = gamma(color_linear.rgb);
        if (pp.saturation != 1.0 || pp.vibrance != 0.0 || pp.contrast != 0.0 ||
            pp.split_tone != 0.0) {
            display = Grade(display);
        }
        color = vec4(display, color_linear.a);
    }
}
