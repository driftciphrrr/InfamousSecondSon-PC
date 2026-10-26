#include "lights.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>

namespace lights {
namespace {

using Vec3 = std::array<float, 3>;
using Vec4 = std::array<float, 4>;

float Dot(const Vec3& a, const Vec3& b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
Vec3 Cross(const Vec3& a, const Vec3& b) {
    return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
}
float Length(const Vec3& a) { return std::sqrt(Dot(a, a)); }

std::uint32_t Bits(float f) {
    std::uint32_t u;
    std::memcpy(&u, &f, 4);
    return u;
}

// Plane (world, camera-relative) -> the screen-space plane of the cull
// record: dot with each input column of the pixel->position matrix (the
// singleton's +0x180 matrix is its transpose, 0x16bfd0), w negated.
Vec4 ScreenPlane(const View& view, const Vec4& p) {
    Vec4 out{};
    for (int j = 0; j < 4; ++j) {
        const auto& r = view.screen[j];
        out[j] = p[0] * r[0] + p[1] * r[1] + p[2] * r[2] + p[3] * r[3];
    }
    out[3] = -out[3];
    return out;
}

// sRGB -> linear as 0x16c430 does it (threshold 0.03928).
float Linear(float c) { return c <= 0.03928f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f); }

// 0x60d4c0: rgb / luminance (Rec. 709) * max(rgb) * 2^(I - 10), as for the sun.
Vec3 Intensity(const Vec3& c, float intensity) {
    const float lum = 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2];
    const float mx = std::max({c[0], c[1], c[2]});
    const float k = lum > 0.0f ? mx / lum * std::exp2(intensity - 10.0f) : 0.0f;
    return {c[0] * k, c[1] * k, c[2] * k};
}

// Normals of the tetrahedron 0x16c430 puts around a point light (0x997e80).
constexpr float kTetra[4][3] = {{0.0f, 0.0f, 1.0f},
                                {0.4714045f, 0.8164966f, -0.3333333f},
                                {0.4714045f, -0.8164966f, -0.3333333f},
                                {-0.942809f, 0.0f, -0.3333333f}};

struct Block {
    const xpps::Pack& pack;
    std::uint64_t base;
    float F(int off) const {
        float f;
        std::memcpy(&f, pack.raw.data() + pack.data_start + base + off, 4);
        return f;
    }
    std::uint32_t U(int off) const {
        std::uint32_t u;
        std::memcpy(&u, pack.raw.data() + pack.data_start + base + off, 4);
        return u;
    }
    std::uint8_t B(int off) const { return pack.raw[pack.data_start + base + off]; }
};

// 0x16c430 with no owning LIGHT entity. axes = the light's x/y/z axes
// scaled by 1.00005 x block+0x44 (0x19a4d0), pos = camera-relative position.
bool Fill(const Block& d, const std::array<Vec3, 3>& axes, const Vec3& pos, const View& view,
          std::uint32_t* full, std::uint32_t* cull) {
    // Colour: the second set unless the global 0xefadbc is set (taken as 0).
    const int colour = 0x88;
    // PLACEHOLDER: the draw item's byte +0x12 / 64 scales the colour; the
    // root instance table does not hold it, taken as 64 (1.0).
    const float item_scale = 64.0f * 0.015625f;
    Vec3 c{};
    for (int k = 0; k < 3; ++k) c[k] = Linear(d.F(colour + 4 * k)) * item_scale;
    c = Intensity(c, d.F(0x94));
    // View-distance fade.
    const float dist = Length(pos);
    const float fade_start = d.F(0xc4) * view.lod_scale, fade_end = d.F(0xc8) * view.lod_scale;
    const float fade = std::clamp((fade_end - dist) / (fade_end - fade_start), 0.0f, 1.0f);
    for (auto& x : c) x *= fade;
    if (c[0] == 0.0f && c[1] == 0.0f && c[2] == 0.0f) return false;

    const std::uint32_t type = d.U(0x74);
    if (type < 1 || type > 3) return false;
    const float radius = Length(axes[2]) * d.F(0xb0);
    const float r_in = d.F(0xa8) * radius, r_out = d.F(0xac) * radius;
    const float inv = 1.0f / std::max(1.0f, r_out - r_in);
    float* f = reinterpret_cast<float*>(full);
    std::fill(full, full + kFullDwords, 0u);
    f[0] = pos[0], f[1] = pos[1], f[2] = pos[2];
    f[3] = -inv;  // attenuation = saturate(dist * +0x0c + +0x1c), squared by the CS
    f[4] = c[0], f[5] = c[1], f[6] = c[2];
    f[7] = r_out * inv;
    f[8] = d.B(0xd1) ? 1.0f : 0.0f;  // specular on
    f[9] = d.B(0xd0) ? 1.0f : 0.0f;  // diffuse on
    f[10] = d.F(0xb4);               // source size
    full[11] = type;
    full[18] = d.U(0x78);            // G-buffer flag select
    full[19] = 0xFFFFFFFFu;          // shadow slot: none

    std::fill(cull, cull + kCullDwords, 0u);
    float* q = reinterpret_cast<float*>(cull);
    auto put_plane = [&](int slot, const Vec4& world) {
        const Vec4 p = ScreenPlane(view, world);
        std::memcpy(q + 4 + 4 * slot, p.data(), 16);
    };
    if (type == 3) {
        // Box: unit coordinates u in [0, 1]^3 across the box,
        // u_k = 0.5 + h_k * l_k with l = A^-1 (P - pos), A = the axes as
        // columns and h = 0.5 / max(extent, 0.001) (+0xb8..+0xc0 half sizes).
        const float size = d.F(0xb4);
        f[3] = -1.0f / size;  // attenuation = saturate(1 - distance to the box / size)
        f[7] = 1.0f;
        f[8] = 0.0f;  // 0x16c430 forces specular off and diffuse on
        f[9] = 1.0f;
        Vec3 h;
        for (int k = 0; k < 3; ++k) h[k] = 0.5f / std::max(d.F(0xb8 + 4 * k), 0.001f);
        const Vec3 c0 = Cross(axes[1], axes[2]), c1 = Cross(axes[2], axes[0]), c2 = Cross(axes[0], axes[1]);
        const float det = Dot(axes[0], c0);
        const Vec3 a_inv[3] = {{c0[0] / det, c0[1] / det, c0[2] / det},  // rows of A^-1
                             {c1[0] / det, c1[1] / det, c1[2] / det},
                             {c2[0] / det, c2[1] / det, c2[2] / det}};
        Vec4 to_u[3];  // u_k = dot(to_u[k].xyz, P) + to_u[k].w
        for (int k = 0; k < 3; ++k) {
            to_u[k] = {h[k] * a_inv[k][0], h[k] * a_inv[k][1], h[k] * a_inv[k][2], 0.5f - h[k] * Dot(a_inv[k], pos)};
            std::memcpy(f + 20 + 4 * k, to_u[k].data(), 16);  // +0x50..+0x7f
        }
        for (int j = 0; j < 3; ++j) {  // +0x80..+0xaf: P_j = sum_k u_k A[j][k] / h_k + c_j
            float row[4], cj = pos[j];
            for (int k = 0; k < 3; ++k) {
                row[k] = axes[k][j] / h[k];
                cj -= axes[k][j] * 0.5f / h[k];
            }
            row[3] = cj;
            std::memcpy(f + 32 + 4 * j, row, 16);
        }
        q[0] = pos[0], q[1] = pos[1], q[2] = pos[2], q[3] = r_out;
        // The six faces in u space, pushed out by size * h; the pair across
        // the largest extent (smallest h) is left out.
        int skip;
        if (h[0] < h[1] && h[0] < h[2]) skip = 0;
        else skip = h[1] < h[2] ? 1 : 2;
        int slot = 0;
        for (int axis = 0; axis < 3; ++axis) {
            if (axis == skip) continue;
            for (int side = 0; side < 2; ++side) {
                Vec4 uq{};  // +u - (1 + size h) <= 0, then -u - size h <= 0
                uq[axis] = side == 0 ? 1.0f : -1.0f;
                uq[3] = side == 0 ? -1.0f - size * h[axis] : -size * h[axis];
                Vec4 pq{0.0f, 0.0f, 0.0f, uq[3]};
                for (int k = 0; k < 3; ++k) {
                    for (int j = 0; j < 3; ++j) pq[j] += uq[k] * to_u[k][j];
                    pq[3] += uq[k] * to_u[k][3];
                }
                put_plane(slot++, pq);
            }
        }
        return true;
    }
    if (type == 1) {
        q[0] = pos[0], q[1] = pos[1], q[2] = pos[2], q[3] = r_out;
        for (int i = 0; i < 4; ++i) {
            const Vec3 n{kTetra[i][0], kTetra[i][1], kTetra[i][2]};
            const Vec4 p = ScreenPlane(view, {n[0], n[1], n[2], -r_out - Dot(n, pos)});
            std::memcpy(q + 4 + 4 * i, p.data(), 16);
        }
        return true;
    }
    // Spot: the cone runs along -z.
    const float zl = Length(axes[2]);
    const Vec3 dir{-axes[2][0] / zl, -axes[2][1] / zl, -axes[2][2] / zl};
    const float cos_in = d.F(0x98), cos_out = d.F(0x9c);
    const float k = 1.0f / std::min(-0.001f, cos_out - cos_in);
    f[12] = dir[0], f[13] = dir[1], f[14] = dir[2];
    f[15] = -k;              // cone = saturate(dot(dir, L) * +0x3c + +0x40)
    f[16] = cos_out * k;
    f[17] = radius * d.F(0xa4);  // no light nearer than this
    // Bounding sphere of the cone.
    Vec3 centre = pos;
    float r = r_out;
    if (cos_out > 0.70710677f) {
        r = r_out * 0.5f / cos_out;
        for (int a = 0; a < 3; ++a) centre[a] = pos[a] + dir[a] * r;
    } else if (cos_out > 0.0f) {
        r = std::sqrt(1.0f - cos_out * cos_out) * r_out;
        for (int a = 0; a < 3; ++a) centre[a] = pos[a] + dir[a] * (cos_out * r_out);
    }
    q[0] = centre[0], q[1] = centre[1], q[2] = centre[2], q[3] = r;
    // Four planes: a cap, then three sides 120 degrees apart around the
    // axis. v is normal to the axis: normalize(-z.y, z.x, 0) of z = -dir,
    // or (0, 1, 0) when the axis is vertical.
    const Vec3 z{-dir[0], -dir[1], -dir[2]};
    Vec3 v{-z[1], z[0], 0.0f};
    const float vl2 = Dot(v, v);
    if (vl2 > 1e-30f) {
        const float vl = std::sqrt(vl2);
        for (auto& x : v) x /= vl;
    } else {
        v = {0.0f, 1.0f, 0.0f};
    }
    // Rotation by 120 degrees about dir (Rodrigues; 0x009843e6 gives the
    // cosine and sine of 0x997c3c = 2.094395).
    const float rc = std::cos(2.094395f), rs = std::sin(2.094395f), rt = 1.0f - rc;
    auto rotate = [&](const Vec3& a) {
        const Vec3 kxa = Cross(dir, a);
        const float kd = Dot(dir, a);
        return Vec3{a[0] * rc + kxa[0] * rs + dir[0] * kd * rt, a[1] * rc + kxa[1] * rs + dir[1] * kd * rt,
                    a[2] * rc + kxa[2] * rs + dir[2] * kd * rt};
    };
    const float pd = Dot(pos, dir);
    Vec3 n, apex;
    if (cos_out > 0.0f) {
        // Cap at r_out along the axis; sides tangent to the cone, through the light.
        put_plane(0, {dir[0], dir[1], dir[2], -r_out - pd});
        const float sin_out = std::sqrt(std::max(0.0f, 1.0f - cos_out * cos_out));
        for (int a = 0; a < 3; ++a) n[a] = v[a] * cos_out - dir[a] * sin_out;
        apex = pos;
    } else {
        // Wide cone: a back plane at cos_out * r_out behind the light, and a
        // pyramid with its apex sqrt(3) r_out ahead whose faces lie r_out from it.
        put_plane(0, {z[0], z[1], z[2], cos_out * r_out + pd});
        for (int a = 0; a < 3; ++a) n[a] = v[a] * 0.8164966f - z[a] * 0.5773503f;
        for (int a = 0; a < 3; ++a) apex[a] = pos[a] + dir[a] * r_out * 1.732051f;
    }
    for (int i = 0; i < 3; ++i) {
        put_plane(1 + i, {n[0], n[1], n[2], -Dot(n, apex)});
        n = rotate(n);
    }
    return true;
}

}  // namespace

void Build(const xpps::Pack& pack, const View& view, Records& out, const std::vector<std::int32_t>* phases) {
    Begin(out);
    Add(pack, view, out, phases);
    Finish(view, out);
}

void Begin(Records& out) {
    out.full.clear();
    out.cull.clear();
    out.count = 0;
}

void Add(const xpps::Pack& pack, const View& view, Records& out, const std::vector<std::int32_t>* phases,
         const std::array<float, 3>& origin) {
    std::uint32_t full[kFullDwords], cull[kCullDwords];
    // Debug aid: INFAMOUS_LIGHT_TYPES=<digits> keeps only those types (e.g. 3).
    static const std::string only = [] {
        char buf[16];
        std::size_t len = 0;
        return getenv_s(&len, buf, sizeof(buf), "INFAMOUS_LIGHT_TYPES") == 0 && len > 1 ? std::string(buf) : std::string();
    }();
    for (const auto& L : pack.lights) {
        if (out.count >= kMaxLights - 1) break;
        if (phases && !xpps::LampOn(L.lamp, *phases)) continue;
        const Block d{pack, L.block};
        if (!only.empty() && only.find(static_cast<char>('0' + d.U(0x74))) == std::string::npos) continue;
        const auto& m = L.matrix;  // row-major 3x4, translation in column 3
        const float s = 1.00005f * d.F(0x44);
        std::array<Vec3, 3> axes;
        for (int a = 0; a < 3; ++a) axes[a] = {m[a] * s, m[4 + a] * s, m[8 + a] * s};
        const Vec3 o{d.F(0x38), d.F(0x3c), d.F(0x40)};
        Vec3 pos;
        for (int k = 0; k < 3; ++k)
            pos[k] = m[4 * k] * o[0] + m[4 * k + 1] * o[1] + m[4 * k + 2] * o[2] + m[4 * k + 3] + origin[k] -
                     view.camera[k];
        if (!Fill(d, axes, pos, view, full, cull)) continue;
        out.full.insert(out.full.end(), full, full + kFullDwords);
        out.cull.insert(out.cull.end(), cull, cull + kCullDwords);
        ++out.count;
    }
}

void Finish(const View& view, Records& out) {
    std::uint32_t full[kFullDwords], cull[kCullDwords];
    // 0x16df30: a zero light of type 1 at index `count` (where the CS clamps
    // its spare lanes), culled by a zero-radius sphere 1e10 along view+0x110.
    std::fill(full, full + kFullDwords, 0u);
    full[11] = 1;
    std::fill(cull, cull + kCullDwords, 0u);
    for (int k = 0; k < 3; ++k) cull[k] = Bits(view.side[k] * 1e10f);
    out.full.insert(out.full.end(), full, full + kFullDwords);
    out.cull.insert(out.cull.end(), cull, cull + kCullDwords);
}

void TilePlanes(const View& view, unsigned width, unsigned height, std::uint32_t* cb0) {
    const unsigned nx = std::min<unsigned>((width + 15) / 16, kMaxColumns - 1);
    const unsigned ny = std::min<unsigned>((height + 15) / 16, kMaxRows - 1);
    // Viewport corners at depth 0 (pixel edges: the matrix is centred on
    // pixels), divided by w. 0x16a4e0: A = (x1, y1), B = (x0, y1),
    // C = (x0, y0) of the NDC rect, i.e. left/right x0/x1, bottom/top y0/y1.
    auto corner = [&](float x, float y) {
        Vec4 p{};
        for (int i = 0; i < 4; ++i) p[i] = x * view.screen[0][i] + y * view.screen[1][i] + view.screen[3][i];
        return Vec3{p[0] / p[3], p[1] / p[3], p[2] / p[3]};
    };
    const float left = -0.5f, right = width - 0.5f, top = -0.5f, bottom = height - 0.5f;
    const Vec3 A = corner(right, top), B = corner(left, top), C = corner(left, bottom);
    const Vec3 across{A[0] - B[0], A[1] - B[1], A[2] - B[2]};  // B -> A
    const Vec3 down{C[0] - B[0], C[1] - B[1], C[2] - B[2]};    // B -> C
    // The CS keeps a tile's column between plane gx (positive side) and
    // gx + 1 (negative side), so normals point along +x; rows along +y.
    auto store = [&](std::uint32_t* at, const Vec3& q, Vec3 n, const Vec3& inside) {
        const float l = Length(n);
        for (auto& x : n) x /= l;
        if (Dot(n, inside) < 0.0f)
            for (auto& x : n) x = -x;
        const float w = Dot(n, q);
        const float v[4] = {n[0], n[1], n[2], w};
        std::memcpy(at, v, 16);
    };
    for (unsigned k = 0; k <= nx; ++k) {
        const float t = static_cast<float>(k) / nx;
        const Vec3 q{B[0] + t * across[0], B[1] + t * across[1], B[2] + t * across[2]};
        store(cb0 + 0x120 / 4 + 4 * k, q, Cross(q, down), across);
    }
    for (unsigned k = 0; k <= ny; ++k) {
        const float t = static_cast<float>(k) / ny;
        const Vec3 q{B[0] + t * down[0], B[1] + t * down[1], B[2] + t * down[2]};
        store(cb0 + 0xdb0 / 4 + 4 * k, q, Cross(across, q), down);
    }
}

}  // namespace lights
