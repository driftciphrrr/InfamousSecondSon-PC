// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#version 450

// A full-screen fill with one colour (game ps 0xfa2ea78e), made natively.

layout(push_constant) uniform Params {
    // [0..3] the colour (buffer 0, dwords 32-35); [4] the export map.
    float f[5];
} p;

layout(location = 0) out vec4 frag_color;

float Keep(float x) {
    return (isnan(x) || isinf(x)) ? x : clamp(x, -65504.0, 65504.0);
}

void main() {
    const vec4 o = vec4(Keep(p.f[0]), Keep(p.f[1]), Keep(p.f[2]), Keep(p.f[3]));
    const uint map = floatBitsToUint(p.f[4]);
    frag_color = vec4(o[map & 3u], o[(map >> 8) & 3u], o[(map >> 16) & 3u], o[(map >> 24) & 3u]);
}
