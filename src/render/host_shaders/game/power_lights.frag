// SPDX-FileCopyrightText: Copyright 2026 InfamousSecondSon-PC
// SPDX-License-Identifier: GPL-2.0-or-later

// Lights the scene with the powers' lights (power_lights.comp), from the frame's depth, albedo and
// normals: added before the sprites are drawn over it.
#version 460

struct Light {
    vec4 place;
    vec4 colour;
};

layout(set = 0, binding = 1, std430) readonly buffer View { float view[]; };
layout(set = 0, binding = 6) uniform sampler2D scene_depth;
layout(set = 0, binding = 8, std430) readonly buffer Lights {
    uint draw[4];
    uint count;
    uint unused[3];
    Light lights[];
};
layout(set = 0, binding = 9) uniform sampler2D albedos;
layout(set = 0, binding = 10) uniform sampler2D normals;
// The depth before the water wrote its own: where they differ the G-buffer is what lies under
// the water (or under a later forward surface), not what is seen.
layout(set = 0, binding = 11) uniform sampler2D opaque_depth;

// sparks.comp's block.
layout(push_constant) uniform Params {
    float time;
    float dt;
    uint mode;
    uint base;
    uint view_at;
    uint particles_at;
    uint list_at;
    uint materials_at;
    uint args_at;
    uint per_particle;
    uint seed;
    uint export_map;
    float depth_bias;
    float depth_scale;
    vec2 target;
    vec4 sun;
} p;

layout(location = 0) out vec4 frag_color;

float V(uint i) {
    return view[p.view_at + i];
}

vec3 ToLinear(vec3 c) {
    return mix(c * 0.07739938050508499, pow((c + 0.055) * 0.9478673338890076, vec3(2.4)),
               greaterThan(c, vec3(0.04045)));
}

/// The G-buffer's octahedral normal.
vec3 Normal(vec2 e) {
    e = e * 2.0 - 1.0;
    const float z = 1.0 - abs(e.x) - abs(e.y);
    const vec2 s = mix(vec2(-1.0), vec2(1.0), greaterThanEqual(e, vec2(0.0)));
    return normalize(vec3(z < 0.0 ? s * (1.0 - abs(e.yx)) : e, z));
}

float Linear(float z) {
    return 1.0 / (p.depth_scale * z + p.depth_bias);
}

void main() {
    const ivec2 pixel = ivec2(gl_FragCoord.xy);
    const float z = texelFetch(scene_depth, pixel, 0).x;
    if (z <= 0.0 || abs(texelFetch(opaque_depth, pixel, 0).x - z) > 1e-7 + 1e-5 * z) {
        discard;
    }
    const float w = Linear(z);
    if (w > 9000.0) {
        discard;
    }
    // The pixel's place, around the eye: the matrix's x, y and w rows give it back.
    const vec3 eye = vec3(V(32u), V(33u), V(34u));
    const mat3 rows =
        transpose(mat3(V(0u), V(4u), V(8u), V(1u), V(5u), V(9u), V(3u), V(7u), V(11u)));
    const vec2 ndc = (gl_FragCoord.xy / p.target - vec2(V(38u), V(39u))) / vec2(V(36u), V(37u));
    const vec3 at = inverse(rows) * vec3(ndc * w, w); // From the eye.
    const vec3 v = normalize(at);
    // The G-buffer may be bigger than the sprites' target.
    const ivec2 gpix = ivec2(gl_FragCoord.xy * vec2(textureSize(albedos, 0)) / p.target);
    const vec3 n = Normal(texelFetch(normals, gpix, 0).xy);
    const vec3 albedo = ToLinear(texelFetch(albedos, gpix, 0).rgb);

    vec3 diffuse = vec3(0.0);
    vec3 shine = vec3(0.0);
    vec3 strongest = vec3(0.0);
    vec3 strongest_shine = vec3(0.0);
    vec3 strongest_at = vec3(0.0);
    float most = 0.0;
    const uint all = min(count, 64u);
    for (uint i = 0u; i < all; ++i) {
        const vec4 place = lights[i].place;
        const vec3 d = place.xyz - eye - at;
        const float d2 = dot(d, d);
        const float reach2 = place.w * place.w;
        if (d2 > reach2) {
            continue;
        }
        const float share = d2 / reach2;
        const float window = (1.0 - share) * (1.0 - share);
        const vec3 l = d * inversesqrt(max(d2, 1e-4));
        // A cloud of light, no point: it wraps around what is near it.
        const float size2 = lights[i].colour.w;
        const float wrap = 0.45 * size2 / (size2 + d2);
        const float facing = clamp((dot(n, l) + wrap) / (1.0 + wrap), 0.0, 1.0);
        const vec3 here = lights[i].colour.rgb * (window / (d2 + size2)) * facing;
        const vec3 h = normalize(l - v);
        const float gloss = pow(clamp(dot(n, h), 0.0, 1.0), 40.0);
        const float edge = 0.04 + 0.5 * pow(1.0 - clamp(dot(h, l), 0.0, 1.0), 5.0);
        const vec3 here_shine = here * gloss * edge * 3.0;
        const float bright = max(here.r, max(here.g, here.b));
        if (bright > most) {
            diffuse += strongest;
            shine += strongest_shine;
            most = bright;
            strongest = here;
            strongest_shine = here_shine;
            strongest_at = d;
        } else {
            diffuse += here;
            shine += here_shine;
        }
    }
    if (most <= 0.0) {
        discard;
    }
    float through = 1.0;
    if (most > 0.004) {
        // The brightest's shadow, as far as the depth shows what stands between.
        const vec2 spot = gl_FragCoord.xy + 5.588 * float(p.seed & 63u);
        const float noise = fract(52.9829189 * fract(dot(spot, vec2(0.06711056, 0.00583715))));
        const float run = min(length(strongest_at), 140.0);
        const vec3 to = strongest_at / max(length(strongest_at), 1e-3) * run * 0.8;
        for (int i = 0; i < 8; ++i) {
            const float t = (float(i) + noise) / 8.0;
            const vec3 q = at + n * 1.5 + to * t * t;
            const vec3 clip = rows * q;
            if (clip.z < 12.0) {
                break;
            }
            const vec2 uv = clip.xy / clip.z * vec2(V(36u), V(37u)) + vec2(V(38u), V(39u));
            if (any(lessThan(uv, vec2(0.0))) || any(greaterThanEqual(uv, vec2(1.0)))) {
                break;
            }
            const float behind =
                clip.z - Linear(texelFetch(scene_depth, ivec2(uv * p.target), 0).x);
            if (behind > 1.0 + 0.002 * clip.z && behind < 22.0) {
                through = 0.2;
                break;
            }
        }
    }
    diffuse += strongest * through;
    shine += strongest_shine * through;
    vec3 c = albedo * diffuse + shine;
    const float top = max(c.r, max(c.g, c.b));
    c *= exp(-w / 7000.0) / (1.0 + 0.35 * top);
    const vec4 o = vec4(any(isnan(c)) ? vec3(0.0) : min(c, vec3(8.0)), 0.0);
    const uint map = p.export_map;
    frag_color = vec4(o[map & 3u], o[(map >> 8) & 3u], o[(map >> 16) & 3u], o[(map >> 24) & 3u]);
}
