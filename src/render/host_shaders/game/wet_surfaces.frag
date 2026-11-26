// SPDX-FileCopyrightText: Copyright 2026 InfamousSecondSon-PC
// SPDX-License-Identifier: GPL-2.0-or-later

// Replacement for the game's wetness pixel shader 0x9215a6e8, the full-screen pass that makes the
// G-buffer wet where the rain map says the sky is open: darker, smoother, flatter, with puddles
// and rain ripples. Written from its SPIR-V, shaded once a pixel. With kLook at 0 it draws what
// the game's does; at 1 the wet film has soft edges, and while it rains (the game's ripple
// strengths, 0 on dry days with wet streets) drops make rings, water runs down walls and low
// places fill a little.
#version 460
#extension GL_EXT_fragment_shader_barycentric : require
#extension GL_EXT_samplerless_texture_functions : require

// Replaced when the shader is made (PipelineCache::GetGameShader): 0 the game's look, 1 enhanced.
layout(constant_id = 0) const uint kLook = 0xEFFEC7A1u;

layout(set = 0, binding = 0, std430) readonly buffer ViewC { float data[]; } b1;
layout(set = 0, binding = 1, std430) readonly buffer RainMapC { float data[]; } b2;
layout(set = 0, binding = 2, std430) readonly buffer WetC { float data[]; } b3;
layout(set = 0, binding = 3, std430) readonly buffer CameraC { float data[]; } b4;

layout(push_constant, std430) uniform AuxData {
    float xoffset;
    float yoffset;
    float xscale;
    float yscale;
    uvec4 buf_offsets0;
    uvec4 buf_offsets1;
    uvec2 buf_offsets2;
    float jitter_x; // Seconds (PassReplace::g_effects_time).
    float jitter_y;
} push_data;

layout(set = 0, binding = 4) uniform texture2D normals;
layout(set = 0, binding = 5) uniform texture2D depth;
layout(set = 0, binding = 6) uniform texture2D rain_map;
layout(set = 0, binding = 7) uniform utexture2D stencil;
layout(set = 0, binding = 8) uniform texture2D material;
layout(set = 0, binding = 9) uniform texture2D response;
layout(set = 0, binding = 10) uniform texture2D film;
layout(set = 0, binding = 11) uniform texture2D film_normal;
layout(set = 0, binding = 12) uniform texture2D ripples;
layout(set = 0, binding = 13) uniform texture2D specular;
layout(set = 0, binding = 14) uniform texture2D albedo;
layout(set = 0, binding = 15) uniform sampler s0;
layout(set = 0, binding = 16) uniform samplerShadow s1;
layout(set = 0, binding = 17) uniform sampler s2;
layout(set = 0, binding = 18) uniform sampler s3;
layout(set = 0, binding = 19) uniform sampler s4;

layout(location = 0) pervertexEXT in vec4 a0[3];
layout(location = 1) pervertexEXT in vec4 a1[3];

layout(location = 0) out vec4 out0;
layout(location = 1) out vec4 out1;
layout(location = 2) out vec4 out2;

uint o1, o2, o3, o4;
float B1(uint i) { return b1.data[o1 + i]; }
float B2(uint i) { return b2.data[o2 + i]; }
float B3(uint i) { return b3.data[o3 + i]; }
float B4(uint i) { return b4.data[o4 + i]; }

vec4 Lerp(vec4 p0, vec4 p1, vec4 p2, vec3 b) {
    return p0 + (p1 - p0) * b.y + (p2 - p0) * b.z;
}

float Even(float x) {
    return uintBitsToFloat(0xfffffffeu & floatBitsToUint(x));
}

/// A normal from two numbers in -1..1; the lower half folded back the way the game does.
vec3 Unfold(vec2 e) {
    const float rest = 1.0 - abs(e.x);
    const float z = rest - abs(e.y);
    if (rest < abs(e.y)) {
        const float s = 0.0 <= e.x ? 1.0 : -1.0;
        return vec3(s - s * abs(e.y), 0.0 <= e.y ? rest : -rest, z);
    }
    return vec3(e, z);
}

vec2 Weight(vec2 x, float inv, float bias) {
    return clamp(abs(x) * inv - bias, vec2(0.0), vec2(1.0));
}

/// How open to the sky, 0..1: the rain map filtered as the game does.
float OpenSky(vec3 at) {
    const float iw =
        1.0 / (B2(35u) * at.x + (B2(39u) * at.y + (B2(43u) * at.z + B2(47u))));
    const vec2 p = iw * vec2(B2(32u) * at.x + (B2(36u) * at.y + (B2(40u) * at.z + B2(44u))),
                             B2(33u) * at.x + (B2(37u) * at.y + (B2(41u) * at.z + B2(45u))));
    const float pz = iw * (B2(34u) * at.x + (B2(38u) * at.y + (B2(42u) * at.z + B2(46u))));
    const float texel = B2(101u);
    const float two = 2.0000002384185791 * texel;
    const float inv = 1.0 / (1.0000001192092896 * texel - two);
    const float bias = inv * two;
    const vec2 f = fract(B2(100u) * p - 0.5);
    const vec2 low = texel * (-1.0 - f);
    const vec2 high = texel - texel * f;
    const vec2 wl1 = Weight(low + texel, inv, bias);
    const vec2 wl = Weight(low, inv, bias) + wl1;
    const vec2 wh1 = Weight(high + texel, inv, bias);
    const vec2 wh = Weight(high, inv, bias) + wh1;
    const vec2 pl = p + low + texel / wl * wl1;
    const vec2 ph = p + high + texel / wh * wh1;
    float sum = textureLod(sampler2DShadow(rain_map, s1), vec3(pl.x, pl.y, pz), 0.0) * (wl.x * wl.y);
    sum += textureLod(sampler2DShadow(rain_map, s1), vec3(ph.x, pl.y, pz), 0.0) * (wl.y * wh.x);
    sum += textureLod(sampler2DShadow(rain_map, s1), vec3(pl.x, ph.y, pz), 0.0) * (wl.x * wh.y);
    sum += textureLod(sampler2DShadow(rain_map, s1), vec3(ph.x, ph.y, pz), 0.0) * (wh.y * wh.x);
    return sum / (wh.y * wh.x + (wl.x * wh.y + (wl.y * wh.x + wl.x * wl.y)));
}

float Hash(vec2 p) {
    uvec2 q = uvec2(ivec2(p)) * uvec2(1597334673u, 3812015801u);
    uint n = (q.x ^ q.y) * 1597334673u;
    n ^= n >> 16;
    return float(n & 0xffffffu) * (1.0 / 16777215.0);
}

vec2 Hash2(vec2 p) {
    return vec2(Hash(p), Hash(p + vec2(173.0, 419.0)));
}

float Noise(vec2 p) {
    const vec2 i = floor(p);
    const vec2 f = p - i;
    const vec2 u = f * f * (3.0 - 2.0 * f);
    return mix(mix(Hash(i), Hash(i + vec2(1, 0)), u.x),
               mix(Hash(i + vec2(0, 1)), Hash(i + vec2(1, 1)), u.x), u.y);
}

/// The slope of the rings drops make, one drop a cell at a time (cells of 1 in p).
vec2 Rings(vec2 p, float time, float rate) {
    const vec2 cell = floor(p);
    const float phase = Hash(cell) + time * rate * (0.8 + 0.4 * Hash(cell + 31.0));
    const float life = fract(phase);
    const vec2 seed = cell + floor(phase) * vec2(17.0, 59.0);
    const float size = 0.18 + 0.16 * Hash(seed + 7.0);
    const vec2 at = 0.5 + (Hash2(seed) - 0.5) * (1.0 - 2.0 * size - 0.1) - fract(p);
    const float dist = length(at);
    const float width = 0.030 + 0.03 * life;
    const float wave = (dist - life * size) / width;
    const float ring = sin(clamp(wave, -1.0, 1.0) * 4.7123890);
    const float fade = (1.0 - smoothstep(0.75, 1.0, abs(wave))) * (1.0 - life) * (1.0 - life);
    return at / max(dist, 1e-3) * (ring * fade);
}

/// Water running down a wall, p across and up in cm: x the slope across it, y how much water.
vec2 Running(vec2 p, float time) {
    const float across = p.x / 9.0;
    const float column = floor(across);
    const float r = Hash(vec2(column, 11.0));
    if (r < 0.55) {
        return vec2(0.0);
    }
    const float speed = 14.0 + 40.0 * Hash(vec2(column, 3.0));
    const float period = 70.0 + 90.0 * Hash(vec2(column, 5.0));
    const float wobble = 0.16 * sin(p.y * 0.07 + 6.0 * r) + 0.09 * sin(p.y * 0.19 + 13.0 * r);
    const float along = (p.y + time * speed) / period + r * 7.0;
    const float drop = Hash(vec2(column, floor(along)));
    const float f = fract(along);
    // A drop at the lower end and the trail it leaves above.
    const float head = smoothstep(0.0, 0.03, f) * (1.0 - smoothstep(0.05, 0.14, f));
    const float trail = smoothstep(0.02, 0.10, f) * (1.0 - smoothstep(0.2, 0.95, f));
    const float width = 0.07 + 0.09 * head;
    const float x = (fract(across) - 0.5 - wobble) / width;
    const float amount = exp(-x * x) * (head + 0.45 * trail) * step(0.35, drop);
    return vec2(-x * amount, amount);
}

vec3 ToLinear(vec3 c) {
    return mix(c * 0.077399380505084991, pow((c + 0.055) * 0.94786733388900757, vec3(2.4)),
               greaterThan(c, vec3(0.04045)));
}

vec3 ToSrgb(vec3 c) {
    return mix(1.055 * pow(abs(c), vec3(0.41666666)) - 0.055, 12.92 * c,
               lessThanEqual(c, vec3(0.0031308)));
}

float Keep(float x) {
    return isnan(x) ? 0.0 : clamp(x, -65504.0, 65504.0);
}

void main() {
    const bool enhanced = kLook == 1u;
    const float time = push_data.jitter_x;
    o1 = bitfieldExtract(push_data.buf_offsets0.x, 0, 8) >> 2u;
    o2 = bitfieldExtract(push_data.buf_offsets0.x, 8, 8) >> 2u;
    o3 = bitfieldExtract(push_data.buf_offsets0.x, 16, 8) >> 2u;
    o4 = bitfieldExtract(push_data.buf_offsets0.x, 24, 8) >> 2u;

    const vec2 at = Lerp(a0[0], a0[1], a0[2], gl_BaryCoordEXT).xy;
    const vec2 uv = vec2(Even(at.x), at.y);
    const vec4 packed_n = texture(sampler2D(normals, s0), uv);
    const vec3 fine = normalize(Unfold(packed_n.xy * 2.0 - 1.0));
    const vec3 flat_n = normalize(Unfold(packed_n.zw * 2.0 - 1.0));
    const float d = texture(sampler2D(depth, s0), uv).x;
    const vec4 h = Lerp(a1[0], a1[1], a1[2], gl_BaryCoordEXT) +
                   vec4(B1(24u), B1(25u), B1(26u), B1(27u)) * d;
    const vec3 rel = h.xyz / h.w;

    const float lit = OpenSky(rel + B2(104u) * flat_n);
    const float far = clamp(B2(48u) * d + B2(49u), 0.0, 1.0);
    const float open = lit + far - lit * far;

    const vec4 mat = texture(sampler2D(material, s0), uv);
    const vec4 r0 = texture(sampler2D(response, s2), vec2(mat.x, 0.0));
    const float r1 = texture(sampler2D(response, s2), vec2(mat.x, 1.0)).x;
    const vec2 world = rel.xy + vec2(B4(48u), B4(49u));
    const vec2 film_at = vec2(Even(B3(0u) * world.x), B3(0u) * world.y);
    const vec4 film_t = texture(sampler2D(film, s3), film_at);
    const vec4 film_n = texture(sampler2D(film_normal, s3), film_at);
    const vec4 rings_t =
        texture(sampler2D(ripples, s3), vec2(Even(B3(4u) * world.x), B3(4u) * world.y));
    const uvec2 texel = uvec2(uint(int(B3(8u) * at.x)), uint(int(B3(9u) * at.y)));
    const bool person = 0u != (16u & texelFetch(stencil, ivec2(texel), 0).x);

    const float wet_now = B4(54u);
    const float up = clamp(2.0 * flat_n.z + 1.0, 0.0, 1.0);
    const float ground = clamp(6.6666679382324219 * flat_n.z - 5.6666679382324219, 0.0, 1.0);
    const float exposed = person ? 1.0 : open;
    const float pool = clamp(3.0 * mat.w - 2.0, 0.0, 1.0);
    const float middle = 3.0 * mat.w - 1.0;

    const float most = B4(53u) * r0.z + r0.w;
    const float takes = max(min(0.0, most), min(max(0.0, most), 0.95));
    // The game's film ends in a hard line.
    const float contrast = enhanced ? min(B3(1u), 9.0) : B3(1u);
    const float filmed = clamp(contrast * (exposed * takes - film_t.x) + film_t.x, 0.0, 1.0);
    const float soaked = takes * clamp(exposed - film_t.w * B3(2u), 0.0, 1.0);
    const float covered = r1 * (soaked - filmed) + filmed;
    const float on_walls = wet_now * exposed * up;
    const float amount = (covered - up * (wet_now * exposed)) * ground + on_walls;
    const float sheet = (filmed - filmed * r1) * ground;
    const float wet = clamp((person ? wet_now : amount) + middle, 0.0, 1.0);

    // Flatter under the water.
    vec3 n = fine + (flat_n - fine) * (mat.z * wet * (1.0 - pool));
    const float streak = sheet * clamp(1.0 - abs(middle), 0.0, 1.0);
    n.xy += (2.0 * vec2(film_n.w, film_n.y) - 1.0 - n.xy) * streak;
    n.z += (B3(3u) - n.z) * streak;

    const vec4 spec_t = texture(sampler2D(specular, s0), uv);
    const float gloss = spec_t.w;
    const float in_pool = open * pool * clamp(20.0 * flat_n.z - 19.0, 0.0, 1.0);
    const float on_film = B3(5u) * open * clamp(4.0 * flat_n.z - 3.0, 0.0, 1.0) *
                          clamp(1.1 - gloss, 0.0, 1.0);
    const float film_rings = on_film + pool * (B3(6u) * open - on_film);
    n.xy += in_pool * rings_t.xy + film_rings * rings_t.zw;

    float more_gloss = 0.0;
    float darkened = 1.0;
    const float rain = enhanced ? clamp(B3(5u) * 10.0, 0.0, 1.5) : 0.0;
    if (rain > 0.0 && d > 0.0) {
        // A pixel's size in the world, across.
        const float pixel = length(vec3(B1(16u), B1(17u), B1(18u))) / (h.w * B3(8u));
        const float level = clamp(10.0 * flat_n.z - 8.8, 0.0, 1.0) * open;
        if (level > 0.01 && pixel < 12.0) {
            // Water standing in low places of the open ground.
            const float low = 0.6 * Noise(world * 0.0031) + 0.4 * Noise(world * 0.011 + 37.0);
            const float stands = smoothstep(0.56, 0.70, low) * level * clamp(takes * 1.3, 0.0, 1.0) *
                                 (1.0 - pool) * min(rain, 1.0);
            n = mix(n, flat_n, 0.75 * stands);
            more_gloss = 0.6 * stands;
            darkened = 1.0 - 0.25 * stands;
            // Rings where there is water to make them in, until they get smaller than a pixel.
            const float shown = clamp(1.7 - pixel * 1.4, 0.0, 1.0);
            const float holds = max(max(pool, stands), 0.35 * sheet) * shown;
            if (holds > 0.01) {
                vec2 rings = Rings(world * (1.0 / 34.0), time, 1.25);
                rings += Rings(world * (1.0 / 23.0) + vec2(5.3, 8.1), time, 1.6);
                rings += 0.7 * Rings(world * (1.0 / 13.0) + vec2(2.7, 3.9), time, 1.9);
                n.xy += rings * (0.34 * rain * holds * open);
            }
        }
        // Water running down what stands in the open. Not on people: it is fixed in the world.
        const float wall = clamp(1.4 - 2.2 * abs(flat_n.z), 0.0, 1.0);
        const float reached = open * rain * wall * clamp(1.6 - pixel * 0.9, 0.0, 1.0);
        if (!person && reached > 0.01) {
            const float z = rel.z + B4(50u);
            const vec2 t = normalize(vec2(-flat_n.y, flat_n.x) + vec2(1e-5, 0.0));
            const float u = dot(world, t);
            const vec2 run = Running(vec2(u, z), time) +
                             0.6 * Running(vec2(u * 1.7 + 41.0, z * 1.3 + 300.0), time);
            n.xy += t * (run.x * 0.42 * reached);
            const float water = clamp(run.y, 0.0, 1.0) * min(reached, 1.0);
            more_gloss = max(more_gloss, 0.5 * water);
            darkened *= 1.0 - 0.18 * water;
        }
    }
    n = normalize(n);
    const vec3 an = abs(n);
    vec2 e = n.xy / (an.x + an.y + an.z);
    if (n.z < 0.0) {
        const vec2 s = vec2(0.0 <= e.x ? 1.0 : -1.0, 0.0 <= e.y ? 1.0 : -1.0);
        e = s * (1.0 - abs(e.yx));
    }

    const vec3 base = texture(sampler2D(albedo, s4), uv).rgb;
    float darker = wet * (mat.y - 1.0) + 1.0;
    darker = pool + darker - darker * pool;
    const vec3 colour = ToSrgb(ToLinear(base) * (darker * darkened));

    const float gloss_by = wet * wet * (r0.y + pool - r0.y * pool);
    const float spec_by = wet * wet * (r0.x + pool - r0.x * pool);
    float gloss_out = gloss + gloss_by - gloss_by * gloss;
    gloss_out = mix(gloss_out, max(gloss_out, 0.9), more_gloss);
    const float spec = spec_t.z;
    const float spec_out = 0.4 < spec ? spec : spec + 0.15 * spec_by - spec_by * spec;

    out2 = vec4(Keep(spec_out), 0.0, 0.0, Keep(gloss_out));
    out1 = vec4(0.0, Keep(0.5 * e.y + 0.5), Keep(0.5 * e.x + 0.5), 0.0);
    out0 = vec4(Keep(colour.z), Keep(colour.y), Keep(colour.x), 0.0);
}
