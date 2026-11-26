// SPDX-FileCopyrightText: Copyright 2026 InfamousSecondSon-PC
// SPDX-License-Identifier: GPL-2.0-or-later

// Replacement for the game's debris pixel shader 0x0f123a9f: the powers' and explosions' chips,
// shards and embers, drawn as meshes into the G-buffer with debris_light_walk.vert. Written from
// its SPIR-V. kLook 0 draws what the game's does; 1 gives the glowing ones incandescent cracks
// and hotter middles.
#version 460
#extension GL_EXT_fragment_shader_barycentric : require
#extension GL_EXT_demote_to_helper_invocation : require

// Replaced when the shader is made (PipelineCache::GetGameShader).
layout(constant_id = 0) const uint kLook = 0xEFFEC7A1u;

layout(set = 0, binding = 0, std430) readonly buffer Params { float data[]; } params;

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

layout(set = 0, binding = 1) uniform texture2D dither;
layout(set = 0, binding = 2) uniform texture2D surface;
layout(set = 0, binding = 3) uniform sampler dither_sampler;
layout(set = 0, binding = 4) uniform sampler surface_sampler;

// Normal.
layout(location = 0) pervertexEXT in vec4 a0[3];
// xy place in the texture, z gloss.
layout(location = 1) pervertexEXT in vec4 a1[3];
// Colour, w how much is left of it as it fades out.
layout(location = 2) pervertexEXT in vec4 a2[3];
// xyz place in the dither (screen linear).
layout(location = 3) pervertexEXT in vec4 a3[3];
// Glow.
layout(location = 4) pervertexEXT in vec4 a4[3];
// Light on the front and the back.
layout(location = 5) pervertexEXT in vec4 a5[3];
layout(location = 6) pervertexEXT in vec4 a6[3];

layout(location = 0) out vec4 out_colour;
layout(location = 1) out vec4 out_normal;
layout(location = 2) out vec4 out_material;
layout(location = 3) out vec4 out_unused;
layout(location = 4) out vec4 out_light;
layout(location = 5) out vec4 out_glow;

vec4 Lerp(vec4 p0, vec4 p1, vec4 p2, vec3 b) {
    return p0 + (p1 - p0) * b.y + (p2 - p0) * b.z;
}
#define AT(a) Lerp(a[0], a[1], a[2], gl_BaryCoordEXT)

vec3 Keep(vec3 c) {
    return any(isnan(c)) ? vec3(0.0) : clamp(c, -65504.0, 65504.0);
}

float Hash(vec2 p) {
    uvec2 q = uvec2(ivec2(p)) * uvec2(1597334673u, 3812015801u);
    uint n = (q.x ^ q.y) * 1597334673u;
    n ^= n >> 16;
    return float(n & 0xffffffu) * (1.0 / 16777215.0);
}

float Noise(vec2 p) {
    const vec2 i = floor(p);
    const vec2 f = p - i;
    const vec2 u = f * f * (3.0 - 2.0 * f);
    return mix(mix(Hash(i), Hash(i + vec2(1, 0)), u.x),
               mix(Hash(i + vec2(0, 1)), Hash(i + vec2(1, 1)), u.x), u.y);
}

void main() {
    const uint off = bitfieldExtract(push_data.buf_offsets0.x, 0, 8) >> 2u;
    const vec4 i1 = AT(a1);
    const vec4 i2 = AT(a2);
    const vec3 d = Lerp(a3[0], a3[1], a3[2], gl_BaryCoordNoPerspEXT).xyz;
    const vec4 tex = texture(sampler2D(surface, surface_sampler), i1.xy);
    const vec2 turned = vec2(1.26 * d.x + 0.642 * d.y, 1.26 * d.y - 0.642 * d.x);
    const float noise = texture(sampler2D(dither, dither_sampler), turned).x +
                        texture(sampler2D(dither, dither_sampler), d.xy).x;
    const vec2 cell_size = fwidth(i1.xy);
    if (!(i2.w >= fract(fract(noise) + d.z)) || params.data[2u + off] > tex.a) {
        demote;
        return;
    }

    const vec3 n = normalize(AT(a0).xyz);
    vec2 oct = n.xy / (abs(n.x) + abs(n.y) + abs(n.z));
    if (n.z < 0.0) {
        oct = (1.0 - abs(oct.yx)) * vec2(oct.x >= 0.0 ? 1.0 : -1.0, oct.y >= 0.0 ? 1.0 : -1.0);
    }

    vec3 glow = AT(a4).rgb * tex.rgb * (tex.a * i2.w);
    if (kLook == 1u) {
        const float peak = max(glow.r, max(glow.g, glow.b));
        if (peak > 0.01) {
            // Cracks: thin bright lines between cooling plates, left out where a pixel covers one.
            const vec2 p = i1.xy * 9.0;
            const float pixel = 9.0 * max(cell_size.x, cell_size.y);
            const float shown = clamp(2.0 - 3.0 * pixel, 0.0, 1.0);
            const float ridge = 1.0 - abs(2.0 * Noise(p + Noise(p * 0.5) * 1.7) - 1.0);
            const float cracks = ridge * ridge * ridge * ridge;
            const float bright = smoothstep(0.15, 0.8, max(tex.r, max(tex.g, tex.b)));
            // Embers breathe: waves of heat run through the plates.
            const float breath =
                0.8 + 0.4 * Noise(i1.xy * 3.0 + push_data.jitter_x * vec2(0.5, 0.35));
            glow *= breath * mix(1.0 + 0.5 * bright, 0.55 + 2.6 * cracks, 0.75 * shown);
        }
    }

    const vec4 front = AT(a5);
    const vec3 light = gl_FrontFacing ? front.rgb : AT(a6).rgb;
    out_colour = vec4(Keep((i2.rgb * tex.rgb).bgr), 0.0);
    out_normal = vec4(oct, oct) * 0.5 + 0.5;
    out_material = vec4(params.data[off], i1.z, i1.z, params.data[1u + off]);
    out_unused = vec4(0.0);
    out_light = vec4(Keep(light.bgr), front.w);
    out_glow = vec4(Keep(glow.bgr), 0.0);
}
