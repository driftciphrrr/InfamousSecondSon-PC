// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#version 450

// The half-size depth (game ps 0x9f350c18), made natively: one point sample of the full-size
// depth per pixel, written as the target's depth (test always, write on).

layout(set = 0, binding = 0) uniform sampler2D depth; // Point, clamp.

layout(push_constant) uniform Params {
    float f[2]; // 1 / the target's size.
} p;

void main() {
    const vec2 uv = gl_FragCoord.xy * vec2(p.f[0], p.f[1]);
    gl_FragDepth = texture(depth, vec2(uintBitsToFloat(floatBitsToUint(uv.x) & ~1u), uv.y)).x;
}
