// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#version 450

// The half-size ambient occlusion (game ps 0xa43fe5bd, P423), made natively. Per pixel: the
// G-buffer normal (octahedral, rg of the normal target) turned to screen space by the constants'
// 3x3, and 64 taps of the linear depth (linear_depth) on a fixed kernel around the pixel moved
// along that normal. Each tap's depth against the normal's plane at the tap's height gives its
// occlusion: the part within the tap's height, plus the height faded by distance.
// See docs/native/ambient_occlusion.md.
//
// The kernel (constants 24-215: 64 offsets, 64 heights) is the game's own, given exactly as
// specialization constants k0-k191 (the pass checks it against the game's every draw).

layout(constant_id = 0) const float k0 = 0.0;
layout(constant_id = 1) const float k1 = 0.0;
layout(constant_id = 2) const float k2 = 0.0;
layout(constant_id = 3) const float k3 = 0.0;
layout(constant_id = 4) const float k4 = 0.0;
layout(constant_id = 5) const float k5 = 0.0;
layout(constant_id = 6) const float k6 = 0.0;
layout(constant_id = 7) const float k7 = 0.0;
layout(constant_id = 8) const float k8 = 0.0;
layout(constant_id = 9) const float k9 = 0.0;
layout(constant_id = 10) const float k10 = 0.0;
layout(constant_id = 11) const float k11 = 0.0;
layout(constant_id = 12) const float k12 = 0.0;
layout(constant_id = 13) const float k13 = 0.0;
layout(constant_id = 14) const float k14 = 0.0;
layout(constant_id = 15) const float k15 = 0.0;
layout(constant_id = 16) const float k16 = 0.0;
layout(constant_id = 17) const float k17 = 0.0;
layout(constant_id = 18) const float k18 = 0.0;
layout(constant_id = 19) const float k19 = 0.0;
layout(constant_id = 20) const float k20 = 0.0;
layout(constant_id = 21) const float k21 = 0.0;
layout(constant_id = 22) const float k22 = 0.0;
layout(constant_id = 23) const float k23 = 0.0;
layout(constant_id = 24) const float k24 = 0.0;
layout(constant_id = 25) const float k25 = 0.0;
layout(constant_id = 26) const float k26 = 0.0;
layout(constant_id = 27) const float k27 = 0.0;
layout(constant_id = 28) const float k28 = 0.0;
layout(constant_id = 29) const float k29 = 0.0;
layout(constant_id = 30) const float k30 = 0.0;
layout(constant_id = 31) const float k31 = 0.0;
layout(constant_id = 32) const float k32 = 0.0;
layout(constant_id = 33) const float k33 = 0.0;
layout(constant_id = 34) const float k34 = 0.0;
layout(constant_id = 35) const float k35 = 0.0;
layout(constant_id = 36) const float k36 = 0.0;
layout(constant_id = 37) const float k37 = 0.0;
layout(constant_id = 38) const float k38 = 0.0;
layout(constant_id = 39) const float k39 = 0.0;
layout(constant_id = 40) const float k40 = 0.0;
layout(constant_id = 41) const float k41 = 0.0;
layout(constant_id = 42) const float k42 = 0.0;
layout(constant_id = 43) const float k43 = 0.0;
layout(constant_id = 44) const float k44 = 0.0;
layout(constant_id = 45) const float k45 = 0.0;
layout(constant_id = 46) const float k46 = 0.0;
layout(constant_id = 47) const float k47 = 0.0;
layout(constant_id = 48) const float k48 = 0.0;
layout(constant_id = 49) const float k49 = 0.0;
layout(constant_id = 50) const float k50 = 0.0;
layout(constant_id = 51) const float k51 = 0.0;
layout(constant_id = 52) const float k52 = 0.0;
layout(constant_id = 53) const float k53 = 0.0;
layout(constant_id = 54) const float k54 = 0.0;
layout(constant_id = 55) const float k55 = 0.0;
layout(constant_id = 56) const float k56 = 0.0;
layout(constant_id = 57) const float k57 = 0.0;
layout(constant_id = 58) const float k58 = 0.0;
layout(constant_id = 59) const float k59 = 0.0;
layout(constant_id = 60) const float k60 = 0.0;
layout(constant_id = 61) const float k61 = 0.0;
layout(constant_id = 62) const float k62 = 0.0;
layout(constant_id = 63) const float k63 = 0.0;
layout(constant_id = 64) const float k64 = 0.0;
layout(constant_id = 65) const float k65 = 0.0;
layout(constant_id = 66) const float k66 = 0.0;
layout(constant_id = 67) const float k67 = 0.0;
layout(constant_id = 68) const float k68 = 0.0;
layout(constant_id = 69) const float k69 = 0.0;
layout(constant_id = 70) const float k70 = 0.0;
layout(constant_id = 71) const float k71 = 0.0;
layout(constant_id = 72) const float k72 = 0.0;
layout(constant_id = 73) const float k73 = 0.0;
layout(constant_id = 74) const float k74 = 0.0;
layout(constant_id = 75) const float k75 = 0.0;
layout(constant_id = 76) const float k76 = 0.0;
layout(constant_id = 77) const float k77 = 0.0;
layout(constant_id = 78) const float k78 = 0.0;
layout(constant_id = 79) const float k79 = 0.0;
layout(constant_id = 80) const float k80 = 0.0;
layout(constant_id = 81) const float k81 = 0.0;
layout(constant_id = 82) const float k82 = 0.0;
layout(constant_id = 83) const float k83 = 0.0;
layout(constant_id = 84) const float k84 = 0.0;
layout(constant_id = 85) const float k85 = 0.0;
layout(constant_id = 86) const float k86 = 0.0;
layout(constant_id = 87) const float k87 = 0.0;
layout(constant_id = 88) const float k88 = 0.0;
layout(constant_id = 89) const float k89 = 0.0;
layout(constant_id = 90) const float k90 = 0.0;
layout(constant_id = 91) const float k91 = 0.0;
layout(constant_id = 92) const float k92 = 0.0;
layout(constant_id = 93) const float k93 = 0.0;
layout(constant_id = 94) const float k94 = 0.0;
layout(constant_id = 95) const float k95 = 0.0;
layout(constant_id = 96) const float k96 = 0.0;
layout(constant_id = 97) const float k97 = 0.0;
layout(constant_id = 98) const float k98 = 0.0;
layout(constant_id = 99) const float k99 = 0.0;
layout(constant_id = 100) const float k100 = 0.0;
layout(constant_id = 101) const float k101 = 0.0;
layout(constant_id = 102) const float k102 = 0.0;
layout(constant_id = 103) const float k103 = 0.0;
layout(constant_id = 104) const float k104 = 0.0;
layout(constant_id = 105) const float k105 = 0.0;
layout(constant_id = 106) const float k106 = 0.0;
layout(constant_id = 107) const float k107 = 0.0;
layout(constant_id = 108) const float k108 = 0.0;
layout(constant_id = 109) const float k109 = 0.0;
layout(constant_id = 110) const float k110 = 0.0;
layout(constant_id = 111) const float k111 = 0.0;
layout(constant_id = 112) const float k112 = 0.0;
layout(constant_id = 113) const float k113 = 0.0;
layout(constant_id = 114) const float k114 = 0.0;
layout(constant_id = 115) const float k115 = 0.0;
layout(constant_id = 116) const float k116 = 0.0;
layout(constant_id = 117) const float k117 = 0.0;
layout(constant_id = 118) const float k118 = 0.0;
layout(constant_id = 119) const float k119 = 0.0;
layout(constant_id = 120) const float k120 = 0.0;
layout(constant_id = 121) const float k121 = 0.0;
layout(constant_id = 122) const float k122 = 0.0;
layout(constant_id = 123) const float k123 = 0.0;
layout(constant_id = 124) const float k124 = 0.0;
layout(constant_id = 125) const float k125 = 0.0;
layout(constant_id = 126) const float k126 = 0.0;
layout(constant_id = 127) const float k127 = 0.0;
layout(constant_id = 128) const float k128 = 0.0;
layout(constant_id = 129) const float k129 = 0.0;
layout(constant_id = 130) const float k130 = 0.0;
layout(constant_id = 131) const float k131 = 0.0;
layout(constant_id = 132) const float k132 = 0.0;
layout(constant_id = 133) const float k133 = 0.0;
layout(constant_id = 134) const float k134 = 0.0;
layout(constant_id = 135) const float k135 = 0.0;
layout(constant_id = 136) const float k136 = 0.0;
layout(constant_id = 137) const float k137 = 0.0;
layout(constant_id = 138) const float k138 = 0.0;
layout(constant_id = 139) const float k139 = 0.0;
layout(constant_id = 140) const float k140 = 0.0;
layout(constant_id = 141) const float k141 = 0.0;
layout(constant_id = 142) const float k142 = 0.0;
layout(constant_id = 143) const float k143 = 0.0;
layout(constant_id = 144) const float k144 = 0.0;
layout(constant_id = 145) const float k145 = 0.0;
layout(constant_id = 146) const float k146 = 0.0;
layout(constant_id = 147) const float k147 = 0.0;
layout(constant_id = 148) const float k148 = 0.0;
layout(constant_id = 149) const float k149 = 0.0;
layout(constant_id = 150) const float k150 = 0.0;
layout(constant_id = 151) const float k151 = 0.0;
layout(constant_id = 152) const float k152 = 0.0;
layout(constant_id = 153) const float k153 = 0.0;
layout(constant_id = 154) const float k154 = 0.0;
layout(constant_id = 155) const float k155 = 0.0;
layout(constant_id = 156) const float k156 = 0.0;
layout(constant_id = 157) const float k157 = 0.0;
layout(constant_id = 158) const float k158 = 0.0;
layout(constant_id = 159) const float k159 = 0.0;
layout(constant_id = 160) const float k160 = 0.0;
layout(constant_id = 161) const float k161 = 0.0;
layout(constant_id = 162) const float k162 = 0.0;
layout(constant_id = 163) const float k163 = 0.0;
layout(constant_id = 164) const float k164 = 0.0;
layout(constant_id = 165) const float k165 = 0.0;
layout(constant_id = 166) const float k166 = 0.0;
layout(constant_id = 167) const float k167 = 0.0;
layout(constant_id = 168) const float k168 = 0.0;
layout(constant_id = 169) const float k169 = 0.0;
layout(constant_id = 170) const float k170 = 0.0;
layout(constant_id = 171) const float k171 = 0.0;
layout(constant_id = 172) const float k172 = 0.0;
layout(constant_id = 173) const float k173 = 0.0;
layout(constant_id = 174) const float k174 = 0.0;
layout(constant_id = 175) const float k175 = 0.0;
layout(constant_id = 176) const float k176 = 0.0;
layout(constant_id = 177) const float k177 = 0.0;
layout(constant_id = 178) const float k178 = 0.0;
layout(constant_id = 179) const float k179 = 0.0;
layout(constant_id = 180) const float k180 = 0.0;
layout(constant_id = 181) const float k181 = 0.0;
layout(constant_id = 182) const float k182 = 0.0;
layout(constant_id = 183) const float k183 = 0.0;
layout(constant_id = 184) const float k184 = 0.0;
layout(constant_id = 185) const float k185 = 0.0;
layout(constant_id = 186) const float k186 = 0.0;
layout(constant_id = 187) const float k187 = 0.0;
layout(constant_id = 188) const float k188 = 0.0;
layout(constant_id = 189) const float k189 = 0.0;
layout(constant_id = 190) const float k190 = 0.0;
layout(constant_id = 191) const float k191 = 0.0;

layout(set = 0, binding = 0) uniform sampler2D normals;   // G-buffer normal (rg: octahedral).
layout(set = 0, binding = 1) uniform sampler2D lin_depth; // R32: linear_depth.

layout(push_constant) uniform Params {
    // [0..1] 1 / the target's size; [2..3] the vertex shader's normal texcoord offset;
    // [4..13] constants 4-13; [14..22] constants 216-218, 220-222, 224-226 (screen from normal);
    // [23..31] enhanced: the camera's right, up and forward rays (one unit of linear depth long,
    // from the fog's constants), all 0 for the game's look.
    float f[32];
} p;

layout(location = 0) out vec4 frag_color;

float C(uint i) {
    return p.f[i];
}

vec2 Snap(vec2 uv) {
    return vec2(uintBitsToFloat(floatBitsToUint(uv.x) & ~1u), uv.y);
}

float Keep(float x) {
    return (isnan(x) || isinf(x)) ? x : clamp(x, -65504.0, 65504.0);
}

// One kernel tap: its occlusion added to the sum.
float Tap(float sum, float ox, float oy, float height, float sx, float sy, float bx, float by,
          float hs, float plane, float a, float b) {
    precise float h = height * hs;
    precise float ref_depth = -height * hs + plane;
    precise float tx = ox * sx + bx;
    precise float ty = oy * sy + by;
    precise float diff = (texture(lin_depth, Snap(vec2(tx, ty))).x - ref_depth) * 0.5;
    precise float s = sum + max(0.0, min(h, diff));
    s = clamp(a * diff + b, 0.0, 1.0) * h + s;
    return s;
}

vec3 Ray(vec2 uv) {
    const float cx = 2.0 * uv.x - 1.0;
    const float cy = 1.0 - 2.0 * uv.y;
    return vec3(p.f[23], p.f[24], p.f[25]) * cx + vec3(p.f[26], p.f[27], p.f[28]) * cy +
           vec3(p.f[29], p.f[30], p.f[31]);
}

/// Not the game's: ground-truth-style horizon occlusion (cosine weighted) over two metres, in 4 slices of 5 steps each way, the same at every pixel.
/// Then light bounced between bright surfaces gives some back (multi-bounce, a mid albedo).
float Horizons(vec2 uv, float d, vec3 n) {
    const float kPi = 3.14159265;
    const vec3 right = vec3(p.f[23], p.f[24], p.f[25]);
    const vec3 up = vec3(p.f[26], p.f[27], p.f[28]);
    const vec3 at = Ray(uv) * d;
    const vec3 v = normalize(-at);
    const float radius = 150.0;
    // The radius on screen, in uv per unit of the slice's direction.
    const vec2 reach = 0.5 * radius / (vec2(length(right), length(up)) * d);
    const float largest = max(reach.x, reach.y);
    if (largest < 2.0 * p.f[0] || d > 60000.0) {
        return 1.0;
    }
    const vec2 limit = reach * min(1.0, 0.15 / largest);
    // The same directions and steps at every pixel: the blur after (ao_blur) takes taps two
    // texels apart, so a pattern that changes with the pixel's parity is never averaged out and
    // shows as fine stripes. Four slices instead.
    const float jitter = 0.5;
    float visible = 0.0;
    for (uint s = 0u; s < 4u; ++s) {
        const float phi = (float(s) + 0.5) * (kPi / 4.0);
        const vec2 c = vec2(cos(phi), sin(phi));
        const vec3 dir = normalize(normalize(right) * c.x + normalize(up) * c.y);
        const vec2 step_uv = vec2(c.x, -c.y) * limit;
        float h0 = -1.0;
        float h1 = -1.0;
        for (uint i = 0u; i < 5u; ++i) {
            const float t = (float(i) + jitter) / 5.0;
            const float t2 = t * t;
            for (int side = 0; side < 2; ++side) {
                const vec2 su = uv + (side == 0 ? step_uv : -step_uv) * t2;
                if (any(lessThan(su, vec2(0.0))) || any(greaterThan(su, vec2(1.0)))) {
                    continue;
                }
                const float sd = textureLod(lin_depth, Snap(su), 0.0).x;
                const vec3 delta = Ray(su) * sd - at;
                const float dist2 = dot(delta, delta);
                const float w = clamp(1.0 - dist2 / (radius * radius), 0.0, 1.0);
                const float cos_h = mix(-1.0, dot(delta, v) * inversesqrt(max(dist2, 1e-4)), w);
                if (side == 0) {
                    h1 = max(h1, cos_h);
                } else {
                    h0 = max(h0, cos_h);
                }
            }
        }
        // The normal in the slice's plane, and the arc between the horizons it sees.
        const vec3 axis = normalize(cross(dir, v));
        const vec3 pn = n - axis * dot(n, axis);
        const float pn_len = length(pn);
        if (pn_len < 1e-4) {
            visible += 1.0;
            continue;
        }
        const vec3 ortho = dir - dot(dir, v) * v;
        const float cos_n = clamp(dot(pn, v) / pn_len, -1.0, 1.0);
        const float gamma = sign(dot(ortho, pn)) * acos(cos_n);
        const float a0 = gamma + max(-acos(h0) - gamma, -0.5 * kPi);
        const float a1 = gamma + min(acos(h1) - gamma, 0.5 * kPi);
        const float sin_g = sin(gamma);
        visible += pn_len * 0.25 * ((-cos(2.0 * a0 - gamma) + cos_n + 2.0 * a0 * sin_g) +
                                    (-cos(2.0 * a1 - gamma) + cos_n + 2.0 * a1 * sin_g));
    }
    const float x = clamp(visible / 4.0, 0.0, 1.0);
    const float albedo = 0.3;
    const float a = 2.0404 * albedo - 0.3324;
    const float b = -4.7951 * albedo + 0.6417;
    const float cc = 2.7552 * albedo + 0.6903;
    const float bounced = max(x, ((x * a + b) * x + cc) * x);
    return mix(bounced, 1.0, smoothstep(5000.0, 9000.0, d));
}

void main() {
    const vec2 uv = gl_FragCoord.xy * vec2(p.f[0], p.f[1]);
    const vec2 uv_n = uv - vec2(p.f[2], p.f[3]);
    const vec4 enc = texture(normals, Snap(uv_n));

    // Octahedral normal.
    precise float x = 2.0 * enc.x + -1.0;
    precise float y = 2.0 * enc.y + -1.0;
    precise float t = 1.0 + -abs(x);
    precise float z = t + -abs(y);
    precise float nx;
    precise float ny;
    if (t < abs(y)) {
        const float s = (0.0 <= x) ? 1.0 : -1.0;
        nx = s * -abs(y) + s;
        ny = (0.0 <= y) ? t : -t;
    } else {
        nx = x;
        ny = y;
    }
    precise float len2 = z * z + (ny * ny + nx * nx);
    const float inv_len = inversesqrt(len2);
    precise float n_z = z * inv_len;
    precise float n_x = inv_len * nx;
    precise float n_y = inv_len * ny;

    const float d0 = texture(lin_depth, Snap(uv)).x;
    // Constants c[i] are p.f[i] for 4-13; the 3x3 rows by screen axis.
    precise float rx = p.f[14] * n_x + (p.f[17] * n_y + p.f[20] * n_z);
    precise float ry = p.f[15] * n_x + (p.f[18] * n_y + p.f[21] * n_z);
    precise float rz = p.f[16] * n_x + (p.f[19] * n_y + p.f[22] * n_z);
    const float inv = 1.0 / max(C(8), min(C(9), d0));
    precise float bx = rx * inv + uv.x;
    precise float by = ry * inv + uv.y;
    precise float sx = C(4) * inv;
    precise float sy = C(5) * inv;
    precise float dd = d0 * inv;
    precise float plane = dd * rz + d0;
    precise float hs = C(6) * dd;
    precise float a = C(10) * (1.0 / dd);
    precise float b = C(11) * dd;
    precise float scale = C(12) * (1.0 / (C(7) * dd));

    precise float sum = 0.0;
    // Unrolled: the kernel is specialization constants (k0..k127 offsets, k128..k191 heights).
    sum = Tap(sum, k0, k1, k128, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k2, k3, k129, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k4, k5, k130, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k6, k7, k131, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k8, k9, k132, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k10, k11, k133, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k12, k13, k134, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k14, k15, k135, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k16, k17, k136, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k18, k19, k137, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k20, k21, k138, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k22, k23, k139, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k24, k25, k140, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k26, k27, k141, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k28, k29, k142, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k30, k31, k143, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k32, k33, k144, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k34, k35, k145, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k36, k37, k146, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k38, k39, k147, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k40, k41, k148, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k42, k43, k149, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k44, k45, k150, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k46, k47, k151, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k48, k49, k152, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k50, k51, k153, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k52, k53, k154, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k54, k55, k155, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k56, k57, k156, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k58, k59, k157, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k60, k61, k158, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k62, k63, k159, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k64, k65, k160, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k66, k67, k161, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k68, k69, k162, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k70, k71, k163, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k72, k73, k164, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k74, k75, k165, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k76, k77, k166, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k78, k79, k167, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k80, k81, k168, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k82, k83, k169, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k84, k85, k170, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k86, k87, k171, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k88, k89, k172, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k90, k91, k173, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k92, k93, k174, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k94, k95, k175, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k96, k97, k176, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k98, k99, k177, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k100, k101, k178, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k102, k103, k179, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k104, k105, k180, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k106, k107, k181, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k108, k109, k182, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k110, k111, k183, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k112, k113, k184, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k114, k115, k185, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k116, k117, k186, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k118, k119, k187, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k120, k121, k188, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k122, k123, k189, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k124, k125, k190, sx, sy, bx, by, hs, plane, a, b);
    sum = Tap(sum, k126, k127, k191, sx, sy, bx, by, hs, plane, a, b);
    float result = scale * sum + C(13);
    if (p.f[29] != 0.0 || p.f[30] != 0.0 || p.f[31] != 0.0) {
        const vec3 n = vec3(n_x, n_y, n_z);
        const float h = Horizons(uv, d0, n);
        // Over the game's own occlusion, which already darkens creases: a gentler curve, so
        // faces and folds in little but ambient light (night, overcast) don't sink to black.
        result *= h * sqrt(h);
    }
    frag_color = vec4(Keep(result));
}
