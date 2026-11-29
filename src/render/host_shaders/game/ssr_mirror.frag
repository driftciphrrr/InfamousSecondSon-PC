// SPDX-FileCopyrightText: Copyright 2026 InfamousSecondSon-PC
// SPDX-License-Identifier: GPL-2.0-or-later

// The game's reflection composite (ps 0xd08aae1, P451's first draw) in its place: the lit frame
// plus the reflection times the lit frame's reflection weight (its w). Everywhere: the game's
// quarter-size result, read through a small tent so its empty rows don't show, moved by the
// rain's ripples less than the game moves it. On flat glossy surfaces (wet streets, polished
// floors, car panels) where the game reflects: the colour of a ray traced at full size through
// the depth into the lit frame. docs/native/reflections.md.
#version 450

layout(set = 0, binding = 0) uniform sampler2D ssr;      // The game's quarter-size result.
layout(set = 0, binding = 1) uniform sampler2D lit;      // The lit frame, w the reflection weight.
layout(set = 0, binding = 2) uniform sampler2D normals;  // xy the detail normal, zw the smooth.
layout(set = 0, binding = 3) uniform sampler2D depth;
layout(set = 0, binding = 4) uniform sampler2D gloss;    // The G-buffer's third target: w gloss.
layout(set = 0, binding = 5) uniform usampler2D stencil; // Bit 32: not moved by the ripples.

layout(push_constant) uniform Params {
    // [0..15] screen (u, v, depth) to view, [16..31] view to screen (ssr_trace's); [32..34] the
    // camera; [35..36] 1 / the target's size; [37] 1, or 2 to show red: traced here, green: the
    // game reflects there, blue: our ray hit; [38..39] uv to the stencil's texels; [40] the
    // export map; [41] steps of the full-size march (0: none), [42] how much each step grows;
    // [43..44] linear depth = 1 / ([44] * depth + [43]) (ssr_trace's constants 13, 14);
    // [45] the frame index (0-63), for the march's offset.
    float f[46];
} p;

layout(location = 0) out vec4 frag_color;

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

float DepthAt(vec2 uv) {
    return textureLod(depth, uv, 0.0).x;
}

/// Distance along the view in centimetres (reversed depth: 0 is infinitely far).
float Linear(float d) {
    return 1.0 / max(p.f[44] * d + p.f[43], 1e-9);
}

vec3 Position(vec2 uv, float d) {
    const vec4 h = vec4(Inv(0) * uv.x + Inv(4) * uv.y + Inv(8) * d + Inv(12),
                        Inv(1) * uv.x + Inv(5) * uv.y + Inv(9) * d + Inv(13),
                        Inv(2) * uv.x + Inv(6) * uv.y + Inv(10) * d + Inv(14),
                        Inv(3) * uv.x + Inv(7) * uv.y + Inv(11) * d + Inv(15));
    return h.xyz / h.w;
}

vec3 Camera() {
    return vec3(p.f[32], p.f[33], p.f[34]);
}

void Export(vec4 o) {
    const uint map = floatBitsToUint(p.f[40]);
    frag_color = vec4(o[map & 3u], o[(map >> 8) & 3u], o[(map >> 16) & 3u], o[(map >> 24) & 3u]);
}

float Keep(float x) {
    return (isnan(x) || isinf(x)) ? 0.0 : clamp(x, -65504.0, 65504.0);
}

/// Whether a point on the ray is behind the surface there by less than `thick` centimetres.
bool Inside(float at_z, float there, float thick) {
    return at_z < there && Linear(at_z) - Linear(there) < thick;
}

/// The traced hit's uv (xy) and how sure it is (w, 0: no hit).
vec4 Trace(vec2 uv, float d, vec3 n, out float facing) {
    facing = 0.0;
    const vec3 pos = Position(uv, d);
    const vec3 i = normalize(pos - Camera());
    const vec3 r = i - 2.0 * dot(i, n) * n;
    facing = dot(r, i);
    if (facing < 0.25) {
        return vec4(0.0);
    }
    // One unit along the reflection on the screen: the march's direction and depth slope.
    const vec3 q = pos + r;
    const float sw = Proj(3) * q.x + Proj(7) * q.y + Proj(11) * q.z + Proj(15);
    const vec3 sq = vec3(Proj(0) * q.x + Proj(4) * q.y + Proj(8) * q.z + Proj(12),
                         Proj(1) * q.x + Proj(5) * q.y + Proj(9) * q.z + Proj(13),
                         Proj(2) * q.x + Proj(6) * q.y + Proj(10) * q.z + Proj(14)) / sw;
    const vec2 t = vec2(0.5 + 0.5 * sq.x, 0.5 - 0.5 * sq.y) - uv;
    const float tlen = length(t);
    if (tlen < 1e-6 || sw <= 0.0) {
        return vec4(0.0);
    }
    const vec3 dir = vec3(t / tlen, (sq.z - d) / tlen);
    // 1.5 pixels a step at first, each growing. Every sample is moved by a fraction j of its own
    // step (interleaved gradient noise, changing every frame): sample k is at
    // s0 * (g^(k+j) - 1) / (g - 1). Moving only the start (by up to 1.5 px) left the far steps,
    // 20-40 px long, in lockstep between neighbours, and thin things (bollards, poles, people)
    // were caught or missed in whole rows: the bars on wet streets. Now that is grain, which
    // the upscaler averages over frames.
    const int steps = int(p.f[41]);
    const float grow = p.f[42];
    const vec2 noise_at = gl_FragCoord.xy + 5.588238 * p.f[45];
    const float jitter = fract(52.9829189 * fract(dot(noise_at, vec2(0.06711056, 0.00583715))));
    const float s0 = 1.5 * p.f[36];
    float step_by = s0 * pow(grow, jitter);
    const float lead = grow > 1.0001 ? s0 * (pow(grow, jitter) - 1.0) / (grow - 1.0) : s0 * jitter;
    vec3 at = vec3(uv, d) + dir * lead;
    vec3 last = at;
    float last_lin = Linear(d);
    float thick = 0.0;
    int hit = -1;
    for (int k = 0; k < steps; ++k) {
        last = at;
        at += dir * step_by;
        if (any(lessThan(at.xy, vec2(0.0))) || any(greaterThan(at.xy, vec2(1.0))) || at.z <= 0.0) {
            break;
        }
        const float there = DepthAt(at.xy);
        const float at_lin = Linear(at.z);
        // Behind a surface by less than its thickness: a thin thing (a pole, a leaf, a person)
        // is passed behind, not taken for a wall the reflection smears down from.
        if (at.z < there) {
            thick = max(35.0 + 0.025 * Linear(there), 0.75 * abs(at_lin - last_lin));
            if (at_lin - Linear(there) < thick) {
                hit = k;
                break;
            }
        }
        last_lin = at_lin;
        step_by *= grow;
    }
    if (hit < 0) {
        return vec4(0.0);
    }
    // Refined by the same test: the step before may itself be behind something thin the ray
    // passed, and refining by depth alone would stop there, in bands a step apart.
    vec3 lo = last;
    vec3 hi = at;
    for (int k = 0; k < 5; ++k) {
        const vec3 mid = 0.5 * (lo + hi);
        if (Inside(mid.z, DepthAt(mid.xy), thick)) {
            hi = mid;
        } else {
            lo = mid;
        }
    }
    // A surface the ray meets from behind (its normal along the ray) is the back of something
    // the ray passed: no reflection of it.
    const vec3 hn = normalize(Unfold(2.0 * textureLod(normals, hi.xy, 0.0).zw - 1.0));
    const float front = 1.0 - smoothstep(0.1, 0.45, dot(hn, r));
    const vec2 edge = min(hi.xy, 1.0 - hi.xy);
    const float end = float(steps);
    const float sure = smoothstep(0.0, 0.08, edge.x) * smoothstep(0.0, 0.08, edge.y) *
                       (1.0 - smoothstep(0.7 * end, end, float(hit))) *
                       smoothstep(0.25, 0.45, facing) * front;
    return vec4(hi.xy, 0.0, sure);
}

/// The game's quarter-size result at uv through a tent of four bilinear taps half a quarter
/// texel apart: its rows of weight 0 (it traces every other one) average out instead of
/// showing as strips. rgb is premultiplied by w: the sum normalised by the total weight.
vec4 GameReflection(vec2 uv) {
    // Its rows come out filled and empty by turns (one quarter texel tall, smeared sideways by
    // the game's blur), which showed as bars and boxes on wet streets. Five rows tall in a tent
    // (1 2 3 2 1), two columns half a texel either side: every pixel sees filled rows.
    const vec2 t = 1.0 / vec2(textureSize(ssr, 0));
    vec4 s = vec4(0.0);
    float filled = 0.0;
    for (int y = -2; y <= 2; ++y) {
        const float k = float(3 - abs(y));
        const vec2 at = uv + vec2(0.0, float(y) * t.y);
        const vec4 a = textureLod(ssr, at - vec2(0.5 * t.x, 0.0), 0.0);
        const vec4 b = textureLod(ssr, at + vec2(0.5 * t.x, 0.0), 0.0);
        s += k * (a + b);
        filled += k * (step(1e-4, a.w) + step(1e-4, b.w));
    }
    s = (any(isnan(s)) || any(isinf(s))) ? vec4(0.0) : s;
    // rgb is premultiplied by w: normalised by the total weight. The weight is the mean over the
    // filled taps, so empty rows between filled ones no longer halve it or cut it to 0; where
    // under a third of the kernel is filled it fades out (an edge of the reflection).
    const float w = filled > 0.0 ? s.w / filled : 0.0;
    return vec4(s.w > 1e-4 ? clamp(s.rgb / s.w, 0.0, 64.0) : vec3(0.0),
                clamp(w * smoothstep(0.0, 6.0, filled), 0.0, 1.0));
}

void main() {
    const vec2 uv = gl_FragCoord.xy * vec2(p.f[35], p.f[36]);
    const vec4 nn = textureLod(normals, uv, 0.0);
    const vec3 detail = normalize(Unfold(2.0 * nn.xy - 1.0));
    const vec3 smooth_n = normalize(Unfold(2.0 * nn.zw - 1.0));
    // How much the surface curves within this 2x2 quad (uniform control flow, before any
    // branch): rocks, people and debris turn a single mirror ray into noise.
    const float bend = length(fwidth(smooth_n));
    // The game's: the ripples move where the reflection is read, except where the stencil says;
    // a third as far, as our sharper result tore along them.
    const vec2 ripple = 0.1 * (smooth_n.xy - detail.xy);
    const ivec2 st = ivec2(uv * vec2(p.f[38], p.f[39]));
    const bool still = (texelFetch(stencil, st, 0).x & 32u) != 0u;
    const vec4 frame = textureLod(lit, uv, 0.0);

    // Traced only where it shows: the frame reflects here (w), the surface is glossy and flat.
    const float shows = smoothstep(0.0, 0.02, frame.w);
    const float mirror = smoothstep(0.55, 0.85, textureLod(gloss, uv, 0.0).w) *
                         (1.0 - smoothstep(0.02, 0.08, bend)) * shows;
    const bool debug = p.f[37] > 1.5;
    const float d = DepthAt(uv);
    float facing = 0.0;
    vec4 traced = vec4(0.0);
    if (p.f[41] > 0.0 && mirror >= 0.01 && d > 0.0) {
        traced = Trace(uv, d, smooth_n, facing);
    }
    const float k = mirror * traced.w;
    // The game's result (ten taps) only where the traced colour doesn't replace it outright.
    const vec4 game = k < 0.999 || debug ? GameReflection(still ? uv : uv + 0.35 * ripple)
                                         : vec4(0.0, 0.0, 0.0, 1.0);
    vec3 reflection = game.rgb;
    float weight = game.w;
    vec3 shown = vec3(mirror, game.w > 1e-3 ? 1.0 : 0.0, traced.w);
    {
        if (k > 0.0) {
            // Point sampled: at an outline the sky behind would bleed in. Moved by the ripples a
            // tenth as far as the game's, so rain wrinkles the reflection instead of tearing it.
            // Capped: a lamp or headlight made stronger would pass half float's range.
            vec3 colour = textureLod(lit, traced.xy + (still ? vec2(0.0) : 0.1 * ripple), 0.0).rgb;
            colour = any(isnan(colour)) || any(isinf(colour)) ? vec3(0.0) : clamp(colour, 0.0, 64.0);
            const vec3 from_game = weight > 0.01 ? reflection : colour;
            // Up to 1.6 times the game's at a grazing look along a wet street, less looking down.
            const float graze = smoothstep(0.4, 0.95, facing);
            reflection = mix(from_game, colour, k) * (1.0 + 0.6 * k * (0.3 + 0.7 * graze));
            weight = mix(weight, 1.0, k);
        }
    }
    if (debug) {
        // Small: this is drawn before the tone mapping, bloom and upscaling.
        Export(vec4(0.4 * shown, 1.0));
        return;
    }
    // As the game's: rgb + reflection times the frame's weight. Export() places the channels
    // as the target holds them, so this is in plain r, g, b order.
    const vec3 c = frame.rgb + reflection * frame.w;
    Export(vec4(Keep(c.x), Keep(c.y), Keep(c.z), Keep(weight)));
}
