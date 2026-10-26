#include "scene_mesh.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <map>

#include "textures.h"

void AppendRecord(const xpps::DrawRecord& r, const float* m, float ox_cm, float oy_cm, float scale,
                  std::vector<StreamVertex>& vertices, std::vector<std::uint32_t>& indices) {
    using Vec3 = std::array<float, 3>;
    const auto base = static_cast<std::uint32_t>(vertices.size());
    std::vector<Vec3> pos;
    pos.reserve(r.positions.size());
    for (const auto& v : r.positions) {
        float x = v[0], y = v[1], z = v[2];
        if (m) {
            x = m[0] * v[0] + m[1] * v[1] + m[2] * v[2] + m[3];
            y = m[4] * v[0] + m[5] * v[1] + m[6] * v[2] + m[7];
            z = m[8] * v[0] + m[9] * v[1] + m[10] * v[2] + m[11];
        }
        // Resource space is right-handed Z-up; the viewer is left-handed Y-up,
        // so swapping Y and Z (a reflection) keeps text and models unmirrored.
        pos.push_back({(x + ox_cm) * scale, z * scale, (y + oy_cm) * scale});
    }
    std::vector<Vec3> normals(pos.size(), Vec3{0, 0, 0});
    for (std::size_t t = 0; t + 2 < r.indices.size(); t += 3) {
        const Vec3& a = pos[r.indices[t]];
        const Vec3& b = pos[r.indices[t + 1]];
        const Vec3& c = pos[r.indices[t + 2]];
        const Vec3 u{b[0] - a[0], b[1] - a[1], b[2] - a[2]}, w{c[0] - a[0], c[1] - a[1], c[2] - a[2]};
        const Vec3 n{u[1] * w[2] - u[2] * w[1], u[2] * w[0] - u[0] * w[2], u[0] * w[1] - u[1] * w[0]};
        for (int k = 0; k < 3; ++k)
            for (int a2 = 0; a2 < 3; ++a2) normals[r.indices[t + k]][a2] += n[a2];
    }
    for (std::size_t i = 0; i < pos.size(); ++i) {
        Vec3 n = normals[i];
        const float len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
        if (len > 1e-20f) n = {n[0] / len, n[1] / len, n[2] / len};
        const float u = i < r.uvs.size() ? r.uvs[i][0] : 0.0f, v = i < r.uvs.size() ? r.uvs[i][1] : 0.0f;
        vertices.push_back({{pos[i][0], pos[i][1], pos[i][2]}, {n[0], n[1], n[2]}, {u, v}});
    }
    for (auto i : r.indices) indices.push_back(base + i);
}

bool FindStandingSpot(const SceneMesh& mesh, float cx, float cz, float radius, float cell, float& x, float& y,
                      float& z) {
    const int n = static_cast<int>(2 * radius / cell) + 1;
    const float x0 = cx - radius, z0 = cz - radius;
    std::vector<float> top(static_cast<std::size_t>(n) * n, -1e30f);
    for (std::size_t t = 0; t + 2 < mesh.indices.size(); t += 3) {
        const auto& a = mesh.vertices[mesh.indices[t]].position;
        const auto& b = mesh.vertices[mesh.indices[t + 1]].position;
        const auto& c = mesh.vertices[mesh.indices[t + 2]].position;
        const float den = (b[2] - c[2]) * (a[0] - c[0]) + (c[0] - b[0]) * (a[2] - c[2]);
        if (std::fabs(den) < 1e-9f) continue;  // vertical face
        const int i0 = std::max(0, static_cast<int>((std::min({a[0], b[0], c[0]}) - x0) / cell));
        const int i1 = std::min(n - 1, static_cast<int>((std::max({a[0], b[0], c[0]}) - x0) / cell));
        const int j0 = std::max(0, static_cast<int>((std::min({a[2], b[2], c[2]}) - z0) / cell));
        const int j1 = std::min(n - 1, static_cast<int>((std::max({a[2], b[2], c[2]}) - z0) / cell));
        for (int j = j0; j <= j1; ++j)
            for (int i = i0; i <= i1; ++i) {
                const float px = x0 + (i + 0.5f) * cell, pz = z0 + (j + 0.5f) * cell;
                const float w0 = ((b[2] - c[2]) * (px - c[0]) + (c[0] - b[0]) * (pz - c[2])) / den;
                const float w1 = ((c[2] - a[2]) * (px - c[0]) + (a[0] - c[0]) * (pz - c[2])) / den;
                const float w2 = 1 - w0 - w1;
                if (w0 < 0 || w1 < 0 || w2 < 0) continue;
                float& h = top[static_cast<std::size_t>(j) * n + i];
                h = std::max(h, w0 * a[1] + w1 * b[1] + w2 * c[1]);
            }
    }
    // Lowest column whose 5x5 neighbourhood is covered and flat (open street).
    float best = 1e30f, best_d = 1e30f;
    for (int j = 2; j < n - 2; ++j)
        for (int i = 2; i < n - 2; ++i) {
            const float h = top[static_cast<std::size_t>(j) * n + i];
            if (h < -1e29f) continue;
            bool flat = true;
            for (int dj = -2; dj <= 2 && flat; ++dj)
                for (int di = -2; di <= 2 && flat; ++di) {
                    const float hn = top[static_cast<std::size_t>(j + dj) * n + i + di];
                    flat = hn > -1e29f && std::fabs(hn - h) < 0.01f * radius;
                }
            if (!flat) continue;
            const float px = x0 + (i + 0.5f) * cell, pz = z0 + (j + 0.5f) * cell;
            const float d = (px - cx) * (px - cx) + (pz - cz) * (pz - cz);
            if (h < best - 0.01f * radius || (h < best + 0.01f * radius && d < best_d)) {
                best = h;
                best_d = d;
                x = px;
                y = h;
                z = pz;
            }
        }
    return best < 1e29f;
}

void AppendPackInstances(const xpps::Pack& pack, float ox_cm, float oy_cm, float scale, bool hide_proxy_quads,
                         TextureLibrary* textures, ID3D11Device* device, SceneMesh& out) {
    // Group placed records by material textures so each set is bound once.
    std::map<std::array<std::uint64_t, 3>, std::vector<const xpps::Instance*>> groups;
    for (const auto& inst : pack.instances) {
        const auto& r = pack.records[inst.record];
        if (inst.flags != 0 || r.stream_count < 2) continue;  // joint-driven or proxy
        if (hide_proxy_quads && r.indices.size() <= 6) {
            // Huge 2-triangle quads are proxy planes, not visible geometry.
            float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
            const auto& m = inst.matrix;
            for (const auto& v : r.positions)
                for (int a = 0; a < 3; ++a) {
                    const float c = m[4 * a] * v[0] + m[4 * a + 1] * v[1] + m[4 * a + 2] * v[2] + m[4 * a + 3];
                    lo[a] = std::min(lo[a], c);
                    hi[a] = std::max(hi[a], c);
                }
            if (std::max({hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2]}) > 5000.0f) continue;
        }
        groups[{r.albedo_hash, r.normal_hash, r.mask_hash}].push_back(&inst);
    }
    for (const auto& [key, insts] : groups) {
        DrawBatch batch;
        batch.start = static_cast<UINT>(out.indices.size());
        batch.albedo_hash = key[0];
        batch.normal_hash = key[1];
        batch.mask_hash = key[2];
        for (const auto* inst : insts)
            AppendRecord(pack.records[inst->record], inst->matrix.data(), ox_cm, oy_cm, scale, out.vertices,
                         out.indices);
        batch.count = static_cast<UINT>(out.indices.size()) - batch.start;
        ResolveBatch(batch, textures, device);
        if (batch.count) out.batches.push_back(batch);
    }
}

void ResolveBatch(DrawBatch& batch, TextureLibrary* textures, ID3D11Device* device) {
    if (!textures || !device) return;
    batch.albedo = textures->Get(device, batch.albedo_hash);
    batch.normal = textures->Get(device, batch.normal_hash);
    batch.mask = textures->Get(device, batch.mask_hash);
}

void BindBatch(ID3D11DeviceContext* context, const DrawBatch& batch, const BatchFallbacks& fallbacks, bool textured) {
    ID3D11ShaderResourceView* views[3] = {
        textured && batch.albedo ? batch.albedo : fallbacks.albedo,
        textured && batch.normal ? batch.normal : fallbacks.normal,
        textured && batch.mask ? batch.mask : fallbacks.mask,
    };
    context->PSSetShaderResources(0, 3, views);
}
