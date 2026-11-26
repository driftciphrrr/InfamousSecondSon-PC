// SPDX-FileCopyrightText: Copyright 2026 InfamousSecondSon-PC
// SPDX-License-Identifier: GPL-2.0-or-later

// The reflections at full size for the game's composite (ps 0xd08aae1, P451's first draw), bound
// in place of its quarter-size result. Everywhere: the quarter-size result as the composite would
// sample it. On glossy surfaces (wet streets, polished floors, cars), where the game reflects at
// all: the colour of a ray traced at full size through the depth into the lit frame, up to 3
// times as strong as the game's on the glossiest. docs/native/reflections.md.
#version 450

layout(set = 0, binding = 0) uniform sampler2D ssr;     // The game's result, as the composite reads it.
layout(set = 0, binding = 1) uniform sampler2D lit;     // The lit frame, as the composite reads it.
layout(set = 0, binding = 2) uniform sampler2D normals; // The G-buffer's: zw the smooth normal.
layout(set = 0, binding = 3) uniform sampler2D depth;
layout(set = 0, binding = 4) uniform sampler2D gloss;   // The G-buffer's third target: w gloss.

layout(push_constant) uniform Params {
    // [0..15] screen (u, v, depth) to view, [16..31] view to screen (ssr_trace's); [32..34] the
    // camera; [35..36] 1 / this target's size; [37] 1, or 2 to show red: glossy enough,
    // green: the game reflects there, blue: our ray hit.
    float f[38];
} p;

layout(location = 0) out vec4 o;

float Inv(int i) { return p.f[i]; }
float Proj(int i) { return p.f[16 + i]; }

vec3 Unfold(vec2 e) {
    const float rest = 1.0 - abs(e.x);
    const float z = rest - abs(e.y);
    if (rest < abs(e.y)) {
        const float s = 0.0 <= e.x ? 1.0 : -1.0;
        return vec3(s - s * abs(e.y), 0.0 <= e.y ? rest : -rest, z);
    }
    return vec3(e, z);
}

// The game's result, weighted over its neighbours: it leaves every other quarter-size row empty
// (weight 0) and the composite, reading this target at full size, would show those rows as
// stripes. rgb is premultiplied by w, so the sums divide out to the filled colour.
vec4 Game(vec2 uv) {
    const vec2 texel = 1.0 / vec2(textureSize(ssr, 0));
    vec4 sum = textureLod(ssr, uv, 0.0) * 2.0;
    sum += textureLod(ssr, uv + vec2(0.0, texel.y), 0.0);
    sum += textureLod(ssr, uv - vec2(0.0, texel.y), 0.0);
    sum += 0.5 * textureLod(ssr, uv + vec2(texel.x, 0.0), 0.0);
    sum += 0.5 * textureLod(ssr, uv - vec2(texel.x, 0.0), 0.0);
    return sum;
}

float DepthAt(vec2 uv) {
    return textureLod(depth, uv, 0.0).x;
}

void main() {
    const vec2 uv = gl_FragCoord.xy * vec2(p.f[35], p.f[36]);
    const vec4 base = Game(uv);
    // Still premultiplied (the composite divides rgb by w), so the ratio is the game's own and
    // a nearly empty texel can't blow up.
    o = base * 0.2;
    const float mirror = smoothstep(0.55, 0.85, textureLod(gloss, uv, 0.0).w);
    const bool debug = p.f[37] > 1.5;
    if (debug) {
        o = vec4(mirror * 20.0, base.w > 1e-4 ? 20.0 : 0.0, 0.0, 1.0);
    }
    if (!(base.w > 1e-4) && !debug && mirror < 0.01) {
        return;
    }
    if (mirror < 0.01) {
        return;
    }
    const float d = DepthAt(uv);
    if (d <= 0.0) {
        return;
    }
    const vec3 n = normalize(Unfold(2.0 * textureLod(normals, uv, 0.0).zw - 1.0));
    const vec4 vh = vec4(Inv(0) * uv.x + Inv(4) * uv.y + Inv(8) * d + Inv(12),
                         Inv(1) * uv.x + Inv(5) * uv.y + Inv(9) * d + Inv(13),
                         Inv(2) * uv.x + Inv(6) * uv.y + Inv(10) * d + Inv(14),
                         Inv(3) * uv.x + Inv(7) * uv.y + Inv(11) * d + Inv(15));
    const vec3 pos = vh.xyz / vh.w;
    const vec3 i = normalize(pos - vec3(p.f[32], p.f[33], p.f[34]));
    const vec3 r = i - 2.0 * dot(i, n) * n;
    const float facing = dot(r, i);
    if (facing < 0.25) {
        return;
    }
    // One unit along the reflection on the screen: the march's direction and depth slope.
    const vec3 q = pos + r;
    const float sw = Proj(3) * q.x + Proj(7) * q.y + Proj(11) * q.z + Proj(15);
    const vec3 sq = vec3(Proj(0) * q.x + Proj(4) * q.y + Proj(8) * q.z + Proj(12),
                         Proj(1) * q.x + Proj(5) * q.y + Proj(9) * q.z + Proj(13),
                         Proj(2) * q.x + Proj(6) * q.y + Proj(10) * q.z + Proj(14)) / sw;
    const vec2 t = vec2(0.5 + 0.5 * sq.x, 0.5 - 0.5 * sq.y) - uv;
    const float tlen = length(t);
    if (tlen < 1e-6) {
        return;
    }
    const vec2 dir = t / tlen;
    const float slope = (sq.z - d) / tlen;
    // Two pixels a step at first, growing, up to most of the screen.
    const float px = 2.0 * p.f[36];
    vec3 at = vec3(uv, d);
    vec3 last = at;
    float step_by = px;
    bool hit = false;
    float steps = 0.0;
    for (int k = 0; k < 72; ++k) {
        last = at;
        at += vec3(dir, slope) * step_by;
        if (any(lessThan(at.xy, vec2(0.0))) || any(greaterThan(at.xy, vec2(1.0)))) {
            break;
        }
        const float there = DepthAt(at.xy);
        // Behind the surface (reversed depth: smaller is farther), by less than about a step.
        if (at.z < there && there - at.z < 3.0 * abs(slope * step_by) + 1e-6) {
            hit = there > 0.0;
            steps = float(k);
            break;
        }
        step_by *= 1.045;
    }
    if (!hit) {
        return;
    }
    vec3 lo = last;
    vec3 hi = at;
    for (int k = 0; k < 6; ++k) {
        const vec3 mid = 0.5 * (lo + hi);
        if (mid.z < DepthAt(mid.xy)) {
            hi = mid;
        } else {
            lo = mid;
        }
    }
    const vec2 edge = min(hi.xy, 1.0 - hi.xy);
    const float sure = smoothstep(0.0, 0.06, edge.x) * smoothstep(0.0, 0.06, edge.y) *
                       (1.0 - smoothstep(48.0, 72.0, steps)) * smoothstep(0.25, 0.45, facing);
    // Point sampled: at an outline the sky behind would bleed in.
    // Capped: a lamp or headlight in the lit frame, made 3x as strong, would pass half float's
    // range, and the infinity turns to black blocks in the upscaler.
    vec3 colour = textureLod(lit, hi.xy, 0.0).rgb;
    colour = any(isnan(colour)) ? vec3(0.0) : clamp(colour, 0.0, 64.0);
    if (debug) {
        o.b = 20.0 * sure;
        return;
    }
    // The composite shows rgb / w times its own reflection weight, small on wet asphalt: the
    // glossiest surfaces get up to 3 times it, and the gaps the quarter-size result leaves
    // (rows where its weight is 0) are filled.
    const float k = mirror * sure;
    const vec3 game = base.w > 0.01 ? clamp(base.rgb / base.w, 0.0, 64.0) : colour;
    o = vec4(mix(game, colour, k) * (1.0 + 2.0 * k), 1.0);
}
