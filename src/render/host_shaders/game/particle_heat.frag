// SPDX-FileCopyrightText: Copyright 2026 InfamousSecondSon-PC
// SPDX-License-Identifier: GPL-2.0-or-later

// Replacement for the game's heat haze pixel shaders 0x57c0c46b and 0x49724ebb (kFade), which draw
// each ripple sprite's screen offset into the 480x270 map the tone mapping bends the picture by.
// Written from their SPIR-V. kLook 0 draws what the game's do; 1 bends the ripple by itself for
// finer turbulence and fades it out where it meets the scene, in place of a hard cut.
#version 460
#extension GL_EXT_fragment_shader_barycentric : require
#extension GL_EXT_demote_to_helper_invocation : require

// Replaced when the shader is made (PipelineCache::GetGameShader).
layout(constant_id = 0) const uint kLook = 0xEFFEC7A1u;
layout(constant_id = 1) const uint kFade = 0xEFFEC7A2u;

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

layout(set = 0, binding = 0) uniform texture2D scene_depth;
layout(set = 0, binding = 1) uniform texture2D ripple;
layout(set = 0, binding = 2) uniform sampler depth_sampler;
layout(set = 0, binding = 3) uniform sampler ripple_sampler;

// w strength.
layout(location = 0) pervertexEXT in vec4 a0[3];
// xy place in the texture, z distance.
layout(location = 1) pervertexEXT in vec4 a1[3];
// xyz place on screen (linear).
layout(location = 2) pervertexEXT in vec4 a2[3];

layout(location = 0) out vec4 frag_color;

vec4 Lerp(vec4 p0, vec4 p1, vec4 p2, vec3 b) {
    return p0 + (p1 - p0) * b.y + (p2 - p0) * b.z;
}

vec2 Ripple(vec2 uv) {
    const vec4 t = texture(sampler2D(ripple, ripple_sampler), uv);
    return vec2(t.w, t.y) * 2.0 - 1.0;
}

void main() {
    const vec3 at = Lerp(a2[0], a2[1], a2[2], gl_BaryCoordNoPerspEXT).xyz;
    const float there = texture(sampler2D(scene_depth, depth_sampler), at.xy).x;
    const vec3 i1 = Lerp(a1[0], a1[1], a1[2], gl_BaryCoordEXT).xyz;
    float strength = Lerp(a0[0], a0[1], a0[2], gl_BaryCoordEXT).w;
    vec2 n = Ripple(i1.xy);
    if (there >= at.z) {
        demote;
        return;
    }
    if (kFade == 1u) {
        strength *= clamp(300.0 / i1.z, 0.0, 1.0);
        n *= inversesqrt(1.0 + dot(n, n));
    }
    if (kLook == 1u) {
        const vec2 finer = Ripple(i1.xy + n * 0.07 + vec2(0.0, fract(0.09 * push_data.jitter_x)));
        n = mix(n, finer, 0.55);
        // Depths count down with distance: their ratio is how much farther the scene is.
        strength *= smoothstep(0.0, 0.06, at.z / max(there, 1e-7) - 1.0);
    }
    n *= strength;
    const vec2 o = vec2(n.y, n.x);
    frag_color = vec4(0.0, any(isnan(o)) ? vec2(0.0) : clamp(o, -65504.0, 65504.0), 0.0);
}
