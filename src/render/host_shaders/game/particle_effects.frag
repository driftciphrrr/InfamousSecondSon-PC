// SPDX-FileCopyrightText: Copyright 2026 InfamousSecondSon-PC
// SPDX-License-Identifier: GPL-2.0-or-later

// Replacement for the game's particle pixel shader 0x24dad4be, which draws every sprite of every
// power (smoke, fire, neon, video) in one indirect draw with particle_light_walk.vert. Written
// from its SPIR-V, shaded once a pixel (the target has one sample). With kLook at 0 it draws what
// the game's does; at 1 the effects are enhanced:
//  - smoke keeps the shape its texture has, as thick as it is dense: it billows and has finer
//    swirls, and the light marches to the sun and the sky through it. Thin edges light up against
//    the sun;
//  - glowing sprites have hot cores, so the bloom and the tone mapping see a wider range;
//  - fire, neon and video are drawn through with filaments, fixed in the world, so they flow as
//    the sprites move and go on unbroken from one sprite of a trail to the next;
//  - what a sprite shows (kArt, from a table in our array of the 512 wide sprites,
//    game_textures.cpp) picks how it is shaded: splashes as water, video as crisp pixels, litter
//    and glass as solid, sparks as points of light.
#version 460
#extension GL_EXT_fragment_shader_barycentric : require
#extension GL_EXT_demote_to_helper_invocation : require

// Replaced when the shader is made (PipelineCache::GetGameShader): 0 the game's look, 1 enhanced.
layout(constant_id = 0) const uint kLook = 0xEFFEC7A1u;

layout(set = 0, binding = 0, std430) readonly buffer Materials { uint data[]; } materials;
layout(set = 0, binding = 1, std430) readonly buffer Depths { float data[]; } depths;
layout(set = 0, binding = 2, std430) readonly buffer Lights { float data[]; } lights;
layout(set = 0, binding = 3, std430) readonly buffer Views { float data[]; } views;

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

layout(set = 0, binding = 4) uniform texture2D scene_depth;
layout(set = 0, binding = 5) uniform texture2DArray sprites64;
layout(set = 0, binding = 6) uniform texture2DArray sprites512;
layout(set = 0, binding = 7) uniform texture2DArray sprites256;
layout(set = 0, binding = 8) uniform texture2DArray sprites128;
layout(set = 0, binding = 9) uniform texture2D shadow_map;
layout(set = 0, binding = 10) uniform sampler point_clamp;
layout(set = 0, binding = 11) uniform sampler linear_wrap;
layout(set = 0, binding = 12) uniform samplerShadow shadow_compare;

// xy place in the sprite, z additive share, w 1 / soft thickness.
layout(location = 0) pervertexEXT in vec4 a0[3];
// xyz place on screen (linear), w the world x (particle_light_walk.vert).
layout(location = 1) pervertexEXT in vec4 a1[3];
// Lit colour and alpha.
layout(location = 2) pervertexEXT in vec4 a2[3];
// Glow colour, w how much sun gets to it.
layout(location = 3) pervertexEXT in vec4 a3[3];
// Shadow map place.
layout(location = 4) pervertexEXT in vec4 a4[3];
// Normal, w the world y.
layout(location = 5) pervertexEXT in vec4 a5[3];
// Rectangle in the texture.
layout(location = 6) pervertexEXT in vec4 a6[3];
// x material, y texture layer, z a random number in 0..1 of the material's own.
layout(location = 7) pervertexEXT in vec4 a7[3];
// Fog.
layout(location = 8) pervertexEXT in vec4 a8[3];
// Ambient light, w the world z.
layout(location = 9) pervertexEXT in vec4 a9[3];

layout(location = 0) out vec4 frag_color;

vec4 Lerp(vec4 p0, vec4 p1, vec4 p2, vec3 b) {
    return p0 + (p1 - p0) * b.y + (p2 - p0) * b.z;
}
#define AT(a) Lerp(a[0], a[1], a[2], gl_BaryCoordEXT)

vec3 ToLinear(vec3 c) {
    return mix(c * 0.07739938050508499, pow((c + 0.055) * 0.9478673338890076, vec3(2.4)),
               greaterThan(c, vec3(0.04045)));
}

// What a sprite shows (sprite_art.inc). 0: not known.
const uint kArtWater = 1u;  // Splashes and foam.
const uint kArtDrops = 2u;  // Single drops.
const uint kArtFire = 3u;
const uint kArtSpark = 4u;
const uint kArtVideo = 5u;  // The Video power's broken pictures.
const uint kArtSolid = 6u;  // Litter, chips, moths: the game's look.
const uint kArtGlass = 7u;
const uint kArtSmoke = 8u;
const uint kArtArc = 9u;    // Filaments and ribbons of light.
const uint kArtFlat = 10u;  // Signs and marks: the game's look.

// game_textures.cpp: TableLayer, NoiseLayer.
const float kTableLayer = 16.0;
const float kNoiseLayer = 17.0;

uint material_at;
uint art = 0u;
bool own_noise = false;
uint tex_kind;
float tex_layer;

float Mat(uint i) {
    return uintBitsToFloat(materials.data[material_at + i]);
}

vec4 Sprite(vec2 uv, vec2 dx, vec2 dy) {
    const vec3 at = vec3(uv, tex_layer);
    if (tex_kind == 2u) {
        return textureGrad(sampler2DArray(sprites128, linear_wrap), at, dx, dy);
    }
    if (tex_kind == 1u) {
        return textureGrad(sampler2DArray(sprites256, linear_wrap), at, dx, dy);
    }
    if (tex_kind == 0u) {
        return textureGrad(sampler2DArray(sprites512, linear_wrap), at, dx, dy);
    }
    return textureGrad(sampler2DArray(sprites64, linear_wrap), at, dx, dy);
}

/// The sprite's own texture lookup: the mip chosen as the game's shader does.
vec4 SpriteHere(vec2 uv) {
    const vec3 at = vec3(uv, tex_layer);
    if (tex_kind == 2u) {
        return texture(sampler2DArray(sprites128, linear_wrap), at);
    }
    if (tex_kind == 1u) {
        return texture(sampler2DArray(sprites256, linear_wrap), at);
    }
    if (tex_kind == 0u) {
        return texture(sampler2DArray(sprites512, linear_wrap), at);
    }
    return texture(sampler2DArray(sprites64, linear_wrap), at);
}

/// The lens the material bends the sprite's coordinates with.
vec2 Bend(vec2 p, float r) {
    const float lens = Mat(7u);
    if (abs(lens) <= 0.001) {
        return p * 0.5 + 0.5;
    }
    const float n = 1.0 - lens;
    const float r2 = r * r;
    const float c = (max(0.0, -n) * r2 + max(0.0, n)) * r + (r2 - abs(n) * r2);
    return 0.5 * (p / max(r, 1e-6)) * c + 0.5;
}

/// The round fade toward the sprite's border.
float Round(float r) {
    const float f = clamp(r * Mat(1u) + Mat(0u), 0.0, 1.0);
    return f * f * (3.0 - 2.0 * f);
}

float Hash(vec2 p) {
    uvec2 q = uvec2(ivec2(p)) * uvec2(1597334673u, 3812015801u);
    uint n = (q.x ^ q.y) * 1597334673u;
    n ^= n >> 16;
    return float(n & 0xffffffu) * (1.0 / 16777215.0);
}

float Noise(vec2 p) {
    if (own_noise) {
        return textureLod(sampler2DArray(sprites512, linear_wrap), vec3(p / 16.0, kNoiseLayer), 0.0).a;
    }
    const vec2 i = floor(p);
    const vec2 f = p - i;
    const vec2 u = f * f * f * (f * (f * 6.0 - 15.0) + 10.0);
    return mix(mix(Hash(i), Hash(i + vec2(1, 0)), u.x),
               mix(Hash(i + vec2(0, 1)), Hash(i + vec2(1, 1)), u.x), u.y);
}

/// Wisps: two octaves of noise, the second bent by the first, left out where a pixel covers
/// more than a swirl. Around 0, within -1..1.
float Wisps(vec2 p, float pixel) {
    float sum = 0.0;
    float weight = 0.65;
    vec2 bend = vec2(0.0);
    for (int i = 0; i < 2; ++i) {
        const float n = Noise(p + bend) * 2.0 - 1.0;
        sum += n * weight * clamp(2.0 - 2.0 * pixel, 0.0, 1.0);
        bend += vec2(n, -n) * 0.55;
        p = mat2(1.6, 1.2, -1.2, 1.6) * p;
        pixel *= 2.0;
        weight *= 0.5;
    }
    return sum;
}

/// The world position at barycentrics (particle_light_walk.vert).
vec3 WorldAt(vec3 b) {
    const vec3 p0 = vec3(a1[0].w, a5[0].w, a9[0].w);
    return p0 + (vec3(a1[1].w, a5[1].w, a9[1].w) - p0) * b.y +
           (vec3(a1[2].w, a5[2].w, a9[2].w) - p0) * b.z;
}

float Hash3(vec3 p) {
    uvec3 q = uvec3(ivec3(p)) * uvec3(1597334673u, 3812015801u, 2798796415u);
    uint n = (q.x ^ q.y ^ q.z) * 1597334673u;
    n ^= n >> 15;
    n *= 2246822519u;
    n ^= n >> 13;
    return float(n & 0xffffffu) * (1.0 / 16777215.0);
}

float Noise3(vec3 p) {
    if (own_noise) {
        // A slice below and one above of the noise's layer, each at its own place in it.
        const float z = floor(p.z);
        float f = p.z - z;
        f = f * f * (3.0 - 2.0 * f);
        const vec2 at = p.xy + vec2(5.0, 11.0) * z + vec2(0.37, 0.71) * z;
        const float below =
            textureLod(sampler2DArray(sprites512, linear_wrap), vec3(at / 16.0, kNoiseLayer), 0.0).a;
        const float above = textureLod(sampler2DArray(sprites512, linear_wrap),
                                       vec3((at + vec2(5.37, 11.71)) / 16.0, kNoiseLayer), 0.0).a;
        return mix(below, above, f);
    }
    const vec3 i = floor(p);
    const vec3 f = p - i;
    const vec3 u = f * f * (3.0 - 2.0 * f);
    const vec4 near = vec4(Hash3(i), Hash3(i + vec3(1, 0, 0)), Hash3(i + vec3(0, 1, 0)),
                           Hash3(i + vec3(1, 1, 0)));
    const vec4 far = vec4(Hash3(i + vec3(0, 0, 1)), Hash3(i + vec3(1, 0, 1)),
                          Hash3(i + vec3(0, 1, 1)), Hash3(i + vec3(1, 1, 1)));
    const vec4 z = mix(near, far, u.z);
    const vec2 y = mix(z.xy, z.zw, u.y);
    return mix(y.x, y.y, u.x);
}

/// Two octaves of smooth noise, 0..1.
float Fbm3(vec3 p) {
    return 0.64 * Noise3(p) + 0.36 * Noise3(p * 2.13 + 5.7);
}

/// A flame's colour by how hot it is, 0..1: deep red, orange, yellow, nearly white.
vec3 Flame(float heat) {
    const vec3 a = mix(vec3(1.0, 0.075, 0.008), vec3(1.0, 0.27, 0.035), smoothstep(0.0, 0.4, heat));
    const vec3 b = mix(a, vec3(1.0, 0.56, 0.16), smoothstep(0.35, 0.7, heat));
    return mix(b, vec3(1.0, 0.86, 0.56), smoothstep(0.7, 1.0, heat));
}

/// Thin bright lines where noise crosses its middle, 0..1, about a third on average.
float Filaments(vec3 p) {
    const float n = 1.0 - abs(2.0 * Noise3(p) - 1.0);
    return n * n * n;
}

/// How much smoke a column of the sprite at `at` (0..1 across it) has, as an optical depth: from a
/// texture as blurred as `blur` says.
float Column(vec2 at, vec4 rect, vec2 dx, vec2 dy, float blur) {
    const vec2 q = at * 2.0 - 1.0;
    if (any(greaterThan(abs(q), vec2(1.0)))) {
        return 0.0;
    }
    const float r = length(q);
    const float a = Sprite(rect.xy + Bend(q, r) * rect.zw, dx * blur, dy * blur).a * Round(r);
    return -log(1.0 - min(a, 0.95));
}

/// The video power's broken pictures, drawn as the pixels they are: the texels kept square however
/// near, whole rows torn aside now and then, red and blue a little apart, and up close each texel
/// the three lamps of a screen.
vec4 VideoHere(vec2 uv, vec2 dx, vec2 dy, float time, vec3 world, float world_pixel) {
    const float res = tex_kind == 0u ? 512.0 : tex_kind == 1u ? 256.0 : tex_kind == 2u ? 128.0 : 64.0;
    vec2 t = uv * res;
    const vec2 pixel = max(abs(dx) + abs(dy), vec2(1e-5)) * res;
    const float near = 1.0 - smoothstep(0.35, 0.9, max(pixel.x, pixel.y));
    const float tick = floor(time * 14.0);
    const float row = floor(t.y / 3.0);
    const float torn = Hash(vec2(row + 64.0, tick + tex_layer * 7.0));
    t.x += torn > 0.90 ? (torn - 0.95) * 160.0 : 0.0;
    const vec2 seam = floor(t + 0.5);
    t = mix(t, seam + clamp((t - seam) / max(pixel, vec2(1e-3)), -0.5, 0.5), near);
    const float apart = 0.9 + (torn > 0.8 ? 2.0 : 0.0);
    const vec4 g = Sprite(t / res, dx, dy);
    const vec4 r = Sprite((t + vec2(apart, 0.0)) / res, dx, dy);
    const vec4 b = Sprite((t - vec2(apart, 0.0)) / res, dx, dy);
    vec4 c = vec4(r.r * r.a, g.g * g.a, b.b * b.a, max(g.a, 0.7 * max(r.a, b.a)));
    c.rgb /= max(c.a, 1e-3);
    // Lamps and lines, once a texel is several pixels wide.
    const float lamps = 1.0 - smoothstep(0.07, 0.17, max(pixel.x, pixel.y));
    const vec2 in_texel = fract(uv * res);
    const vec3 lamp = smoothstep(0.42, 0.18, abs(fract(in_texel.x - vec3(0.0, 0.333, 0.667) + 0.333) - 0.5) );
    c.rgb *= mix(vec3(1.0), 0.6 + 1.2 * lamp, 0.6 * lamps);
    c.rgb *= 1.0 - 0.25 * lamps * smoothstep(0.7, 0.95, in_texel.y);
    // A bright line runs down it.
    const float scan = fract(uv.y * 1.0 - time * 0.55);
    c.rgb *= 0.92 + 0.65 * exp(-scan * 26.0) + 0.10 * (Hash(floor(t / 4.0) + tick) - 0.5);
    // Toward its edges the picture breaks off block by block, the next to go the brightest.
    const vec2 block = floor(uv * res / 6.0);
    const float breaks = 0.08 + 0.50 * Hash(block + floor(time * 5.0 + 4.0 * Hash(block)) * 3.0);
    const float shown = 1.0 - smoothstep(0.12, 0.30, 1.0 / 6.0 * max(pixel.x, pixel.y));
    const float kept = smoothstep(breaks - 0.03, breaks + 0.03, c.a);
    const float rim = kept * (1.0 - smoothstep(breaks, breaks + 0.22, c.a));
    c.a *= mix(1.0, kept, 0.85 * shown);
    c.rgb *= 1.0 + 1.3 * rim * shown;
    // Projected: lines a hand apart through everything at once, and a sweep running up.
    const float lines = 1.0 - smoothstep(0.15, 0.45, world_pixel / 2.4);
    c.rgb *= 1.0 + 0.28 * lines * sin(world.z * (6.2831853 / 2.4) + 5.0 * time);
    const float sweep = fract((world.z + 0.15 * (world.x + world.y)) / 240.0 - 0.9 * time);
    c.rgb *= 1.0 + 1.1 * exp(-90.0 * (sweep - 0.5) * (sweep - 0.5));
    return c;
}

/// Turns a colour's hue by `turn` (radians).
vec3 HueTurn(vec3 c, float turn) {
    const vec3 k = vec3(0.57735);
    const float co = cos(turn);
    return max(c * co + cross(k, c) * sin(turn) + k * dot(k, c) * (1.0 - co), vec3(0.0));
}

void main() {
    const bool enhanced = kLook >= 1u;
    const float time = push_data.jitter_x;
    const uint off0 = bitfieldExtract(push_data.buf_offsets0.x, 0, 8) >> 2u;
    const uint off1 = bitfieldExtract(push_data.buf_offsets0.x, 8, 8) >> 2u;
    const uint off2 = bitfieldExtract(push_data.buf_offsets0.x, 16, 8) >> 2u;
    const uint off3 = bitfieldExtract(push_data.buf_offsets0.x, 24, 8) >> 2u;

    material_at = floatBitsToUint(a7[0].x) * 13u + off0;
    tex_kind = materials.data[material_at + 11u];
    tex_layer = roundEven(float(int(floatBitsToUint(a7[0].y))));

    if (enhanced && textureSize(sampler2DArray(sprites512, linear_wrap), 0).z > int(kNoiseLayer)) {
        own_noise = true;
        const uint layer = uint(tex_layer) & 255u;
        const uint row = min(tex_kind, 3u) * 2u + (layer >> 7u);
        art = uint(texelFetch(sampler2DArray(sprites512, linear_wrap),
                              ivec3(ivec2(layer & 127u, row) * 4 + 1, int(kTableLayer)), 0).a *
                       255.0 + 0.5);
    }

    const vec4 i0 = AT(a0);
    const vec4 i6 = AT(a6);
    const vec2 p = i0.xy * 2.0 - 1.0;
    const float r = length(p);
    const vec2 bent = Bend(p, r);
    const vec2 uv = i6.xy + bent * i6.zw;
    const vec2 uv_dx = dFdx(uv);
    const vec2 uv_dy = dFdy(uv);
    const vec4 i1 = Lerp(a1[0], a1[1], a1[2], gl_BaryCoordNoPerspEXT);

    // How far behind the scene the sprite is, in its soft thickness.
    const float d0 = depths.data[8u + off1];
    const float d1 = depths.data[9u + off1];
    const float there = textureLod(sampler2D(scene_depth, point_clamp), i1.xy, 0.0).x;
    const float behind = (1.0 / (d1 * i1.z + d0) - 1.0 / (d1 * there + d0)) * i0.w;
    if (behind >= 1.0) {
        demote;
        return;
    }

    vec4 tex = SpriteHere(uv);
    if (art == kArtVideo) {
        const vec3 here = WorldAt(gl_BaryCoordEXT);
        tex = VideoHere(uv, uv_dx, uv_dy, time, here,
                        max(length(dFdx(here)), length(dFdy(here))));
    }
    float alpha = tex.a * Round(r);
    if (!(alpha >= 0.001)) {
        demote;
        return;
    }

    tex.rgb = ToLinear(tex.rgb);
    const vec4 lit = AT(a2);
    const vec4 glow = AT(a3);
    const bool has_lit = lit.x + lit.y > -lit.z || 1.0 > i0.z;

    const float soft = clamp(behind, -1.0, 1.0);
    const float front = min(1.0, max(0.0, -soft));
    const float front2 = front * front;

    // The sprite's scale in the world, for the filaments: derivatives before anything is left out.
    float sprite_per_unit = 1.0;
    float world_pixel = 0.0;
    if (enhanced) {
        const vec3 e1 = WorldAt(vec3(0, 1, 0)) - WorldAt(vec3(1, 0, 0));
        const vec3 e2 = WorldAt(vec3(0, 0, 1)) - WorldAt(vec3(1, 0, 0));
        const vec2 l1 = a0[1].xy - a0[0].xy;
        const vec2 l2 = a0[2].xy - a0[0].xy;
        sprite_per_unit = clamp(
            sqrt((dot(l1, l1) + dot(l2, l2)) / max(dot(e1, e1) + dot(e2, e2), 1e-12)), 1e-4, 1e4);
        const vec3 here = WorldAt(gl_BaryCoordEXT);
        world_pixel = max(length(dFdx(here)), length(dFdy(here)));
    }

    // How much the sprite is smoke (lit, covering) instead of glow.
    float smoke = 0.0;
    // How much of the sun and of the sky's light gets to it.
    float smoke_sun = 1.0;
    float smoke_sky = 1.0;
    if (enhanced) {
        const float l = dot(lit.rgb, vec3(0.3333));
        const float g = dot(glow.rgb, vec3(0.3333));
        smoke = has_lit ? (1.0 - clamp(i0.z, 0.0, 1.0)) * (l + 0.02) / (l + 0.02 + 0.25 * g) : 0.0;
        // Mist is hundreds of barely visible sprites over the whole screen: left as they are.
        smoke *= smoothstep(0.03, 0.12, lit.a * alpha);
        if (art != 0u && art != kArtSmoke && art != kArtFire) {
            smoke = 0.0;
        }
        // Trails share their edges between particles: their own noise would show the seams.
        const vec2 l1 = a0[1].xy - a0[0].xy;
        const vec2 l2 = a0[2].xy - a0[0].xy;
        const float area = l1.x * l2.y - l1.y * l2.x;
        if (smoke > 0.01 && abs(area) > 1e-6 && materials.data[material_at + 10u] == 0u) {
            const vec2 seed = vec2(a7[0].z * 811.0, fract(a7[0].z * 137.0) * 613.0);
            const vec2 per = vec2(length(uv_dx / i6.zw), length(uv_dy / i6.zw));
            const float pixel = max(per.x, per.y);
            // It billows: its picture is bent by slow swirls, less toward its border.
            const float calm = clamp(1.0 - r * r, 0.0, 1.0);
            const vec2 at0 = i0.xy * 2.6 + seed + time * vec2(0.11, 0.07);
            const vec2 at1 = i0.xy * 6.1 + seed.yx - time * vec2(0.13, -0.21);
            const float e = 0.35;
            const float n0 = Noise(at0);
            const float n1 = Noise(at1);
            const vec2 turn0 = vec2(Noise(at0 + vec2(0.0, e)) - n0, n0 - Noise(at0 + vec2(e, 0.0)));
            const vec2 turn1 = vec2(Noise(at1 + vec2(0.0, e)) - n1, n1 - Noise(at1 + vec2(e, 0.0)));
            const vec2 moved = i0.xy + (turn0 * 0.16 + turn1 * 0.05) * calm * smoke;
            const vec2 q = moved * 2.0 - 1.0;
            const float qr = length(q);
            const vec4 bent_tex = Sprite(i6.xy + Bend(q, qr) * i6.zw, uv_dx, uv_dy);
            tex = mix(tex, vec4(ToLinear(bent_tex.rgb), bent_tex.a), smoothstep(0.0, 0.2, smoke));
            const float column = tex.a * Round(mix(r, qr, smoothstep(0.0, 0.2, smoke)));
            // Finer swirls than the texture has: more and less smoke along the ray, never an edge.
            float swirls = 0.0;
            float share = 0.55;
            vec2 fine_at = moved * 5.0 + seed + time * vec2(0.10, 0.26);
            float fine_pixel = 5.0 * pixel;
            vec2 fine_bend = vec2(n0, n1);
            for (int i = 0; i < 3; ++i) {
                const float n = Noise(fine_at + fine_bend) * 2.0 - 1.0;
                swirls += n * share * clamp(1.6 - 2.0 * fine_pixel, 0.0, 1.0);
                fine_bend += vec2(n, -n) * 0.6;
                fine_at = mat2(1.6, 1.2, -1.2, 1.6) * fine_at + time * vec2(0.05, 0.11);
                fine_pixel *= 2.0;
                share *= 0.55;
            }
            const float depth0 = -log(1.0 - min(column, 0.97));
            alpha = mix(alpha, 1.0 - exp(-depth0 * exp(1.15 * smoke * swirls)),
                        smoothstep(0.0, 0.2, smoke));

            // The light through it: smoke as thick toward the eye as its blurred column is dense.
            const vec3 w0 = WorldAt(vec3(1, 0, 0));
            const vec3 e1 = WorldAt(vec3(0, 1, 0)) - w0;
            const vec3 e2 = WorldAt(vec3(0, 0, 1)) - w0;
            const vec3 eye = vec3(views.data[44u + off3], views.data[45u + off3],
                                  views.data[46u + off3]);
            const vec3 to_sun = -vec3(lights.data[20u + off2], lights.data[21u + off2],
                                      lights.data[22u + off2]);
            const float f11 = dot(e1, e1);
            const float f12 = dot(e1, e2);
            const float f22 = dot(e2, e2);
            const float det = f11 * f22 - f12 * f12;
            if (det > 1e-12) {
                // A direction of the world across the sprite (its width 1) and along the ray.
                const float width = 1.0 / sprite_per_unit;
                const vec3 v = normalize(WorldAt(gl_BaryCoordEXT) - eye);
                const vec2 sun_on = vec2(dot(to_sun, e1), dot(to_sun, e2));
                const vec2 sun_across = ((sun_on.x * f22 - sun_on.y * f12) * l1 +
                                         (sun_on.y * f11 - sun_on.x * f12) * l2) / det * width;
                const float sun_away = dot(to_sun, v);
                const vec2 up_across =
                    ((e1.z * f22 - e2.z * f12) * l1 + (e2.z * f11 - e1.z * f12) * l2) / det * width;
                const float body = Column(moved, i6, uv_dx, uv_dy, max(3.0, 0.03 / max(pixel, 1e-4)));
                const float thick = 0.10 + 0.16 * clamp(body, 0.0, 1.5);
                // From what is seen, in front of the column's middle.
                const float from = -0.6 * thick;
                float shade = 0.0;
                float reach = 0.0;
                float next = 0.05;
                for (int i = 0; i < 4; ++i) {
                    const float step_by = next;
                    const float s = reach + 0.6 * step_by;
                    const float blur = max(1.5, (0.4 * step_by) / max(pixel, 1e-4));
                    const float there_z = (from + sun_away * s) / (1.6 * thick);
                    shade += Column(moved + sun_across * s, i6, uv_dx, uv_dy, blur) *
                             exp(-there_z * there_z) * step_by;
                    reach += step_by;
                    next *= 1.7;
                }
                shade *= 3.2;
                // Light scattered more than once gets further.
                const float through =
                    0.62 * exp(-1.5 * shade) + 0.28 * exp(-0.5 * shade) + 0.10 * exp(-0.15 * shade);
                // The swirls have relief: lit where there is less smoke toward the sun.
                float relief = 1.0;
                if (pixel < 0.06) {
                    const vec2 k = moved * 5.0 + seed + time * vec2(0.10, 0.26) + vec2(n0, n1);
                    const float ahead = Noise(k + sun_across * 0.45) - Noise(k);
                    relief = clamp(1.0 - 0.9 * ahead * clamp(1.6 - 8.0 * pixel, 0.0, 1.0), 0.55, 1.5);
                }
                smoke_sun = (0.22 + 1.35 * through) * relief;
                const float over = Column(moved + up_across * 0.16, i6, uv_dx, uv_dy,
                                          max(2.0, 0.08 / max(pixel, 1e-4)));
                smoke_sky = (0.80 + 0.40 * exp(-1.2 * over)) * mix(1.0, relief, 0.4);
            }
        }
    }

    const float base = lit.a * alpha;
    const float cut = Mat(2u);
    const float cut_scale = Mat(3u);

    vec3 lit_colour = lit.rgb;
    float lit_alpha = lit.a;
    if (has_lit) {
        const vec4 i5 = AT(a5);
        const vec4 i9 = AT(a9);
        const vec3 to_light_from = vec3(lights.data[20u + off2], lights.data[21u + off2],
                                        lights.data[22u + off2]);
        const float x = 0.5 - 0.5 * dot(to_light_from, normalize(i5.xyz));
        const float facing = clamp(Mat(8u) * (1.414000034332275 * x * x - 1.414000034332275) + 1.0,
                                   0.0, 1.0);
        const vec4 i4 = AT(a4);
        const float lit_by_map =
            textureLod(sampler2DShadow(shadow_map, shadow_compare), i4.xyz / i4.w, 0.0);
        const float far = clamp(views.data[48u + off3] * i1.z + views.data[49u + off3], 0.0, 1.0);
        float sun = glow.w * (lit_by_map + far - lit_by_map * far) * facing;
        vec3 ambient = i9.xyz;
        if (enhanced && smoke > 0.01) {
            const vec3 to_sun = -to_light_from;
            const vec3 world = WorldAt(gl_BaryCoordEXT);
            sun *= mix(1.0, smoke_sun, smoke);
            ambient *= mix(1.0, smoke_sky, smoke);
            // Against the sun, thin smoke passes its light on.
            const vec3 eye = vec3(views.data[44u + off3], views.data[45u + off3],
                                  views.data[46u + off3]);
            float toward = clamp(dot(normalize(world - eye), to_sun), 0.0, 1.0);
            toward *= toward;
            sun *= 1.0 + smoke * 1.6 * toward * toward * toward * (1.0 - 0.7 * alpha);
        }
        const vec3 sun_light = vec3(lights.data[24u + off2], lights.data[25u + off2],
                                    lights.data[26u + off2]) * sun;
        const vec3 light = sun_light + ambient;
        lit_colour = lit.rgb * tex.rgb * light;
        lit_alpha = clamp((base * front2 - cut) * cut_scale, 0.0, 1.0);
        if (art == kArtWater || art == kArtDrops) {
            // Water: broken into drops and threads toward its edges, frothy where it is thick,
            // mirroring the sky and the sun where it is thin.
            const bool drop = art == kArtDrops;
            const vec3 w0 = WorldAt(vec3(1, 0, 0));
            const vec3 e1 = WorldAt(vec3(0, 1, 0)) - w0;
            const vec3 e2 = WorldAt(vec3(0, 0, 1)) - w0;
            const vec2 l1 = a0[1].xy - a0[0].xy;
            const vec2 l2 = a0[2].xy - a0[0].xy;
            const float area = l1.x * l2.y - l1.y * l2.x;
            const float side = abs(area) > 1e-6 ? sign(area) : 1.0;
            const vec3 along_x = normalize((e1 * l2.y - e2 * l1.y) * side + vec3(1e-6, 0.0, 0.0));
            const vec3 along_y = normalize((e2 * l1.x - e1 * l2.x) * side + vec3(0.0, 1e-6, 0.0));
            const vec3 spot = WorldAt(gl_BaryCoordEXT);
            const vec3 eye = vec3(views.data[44u + off3], views.data[45u + off3],
                                  views.data[46u + off3]);
            const vec3 v = normalize(spot - eye);
            // The sprite's shape as a height: its slope, with finer ripples of our own.
            const vec2 per = vec2(max(length(uv_dx / i6.zw), length(uv_dy / i6.zw)));
            const float reach = max(drop ? 0.05 : 0.018, 1.2 * per.x);
            const float ax = Sprite(uv + vec2(reach, 0.0) * i6.zw, uv_dx, uv_dy).a;
            const float ay = Sprite(uv + vec2(0.0, reach) * i6.zw, uv_dx, uv_dy).a;
            const vec2 seed = vec2(a7[0].z * 811.0, tex_layer * 3.7);
            const float grain = drop ? 5.0 : 17.0;
            const vec2 q = i0.xy * grain + seed + vec2(0.0, 0.7 * time);
            const float n0 = Noise(q);
            const vec2 ripple = vec2(Noise(q + vec2(0.35, 0.0)), Noise(q + vec2(0.0, 0.35))) - n0;
            const float fine = Noise(q * 2.7 + 13.1);
            const float seen_fine = clamp(1.6 - 2.5 * grain * per.x, 0.0, 1.0);
            const vec2 slope = vec2(ax - tex.a, ay - tex.a) * (0.05 / reach) * 2.6 +
                               ripple * (drop ? 0.5 : 2.2) * seen_fine;
            const vec3 normal = normalize(-v - along_x * slope.x - along_y * slope.y);
            const float there = clamp((base * front2 - cut) * cut_scale, 0.0, 1.0);
            // Eaten away toward its edges by the noise: strings and beads.
            const float eaten = there * 1.75 - (drop ? 0.10 : 0.95 * mix(0.5, 0.6 * n0 + 0.4 * fine, seen_fine)) *
                                                   (1.0 - 0.55 * there);
            const float edge = max(0.10, 1.5 * fwidth(eaten));
            const float water = smoothstep(0.04, 0.04 + edge + 0.16, eaten);
            const float froth = drop ? 0.12 : smoothstep(0.30, 0.95, there * (0.65 + 0.7 * n0));
            const float facing_us = clamp(dot(normal, -v), 0.0, 1.0);
            const float f5 = pow(1.0 - facing_us, 5.0);
            const float mirror = 0.03 + 0.75 * f5;
            const vec3 r3 = reflect(v, normal);
            const vec3 sky = ambient * (0.75 + 0.85 * clamp(r3.z, -0.6, 1.0));
            const float glint = pow(clamp(dot(r3, -to_light_from), 0.0, 1.0), 48.0);
            const float wrap = clamp(0.35 + 0.65 * dot(normal, -to_light_from), 0.0, 1.0);
            // Against the sun the light comes through it.
            const float toward = pow(clamp(dot(v, -to_light_from), 0.0, 1.0), 5.0);
            const vec3 white = vec3(0.86, 0.90, 0.92) * (ambient * 1.05 + sun_light * (wrap + 1.1 * toward));
            const vec3 clear = vec3(0.55, 0.70, 0.74) * (0.55 * ambient + 0.35 * sun_light * toward);
            const vec3 tint = mix(vec3(1.0), clamp(lit.rgb * 1.2, 0.0, 1.0), 0.6);
            const float thick = mix(drop ? 0.30 : 0.26, 0.95, froth);
            const vec3 over = sky * mirror + sun_light * glint * (drop ? 5.0 : 2.4);
            lit_alpha = water * thick;
            lit_colour = (mix(clear, white, froth) * tint * thick + over) / max(thick, 1e-3);
        } else if (art == kArtGlass) {
            // A flake's flash as it turns through the sun.
            const float flash = pow(0.5 + 0.5 * sin(time * 11.0 + a7[0].z * 631.0 + 9.0 * i0.x + 7.0 * i0.y), 24.0);
            lit_colour += sun_light * flash * 2.5 + ambient * flash;
        }
    }

    // Glow, brighter where it meets the scene.
    const float rim = Mat(6u) - 1.0;
    const float close = 1.0 - abs(soft);
    const float meets = clamp(1.0 - soft, 0.0, 1.0);
    const float share = clamp(max(0.0, rim), 0.0, 1.0) * (meets * meets - front2) + front2;
    float glow_alpha = clamp((base * share - cut) * cut_scale, 0.0, 1.0);
    vec3 glow_colour = glow.rgb * tex.rgb * (close * close * rim + 1.0);
    if (enhanced) {
        const float peak = max(glow_colour.r, max(glow_colour.g, glow_colour.b)) * glow_alpha;
        if (art == kArtSpark && peak > 0.02) {
            // A point of light: white hot in the middle, its colour around, never steady.
            const float shape = max(tex.r, max(tex.g, tex.b)) * alpha;
            const float top = max(glow_colour.r, max(glow_colour.g, glow_colour.b));
            const vec3 here = WorldAt(gl_BaryCoordEXT);
            const float flicker = 0.65 + 0.7 * Noise3(vec3(here.xy * 0.05, time * 16.0 + here.z * 0.05));
            glow_colour = mix(glow_colour * (0.6 + 0.9 * shape), vec3(top) * 1.5,
                              smoothstep(0.35, 0.9, shape)) * flicker;
            const float now = max(glow_colour.r, max(glow_colour.g, glow_colour.b));
            glow_colour *= now > 1.0 ? pow(now, -0.25) : 1.0;
        } else if (art == kArtVideo && peak > 0.02) {
            // Screens' light: bright texels toward white, the sum kept from flooding.
            const float now = max(glow_colour.r, max(glow_colour.g, glow_colour.b));
            glow_colour = mix(glow_colour, vec3(now), 0.16 * smoothstep(1.5, 5.0, now));
            glow_colour *= now > 1.0 ? pow(now, -0.28) : 1.0;
        } else if (peak > 0.02 && art != kArtSolid && art != kArtFlat && art != kArtGlass) {
            const vec3 world = WorldAt(gl_BaryCoordEXT);
            const float top = max(glow_colour.r, max(glow_colour.g, glow_colour.b));
            const vec3 hue = glow_colour / max(top, 1e-6);
            // Fire: red over green over blue, neither grey nor the powers' pure red.
            const float fire = smoothstep(0.03, 0.14, hue.g - hue.b) *
                               smoothstep(0.05, 0.25, hue.r - hue.g) * step(0.999, hue.r) *
                               smoothstep(0.06, 0.14, hue.g);
            const float saturation = 1.0 - min(hue.r, min(hue.g, hue.b));
            // About five across the sprite, in steps of two so neighbours agree, two steps mixed
            // as the sprite grows.
            const float octave = log2(5.0 * sprite_per_unit);
            const float step_at = floor(octave);
            const float cells = exp2(step_at);
            // Flames rise; the powers' light drifts. Each step has its own place in the noise.
            const vec3 flow0 = mix(vec3(0.33, 0.21, -0.55), vec3(0.1, -0.1, -2.6), fire) * time +
                               3.7 * step_at;
            const vec3 flow1 = mix(vec3(0.33, 0.21, -0.55), vec3(0.1, -0.1, -2.6), fire) * time +
                               3.7 * (step_at + 1.0);
            // Left out where a pixel covers a line.
            const float shown = clamp(1.6 - 2.2 * cells * world_pixel, 0.0, 1.0);
            // Strongest in the body of the glow: its faint haze keeps its softness.
            const float body = smoothstep(0.02, 0.35, peak);
            float lines = 0.35;
            if (shown > 0.0) {
                // Bent by larger, slower swirls, so the lines curl.
                const vec3 bend = 0.9 * vec3(Noise3(world * cells * 0.5 + 0.5 * flow0),
                                             Noise3(world * cells * 0.5 + 0.5 * flow0 + 31.7), 0.5) -
                                  0.45;
                lines = mix(0.35, mix(Filaments(world * cells + flow0 + bend),
                                      Filaments(world * cells * 2.0 + flow1 + bend),
                                      octave - step_at), shown);
                glow_colour *= mix(1.0, 0.55 + 1.45 * lines, 0.85 * shown * body * (1.0 - 0.5 * fire));
                // The powers' light: beats run along it, its cores go white, its colour drifts.
                const float lightness = art == kArtFire && hue.b < 0.3
                                            ? 0.0
                                            : (1.0 - fire) * smoothstep(0.45, 0.85, saturation);
                if (lightness > 0.01) {
                    const float beat = 0.5 + 0.5 * sin(dot(world, vec3(0.8, 0.5, 1.1)) * cells * 0.35 -
                                                       9.0 * time + 5.0 * bend.x);
                    const float core = smoothstep(0.55, 0.95, lines) * body * shown;
                    glow_colour = HueTurn(glow_colour, lightness * mix(0.08, 0.45, smoothstep(0.2, 0.6, hue.b)) *
                                                           (2.0 * lines - 0.7 + bend.y) * shown);
                    const float most = max(glow_colour.r, max(glow_colour.g, glow_colour.b));
                    glow_colour = mix(glow_colour, vec3(most),
                                      lightness * core * (art == kArtArc ? 0.65 : 0.4));
                    glow_colour *= 1.0 + lightness * shown * core * (0.25 + 0.7 * beat);
                }
                if (fire > 0.01) {
                    // Tongues: the sprite eaten away from its thin edges by noise that rises.
                    const float n = Fbm3(world * cells * 0.6 + 0.6 * flow0 + 0.6 * bend);
                    const float density = max(tex.r, max(tex.g, tex.b)) * alpha;
                    const float lick = clamp((density * 1.7 + 0.42 - n) * 2.6, 0.0, 1.0);
                    glow_alpha *= mix(1.0, lick, 0.85 * fire * shown);
                }
            }
            if (fire > 0.01) {
                // Coloured by its heat in place of one colour throughout.
                const float heat =
                    clamp(log2(1.0 + peak) * 0.24 * (0.6 + 1.1 * lines), 0.0, 1.0);
                glow_colour = mix(glow_colour, Flame(heat) * top * 1.1, 0.9 * fire);
            }
            // The game's glow is many times past white (the scene is exposed already): its sprites
            // add up to one flat colour, and the bloom floods the scene with it. Past white it
            // grows more slowly, a flame's with the doublings only.
            const float now = max(glow_colour.r, max(glow_colour.g, glow_colour.b));
            if (now > 0.7) {
                const float x = now / 0.7;
                glow_colour *= mix(pow(x, 0.8), 1.0 + log2(x), fire) / x;
                // Coloured ribbons and discs keep the shape their texture has: without the flood
                // of bloom over it, one flat colour up to a hard edge showed.
                const float shape = max(tex.r, max(tex.g, tex.b)) * alpha;
                const float keep = mix(0.6, 1.0, smoothstep(0.02, 0.55, shape)) *
                                   mix(1.0, 0.7 + 0.9 * lines, 0.5);
                glow_colour *= mix(1.0, keep, (1.0 - fire) * smoothstep(0.5, 0.9, saturation));
            }
            // The wide faint discs around coloured light cover the scene behind: held back.
            glow_colour *= mix(1.0, 0.6, smoothstep(0.7, 0.95, saturation) * (1.0 - body));
        }
        // The sprite's bright middle brighter, its dim parts a little dimmer: more range for the
        // bloom. Less where it is past white already.
        const float middle = smoothstep(0.3, 0.95, max(tex.r, max(tex.g, tex.b)) * alpha);
        glow_colour *= 1.0 + mix(-0.4, 0.7, middle) / (1.0 + 0.5 * peak);
    }

    const float cover = max(lit_alpha, glow_alpha) * (1.0 - i0.z);
    vec3 colour = glow_colour * glow_alpha + lit_colour * lit_alpha;
    const vec4 fog = AT(a8);
    colour = mix(colour, fog.rgb * cover, fog.a);
    if (kLook == 2u) {
        const vec3 kinds[4] = vec3[](vec3(1, 0, 0), vec3(0, 1, 0), vec3(0, 0, 1), vec3(1, 1, 0));
        colour = kinds[tex_kind & 3u] * (smoke > 0.01 ? 0.5 : 0.25) * max(cover, glow_alpha);
    }
    const vec4 o = vec4(colour.bgr, cover);
    frag_color = any(isnan(o)) ? vec4(0.0) : clamp(o, -65504.0, 65504.0);
}
