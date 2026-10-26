#include "character.h"

#include <algorithm>
#include <cmath>
#include <map>

#include "textures.h"

namespace {

using Vec3 = std::array<float, 3>;
constexpr float kDeg = 3.14159265f / 180.0f;

// 3x3 rotation (row-major) applied as R * v.
struct Rot {
    float m[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    Vec3 operator*(const Vec3& v) const {
        return {m[0] * v[0] + m[1] * v[1] + m[2] * v[2], m[3] * v[0] + m[4] * v[1] + m[5] * v[2],
                m[6] * v[0] + m[7] * v[1] + m[8] * v[2]};
    }
    Rot operator*(const Rot& o) const {
        Rot r;
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 3; ++j)
                r.m[3 * i + j] = m[3 * i] * o.m[j] + m[3 * i + 1] * o.m[3 + j] + m[3 * i + 2] * o.m[6 + j];
        return r;
    }
};

Rot AboutX(float a) {
    const float c = std::cos(a), s = std::sin(a);
    return {{1, 0, 0, 0, c, -s, 0, s, c}};
}
Rot AboutY(float a) {
    const float c = std::cos(a), s = std::sin(a);
    return {{c, 0, s, 0, 1, 0, -s, 0, c}};
}
Rot AboutZ(float a) {
    const float c = std::cos(a), s = std::sin(a);
    return {{c, -s, 0, s, c, 0, 0, 0, 1}};
}

// Per-bone rigid motion for this frame: p' = R p + t.
struct Affine {
    Rot r;
    Vec3 t{0, 0, 0};
};

// Rotation `r` about `pivot`: p' = r (p - pivot) + pivot.
Affine About(const Rot& r, const Vec3& pivot) {
    Affine out;
    out.r = r;
    const Vec3 rp = r * pivot;
    out.t = {pivot[0] - rp[0], pivot[1] - rp[1], pivot[2] - rp[2]};
    return out;
}

// a after b.
Affine Compose(const Affine& a, const Affine& b) {
    Affine out;
    out.r = a.r * b.r;
    const Vec3 rt = a.r * b.t;
    out.t = {rt[0] + a.t[0], rt[1] + a.t[1], rt[2] + a.t[2]};
    return out;
}

}  // namespace

bool CharacterModel::Load(const xpps::Pack& pack, TextureLibrary* textures, ID3D11Device* device) {
    const auto& skin = pack.skin.bind;
    if (skin.empty()) return false;
    // Outfit variants are instance flag sets (Delsin: 0x80 default, 0x81
    // alternate); use the one with the most triangles.
    std::map<std::uint16_t, std::size_t> tris_by_flags;
    for (const auto& inst : pack.instances)
        if (inst.flags) tris_by_flags[inst.flags] += pack.records[inst.record].indices.size();
    if (tris_by_flags.empty()) return false;
    const auto variant = std::max_element(tris_by_flags.begin(), tris_by_flags.end(),
                                          [](const auto& a, const auto& b) { return a.second < b.second; })->first;

    // --- Joint pivots from the T-pose bind palette (resource space, cm). ---
    auto pos = [&](std::size_t i) { return Vec3{skin[i][12], skin[i][13], skin[i][14]}; };
    std::vector<float> heights;
    for (std::size_t i = 0; i < skin.size(); ++i)
        if (std::fabs(skin[i][13]) > 30.0f) heights.push_back(skin[i][14]);
    if (heights.empty()) return false;
    std::nth_element(heights.begin(), heights.begin() + heights.size() / 2, heights.end());
    const float arm_z = heights[heights.size() / 2];  // T-pose arm line height
    part_.assign(skin.size(), kBody);
    for (int side = 0; side < 2; ++side) {
        const float sg = side == 0 ? 1.0f : -1.0f;
        // Shoulder: innermost bone on the arm line beyond the torso.
        float best = 1e30f;
        for (std::size_t i = 0; i < skin.size(); ++i) {
            const Vec3 p = pos(i);
            if (p[1] * sg >= 14.0f && std::fabs(p[2] - arm_z) < 3.0f && p[1] * sg < best) {
                best = p[1] * sg;
                shoulder_[side] = p;
            }
        }
        float tip = best;
        for (std::size_t i = 0; i < skin.size(); ++i) {
            const Vec3 p = pos(i);
            if (best < 1e29f && p[1] * sg >= best - 0.5f && std::fabs(p[2] - arm_z) < 15.0f) {
                part_[i] = side == 0 ? kArmL : kArmR;
                tip = std::max(tip, p[1] * sg);
            }
        }
        // Elbow: the arm-line bone nearest 37.5% of shoulder-to-fingertip
        // (human proportions); bones beyond it form the forearm and hand.
        if (best < 1e29f) {
            const float elbow_y = best + 0.375f * (tip - best);
            float d = 1e30f;
            for (std::size_t i = 0; i < skin.size(); ++i) {
                const Vec3 p = pos(i);
                if (std::fabs(p[2] - arm_z) < 3.0f && std::fabs(p[1] * sg - elbow_y) < d) {
                    d = std::fabs(p[1] * sg - elbow_y);
                    elbow_[side] = p;
                }
            }
            for (std::size_t i = 0; i < skin.size(); ++i)
                if ((part_[i] == kArmL || part_[i] == kArmR) && pos(i)[1] * sg >= elbow_[side][1] * sg - 0.5f)
                    part_[i] = side == 0 ? kForearmL : kForearmR;
        }
        // Leg line: bones below the knees at a common |y|; hip = its highest
        // bone below the pelvis, knee = the bone midway down.
        std::vector<float> ys;
        for (std::size_t i = 0; i < skin.size(); ++i) {
            const Vec3 p = pos(i);
            if (p[1] * sg > 4.0f && p[1] * sg < 25.0f && p[2] > 15.0f && p[2] < 60.0f) ys.push_back(p[1] * sg);
        }
        if (ys.empty()) continue;
        std::nth_element(ys.begin(), ys.begin() + ys.size() / 2, ys.end());
        const float leg_y = ys[ys.size() / 2];
        float hip_z = -1e30f, ankle_z = 1e30f;
        for (std::size_t i = 0; i < skin.size(); ++i) {
            const Vec3 p = pos(i);
            if (std::fabs(p[1] * sg - leg_y) > 1.0f || p[2] > arm_z * 0.66f) continue;
            if (p[2] > hip_z) { hip_z = p[2]; hip_[side] = p; }
            if (p[2] > 5.0f && p[2] < ankle_z) ankle_z = p[2];
        }
        const float mid = (hip_z + ankle_z) * 0.5f;
        float knee_d = 1e30f;
        for (std::size_t i = 0; i < skin.size(); ++i) {
            const Vec3 p = pos(i);
            if (std::fabs(p[1] * sg - leg_y) < 1.0f && std::fabs(p[2] - mid) < knee_d) {
                knee_d = std::fabs(p[2] - mid);
                knee_[side] = p;
            }
        }
        for (std::size_t i = 0; i < skin.size(); ++i) {
            const Vec3 p = pos(i);
            if (p[1] * sg < 2.0f || p[1] * sg > 25.0f || p[2] > hip_z + 1.0f) continue;
            part_[i] = p[2] < knee_[side][2] + 1.0f ? (side == 0 ? kShinL : kShinR) : (side == 0 ? kThighL : kThighR);
            // Toes (lowest, furthest from the ankle in X) tell the facing.
            if (side == 0 && p[2] < 6.0f && std::fabs(p[0] - knee_[0][0]) > 8.0f)
                facing_x_ = p[0] > knee_[0][0] ? 1.0f : -1.0f;
        }
    }

    // Pelvis pivot between the hips; everything else above it is the torso
    // (spine, chest, head), which leans and twists about the pelvis.
    pelvis_ = {(hip_[0][0] + hip_[1][0]) * 0.5f, (hip_[0][1] + hip_[1][1]) * 0.5f,
               (hip_[0][2] + hip_[1][2]) * 0.5f + 3.0f};
    for (std::size_t i = 0; i < skin.size(); ++i)
        if (part_[i] == kBody && pos(i)[2] > pelvis_[2] + 2.0f) part_[i] = kTorso;

    // --- Bind-pose geometry of the chosen variant, batched by albedo. ---
    std::map<std::array<std::uint64_t, 3>, std::vector<const xpps::DrawRecord*>> groups;
    for (const auto& inst : pack.instances) {
        const auto& r = pack.records[inst.record];
        if (inst.flags == variant && r.stream_count >= 2)
            groups[{r.albedo_hash, r.normal_hash, r.mask_hash}].push_back(&r);
    }
    for (const auto& [key, records] : groups) {
        DrawBatch batch;
        batch.start = static_cast<UINT>(indices_.size());
        batch.albedo_hash = key[0];
        batch.normal_hash = key[1];
        batch.mask_hash = key[2];
        for (const auto* r : records) {
            const auto base = static_cast<std::uint32_t>(bind_pos_.size());
            std::vector<Vec3> normals(r->positions.size(), Vec3{0, 0, 0});
            for (std::size_t t = 0; t + 2 < r->indices.size(); t += 3) {
                const Vec3& a = r->positions[r->indices[t]];
                const Vec3& b = r->positions[r->indices[t + 1]];
                const Vec3& c = r->positions[r->indices[t + 2]];
                const Vec3 u{b[0] - a[0], b[1] - a[1], b[2] - a[2]}, w{c[0] - a[0], c[1] - a[1], c[2] - a[2]};
                const Vec3 n{u[1] * w[2] - u[2] * w[1], u[2] * w[0] - u[0] * w[2], u[0] * w[1] - u[1] * w[0]};
                for (int k = 0; k < 3; ++k)
                    for (int ax = 0; ax < 3; ++ax) normals[r->indices[t + k]][ax] += n[ax];
            }
            for (std::size_t v = 0; v < r->positions.size(); ++v) {
                bind_pos_.push_back(r->positions[v]);
                Vec3 n = normals[v];
                const float len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
                bind_nrm_.push_back(len > 1e-20f ? Vec3{n[0] / len, n[1] / len, n[2] / len} : Vec3{0, 0, 1});
                uv_.push_back(v < r->uvs.size() ? r->uvs[v][0] : 0.0f);
                uv_.push_back(v < r->uvs.size() ? r->uvs[v][1] : 0.0f);
                if (v < r->bones.size()) {
                    bones_.push_back(r->bones[v]);
                    weights_.push_back({r->weights[v][0] / 255.0f, r->weights[v][1] / 255.0f,
                                        r->weights[v][2] / 255.0f, r->weights[v][3] / 255.0f});
                } else {
                    bones_.push_back({0, 0, 0, 0});
                    weights_.push_back({0, 0, 0, 0});  // rigid: never moves
                }
            }
            for (auto i : r->indices) indices_.push_back(base + i);
        }
        batch.count = static_cast<UINT>(indices_.size()) - batch.start;
        ResolveBatch(batch, textures, device);
        if (batch.count) batches_.push_back(batch);
    }
    return !indices_.empty();
}

void CharacterModel::Skin(const CharacterPose& pose, const CharacterPlacement& place, float scale,
                          std::vector<StreamVertex>& out) const {
    // Per-part motions. Arms drop about X then swing about Y (the side axis);
    // legs swing about Y at the hip; shins add knee flexion. Swinging
    // "forward" moves limbs toward the facing direction (resource X).
    const float f = facing_x_;
    Affine motion[kParts];
    // Whole-body drop (step bob / landing dip), then the upper body leans
    // toward the facing direction (about the side axis) and twists about the
    // vertical axis, pivoting at the pelvis. Arms ride on the torso.
    Affine root;
    root.t = {0.0f, 0.0f, -pose.body_drop_cm};
    const Affine torso = Compose(root, About(AboutY(f * pose.lean_deg * kDeg) * AboutZ(pose.twist_deg * kDeg), pelvis_));
    motion[kBody] = root;
    motion[kTorso] = torso;
    for (int side = 0; side < 2; ++side) {
        const float sg = side == 0 ? 1.0f : -1.0f;  // left = +Y
        const float mirror = side == 0 ? 1.0f : -1.0f;
        const Rot drop = AboutX(-sg * pose.arm_drop_deg * kDeg);
        const Rot arm_swing = AboutY(-f * (mirror * pose.arm_swing_deg + pose.arm_reach_deg) * kDeg);
        const Affine upper = Compose(torso, About(arm_swing * drop, shoulder_[side]));
        // Elbow flexion is applied in the T-pose frame, bending the forearm
        // toward the facing direction about the vertical axis.
        const Affine elbow = About(AboutZ(-sg * f * pose.elbow_deg * kDeg), elbow_[side]);
        motion[side == 0 ? kArmL : kArmR] = upper;
        motion[side == 0 ? kForearmL : kForearmR] = Compose(upper, elbow);
        const Affine thigh = Compose(root, About(AboutY(-f * (mirror * pose.leg_swing_deg + pose.leg_lift_deg) * kDeg), hip_[side]));
        const float knee = side == 0 ? pose.knee_left_deg : pose.knee_right_deg;
        motion[side == 0 ? kThighL : kThighR] = thigh;
        motion[side == 0 ? kShinL : kShinR] = Compose(thigh, About(AboutY(f * knee * kDeg), knee_[side]));
    }
    const float cy = std::cos(place.yaw), sy = std::sin(place.yaw);
    out.resize(bind_pos_.size());
    for (std::size_t v = 0; v < bind_pos_.size(); ++v) {
        Vec3 p{0, 0, 0}, n{0, 0, 0};
        float total = 0;
        for (int k = 0; k < 4; ++k) {
            const float w = weights_[v][k];
            if (w <= 0) continue;
            const std::uint16_t bone = bones_[v][k];
            const Part part = bone < part_.size() ? part_[bone] : kBody;
            const Affine& m = motion[part];
            const Vec3 mp = m.r * bind_pos_[v], mn = m.r * bind_nrm_[v];
            for (int a = 0; a < 3; ++a) { p[a] += w * (mp[a] + m.t[a]); n[a] += w * mn[a]; }
            total += w;
        }
        if (total <= 0) {  // rigid geometry follows the body
            const Affine& m = motion[kBody];
            p = m.r * bind_pos_[v];
            for (int a = 0; a < 3; ++a) p[a] += m.t[a];
            n = bind_nrm_[v];
            total = 1;
        }
        for (int a = 0; a < 3; ++a) { p[a] /= total; }
        // Placement (yaw about Z, translate), then resource Z-up -> viewer Y-up.
        const float x = cy * p[0] - sy * p[1] + place.x, y = sy * p[0] + cy * p[1] + place.y, z = p[2] + place.z;
        const float nx = cy * n[0] - sy * n[1], ny = sy * n[0] + cy * n[1], nz = n[2];
        const float nl = std::sqrt(nx * nx + ny * ny + nz * nz);
        const float inv = nl > 1e-20f ? 1.0f / nl : 0.0f;
        out[v] = {{x * scale, z * scale, y * scale}, {nx * inv, nz * inv, ny * inv}, {uv_[2 * v], uv_[2 * v + 1]}};
    }
}

bool BuildCharacter(const xpps::Pack& pack, const CharacterPose& pose, const CharacterPlacement& place, float scale,
                    TextureLibrary* textures, ID3D11Device* device, SceneMesh& out) {
    CharacterModel model;
    if (!model.Load(pack, textures, device)) return false;
    std::vector<StreamVertex> vertices;
    model.Skin(pose, place, scale, vertices);
    const auto base = static_cast<std::uint32_t>(out.vertices.size());
    const auto first = static_cast<UINT>(out.indices.size());
    out.vertices.insert(out.vertices.end(), vertices.begin(), vertices.end());
    for (auto i : model.indices()) out.indices.push_back(base + i);
    for (auto b : model.batches()) {
        b.start += first;
        out.batches.push_back(b);
    }
    return true;
}
