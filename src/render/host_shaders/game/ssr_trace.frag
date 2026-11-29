// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#version 450

// The reflections' trace (game ps 0x204f45fe, P446), made natively, at quarter size. For pixels
// whose quarter-frame alpha (signed depth) is negative: the view ray reflected about the
// G-buffer normal, marched in screen space through the quarter frame's depths (100 steps at
// most, each 2.5 / 540 of the screen) until it passes behind a surface by less than three
// steps. A hit gives the bilinear quarter frame halfway into the step, faded with the step
// count, by distance, at the screen edges and where the reflection faces the camera; one third
// of it is blended over the reprojected history (last frame's result).
// docs/native/reflections.md.

layout(set = 0, binding = 0) uniform sampler2D quarter;        // Point; a: signed depth.
layout(set = 0, binding = 1) uniform sampler2D normals;        // G-buffer normal (zw).
layout(set = 0, binding = 2) uniform sampler2D quarter_linear; // The same, bilinear.
layout(set = 0, binding = 3) uniform sampler2D history;        // Point.

layout(push_constant) uniform Params {
    // [0] the export map; [1..2] the normal texel scale (constants 20, 21); [3..5] fade,
    // depth bias, depth scale (constants 12-14); [6..17] reprojection (constants 0-11);
    // [18..33] screen to view (buffer 1, dwords 16-31); [34..49] view to screen (buffer 2,
    // dwords 0-15); [50..52] the camera (buffer 2, dwords 32-34); [53..54] 1 / the target's
    // size; [55] the march's step (of the screen), [56] most steps, [57] refinement halvings of
    // a hit (settings.ini ssr_quality; medium is the game's 2.5 / 540, 100, 0); [58] the frame
    // index (0-63), for the march's start offset.
    float f[59];
} p;

layout(location = 0) out vec4 frag_color;

float Keep(float x) {
    return (isnan(x) || isinf(x)) ? x : clamp(x, -65504.0, 65504.0);
}

/// Screen to view, as the game's buffer 1 holds it (4 per column).
float Inv(int i) {
    return p.f[18 + i];
}
/// View to screen, as buffer 2 holds it.
float Proj(int i) {
    return p.f[34 + i];
}
/// Reprojection, constant i.
float Rep(int i) {
    return p.f[6 + i];
}

// The game's step is 2.5 / 540 (0.0046296297).

void main() {
    const vec2 uv = gl_FragCoord.xy * vec2(p.f[53], p.f[54]);
    vec4 result = vec4(0.0);
    const float s = textureLod(quarter, uv, 0.0).w;
    if (!((abs(s) == 0.0) || (0.0 < s))) {
        const float u = uv.x;
        const float v = uv.y;
        const float d = abs(s);
        // The normal, octahedral in zw. The game asks for mip 1 of a view with one mip, at mip 0's
        // coordinates (its scale is the normals' size over this target's); the PS4 clamps that
        // to the last mip there is. Fetched from mip 1 as asked, a missing mip gave zeros or
        // other texels, and the reflections went in wrong directions in rows: the strips.
        const int lod = min(1, textureQueryLevels(normals) - 1);
        const ivec2 at = min(ivec2(int(p.f[1] * gl_FragCoord.x), int(p.f[2] * gl_FragCoord.y)) >> lod,
                             textureSize(normals, lod) - 1);
        const vec4 enc = texelFetch(normals, at, lod);
        precise float ex = 2.0 * enc.z + -1.0;
        precise float t = 1.0 + -abs(ex);
        precise float ey = 2.0 * enc.w + -1.0;
        precise float ez = t + -abs(ey);
        precise float ox;
        precise float oy;
        if (t < abs(ey)) {
            const float sg = (0.0 <= ex) ? 1.0 : -1.0;
            ox = sg * -abs(ey) + sg;
            oy = (0.0 <= ey) ? t : -t;
        } else {
            ox = ex;
            oy = ey;
        }
        precise float nlen2 = ez * ez + (oy * oy + ox * ox);
        const float ninv = inversesqrt(nlen2);
        precise float nx = ninv * ox;
        precise float ny = ninv * oy;
        precise float nz = ez * ninv;

        // The surface in view space, and the direction to it from the camera.
        precise float vx = Inv(0) * u + (Inv(4) * v + (Inv(8) * d + Inv(12)));
        precise float vy = Inv(1) * u + (Inv(5) * v + (Inv(9) * d + Inv(13)));
        precise float vz = Inv(2) * u + (Inv(6) * v + (Inv(10) * d + Inv(14)));
        precise float vw = Inv(3) * u + (Inv(7) * v + (Inv(11) * d + Inv(15)));
        const float iw = 1.0 / vw;
        precise float px = iw * vx;
        precise float py = iw * vy;
        precise float pz = iw * vz;
        precise float dx = px + -p.f[50];
        precise float dy = py + -p.f[51];
        precise float dz = pz + -p.f[52];
        precise float dlen2 = dz * dz + (dy * dy + dx * dx);
        const float dinv = inversesqrt(dlen2);
        precise float ix = dinv * dx;
        precise float iy = dinv * dy;
        precise float iz = dinv * dz;
        precise float ndot = iz * nz + (iy * ny + nx * ix);
        precise float twice = ndot * 2.0;
        precise float rx = -nx * twice + ix;
        precise float ry = -ny * twice + iy;
        precise float rz = -nz * twice + iz;
        precise float facing = rz * iz + (iy * ry + ix * rx);
        if (facing >= 0.25) {
            // One unit along the reflection, to the screen: the march's direction and slope.
            precise float qx = rx + px;
            precise float qy = ry + py;
            precise float qz = rz + pz;
            precise float sw = Proj(3) * qx + (Proj(7) * qy + (Proj(11) * qz + Proj(15)));
            precise float sx = Proj(0) * qx + (Proj(4) * qy + (Proj(8) * qz + Proj(12)));
            precise float sy = Proj(1) * qx + (Proj(5) * qy + (Proj(9) * qz + Proj(13)));
            precise float sz = Proj(2) * qx + (Proj(6) * qy + (Proj(10) * qz + Proj(14)));
            const float isw = 1.0 / sw;
            precise float tx = 0.5 + (0.5 * (isw * sx) + -u);
            precise float ty = 0.5 + (0.5 * (isw * -sy) + -v);
            precise float tlen2 = ty * ty + tx * tx;
            const float tinv = inversesqrt(tlen2);
            precise float slope = (isw * sz + -d) * tinv;
            precise float dir_x = tinv * tx;
            precise float dir_y = tinv * ty;

            const float Step = p.f[55];
            const uint max_steps = uint(p.f[56]);
            const int refine = int(p.f[57]);
            precise float step_x = Step * dir_x;
            precise float step_y = Step * dir_y;
            precise float step_z = Step * slope;
            // Three of the game's steps deep at every quality: with the finer steps of high and
            // epic, three of their own steps let rays pass behind thin edges in every other row,
            // and the composite showed those holes as strips.
            precise float thickness = 3.0 * -abs(max(Step, 2.5 / 540.0) * slope);
            // The start moved by a fraction of a step per pixel, changing every frame
            // (interleaved gradient noise; the game's is a whole step for all). With one phase for
            // every pixel, thin things were caught or missed in whole rows, which the blurs made
            // into bars; now it is grain that the history (a third a frame) averages out.
            const vec2 noise_at = gl_FragCoord.xy + 5.588238 * p.f[58];
            const float jitter =
                fract(52.9829189 * fract(dot(noise_at, vec2(0.06711056, 0.00583715))));
            const float lead = 0.5 + jitter;
            precise float x = dir_x * (Step * lead) + u;
            precise float y = dir_y * (Step * lead) + v;
            precise float z = (Step * lead) * slope + d;
            bool hit = false;
            float hx = 0.0;
            float hy = 0.0;
            float hit_depth = 0.0;
            uint steps = 0u;
            for (uint i = 0u; i < max_steps; ++i) {
                precise float nxp = x + step_x;
                precise float nyp = y + step_y;
                // Off the screen's sides or top: whatever it finds there gets weight 0 (the
                // edge fades below), so the rest of the march (up to 300 steps at epic, most of
                // them for rays going up a street) is skipped. The bottom is kept as the game's.
                if (nxp < 0.0 || nxp > 1.0 || nyp < 0.0) {
                    break;
                }
                const float there = textureLod(quarter, vec2(nxp, nyp), 0.0).w;
                precise float nzp = z + step_z;
                precise float behind = nzp + -abs(there);
                if ((nzp < abs(there)) && (behind > thickness)) {
                    hit = true;
                    hx = nxp;
                    hy = nyp;
                    hit_depth = abs(there);
                    steps = i;
                    break;
                }
                x = nxp;
                y = nyp;
                z = nzp;
            }
            // Out of steps: no colour, nothing faded in; the edges from the last position.
            float conf = 0.0;
            vec3 color = vec3(0.0);
            float end_x = x;
            float end_y = y;
            if (hit) {
                // The game's: halfway into the step. Refined (high, epic): the step halved
                // toward the surface, each time keeping the half the ray passes behind it in.
                precise float mx = (x + hx) * 0.5;
                precise float my = (y + hy) * 0.5;
                if (refine > 0) {
                    vec3 lo = vec3(x, y, z);
                    vec3 hi = vec3(hx, hy, z + step_z);
                    for (int k = 0; k < refine; ++k) {
                        const vec3 mid = (lo + hi) * 0.5;
                        const float at = abs(textureLod(quarter, mid.xy, 0.0).w);
                        if (mid.z < at) {
                            hi = mid;
                        } else {
                            lo = mid;
                        }
                    }
                    mx = hi.x;
                    my = hi.y;
                }
                color = textureLod(quarter_linear, vec2(mx, my), 0.0).xyz;
                precise float lin = p.f[5] * hit_depth + p.f[4];
                precise float by_steps =
                    p.f[3] * clamp(1.0 - fma(float(int(steps)), 2.0 / float(max_steps), -1.0),
                                   0.0, 1.0);
                precise float far = 0.0005 * (1.0 / lin) + -1.5000001;
                conf = clamp(far, 0.0, 1.0) * -by_steps + by_steps;
                end_x = hx;
                end_y = hy;
            }

            // Last frame's result at this pixel's surface, moved at most 1% of the screen.
            precise float hxr = Rep(3) + (Rep(2) * d + (Rep(1) * v + Rep(0) * u));
            precise float hyr = Rep(7) + (Rep(6) * d + (Rep(5) * v + Rep(4) * u));
            precise float hwr = Rep(10) * d + (Rep(9) * v + (Rep(8) * u + Rep(11)));
            const float ihw = 1.0 / hwr;
            precise float mvx = ihw * hxr + -u;
            precise float mvy = ihw * hyr + -v;
            precise float cx = u + max(min(-0.01, mvx), min(max(-0.01, mvx), 0.01));
            precise float cy = v + max(min(-0.01, mvy), min(max(-0.01, mvy), 0.01));
            const vec4 hist = textureLod(history, vec2(cx, cy), 0.0);

            precise float a = conf * fma(1.3333334, facing, -0.33333334);
            precise float edge_y = 10.0 * clamp(max(0.0, end_y), 0.0, 1.0);
            precise float edge_x = 2.0 * clamp(max(0.0, end_x), 0.0, 1.0) + -1.0;
            precise float a2 = a * clamp(edge_y, 0.0, 1.0);
            precise float a3 = a2 * clamp(-0.9 + abs(edge_x), 0.0, 1.0);
            precise float w = 10.0 * -a3 + a2;
            precise vec4 sum = vec4(2.0 * (color * w), 2.0 * w) + hist;
            result = 0.33333334 * sum;
        }
    }
    const uint map = floatBitsToUint(p.f[0]);
    const vec4 k = vec4(Keep(result.x), Keep(result.y), Keep(result.z), Keep(result.w));
    frag_color = vec4(k[map & 3u], k[(map >> 8) & 3u], k[(map >> 16) & 3u], k[(map >> 24) & 3u]);
}
