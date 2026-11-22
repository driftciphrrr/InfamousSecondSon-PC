// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#version 450

// The copy back of P465's result into the scene over its mesh (game ps 0xa310f0fe, P466), made
// natively: the texel under each pixel, as it is.

layout(set = 0, binding = 0) uniform sampler2D source;

layout(push_constant) uniform Params {
    float f[32]; // [18] the export map
} p;

layout(location = 0) out vec4 frag_color;

float Keep(float x) {
    return (isnan(x) || isinf(x)) ? x : clamp(x, -65504.0, 65504.0);
}

void main() {
    const vec4 c = texelFetch(source, ivec2(gl_FragCoord.xy), 0);
    // The game's shader exports the texel as it is; the export map orders it for the target.
    const vec4 o = vec4(Keep(c.x), Keep(c.y), Keep(c.z), Keep(c.w));
    const uint map = floatBitsToUint(p.f[18]);
    frag_color = vec4(o[map & 3u], o[(map >> 8) & 3u], o[(map >> 16) & 3u], o[(map >> 24) & 3u]);
}
