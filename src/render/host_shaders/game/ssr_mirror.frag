// SPDX-FileCopyrightText: Copyright 2026 InfamousSecondSon-PC
// SPDX-License-Identifier: GPL-2.0-or-later

// The game's reflection composite (ps 0xd08aae1, P451's first draw) in its place: the lit frame
// plus the reflection times the lit frame's reflection weight (its w). Everywhere: the game's
// quarter-size result as its composite reads it, moved by the rain's ripples as the game moves
// it. On glossy surfaces (wet streets, polished floors, cars): the colour of a ray traced at
// full size through the depth into the lit frame, moved by the ripples a fifth as far (the
// game's offset tears a sharp reflection to strips). docs/native/reflections.md.
#version 450

layout(set = 0, binding = 0) uniform sampler2D ssr;      // The game's quarter-size result.
layout(set = 0, binding = 1) uniform sampler2D lit;      // The lit frame, w the reflection weight.
layout(set = 0, binding = 2) uniform sampler2D normals;  // xy the detail normal, zw the smooth.
layout(set = 0, binding = 3) uniform sampler2D depth;
layout(set = 0, binding = 4) uniform sampler2D gloss;    // The G-buffer's third target: w gloss.
layout(set = 0, binding = 5) uniform usampler2D stencil; // Bit 32: not moved by the ripples.

layout(push_constant) uniform Params {
    // [0..15] screen (u, v, depth) to view, [16..31] view to screen (ssr_trace's); [32..34] the
    // camera; [35..36] 1 / the target's size; [37] 1, or 2 to show red: glossy enough, green:
    // the game reflects there, blue: our ray hit; [38..39] uv to the stencil's texels; [40] the
    // export map.
    float f[41];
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
    return (isnan(x) || isinf(x)) ? x : clamp(x, -65504.0, 65504.0);
}

/// Whether a point on the ray is behind the surface there (reversed depth: smaller is farther)
/// by less than `thick` centimetres along the view.
bool Inside(vec3 at, float there, float thick) {
    return at.z < there && distance(Position(at.xy, at.z), Camera()) -
                                   distance(Position(at.xy, there), Camera()) < thick;
}

/// The traced reflection's colour and how sure the hit is (0: no hit).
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
    if (tlen < 1e-6) {
        return vec4(0.0);
    }
    const vec2 dir = t / tlen;
    const float slope = (sq.z - d) / tlen;
    // 1.5 pixels a step at first, growing to about 40 by the last; the start moved by up to a
    // step per pixel, so where a thin thing is caught or missed shows as fine grain the
    // upscaler smooths, not as stair steps.
    float step_by = 1.5 * p.f[36];
    const float jitter = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));
    vec3 at = vec3(uv, d) + vec3(dir, slope) * step_by * jitter;
    vec3 last = at;
    float last_dist = distance(pos, Camera());
    bool hit = false;
    float steps = 0.0;
    float thick = 0.0;
    for (int k = 0; k < 56; ++k) {
        last = at;
        at += vec3(dir, slope) * step_by;
        if (any(lessThan(at.xy, vec2(0.0))) || any(greaterThan(at.xy, vec2(1.0))) || at.z <= 0.0) {
            break;
        }
        const float there = DepthAt(at.xy);
        // Behind the surface (reversed depth: smaller is farther).
        if (at.z < there) {
            // By how much, in centimetres along the view: a thin thing (a pole, a leaf, a
            // person) is passed behind, not taken for a wall the reflection smears down from.
            const float ray_dist = distance(Position(at.xy, at.z), Camera());
            thick = max(35.0 + 0.025 * distance(Position(at.xy, there), Camera()),
                        0.75 * abs(ray_dist - last_dist));
            if (Inside(at, there, thick)) {
                hit = true;
                steps = float(k);
                break;
            }
        }
        last_dist = distance(Position(at.xy, at.z), Camera());
        step_by *= 1.06;
    }
    if (!hit) {
        return vec4(0.0);
    }
    // Refined by the same test: the step before may itself be behind something thin the ray
    // passed, and refining by depth alone would stop there, in bands a step apart.
    vec3 lo = last;
    vec3 hi = at;
    for (int k = 0; k < 6; ++k) {
        const vec3 mid = 0.5 * (lo + hi);
        if (Inside(mid, DepthAt(mid.xy), thick)) {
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
    const float sure = smoothstep(0.0, 0.08, edge.x) * smoothstep(0.0, 0.08, edge.y) *
                       (1.0 - smoothstep(40.0, 56.0, steps)) * smoothstep(0.25, 0.45, facing) *
                       front;
    return vec4(hi.xy, 0.0, sure);
}

void main() {
    const vec2 uv = gl_FragCoord.xy * vec2(p.f[35], p.f[36]);
    const vec4 nn = textureLod(normals, uv, 0.0);
    const vec3 detail = normalize(Unfold(2.0 * nn.xy - 1.0));
    const vec3 smooth_n = normalize(Unfold(2.0 * nn.zw - 1.0));
    // The game's: the ripples move where the reflection is read, except where the stencil says.
    const vec2 ripple = 0.1 * (smooth_n.xy - detail.xy);
    const ivec2 st = ivec2(uv * vec2(p.f[38], p.f[39]));
    const bool still = (texelFetch(stencil, st, 0).x & 32u) != 0u;
    const vec4 game = textureLod(ssr, still ? uv : uv + ripple, 0.0);
    const vec4 frame = textureLod(lit, uv, 0.0);

    vec3 reflection = game.w != 0.0 ? game.rgb / game.w : vec3(0.0);
    float weight = game.w;
    const float mirror = smoothstep(0.55, 0.85, textureLod(gloss, uv, 0.0).w);
    const bool debug = p.f[37] > 1.5;
    vec3 shown = vec3(mirror, game.w > 1e-4 ? 1.0 : 0.0, 0.0);
    const float d = DepthAt(uv);
    if (mirror >= 0.01 && d > 0.0) {
        float facing;
        const vec4 traced = Trace(uv, d, smooth_n, facing);
        const float k = mirror * traced.w;
        shown.b = traced.w;
        if (k > 0.0) {
            // Point sampled: at an outline the sky behind would bleed in. Moved by the ripples a
            // fifth as far as the game's, so rain wrinkles the reflection instead of tearing it.
            // Capped: a lamp or headlight made stronger would pass half float's range.
            vec3 colour = textureLod(lit, traced.xy + (still ? vec2(0.0) : 0.2 * ripple), 0.0).rgb;
            colour = any(isnan(colour)) ? vec3(0.0) : clamp(colour, 0.0, 64.0);
            const vec3 from_game = weight > 0.01 ? clamp(reflection, 0.0, 64.0) : colour;
            // Up to 1.6 times the game's at a grazing look along a wet street, less looking down.
            const float graze = smoothstep(0.4, 0.95, facing);
            reflection = mix(from_game, colour, k) * (1.0 + 0.6 * k * (0.3 + 0.7 * graze));
            weight = mix(weight, 1.0, k);
        }
    }
    if (debug) {
        Export(vec4(20.0 * shown.r, 20.0 * shown.g, 20.0 * shown.b, 1.0));
        return;
    }
    // As the game's: rgb + reflection times the frame's weight. Export() places the channels
    // as the target holds them, so this is in plain r, g, b order.
    const vec3 c = frame.rgb + reflection * frame.w;
    Export(vec4(Keep(c.x), Keep(c.y), Keep(c.z), Keep(weight)));
}
