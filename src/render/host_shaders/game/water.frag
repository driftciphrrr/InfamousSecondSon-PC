// SPDX-FileCopyrightText: Copyright 2026 InfamousSecondSon-PC
// SPDX-License-Identifier: GPL-2.0-or-later

// Replacement for the game's water pixel shader 0x29c851e0 (vs 0x74c1d309), which draws the water
// from a copy of the scene, its planar reflection (480x270) and the depth. Written from its
// SPIR-V, shaded once a pixel (the target has one sample). Against the game's:
//  - waves from a texture of our own (game_textures.cpp: a moving spectrum of open water, 256x256
//    with mips) at three sizes, for the game's two 64x64 tiles; what the distance averages out of
//    them widens the sun's glint and blurs the reflection instead of shimmering;
//  - reflections marched through the scene at full size where they are on screen, the planar ones
//    elsewhere, stretched down the screen by the waves as on real water;
//  - light taken up by the water colour by colour with depth, foam at the shore and around what
//    stands in the water, a wider glint of the sun, waves lit through.
#version 460
#extension GL_EXT_fragment_shader_barycentric : require

layout(set = 0, binding = 0, std430) readonly buffer ViewC { float data[]; } b1;
layout(set = 0, binding = 1, std430) readonly buffer CameraC { float data[]; } b2;
layout(set = 0, binding = 2, std430) readonly buffer WaterC { float data[]; } b3;
layout(set = 0, binding = 3, std430) readonly buffer LightC { float data[]; } b4;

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

layout(set = 0, binding = 4) uniform texture2DArray waves; // Ours (GameTextures::Waves).
layout(set = 0, binding = 5) uniform texture2D splashes; // Drawn on screen (0x57c0c46b).
layout(set = 0, binding = 6) uniform texture2D waves_large; // The game's, not read.
layout(set = 0, binding = 7) uniform texture2D rain_ripples;
layout(set = 0, binding = 8) uniform texture2D scene_depth;
layout(set = 0, binding = 9) uniform texture2DArray ambient_cube;
layout(set = 0, binding = 10) uniform texture2D reflection;
layout(set = 0, binding = 11) uniform texture2D brdf;
layout(set = 0, binding = 12) uniform texture2D shadows;
layout(set = 0, binding = 13) uniform texture2D scene;
layout(set = 0, binding = 14) uniform sampler wrap;
layout(set = 0, binding = 15) uniform sampler point_clamp;
layout(set = 0, binding = 16) uniform sampler mip_clamp;
layout(set = 0, binding = 17) uniform sampler linear_clamp;

layout(location = 0) pervertexEXT in vec4 a0[3];
layout(location = 1) pervertexEXT in vec4 a1[3];
layout(location = 2) pervertexEXT in vec4 a2[3];
layout(location = 3) pervertexEXT in vec4 a3[3];

layout(location = 0) out vec4 frag_color;

uint o1, o2, o3, o4;
float B1(uint i) { return b1.data[o1 + i]; }
float B2(uint i) { return b2.data[o2 + i]; }
float B3(uint i) { return b3.data[o3 + i]; }
float B4(uint i) { return b4.data[o4 + i]; }

vec4 Lerp(vec4 p0, vec4 p1, vec4 p2, vec3 b) {
    return p0 + (p1 - p0) * b.y + (p2 - p0) * b.z;
}

float LinearDepth(vec2 uv) {
    return 1.0 / (textureLod(sampler2D(scene_depth, point_clamp), uv, 0.0).x * B1(3u) + B1(2u));
}

/// The cube's face and texel toward n, picked as the game does.
vec3 CubeAt(vec3 n) {
    const vec3 a = abs(n);
    const bool z = a.z >= a.x && a.z >= a.y;
    const bool y = a.y >= a.x;
    const float ma = 1.0 / abs(z ? n.z * 2.0 : (y ? n.y * 2.0 : n.x * 2.0));
    const float s = z ? (n.z < 0.0 ? -n.x : n.x) : (y ? n.x : (n.x < 0.0 ? n.z : -n.z));
    const float t = z ? -n.y : (y ? (n.y < 0.0 ? -n.z : n.z) : -n.y);
    const float face = z ? (n.z < 0.0 ? 5.0 : 4.0) : (y ? (n.y < 0.0 ? 3.0 : 2.0) : float(n.x < 0.0));
    return vec3(fma(s, ma, 1.5) - 1.0, fma(t, ma, 1.5) - 1.0, fma(floor(face / 8.0), -2.0, face));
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

const float kFrames = 48.0; // game_textures.cpp: WaveFrames, WaveLoop, WaveSize.
const float kLoop = 3.0;
const float kTexels = 256.0;

/// The waves with the tile `tile` cm wide, turned by the angle of (c, s): x, y the slopes, z the
/// height, w the slopes' variance in the footprint (dx, dy on the water). Along the footprint's
/// long side up to 4 samples, as an anisotropic filter.
vec4 Field(vec2 world, vec2 dx, vec2 dy, vec2 cs, float tile, float time) {
    const mat2 turn = mat2(cs.x, cs.y, -cs.y, cs.x) / tile;
    const vec2 at = turn * world;
    const vec2 gx = turn * dx;
    const vec2 gy = turn * dy;
    const float lx = dot(gx, gx);
    const float ly = dot(gy, gy);
    const vec2 along = lx > ly ? gx : gy;
    const float longest = sqrt(max(lx, ly));
    const float shortest = max(sqrt(min(lx, ly)), longest * 0.2);
    const int taps = clamp(int(ceil(longest / shortest - 0.2)), 1, 4);
    const float lod = log2(max(shortest * kTexels, 1e-3));
    // A wave as long as the tile passes by in sqrt(2 pi tile / g).
    const float frame = fract(time / (kLoop * sqrt(6.2831853 * tile / 981.0))) * kFrames;
    const float f0 = min(floor(frame), kFrames - 1.0);
    const float f1 = f0 + 1.0 >= kFrames ? 0.0 : f0 + 1.0;
    vec4 sum = vec4(0.0);
    for (int i = 0; i < taps; ++i) {
        const vec2 p = at + along * ((float(i) + 0.5) / float(taps) - 0.5);
        sum += mix(textureLod(sampler2DArray(waves, wrap), vec3(p, f0), lod),
                   textureLod(sampler2DArray(waves, wrap), vec3(p, f1), lod), frame - f0);
    }
    sum /= float(taps);
    return vec4(sum.x * cs.x + sum.y * cs.y, sum.y * cs.x - sum.x * cs.y, sum.z,
                max(sum.w - dot(sum.xy, sum.xy), 0.0));
}

/// The reflected ray through the scene on screen: rgb what it meets, a how sure of it.
vec4 March(vec3 from, vec3 dir, mat3 to_screen, vec2 inv_size) {
    const vec3 h0 = to_screen * from;
    const vec3 hd = to_screen * dir;
    // As far as it goes before it would pass the camera.
    float reach = max(2500.0, 1.5 * h0.z);
    if (hd.z < 0.0) {
        reach = min(reach, 0.8 * h0.z / -hd.z);
    }
    const vec3 h1 = h0 + hd * reach;
    const vec3 p0 = vec3(h0.xy / h0.z * inv_size, 1.0 / h0.z);
    vec3 p1 = vec3(h1.xy / h1.z * inv_size, 1.0 / h1.z);
    // Cut off a little past the screen's edge.
    const vec2 d = p1.xy - p0.xy;
    float cut = 1.0;
    cut = min(cut, d.x > 0.0 ? (1.02 - p0.x) / d.x : d.x < 0.0 ? (-0.02 - p0.x) / d.x : 1.0);
    cut = min(cut, d.y > 0.0 ? (1.02 - p0.y) / d.y : d.y < 0.0 ? (-0.02 - p0.y) / d.y : 1.0);
    p1 = mix(p0, p1, clamp(cut, 0.0, 1.0));
    const int kSteps = 28;
    float last = 0.0;
    for (int i = 1; i <= kSteps; ++i) {
        const float s = float(i) / float(kSteps);
        const float at = s * (0.35 + 0.65 * s);
        const vec3 p = mix(p0, p1, at);
        const float ray = 1.0 / p.z;
        const float there = LinearDepth(p.xy);
        if (ray > there) {
            // Behind something: only what it passed into in this step, not behind a near thing.
            const float before = 1.0 / mix(p0.z, p1.z, last);
            // Nor what stands nearer than the water does: its far side would show.
            if (there > 0.95 * h0.z &&
                ray - there < 1.2 * abs(ray - before) + 0.006 * ray + 8.0) {
                float lo = last;
                float hi = at;
                for (int k = 0; k < 5; ++k) {
                    const float mid = 0.5 * (lo + hi);
                    const vec3 q = mix(p0, p1, mid);
                    if (1.0 / q.z > LinearDepth(q.xy)) {
                        hi = mid;
                    } else {
                        lo = mid;
                    }
                }
                const vec3 q = mix(p0, p1, hi);
                const vec2 edge = min(q.xy, 1.0 - q.xy);
                const float sure = smoothstep(0.0, 0.08, edge.x) * smoothstep(0.0, 0.08, edge.y) *
                                   (1.0 - smoothstep(0.75, 1.0, s)) *
                                   (1.0 - smoothstep(5000.0, 14000.0, 1.0 / q.z));
                // Not filtered: at an outline the sky behind would come in.
                return vec4(textureLod(sampler2D(scene, point_clamp), q.xy, 0.0).rgb,
                            LinearDepth(q.xy) < 22000.0 ? sure : 0.0);
            }
        }
        last = at;
    }
    return vec4(0.0);
}

vec3 Mirrored(vec2 uv) {
    return textureLod(sampler2D(reflection, linear_clamp), uv, 0.0).rgb;
}

void main() {
    const float time = push_data.jitter_x;
    o1 = bitfieldExtract(push_data.buf_offsets0.x, 0, 8) >> 2u;
    o2 = bitfieldExtract(push_data.buf_offsets0.x, 8, 8) >> 2u;
    o3 = bitfieldExtract(push_data.buf_offsets0.x, 16, 8) >> 2u;
    o4 = bitfieldExtract(push_data.buf_offsets0.x, 24, 8) >> 2u;

    const vec4 i0 = Lerp(a0[0], a0[1], a0[2], gl_BaryCoordEXT);
    const vec4 i1 = Lerp(a1[0], a1[1], a1[2], gl_BaryCoordEXT);
    const vec4 i2 = Lerp(a2[0], a2[1], a2[2], gl_BaryCoordEXT);
    const vec4 i3 = Lerp(a3[0], a3[1], a3[2], gl_BaryCoordEXT);

    const float here = 1.0 / gl_FragCoord.w;
    // A pixel's ray, one unit of depth long: right * x + down * y + corner.
    const vec3 right = vec3(B1(20u), B1(21u), B1(22u));
    const vec3 down = vec3(B1(24u), B1(25u), B1(26u));
    const vec3 corner = vec3(B1(28u), B1(29u), B1(30u));
    const vec3 ray = right * gl_FragCoord.x + (down * gl_FragCoord.y + corner);
    const vec3 rel = ray * here;
    const vec2 world = rel.xy + vec2(B2(48u), B2(49u));
    const vec3 v = normalize(rel - vec3(B2(32u), B2(33u), B2(34u)));
    const vec2 inv_size = vec2(B2(44u), B2(45u));
    const vec2 uv = gl_FragCoord.xy * inv_size;

    // The waves.
    const vec2 wdx = dFdx(world);
    const vec2 wdy = dFdy(world);
    const float pixel = max(length(wdx), length(wdy));
    // Patches the wind ruffles, drifting; calm water between them.
    const float gust = 0.4 + 1.0 * smoothstep(0.25, 0.75,
                                              0.65 * Noise(world * 0.00042 + time * vec2(0.021, 0.013)) +
                                                  0.35 * Noise(world * 0.0013 - time * vec2(0.03, 0.017)));
    const vec4 swell = Field(world, wdx, wdy, vec2(0.799, 0.602), 3100.0, time);
    const vec4 chop = Field(world, wdx, wdy, vec2(0.966, 0.259), 890.0, time);
    const vec3 steep = vec3(0.034, 0.050 * (0.35 + 0.65 * gust), 0.046 * gust);
    vec2 slope = steep.x * swell.xy + steep.y * chop.xy;
    float variance = steep.x * steep.x * swell.w + steep.y * steep.y * chop.w;
    if (pixel < 60.0) {
        // Carried along by the larger waves, so the sizes don't slide over each other.
        const vec4 fine = Field(world - 14.0 * chop.xy, wdx, wdy, vec2(0.469, 0.883), 233.0, time);
        slope += steep.z * fine.xy;
        variance += steep.z * steep.z * fine.w;
    } else {
        variance += steep.z * steep.z;
    }
    const float crest = clamp(0.5 + 0.22 * swell.z + 0.28 * chop.z, 0.0, 1.0);
    // The rain's rings (twice, so the tile doesn't show) and what is drawn on screen as splashes.
    slope -= texture(sampler2D(rain_ripples, wrap), world * B1(18u)).xy +
             0.6 * texture(sampler2D(rain_ripples, wrap),
                           vec2(0.83 * world.x - 0.56 * world.y, 0.56 * world.x + 0.83 * world.y) *
                                   B1(18u) * 0.62 + 0.37).xy +
             texture(sampler2D(splashes, wrap), uv).xy;
    const vec3 n = normalize(vec3(-slope, 1.0));

    // The sun.
    const vec3 l = vec3(B1(8u), B1(9u), B1(10u));
    const vec3 sun_colour = vec3(B1(12u), B1(13u), B1(14u));
    const vec3 half_v = normalize(-v - l);
    const float noh = clamp(dot(n, half_v), 0.0, 1.0);
    const float nol = clamp(-dot(n, l), 0.0, 1.0);
    const float nov = clamp(-dot(n, v), 0.0, 1.0);
    const float f = 1.0 + dot(l, half_v);
    const float f5 = f * (f * f) * (f * f);
    const float g = B3(8u);
    const float alpha =
        (1.0 / fma(g, fma(0.014718090184032917, g, -0.00024165000650100410), 0.0025787700433284044)) *
        fma(g, fma(0.0011178699787706137, g, -0.0029485600534826517), 0.0020978099200874567);
    const float k = fma(0.3625, alpha, 0.15625);
    // What the footprint averages out of the waves widens the glint instead.
    const float spread = clamp(sqrt(variance) * 9.0, 0.0, 1.0);
    const float alpha2 = min(alpha * alpha + 0.0010 + 2.0 * variance, 1.0);
    const float dterm = 1.0 + (alpha2 * (noh * noh) - noh * noh);
    const float vis = 2.0 * ((nol * (1.0 - k) + k) * 2.0 * (nov * (1.0 - k) + k));
    const float f0 = B3(7u);
    const float f90 = clamp(B4(16u) * f0 + B4(17u), 0.0, 1.0);
    const float fresnel = f0 + f90 * f5 - f0 * f5;
    const float spec = (1.0 / (dterm * dterm)) * (1.0 / vis) * nol * alpha2 * fresnel;
    const float rest = nol - fresnel * nol;

    // What lies below.
    const float below = LinearDepth(uv);
    const float bend = B3(5u) * clamp(B3(4u) * (below - here), 0.0, 1.0);
    const vec2 bent = uv - n.xy * bend;
    const float below_bent = LinearDepth(bent);
    const vec2 seen_at = below_bent < below ? uv : bent;
    const float deep = max(below, below_bent);
    const float thick = deep - here;

    // The sky's and the probes' light.
    const vec3 cube = texture(sampler2DArray(ambient_cube, mip_clamp), CubeAt(n)).rgb;
    const vec3 probes = max(vec3(B4(11u)), B4(7u) * vec3(i1.z + i1.w, i2.z + i2.w, i3.z + i3.w));
    const vec3 ambient = mix(cube, probes, i0.w);

    const vec2 lut = textureLod(sampler2D(brdf, linear_clamp), vec2(g, -dot(n, v)), 0.0).xy;
    const vec3 body = vec3(B3(0u), B3(1u), B3(2u));
    const vec3 sun = sun_colour * textureLod(sampler2D(shadows, point_clamp), uv, 0.0).w;

    // Screen axes on the water, for the offset into the mirrored picture.
    const vec2 across = normalize(right.xy);
    const vec2 ahead = normalize(v.xy + vec2(1e-5));
    const vec2 tilt = vec2(dot(n.xy, across), dot(n.xy, ahead));
    // A tilted wave turns the reflection twice as far up or down, but across only as much as it
    // is looked at from above: the streaks of reflections on water.
    const vec2 m = uv + vec2((0.12 + nov) * tilt.x, -0.85 * tilt.y) * B3(6u) * 1.35;
    const vec2 smear = vec2(0.0, 0.003 + 0.55 * sqrt(variance));
    vec3 mirrored = 0.30 * Mirrored(m);
    mirrored += 0.22 * (Mirrored(m + smear) + Mirrored(m - smear));
    mirrored += 0.13 * (Mirrored(m + 2.3 * smear) + Mirrored(m - 2.3 * smear));

    // At full size from the scene on screen, with the waves a little flattened.
    vec3 r = reflect(v, normalize(vec3(n.xy * 0.55, n.z)));
    r.z = max(r.z, 0.03);
    const vec4 hit = March(rel + vec3(0.0, 0.0, 2.0), normalize(r),
                           inverse(mat3(right, down, corner)), inv_size);
    // The copy of the scene is from before its fog: nothing much brighter than the mirrored.
    mirrored = mix(mirrored, min(hit.rgb, 3.0 * mirrored + 0.15), hit.a);

    // Water's own reflectance head on, the game's toward grazing.
    const float env = clamp(min(f0, 0.09) * lut.x + f90 * lut.y, 0.0, 1.0);

    // Straight down to what is below.
    const vec2 px = seen_at / inv_size;
    const vec3 bottom = (right * px.x + (down * px.y + corner)) * deep;
    const float height = max(rel.z - bottom.z, 0.0);
    const float path = max(thick, 0.0) * length(ray);
    const vec3 through = exp(-1.5 * B3(4u) * path * vec3(1.45, 0.92, 0.80));
    const vec3 under = textureLod(sampler2D(scene, linear_clamp), seen_at, 0.0).rgb;

    // The water's colour a little greener than the game's grey, and lit through the waves
    // when the sun is ahead.
    const vec3 tinted = body * mix(vec3(1.0), vec3(0.70, 1.08, 1.12), 0.65);
    const float ahead_sun = pow(clamp(dot(v, -l), 0.0, 1.0), 4.0);
    const vec3 glow = sun * tinted * vec3(0.55, 1.15, 1.0) *
                      (2.5 * ahead_sun * clamp(0.15 + 0.9 * crest * crest + 2.0 * length(n.xy), 0.0, 1.3));
    const vec3 inside = tinted * ambient * (1.0 + 0.5 * crest) * (0.55 + 0.45 * (1.0 - exp(-0.02 * path))) + sun * tinted * rest + glow;

    // What is seen through it is wet, and lit through the water above it.
    const vec3 drowned = under * mix(vec3(1.0), vec3(0.70, 0.76, 0.79), 1.0 - exp(-0.10 * height));
    vec3 surface = mix(drowned * through + inside * (1.0 - through), mirrored, env);
    surface += sun * min(spec, 60.0);

    // Foam where the water gets shallow, and around what stands in it: lines of it wash in and
    // out with the swell, and break up into lace as they go.
    const float shore = (1.0 - smoothstep(0.0, 30.0, height + 0.12 * path)) *
                        (1.0 - smoothstep(2.0, 9.0, pixel));
    if (shore > 0.0) {
        const vec2 drift = time * vec2(3.1, -2.3);
        const vec2 at = world + 22.0 * n.xy;
        const float wash = 3.0 * Noise(world * 0.004 + 0.02 * time) + 0.8 * swell.z;
        // Lines that run up the shore, one behind the other.
        const float run = fract(height * 0.045 + 0.16 * time + 0.35 * wash);
        const float line = smoothstep(0.0, 0.10, run) * (1.0 - smoothstep(0.10, 0.75, run));
        // Lace: cells with bright walls, larger ones torn open by smaller ones.
        const vec2 q = (at + drift) * 0.045;
        const vec2 torn = vec2(Noise(q * 1.7), Noise(q * 1.7 + 9.3)) - 0.5;
        const float large = 1.0 - abs(2.0 * Noise(q * 2.0 + 1.6 * torn) - 1.0);
        const float small = 1.0 - abs(2.0 * Noise((at - 1.4 * drift) * 0.21 + 1.2 * torn) - 1.0);
        const float tiny = Noise((at + 2.1 * drift) * 0.62);
        float lace = 0.52 * large * large + 0.33 * small * small + 0.15 * tiny;
        // Averaged out where a pixel covers the cells.
        lace = mix(lace, 0.42, clamp(pixel * 0.10 - 0.15, 0.0, 1.0));
        const float edge = exp(-0.16 * height);
        const float much = shore * (0.20 + 0.50 * line + 0.45 * edge);
        // Bubbles, up close; and a thin sheet of froth the lace is torn from.
        const float seen = 1.0 - smoothstep(0.25, 0.9, pixel);
        const float bubbles = seen > 0.0 ? mix(0.5, 0.6 * Noise(at * 1.9 + drift) + 0.4 * Noise(at * 4.3 - drift), seen)
                                         : 0.5;
        const float froth = lace + 0.30 * (bubbles - 0.5);
        const float foam = clamp(smoothstep(0.60 - 0.42 * much, 1.02 - 0.30 * much, froth) +
                                     0.22 * much * smoothstep(0.25, 0.75, 0.5 * lace + 0.5 * bubbles),
                                 0.0, 1.0) * smoothstep(0.02, 0.35, much);
        const float relief = clamp(1.0 + 0.9 * (lace - 0.45) + 0.9 * (bubbles - 0.5), 0.6, 1.4);
        surface = mix(surface,
                      vec3(0.42, 0.45, 0.46) * relief * (0.75 * ambient + 0.40 * sun * nol), 0.68 * foam);
    }
    // Thin at the very edge, over a bottom the water has wetted: darker, not paler.
    const float film = 1.0 - exp(-0.22 * (height + 0.1 * path));
    const vec3 wet = under * mix(vec3(0.74, 0.77, 0.79), vec3(1.0), exp(-3.0 * max(height, 0.0)));
    const vec3 colour = mix(wet, surface, film);
    const vec4 o = vec4(colour.bgr, 0.0);
    frag_color = any(isnan(o)) ? vec4(0.0) : clamp(o, -65504.0, 65504.0);
}
