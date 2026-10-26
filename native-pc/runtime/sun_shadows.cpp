#include "sun_shadows.h"

#include <algorithm>
#include <cmath>

namespace sun_shadows {
namespace {

constexpr float kSplits[2] = {910.0f, 3000.0f};  // manager +0x240c (count +0x2414), set by 0x4446a0
constexpr float kDefaultDistance = 20000.0f;     // 0xdf9d1c (0x26ea10 when sun +0x368 <= 0)
constexpr float kPadTexels = 8.0f;               // 0xaac7cc (16, 0xaac7c8, for slot 0)
constexpr float kNormalOffset = 0.2f;            // manager +0x2390 rows: (-100, -1000, 0.2, 0.3)

float Dot(const Vec3& a, const Vec3& b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
Vec3 Cross(const Vec3& a, const Vec3& b) {
    return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
}

// View distance <-> the reversed depth, 0x583e20 / 0x583e80.
struct Depth {
    float n, f;
    float Of(float z) const {
        const float c = z < n ? n : std::min(f, z);
        return (f - c) * n / (c * (f - n));
    }
    float Distance(float d) const { return f * n / ((f - n) * d + n); }
};

}  // namespace

std::vector<Cascade> Compute(const Inputs& in) {
    std::vector<Cascade> out;
    const float len = std::sqrt(Dot(in.sun_dir, in.sun_dir));
    if (!(len > 0.0f) || !(in.z_far > in.z_near) || !(in.z_near > 0.0f)) return out;
    const Depth depth{in.z_near, in.z_far};
    const float distance = in.shadow_distance > 0.0f ? in.shadow_distance : kDefaultDistance;

    // 0x43b7b0: split distances scaled by 0.9 / the FOV bucket.
    float bucket = 0.35f;
    if (0.35f < in.fov && (bucket = 0.9f, 0.9f < in.fov) && (bucket = 1.1f, 1.1f < in.fov) &&
        (bucket = 1.5f, 1.5f < in.fov))
        bucket = in.fov;
    const float split[kSlots + 1] = {0, 0, kSplits[0] * (0.9f / bucket), kSplits[1] * (0.9f / bucket), 0};

    // Each cascade's depth range (+0x80: far edge, near edge) and the
    // smallest range, at most 0.001 (the cross-fade width, +0x08).
    std::array<std::array<float, 2>, kSlots> range{};
    float w = 0.001f;
    for (int i = 1; i < kSlots; ++i) {
        range[i] = {-1.0f, 2.0f};
        if (i > 1) range[i][1] = depth.Of(split[i]);
        if (i < kSlots - 1) range[i][0] = depth.Of(split[i + 1]);
        const float r = std::min(range[i][1], 1.0f) - std::max(range[i][0], 0.0f);
        if (r < w) w = r;
    }

    // Fit inputs shared by all cascades (0x441080).
    const Vec3 L{in.sun_dir[0] / len, in.sun_dir[1] / len, in.sun_dir[2] / len};
    const float xy2 = L[0] * L[0] + L[1] * L[1];
    const float qx = xy2 > 1e-30f ? L[0] / std::sqrt(xy2) : 1.0f;
    const float qy = xy2 > 1e-30f ? L[1] / std::sqrt(xy2) : 0.0f;
    const Vec3 A{-qy, qx, 0.0f};
    const Vec3 B = Cross(L, A);
    float half_fov = 0.175f;
    if (0.35f < in.fov && (half_fov = 0.45f, 0.9f < in.fov) && (half_fov = 0.55f, 1.1f < in.fov) &&
        (half_fov = 0.75f, 1.5f < in.fov))
        half_fov = in.fov * 0.5f;
    const float ty = std::tan(half_fov), tx = ty * in.aspect;
    const float cam_ty = std::tan(in.fov * 0.5f), cam_tx = cam_ty * in.aspect;

    for (int i = 1; i < kSlots; ++i) {
        // View-distance slice (+0x70), widened by half the cross-fade.
        float near_d = 0.0f, far_d = distance;
        if (i > 1 && i != kSlots - 1) near_d = depth.Distance(std::max(range[i][1] + 0.5f * w, 0.0f));
        near_d = std::max(near_d, in.z_near);
        if (i < kSlots - 1) far_d = depth.Distance(std::min(range[i][0] - 0.5f * w, 1.0f));
        if (!(far_d - near_d > 0.0f)) {
            near_d = 1.0f;
            far_d = kDefaultDistance;
        }

        // The slice's corners (0x440050: camera frustum cut at near/far) in
        // light space; the cascade is centred on their bounds.
        Vec3 mn{1e30f, 1e30f, 1e30f}, mx{-1e30f, -1e30f, -1e30f};
        for (float d : {near_d, far_d})
            for (float sx : {-1.0f, 1.0f})
                for (float sy : {-1.0f, 1.0f}) {
                    Vec3 p;
                    for (int k = 0; k < 3; ++k)
                        p[k] = in.cam_pos[k] + d * (in.forward[k] + sx * cam_tx * in.right[k] + sy * cam_ty * in.up[k]);
                    const Vec3 l{Dot(A, p), Dot(B, p), Dot(L, p)};
                    for (int k = 0; k < 3; ++k) {
                        mn[k] = std::min(mn[k], l[k]);
                        mx[k] = std::max(mx[k], l[k]);
                    }
                }
        // Size: the longer of the far-face and body diagonals (stable under rotation).
        const float d1 = 2.0f * far_d * std::sqrt(tx * tx + ty * ty);
        const float s = far_d + near_d, t = far_d - near_d;
        const float d2 = std::sqrt(s * s * (tx * tx + ty * ty) + t * t);
        const float D = std::max(d1, d2);
        const float pad = 1.0f + kPadTexels / static_cast<float>(kMapSize);
        const float sxy = 1.0f / (0.5f * D * pad), sz = -1.0f / D;
        // Offsets snapped to whole texels (x, y) and to 2^-23 (z), truncating.
        const float half = 0.5f * static_cast<float>(kMapSize);
        const float ox = static_cast<float>(static_cast<int>(half * (-0.5f * (mn[0] + mx[0]) * sxy))) / half;
        const float oy = static_cast<float>(static_cast<int>(half * (-0.5f * (mn[1] + mx[1]) * sxy))) / half;
        const float oz = static_cast<float>(static_cast<long long>((-mx[2] * sz) * 8388608.0f)) / 8388608.0f;

        Cascade c;
        c.index = i;
        c.last = i == kSlots - 1;
        for (int k = 0; k < 3; ++k) c.clip[k] = {sxy * A[k], sxy * B[k], sz * L[k], 0.0f};
        c.clip[3] = {ox, oy, oz, 1.0f};
        // Clip -> texture (0x439080): x 0.5 + 0.5, y -0.5 + 0.5.
        for (int r = 0; r < 4; ++r) {
            const auto& p = c.clip[r];
            c.texture[r] = {0.5f * p[0] + 0.5f * p[3], -0.5f * p[1] + 0.5f * p[3], p[2], p[3]};
        }

        // cb6 (0x43e3e0), the fields the resolve passes read.
        auto& b = c.cb6;
        for (int r = 0; r < 4; ++r)
            for (int k = 0; k < 4; ++k) b[32 + 4 * r + k] = c.texture[r][k];  // +0x80 (bit 4)
        const float dd = depth.Of(distance), d9 = depth.Of(0.9f * distance);  // +0xc0 (bit 8): fade out
        b[48] = 1.0f / (dd - d9);
        b[49] = -d9 / (dd - d9);
        const float lo = std::max(range[i][0], 0.0f);                          // +0xc8 (bit 0x10)
        const float hi = std::min(std::min(range[i][1], 1.0f), lo + 10.0f * w);
        b[50] = 1.0f / ((lo + w) - hi);
        b[51] = b[50] * (0.5f * w - hi);
        b[52] = range[i][1] + 0.5f * w;                                         // +0xd0 (bit 0x80): window
        b[53] = range[i][0] - 0.5f * w;
        b[54] = -1.0f / w;
        b[55] = 1.0f / w;
        b[56] = 1.0f;                                                           // +0xe0 (bit 0x100)
        b[57] = (in.z_far - in.z_near) / in.z_near;
        b[58] = 0.0005f;                                                        // +0xe8 (bit 0x200)
        b[59] = 0.01f;
        b[96] = 1.0f;                                                           // +0x180 (bit 0x2000): slot 0 not live
        b[97] = 0.0f;
        b[98] = 1.0f / in.z_far;                                                // +0x188 (bit 0x4000)
        b[99] = (in.z_far - in.z_near) / (in.z_near * in.z_far);
        b[100] = static_cast<float>(kMapSize);                                  // +0x190 / +0x194
        b[101] = 1.0f / static_cast<float>(kMapSize);
        b[102] = 1.0f;                                                          // +0x198 (bit 0x20000): +0xa0 = (0, 1)
        b[103] = 0.0f;
        b[104] = kNormalOffset;                                                 // +0x1a0 (bit 0x20): +0x98
        b[105] = kNormalOffset;                                                 // +0x1a4 (bit 0x40): next row +8
        out.push_back(c);
    }
    return out;
}

}  // namespace sun_shadows
