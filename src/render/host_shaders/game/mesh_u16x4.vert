// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#version 450

// A game mesh drawn natively: each vertex's position, read from the game's vertex buffer as the
// game's vertex shader takes it, and placed by the 4x4 matrix it takes from its buffer (game vs
// 0x4ada9d63, dwords 44-59). Three vertex formats: four 16-bit values, unsigned or signed
// (sign-extended as the fetch does), decoded as (v * 2 + 1) / 65535, or three 32-bit floats as
// they are.

layout(set = 0, binding = 7, std430) readonly buffer Vertices {
    uint words[];
} vertices;

layout(push_constant) uniform Params {
    // [0..15] the matrix's dwords 44-59; [16] the first vertex's byte offset in the buffer; [17]
    // the vertex stride in bytes; [19] the format: 0 unsigned 16-bit, 1 32-bit float, 2 signed
    // 16-bit (all as
    // bits); [18], [20..] the pixel shader's.
    float f[32];
} p;

uint Half(uint byte_offset) {
    const uint word = vertices.words[byte_offset >> 2];
    return (byte_offset & 2u) != 0u ? word >> 16 : word & 0xffffu;
}

uint Extend(uint v, bool is_signed) {
    return is_signed ? uint(bitfieldExtract(int(v), 0, 16)) : v;
}

float Decode(uint v) {
    precise float d = float(int(v * 2u + 1u)) / 65535.0;
    return d;
}

void main() {
    const uint start = floatBitsToUint(p.f[16]) + uint(gl_VertexIndex) * floatBitsToUint(p.f[17]);
    float x, y, z;
    const uint format = floatBitsToUint(p.f[19]);
    if (format == 1u) {
        x = uintBitsToFloat(vertices.words[start >> 2]);
        y = uintBitsToFloat(vertices.words[(start >> 2) + 1u]);
        z = uintBitsToFloat(vertices.words[(start >> 2) + 2u]);
    } else {
        const bool is_signed = format == 2u;
        x = Decode(Extend(Half(start), is_signed));
        y = Decode(Extend(Half(start + 2u), is_signed));
        z = Decode(Extend(Half(start + 4u), is_signed));
    }
    precise float px = p.f[0] * x + (p.f[4] * y + (p.f[8] * z + p.f[12]));
    precise float py = p.f[1] * x + (p.f[5] * y + (p.f[9] * z + p.f[13]));
    precise float pz = p.f[2] * x + (p.f[6] * y + (p.f[10] * z + p.f[14]));
    precise float pw = p.f[3] * x + (p.f[7] * y + (p.f[11] * z + p.f[15]));
    gl_Position = vec4(px, py, pz, pw);
}
