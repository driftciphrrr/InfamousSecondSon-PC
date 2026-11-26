// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#version 450

// The sun shafts' occlusion (game ps 0x4aa7c29f, P454), made natively: 16 depth samples marched
// from the pixel toward the sun's screen position, 6% of the way per step, the start dithered by
// a per-pixel hash. Each sample counts the sky (depth 0) or how far the surface is beyond a
// distance, faded out off screen and away from the sun. The average goes to every channel.
// docs/native/sun_shafts.md.

layout(set = 0, binding = 0) uniform sampler2D depth;

layout(push_constant) uniform Params {
    // [0..1] 1 / the target's size; [2] the export map; [3..10] the pixel shader's constants
    // [11] enhanced (settings.ini effects_quality; 0 the game's): 48 finer steps, a smoother start.
    // 0-7: depth bias, scale; the sun's position x, y; aspect; distance falloff; distance cut,
    // distance range.
    float f[12];
} p;

layout(location = 0) out vec4 frag_color;

float Keep(float x) {
    return (isnan(x) || isinf(x)) ? x : clamp(x, -65504.0, 65504.0);
}

void main() {
    const vec2 uv = gl_FragCoord.xy * vec2(p.f[0], p.f[1]);
    const float bias = p.f[3];
    const float scale = p.f[4];
    const vec2 sun = vec2(p.f[5], p.f[6]);
    const float aspect = p.f[7];
    const float falloff = p.f[8];
    const float range = p.f[10];

    precise float a = 0.15915493667125701904296875 *
                      (gl_FragCoord.y * 78.233001708984375 + 12.98980045318603515625 * gl_FragCoord.x);
    precise float h = 43758.546875 * sin(6.283185482025146484375 * fract(a));
    const bool enhanced = p.f[11] > 0.0;
    const float n = enhanced
                        ? fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))))
                        : fract(h);
    const int samples = enhanced ? 48 : 16;
    precise vec2 step = 0.060000002384185791015625 * -uv + 0.060000002384185791015625 * sun;
    if (enhanced) {
        step /= 3.0;
    }
    precise vec2 pos = step * n + uv;
    precise float cut = p.f[9] * range;
    precise float sun_x = aspect * sun.x;

    precise float sum = 0.0;
    for (int i = 0; i < samples; ++i) {
        if (i != 0) {
            pos = step + pos;
        }
        precise vec2 off = pos - clamp(max(vec2(0.0), pos), 0.0, 1.0);
        precise float edge = 1000.0 * -(off.y * off.y + off.x * off.x) + 1.0;
        precise float dx = -aspect * pos.x + sun_x;
        precise float dy = sun.y - pos.y;
        precise float near = -falloff * (dy * dy + dx * dx) + 1.0;
        const float d = textureLod(depth, pos, 0.0).x;
        precise float lin = range * (1.0 / (scale * d + bias)) - cut;
        const float vis = d == 0.0 ? 1.0 : clamp(lin, 0.0, 1.0);
        sum = clamp(near, 0.0, 1.0) * (vis * clamp(edge, 0.0, 1.0)) + sum;
    }
    const float v = Keep(enhanced ? sum / 48.0 : 0.0625 * sum);
    frag_color = vec4(v);
}
