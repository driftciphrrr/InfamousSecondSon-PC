// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#version 450

// The anti-aliasing's blend weights (game ps 0x961c93ba, P514's second draw), made natively.
// For a pixel on an edge it walks the edge both ways, diagonally first and then along the row
// (for a top edge) or the column (for a left edge), and looks up from the ends found how much of
// each neighbour to blend in: P515 uses the weights. The edges are read from a copy of the
// target taken before the draw. docs/native/anti_aliasing.md.

layout(set = 0, binding = 0) uniform sampler2D edges;  // bilinear, as all three of the game's
layout(set = 0, binding = 1) uniform sampler2D area;   // 160x560 RG8
layout(set = 0, binding = 2) uniform sampler2D search; // 64x16 R8

layout(push_constant) uniform Params {
    // [0..1] 1 / the target's size; [2] the export map; [3..10] the pixel shader's buffer 0,
    // dwords 12-19: the table rows of the four lookups, one texel across and down, the size.
    float f[11];
} p;

layout(location = 0) out vec4 frag_color;

float Keep(float x) {
    return (isnan(x) || isinf(x)) ? x : clamp(x, -65504.0, 65504.0);
}

float Lane(float x) {
    return uintBitsToFloat(floatBitsToUint(x) & 0xfffffffeu);
}

float C(uint i) {
    return p.f[3u + i - 12u];
}

vec4 E(float x, float y) {
    return textureLod(edges, vec2(x, y), 0.0);
}

// Which edges a bilinear fetch between two texels saw, as the game's shader decodes them.
float Decode(float v) {
    precise float t = v * abs(fma(5.0, v, -3.75));
    precise float r = t + 0.5;
    return r;
}

// How far past the last texel read the edge ends, from the search table.
float SearchOffset(float e_cross, float e_along, float column) {
    const float s =
        textureLod(search, vec2(fma(0.5, e_cross, column), fma(-2.0, e_along, 2.03125)), 0.0).x;
    return fma(-2.007874011993408203125, s, 3.25);
}

void main() {
    const vec2 uv = gl_FragCoord.xy * vec2(p.f[0], p.f[1]);
    const float u = uv.x;
    const float v = uv.y;
    const float dx = C(16u);
    const float dy = C(17u);
    // The vertex shader's search starts, ends and pixel position.
    precise float left0 = dx * (-0.25) + u;
    precise float right0 = dx * 1.25 + u;
    precise float up0 = dy * (-0.25) + v;
    precise float down0 = dy * 1.25 + v;
    precise float left_end = dx * (-32.0) + left0;
    precise float right_end = dx * 32.0 + right0;
    precise float up_end = dy * (-32.0) + up0;
    precise float down_end = dy * 32.0 + down0;
    precise float row_y = dy * (-0.125) + v;
    precise float column_x = dx * (-0.125) + u;
    precise float pixel_x = C(18u) * u;
    precise float pixel_y = C(19u) * v;

    const vec4 here = texture(edges, vec2(Lane(u), v));
    const float e_left = here.x;
    const bool top = 0.0 < here.y;

    float w_x = 0.0;
    float w_y = 0.0;
    bool vertical = 0.0 < e_left;
    if (top) {
        // Diagonal 1: up-right then down-left from the pixel.
        float d1 = 0.0;
        float end1 = 0.0;
        if (0.0 < e_left) {
            float e = 1.0;
            float steps = -1.0;
            float prev = 0.0;
            float x = u;
            float y = v;
            for (;;) {
                precise float found = steps + float(0.89999997615814208984375 < prev);
                if (!((7.0 > steps) && (0.89999997615814208984375 < e))) {
                    d1 = found;
                    end1 = e;
                    break;
                }
                precise float nx = x + (-1.0) * dx;
                precise float ny = C(17u) + y;
                x = nx;
                y = ny;
                const vec4 s = E(x, y);
                prev = s.y;
                precise float next = 1.0 + steps;
                steps = next;
                precise float hx = 0.5 * s.x;
                precise float hy = 0.5 * s.y;
                precise float both = hy + hx;
                e = both;
            }
        }
        float d2;
        float end2;
        bool long_enough;
        {
            float e = 1.0;
            float steps = -1.0;
            float x = u;
            float y = v;
            for (;;) {
                precise float total = d1 + steps;
                long_enough = 2.0 < total;
                if (!((7.0 > steps) && (0.89999997615814208984375 < e))) {
                    break;
                }
                precise float nx = C(16u) + x;
                precise float ny = y - C(17u);
                x = nx;
                y = ny;
                const vec4 s = E(x, y);
                precise float next = 1.0 + steps;
                steps = next;
                precise float hx = 0.5 * s.x;
                precise float hy = 0.5 * s.y;
                precise float both = hy + hx;
                e = both;
            }
            d2 = steps;
            end2 = e;
        }
        if (long_enough) {
            precise float ax = dx * d2 + u;
            precise float off_y = (-0.25) - d2;
            precise float ay = dy * off_y + v;
            const vec4 c1 = textureLodOffset(edges, vec2(ax, ay), 0.0, ivec2(1, 0));
            precise float off_x = 0.25 - d1;
            precise float bx = dx * off_x + u;
            precise float by = d1 * dy + v;
            const vec4 c2 = textureLodOffset(edges, vec2(bx, by), 0.0, ivec2(-1, 0));
            const float k1x = Decode(c1.x);
            precise float k1y = 0.5 + c1.y;
            const float k2x = Decode(c2.x);
            precise float k2y = 0.5 + c2.y;
            precise float code1 = 2.0 * floor(k1y) + floor(k1x);
            precise float code2 = 2.0 * floor(k2y) + floor(k2x);
            precise float row = 0.0357142873108386993408203125 *
                                ((0.89999997615814208984375 <= end2) ? 0.0 : code1);
            precise float ty = d2 * 0.001785714295692741870880126953125 + row;
            precise float table = C(14u) * 0.14285714924335479736328125 + ty;
            precise float tx = ((0.89999997615814208984375 <= end1) ? 0.0 : code2) * 20.0 + d1;
            precise float y = 0.0008928571478463709354400634765625 + table;
            const vec4 a = textureLod(area, vec2(fma(0.0062500000931322574615478515625, tx,
                                                     0.503125011920928955078125),
                                                 y),
                                      0.0);
            w_x = a.x;
            w_y = a.y;
        }
        // Diagonal 2: up-left then down-right from a quarter texel right.
        precise float start_x = dx * 0.25 + u;
        float d3;
        float end3;
        {
            float e = 1.0;
            float steps = -1.0;
            float x = start_x;
            float y = v;
            for (;;) {
                if (!((7.0 > steps) && (0.89999997615814208984375 < e))) {
                    break;
                }
                precise float nx = x + (-1.0) * dx;
                precise float ny = y - C(17u);
                x = nx;
                y = ny;
                const vec4 s = E(x, y);
                precise float next = 1.0 + steps;
                steps = next;
                const float kx = Decode(s.x);
                precise float ky = 0.5 + s.y;
                precise float half_x = floor(kx) * 0.5;
                const float fy = floor(ky);
                precise float both = 0.5 * fy + half_x;
                e = both;
            }
            d3 = steps;
            end3 = e;
        }
        float d4 = 0.0;
        float end4 = 0.0;
        if (0.0 < textureLodOffset(edges, vec2(u, v), 0.0, ivec2(1, 0)).x) {
            float e = 1.0;
            float steps = -1.0;
            float prev = 0.0;
            float x = start_x;
            float y = v;
            for (;;) {
                precise float found = steps + float(0.89999997615814208984375 < prev);
                if (!((7.0 > steps) && (0.89999997615814208984375 < e))) {
                    d4 = found;
                    end4 = e;
                    break;
                }
                precise float nx = C(16u) + x;
                precise float ny = C(17u) + y;
                x = nx;
                y = ny;
                const vec4 s = E(x, y);
                precise float next = 1.0 + steps;
                steps = next;
                const float kx = Decode(s.x);
                precise float ky = 0.5 + s.y;
                precise float half_x = floor(kx) * 0.5;
                const float fy = floor(ky);
                prev = fy;
                precise float both = 0.5 * fy + half_x;
                e = both;
            }
        }
        precise float total = d4 + d3;
        if (2.0 < total) {
            precise float ax = dx * d4 + u;
            precise float ay = d4 * dy + v;
            const vec4 c1 = textureLodOffset(edges, vec2(ax, ay), 0.0, ivec2(1, 0));
            precise float bx = (-d3) * dx + u;
            precise float by = (-d3) * dy + v;
            precise float code1 = 2.0 * c1.y + c1.x;
            precise float tx = ((0.89999997615814208984375 <= end4) ? 0.0 : code1) * 20.0 + d4;
            precise float ty = 0.001785714295692741870880126953125 * tx;
            precise float table = C(15u) * 0.14285714924335479736328125 + ty;
            precise float y = 0.0008928571478463709354400634765625 + table;
            precise float code2 =
                2.0 * textureLodOffset(edges, vec2(bx, by), 0.0, ivec2(-1, 0)).y +
                textureLodOffset(edges, vec2(bx, by), 0.0, ivec2(0, -1)).x;
            precise float row = 0.125 * ((0.89999997615814208984375 <= end3) ? 0.0 : code2);
            precise float sx = d3 * 0.0062500000931322574615478515625 + row;
            precise float x = 0.503125011920928955078125 + sx;
            const vec4 a = textureLod(area, vec2(x, y), 0.0);
            precise float nx = w_x + a.y;
            precise float ny = a.x + w_y;
            w_x = nx;
            w_y = ny;
        }
        if (w_x == -w_y) {
            // No diagonal: along the row, both ways, two texels a step.
            float cross_l = 0.0;
            float along_l = 1.0;
            float x_l = left0;
            for (;;) {
                if (!((x_l > left_end) && (0.828100025653839111328125 < along_l) &&
                      (0.0 == cross_l))) {
                    break;
                }
                const vec4 s = E(x_l, row_y);
                cross_l = s.x;
                along_l = s.y;
                precise float nx = x_l + (-2.0) * C(16u);
                x_l = nx;
            }
            float cross_r = 0.0;
            float along_r = 1.0;
            float x_r = right0;
            for (;;) {
                if (!((x_r < right_end) && (0.828100025653839111328125 < along_r) &&
                      (0.0 == cross_r))) {
                    break;
                }
                const vec4 s = E(x_r, row_y);
                cross_r = s.x;
                along_r = s.y;
                precise float nx = x_r + 2.0 * C(16u);
                x_r = nx;
            }
            precise float left = dx * SearchOffset(cross_l, along_l, 0.0078125) + x_l;
            precise float right = (-dx) * SearchOffset(cross_r, along_r, 0.5234375) + x_r;
            precise float to_left = C(18u) * left + (-pixel_x);
            precise float to_right = C(18u) * right + (-pixel_x);
            const float dl = floor(0.5 + to_left);
            const float dr = floor(0.5 + to_right);
            const bool left_nearer = abs(dr) >= abs(dl);
            const bool right_nearer = abs(dl) >= abs(dr);
            precise float count = float(left_nearer) + float(right_nearer);
            const float inv = 1.0 / count;
            precise float kl = inv * (left_nearer ? 0.75 : 0.0);
            precise float kr = inv * (right_nearer ? 0.75 : 0.0);
            precise float c_below =
                (-textureLodOffset(edges, vec2(left, v), 0.0, ivec2(0, 1)).x) * kl + 1.0;
            precise float corner1 =
                kr * (-textureLodOffset(edges, vec2(right, v), 0.0, ivec2(1, 1)).x) + c_below;
            precise float end_r =
                floor(4.0 * textureLodOffset(edges, vec2(right, up0), 0.0, ivec2(1, 0)).x + 0.5) *
                    16.0 +
                sqrt(abs(dr));
            precise float end_l = floor(4.0 * E(left, up0).x + 0.5) * 16.0 + sqrt(abs(dl));
            precise float ty = 0.001785714295692741870880126953125 * end_r;
            precise float table = C(13u) * 0.14285714924335479736328125 + ty;
            precise float y = 0.0008928571478463709354400634765625 + table;
            const vec4 a = textureLod(
                area, vec2(fma(0.0062500000931322574615478515625, end_l, 0.00312500004656612873077392578125),
                           y),
                0.0);
            precise float c_above =
                (-textureLodOffset(edges, vec2(left, v), 0.0, ivec2(0, -2)).x) * kl + 1.0;
            precise float corner2 =
                kr * (-textureLodOffset(edges, vec2(right, v), 0.0, ivec2(1, -2)).x) + c_above;
            precise float wx = a.x * clamp(corner1, 0.0, 1.0);
            precise float wy = a.y * clamp(corner2, 0.0, 1.0);
            w_x = wx;
            w_y = wy;
        } else {
            vertical = false;
        }
    }

    float w_z = 0.0;
    float w_w = 0.0;
    if (vertical) {
        // Along the column, both ways.
        float cross_u = 0.0;
        float along_u = 1.0;
        float y_u = up0;
        for (;;) {
            if (!((y_u > up_end) && (0.828100025653839111328125 < along_u) && (0.0 == cross_u))) {
                break;
            }
            const vec4 s = E(column_x, y_u);
            cross_u = s.y;
            along_u = s.x;
            precise float ny = y_u + (-2.0) * C(17u);
            y_u = ny;
        }
        float cross_d = 0.0;
        float along_d = 1.0;
        float y_d = down0;
        for (;;) {
            if (!((y_d < down_end) && (0.828100025653839111328125 < along_d) &&
                  (0.0 == cross_d))) {
                break;
            }
            const vec4 s = E(column_x, y_d);
            cross_d = s.y;
            along_d = s.x;
            precise float ny = y_d + 2.0 * C(17u);
            y_d = ny;
        }
        precise float up = dy * SearchOffset(cross_u, along_u, 0.0078125) + y_u;
        precise float down = (-dy) * SearchOffset(cross_d, along_d, 0.5234375) + y_d;
        precise float to_up = C(19u) * up + (-pixel_y);
        precise float to_down = C(19u) * down + (-pixel_y);
        const float du = floor(0.5 + to_up);
        const float dd = floor(0.5 + to_down);
        const bool up_nearer = abs(du) >= abs(dd);
        const bool down_nearer = abs(dd) >= abs(du);
        precise float count = float(down_nearer) + float(up_nearer);
        const float inv = 1.0 / count;
        precise float ku = inv * (down_nearer ? 0.75 : 0.0);
        precise float kd = inv * (up_nearer ? 0.75 : 0.0);
        precise float c_right = (-textureLodOffset(edges, vec2(u, up), 0.0, ivec2(1, 0)).y) * ku + 1.0;
        precise float c_left = (-textureLodOffset(edges, vec2(u, up), 0.0, ivec2(-2, 0)).y) * ku + 1.0;
        precise float corner1 =
            kd * (-textureLodOffset(edges, vec2(u, down), 0.0, ivec2(1, 1)).y) + c_right;
        precise float end_d =
            floor(4.0 * textureLodOffset(edges, vec2(left0, down), 0.0, ivec2(0, 1)).y + 0.5) *
                16.0 +
            sqrt(abs(dd));
        precise float end_u = floor(4.0 * E(left0, up).y + 0.5) * 16.0 + sqrt(abs(du));
        precise float ty = 0.001785714295692741870880126953125 * end_d;
        precise float table = C(12u) * 0.14285714924335479736328125 + ty;
        precise float y = 0.0008928571478463709354400634765625 + table;
        const vec4 a = textureLod(
            area, vec2(fma(0.0062500000931322574615478515625, end_u, 0.00312500004656612873077392578125), y),
            0.0);
        precise float corner2 =
            kd * (-textureLodOffset(edges, vec2(u, down), 0.0, ivec2(-2, 1)).y) + c_left;
        precise float wz = a.x * clamp(corner1, 0.0, 1.0);
        precise float ww = a.y * clamp(corner2, 0.0, 1.0);
        w_z = wz;
        w_w = ww;
    }
    // The game's shader exports the row's two weights, then the column's; the export map puts
    // them in the target's order.
    const vec4 o = vec4(Keep(w_x), Keep(w_y), Keep(w_z), Keep(w_w));
    const uint map = floatBitsToUint(p.f[2]);
    frag_color = vec4(o[map & 3u], o[(map >> 8) & 3u], o[(map >> 16) & 3u], o[(map >> 24) & 3u]);
}
