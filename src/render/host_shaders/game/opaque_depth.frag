// SPDX-FileCopyrightText: Copyright 2026 InfamousSecondSon-PC
// SPDX-License-Identifier: GPL-2.0-or-later

// The depth as it is before the water writes its own (game ps 0x29c851e0, P465): what the
// G-buffer's albedo and normals belong to. The powers' lights (power_lights.frag) leave out the
// pixels where the depth has changed since, so they don't light the water with what is under it.
#version 450

layout(set = 0, binding = 0) uniform sampler2D depth;

layout(push_constant) uniform Params {
    float unused;
} p;

layout(location = 0) out float o;

void main() {
    o = texelFetch(depth, ivec2(gl_FragCoord.xy), 0).x;
}
