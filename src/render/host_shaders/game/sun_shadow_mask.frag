// SPDX-FileCopyrightText: Copyright 2026 InfamousSecondSon-PC
// SPDX-License-Identifier: GPL-2.0-or-later

// Replacement for the game's sun shadow mask pixel shader 0x9dc08a71, the full-screen pass each of
// the cascades draws into the R8 mask (P431, P435; the far one, ps 0x624af48a, P439,
// with a 3x3 tent of 4 compares and the same interface) after its 2048x2048 map. The
// game's filters a fixed 5x5 texel tent (16 bilinear compares). This one has shadows that are hard
// where they touch what casts them and soft further away (percentage-closer soft shadows):
//
//   1. the same position, normal offset and map coordinates as the game's;
//   2. a search of 8 gathers (32 texels) for what is in front of the pixel toward the sun, and how far
//      (lit and fully shadowed pixels stop here);
//   3. a disk of 12 or 20 compares whose size is that distance times the sun's spread, in cm, so it is
//      the same on both cascades;
//   4. the game's strength, distance fade and cascade slab.
//
// Written from the translated SPIR-V; the bindings are the emulator's for the game's shader.
#version 460
#extension GL_EXT_fragment_shader_barycentric : require
#extension GL_EXT_samplerless_texture_functions : require

layout(set = 0, binding = 0, std430) readonly buffer FrameC { float data[]; } b0;
layout(set = 0, binding = 1, std430) readonly buffer ShadowC { float data[]; } b1;
layout(set = 0, binding = 2, std430) readonly buffer ViewC { float data[]; } b2;

layout(push_constant, std430) uniform AuxData {
    float xoffset;
    float yoffset;
    float xscale;
    float yscale;
    uvec4 buf_offsets0;
    uvec4 buf_offsets1;
    uvec2 buf_offsets2;
    float jitter_x;
    float jitter_y;
} push_data;

layout(set = 0, binding = 3) uniform texture2D normals;   // G-buffer 1: zw octahedral normal.
layout(set = 0, binding = 4) uniform utexture2D stencil;  // Bit 2: translucent.
layout(set = 0, binding = 5) uniform texture2D depth;
layout(set = 0, binding = 6) uniform texture2D shadow_map;
layout(set = 0, binding = 7) uniform sampler s_linear;
layout(set = 0, binding = 8) uniform samplerShadow s_compare;

layout(location = 0) pervertexEXT in vec4 a0[3];
layout(location = 1) pervertexEXT in vec4 a1[3];
layout(location = 0) out vec4 out0;

uint o0, o1, o2;
float B0(uint i) { return b0.data[o0 + i]; }
float B1(uint i) { return b1.data[o1 + i]; }
float B2(uint i) { return b2.data[o2 + i]; }

vec4 Lerp(vec4 p0, vec4 p1, vec4 p2, vec3 b) {
    return p0 + (p1 - p0) * b.y + (p2 - p0) * b.z;
}

vec3 Unfold(vec2 e) {
    const float rest = 1.0 - abs(e.x);
    const float z = rest - abs(e.y);
    if (rest < abs(e.y)) {
        const float s = 0.0 <= e.x ? 1.0 : -1.0;
        return vec3(s - s * abs(e.y), 0.0 <= e.y ? rest : -rest, z);
    }
    return vec3(e, z);
}

// The sun's spread: penumbra width per cm from the occluder. The real sun is ~0.0093; a little
// wider reads as a sky-lit day without washing out short shadows.
const float kSpread = 0.016;
const float kMinRadius = 1.25; // Texels: never harder than the game's tent.
const float kMaxRadius = 11.0;
const float kSearch = 12.0;    // Texels.

vec2 Vogel(uint i, uint n, float turn) {
    const float r = sqrt((float(i) + 0.5) / float(n));
    const float a = float(i) * 2.39996323 + turn;
    return r * vec2(cos(a), sin(a));
}

void main() {
    o0 = bitfieldExtract(push_data.buf_offsets0.x, 0, 8) >> 2u;
    o1 = bitfieldExtract(push_data.buf_offsets0.x, 8, 8) >> 2u;
    o2 = bitfieldExtract(push_data.buf_offsets0.x, 16, 8) >> 2u;
    const vec3 bary = gl_BaryCoordNoPerspEXT;

    const vec4 t = Lerp(a0[0], a0[1], a0[2], bary);
    const vec2 uv = vec2(uintBitsToFloat(0xfffffffeu & floatBitsToUint(t.x)), t.y);
    const vec4 g = texture(sampler2D(normals, s_linear), uv);
    const vec3 n = normalize(Unfold(2.0 * g.zw - 1.0));

    float side = 1.0;
    if (0u != (4u & texelFetch(stencil, ivec2(gl_FragCoord.xy), 0).x)) {
        side = sign(-dot(vec3(B0(20u), B0(21u), B0(22u)), n));
    }

    const float d = texture(sampler2D(depth, s_linear), uv).x;
    const vec4 ray = Lerp(a1[0], a1[1], a1[2], bary);
    vec4 h = vec4(B2(24u), B2(25u), B2(26u), B2(27u)) * d + ray;
    const float bias = (B1(105u) - B1(104u)) * clamp(B1(50u) * d + B1(51u), 0.0, 1.0) + B1(104u);
    h.xyz += n * (side * h.w * bias);

    const float den = B1(35u) * h.x + B1(39u) * h.y + B1(43u) * h.z + B1(47u) * h.w;
    const float inv = 1.0 / den;
    const vec2 coord = vec2(B1(32u) * h.x + B1(36u) * h.y + B1(40u) * h.z + B1(44u) * h.w,
                            B1(33u) * h.x + B1(37u) * h.y + B1(41u) * h.z + B1(45u) * h.w) * inv;
    const float ref = (B1(34u) * h.x + B1(38u) * h.y + B1(42u) * h.z + B1(46u) * h.w) * inv;
    const float size = B1(100u);
    const float texel = B1(101u);

    // Map units per cm (the map is an orthographic one: its w row is (0, 0, 0, B47)).
    const float w_row = max(abs(B1(47u)), 1e-12);
    const float uv_per_cm = length(vec3(B1(32u), B1(36u), B1(40u))) / w_row;
    const float z_per_cm = max(length(vec3(B1(34u), B1(38u), B1(42u))) / w_row, 1e-12);

    // A turn of the disks per pixel, in a 4x4 pattern (fine, and steady from frame to frame).
    const uint bayer[16] = uint[](0u, 8u, 2u, 10u, 12u, 4u, 14u, 6u, 3u, 11u, 1u, 9u, 15u, 7u, 13u, 5u);
    const uvec2 q = uvec2(gl_FragCoord.xy) & 3u;
    const float turn = float(bayer[q.y * 4u + q.x]) * (6.2831853 / 16.0);

    // 2. What is in front, toward the sun: 8 gathers of 4 compares (the middle and 7 around),
    // and only where some are and some aren't, the depths of the same texels.
    vec2 at[8];
    vec4 open[8];
    float blocked = 0.0;
    at[0] = coord;
    for (uint i = 1u; i < 8u; ++i) {
        at[i] = coord + Vogel(i - 1u, 7u, turn) * (kSearch * texel);
    }
    for (uint i = 0u; i < 8u; ++i) {
        open[i] = textureGather(sampler2DShadow(shadow_map, s_compare), at[i], ref);
        blocked += 4.0 - dot(open[i], vec4(1.0));
    }

    float filtered;
    if (blocked < 0.01) {
        filtered = 1.0;
    } else if (blocked > 31.99) {
        filtered = 0.0;
    } else {
        // 3. The penumbra from how far the occluders are.
        float blocker = 0.0;
        for (uint i = 0u; i < 8u; ++i) {
            const vec4 raw = textureGather(sampler2D(shadow_map, s_linear), at[i], 0);
            blocker += dot(raw, vec4(1.0) - open[i]);
        }
        const float dist_cm = abs(ref - blocker / blocked) / z_per_cm;
        const float radius = clamp(dist_cm * kSpread * uv_per_cm * size, kMinRadius, kMaxRadius);
        // Narrow penumbrae (most of them, near contact) need fewer taps.
        const uint taps = radius < 3.0 ? 12u : 20u;
        float sum = 0.0;
        for (uint i = 0u; i < taps; ++i) {
            const vec2 p = coord + Vogel(i, taps, turn + 0.4) * (radius * texel);
            sum += textureLod(sampler2DShadow(shadow_map, s_compare), vec3(p, ref), 0.0);
        }
        filtered = sum / float(taps);
    }

    // 4. The game's strength, fade toward lit with distance, and the cascade's slab.
    const float shadow = clamp(B1(102u) * filtered + B1(103u), 0.0, 1.0);
    const float fade = clamp(B1(48u) * d + B1(49u), 0.0, 1.0);
    const float slab = clamp(B1(54u) * d - B1(52u) * B1(54u), 0.0, 1.0) *
                       clamp(B1(55u) * d - B1(53u) * B1(55u), 0.0, 1.0);
    const float result = slab * (shadow + fade - shadow * fade);
    out0 = vec4(result, result, 0.0, 0.0);
}
