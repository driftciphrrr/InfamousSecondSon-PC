#include "world_stream.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <sstream>

#include "textures.h"
#include "xpps.h"

namespace {

constexpr float kCellCm = 10000.0f;  // tiles sit on a 100 m grid
constexpr float kMetres = 0.01f;     // resource centimetres -> viewer metres

bool CreateBuffers(ID3D11Device* device, const std::vector<StreamVertex>& vertices,
                   const std::vector<std::uint32_t>& indices, Microsoft::WRL::ComPtr<ID3D11Buffer>& vb,
                   Microsoft::WRL::ComPtr<ID3D11Buffer>& ib) {
    if (vertices.empty() || indices.empty()) return false;
    D3D11_BUFFER_DESC desc{};
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    desc.ByteWidth = static_cast<UINT>(vertices.size() * sizeof(StreamVertex));
    D3D11_SUBRESOURCE_DATA initial{};
    initial.pSysMem = vertices.data();
    if (FAILED(device->CreateBuffer(&desc, &initial, vb.ReleaseAndGetAddressOf()))) return false;
    desc.BindFlags = D3D11_BIND_INDEX_BUFFER;
    desc.ByteWidth = static_cast<UINT>(indices.size() * sizeof(std::uint32_t));
    initial.pSysMem = indices.data();
    return SUCCEEDED(device->CreateBuffer(&desc, &initial, ib.ReleaseAndGetAddressOf()));
}

}  // namespace

WorldStreamer::~WorldStreamer() {
    quit_ = true;
    wake_.notify_all();
    for (auto& w : workers_)
        if (w.joinable()) w.join();
}

bool WorldStreamer::Initialize(ID3D11Device* device, const std::filesystem::path& layout_csv,
                               const std::filesystem::path& cache_dir, const std::filesystem::path& world_xpps,
                               float radius_m, TextureLibrary* textures, std::wstring& failure, Prepare prepare) {
    prepare_ = std::move(prepare);
    keep_packs_ = static_cast<bool>(prepare_);
    device_ = device;
    textures_ = textures;
    cache_ = cache_dir;
    radius_m_ = radius_m;
    std::ifstream in(layout_csv);
    if (!in) { failure = L"Cannot open placements CSV."; return false; }
    std::string line;
    std::getline(in, line);  // header
    while (std::getline(in, line)) {
        std::stringstream row(line);
        std::string name, dx, dy, dz;
        std::getline(row, name, ',');
        std::getline(row, dx, ',');
        std::getline(row, dy, ',');
        std::getline(row, dz, ',');
        if (name.empty() || dx.empty() || dy.empty()) continue;
        Tile t;
        // Tiles have their own vertical origin (multiples of 6 m on the flat
        // waterfront); dz_cm comes from tools/register_tiles (dz_mode_cm).
        t.dz_cm = dz.empty() ? 0.0f : std::stof(dz);
        t.name.assign(name.begin(), name.end());
        const float x_cm = std::stof(dx), y_cm = std::stof(dy);
        t.cell_x = static_cast<int>(std::lround(x_cm / kCellCm));
        t.cell_y = static_cast<int>(std::lround(y_cm / kCellCm));
        t.x = x_cm * kMetres;
        t.z = y_cm * kMetres;  // viewer z = resource y (see scene_mesh.h)
        tile_by_cell_[{t.cell_x, t.cell_y}] = tiles_.size();
        tiles_.push_back(std::move(t));
    }
    if (tiles_.empty()) { failure = L"No placed tiles in the CSV."; return false; }
    if (std::filesystem::exists(world_xpps)) BuildBackdrop(world_xpps);
    // Keep-packs tiles touch no shared state while loading (no texture
    // lookups), so several load at once; the stand-in path keeps one loader.
    const unsigned threads = keep_packs_ ? std::clamp(std::thread::hardware_concurrency() / 2, 1u, 6u) : 1u;
    for (unsigned i = 0; i < threads; ++i) workers_.emplace_back(&WorldStreamer::Worker, this);
    return true;
}

void WorldStreamer::BuildBackdrop(const std::filesystem::path& world_xpps) {
    xpps::Pack pack;
    std::string error;
    if (!xpps::Load(world_xpps, pack, error)) return;
    // Bucket city-scale world records by the 100 m cell of each triangle's
    // centroid; drawn untextured where the real tile is not resident.
    std::map<std::pair<int, int>, std::vector<std::uint32_t>> buckets;
    std::vector<StreamVertex> vertices;
    std::vector<std::uint32_t> idx;
    for (const auto& r : pack.records) {
        if (r.stream_count < 2) continue;
        bool in_city = true;
        for (const auto& p : r.positions)
            if (std::fabs(p[0]) > 250000.0f || std::fabs(p[1]) > 250000.0f) { in_city = false; break; }
        if (!in_city) continue;
        idx.clear();
        AppendRecord(r, nullptr, 0.0f, 0.0f, kMetres, vertices, idx);
        for (std::size_t t = 0; t + 2 < idx.size(); t += 3) {
            float cx = 0, cz = 0;
            for (int k = 0; k < 3; ++k) {
                cx += vertices[idx[t + k]].position[0] / 3.0f;
                cz += vertices[idx[t + k]].position[2] / 3.0f;
            }
            const float x_cm = cx / kMetres, y_cm = cz / kMetres;
            auto& b = buckets[{static_cast<int>(std::floor((x_cm + kCellCm / 2) / kCellCm)),
                               static_cast<int>(std::floor((y_cm + kCellCm / 2) / kCellCm))}];
            b.insert(b.end(), idx.begin() + t, idx.begin() + t + 3);
        }
    }
    for (auto& v : vertices) v.uv[0] = v.uv[1] = 0.0f;  // untextured backdrop
    std::vector<std::uint32_t> indices;
    for (auto& [cell, list] : buckets) {
        backdrop_cells_[cell] = {static_cast<UINT>(indices.size()), static_cast<UINT>(list.size())};
        indices.insert(indices.end(), list.begin(), list.end());
    }
    if (!CreateBuffers(device_, vertices, indices, backdrop_vb_, backdrop_ib_)) backdrop_cells_.clear();
}

bool WorldStreamer::LoadTileMesh(const Tile& tile, SceneMesh& mesh, HeightField& ground, WallField& walls,
                                 std::shared_ptr<xpps::Pack>& kept) const {
    auto pack = std::make_shared<xpps::Pack>();
    std::string error;
    if (!xpps::Load(cache_ / (tile.name + L".xpps"), *pack, error)) return false;
    if (!keep_packs_) {
        pack->raw.clear();
        pack->raw.shrink_to_fit();
    }
    // The stand-in mesh: drawn without the game's shaders, and the source of
    // the ground and wall fields either way.
    AppendPackInstances(*pack, tile.cell_x * kCellCm, tile.cell_y * kCellCm, kMetres, true,
                        keep_packs_ ? nullptr : textures_, device_, mesh);
    for (auto& v : mesh.vertices) v.position[1] += tile.dz_cm * kMetres;  // viewer y = resource z
    ground.Build(mesh, tile.x, tile.z, 75.0f);  // tiles span about +/-64 m
    walls.Build(mesh, tile.x, tile.z, 75.0f);
    if (keep_packs_) kept = std::move(pack);
    return !mesh.indices.empty();
}

void WorldStreamer::ForEachResident(const std::function<void(ResidentTile&)>& visit) {
    std::lock_guard lock(mutex_);
    for (auto& t : tiles_) {
        if (t.state != State::Resident || !t.pack) continue;
        ResidentTile r{t.name, {t.cell_x * kCellCm, t.cell_y * kCellCm, t.dz_cm}, *t.pack, t.user};
        visit(r);
    }
}

void WorldStreamer::WallField::Build(const SceneMesh& mesh, float cx, float cz, float half) {
    n = static_cast<int>(2 * half / kCell);
    x0 = cx - half;
    z0 = cz - half;
    spans.assign(static_cast<std::size_t>(n) * n, {});
    count.assign(static_cast<std::size_t>(n) * n, 0);
    auto add = [&](int i, int j, float lo, float hi) {
        if (i < 0 || j < 0 || i >= n || j >= n) return;
        const std::size_t cell = static_cast<std::size_t>(j) * n + i;
        auto& list = spans[cell];
        auto& k = count[cell];
        for (int s = 0; s < k; ++s)
            if (lo <= list[s][1] + 0.3f && hi >= list[s][0] - 0.3f) {  // overlapping or close: merge
                list[s][0] = std::min(list[s][0], lo);
                list[s][1] = std::max(list[s][1], hi);
                return;
            }
        if (k < kSpans) {
            list[k++] = {lo, hi};
        } else {  // full: widen the nearest span
            int best = 0;
            float d = 1e30f;
            for (int s = 0; s < k; ++s) {
                const float ds = std::min(std::fabs(lo - list[s][1]), std::fabs(hi - list[s][0]));
                if (ds < d) { d = ds; best = s; }
            }
            list[best][0] = std::min(list[best][0], lo);
            list[best][1] = std::max(list[best][1], hi);
        }
    };
    for (std::size_t t = 0; t + 2 < mesh.indices.size(); t += 3) {
        const auto& a = mesh.vertices[mesh.indices[t]].position;
        const auto& b = mesh.vertices[mesh.indices[t + 1]].position;
        const auto& c = mesh.vertices[mesh.indices[t + 2]].position;
        const float ux = b[0] - a[0], uy = b[1] - a[1], uz = b[2] - a[2];
        const float vx = c[0] - a[0], vy = c[1] - a[1], vz = c[2] - a[2];
        const float nx = uy * vz - uz * vy, ny = uz * vx - ux * vz, nz = ux * vy - uy * vx;
        const float len = std::sqrt(nx * nx + ny * ny + nz * nz);
        if (len < 1e-9f || std::fabs(ny) / len >= 0.57f) continue;  // walkable: handled by HeightField
        // Sample the triangle at ~0.25 m spacing; each sample marks its
        // column with the triangle's height range clipped near the sample.
        const float lu = std::sqrt(ux * ux + uy * uy + uz * uz), lv = std::sqrt(vx * vx + vy * vy + vz * vz);
        const int su = std::clamp(static_cast<int>(lu / 0.25f) + 1, 1, 400);
        const int sv = std::clamp(static_cast<int>(lv / 0.25f) + 1, 1, 400);
        for (int i = 0; i <= su; ++i)
            for (int j = 0; i * sv + j * su <= su * sv; ++j) {
                const float s = static_cast<float>(i) / su, r = static_cast<float>(j) / sv;
                const float px = a[0] + s * ux + r * vx, py = a[1] + s * uy + r * vy, pz = a[2] + s * uz + r * vz;
                add(static_cast<int>(std::floor((px - x0) / kCell)), static_cast<int>(std::floor((pz - z0) / kCell)),
                    py - 0.1f, py + 0.1f);
            }
    }
}

bool WorldStreamer::WallField::Blocked(float x, float z, float y_lo, float y_hi) const {
    const int i = static_cast<int>(std::floor((x - x0) / kCell)), j = static_cast<int>(std::floor((z - z0) / kCell));
    if (n == 0 || i < 0 || j < 0 || i >= n || j >= n) return false;
    const std::size_t cell = static_cast<std::size_t>(j) * n + i;
    for (int s = 0; s < count[cell]; ++s)
        if (spans[cell][s][0] < y_hi && spans[cell][s][1] > y_lo) return true;
    return false;
}

bool WorldStreamer::Blocked(float x, float z, float y_lo, float y_hi) const {
    std::lock_guard lock(mutex_);
    for (const auto& t : tiles_)
        if (t.state == State::Resident && t.walls.Blocked(x, z, y_lo, y_hi)) return true;
    return false;
}

void WorldStreamer::HeightField::Build(const SceneMesh& mesh, float cx, float cz, float half) {
    constexpr float kCell = 1.0f;
    n = static_cast<int>(2 * half / kCell);
    x0 = cx - half;
    z0 = cz - half;
    layers.assign(static_cast<std::size_t>(n) * n, {});
    count.assign(static_cast<std::size_t>(n) * n, 0);
    for (std::size_t t = 0; t + 2 < mesh.indices.size(); t += 3) {
        const auto& a = mesh.vertices[mesh.indices[t]].position;
        const auto& b = mesh.vertices[mesh.indices[t + 1]].position;
        const auto& c = mesh.vertices[mesh.indices[t + 2]].position;
        // Walkable: the face normal points mostly up (slope under ~55 deg).
        const float ux = b[0] - a[0], uy = b[1] - a[1], uz = b[2] - a[2];
        const float vx = c[0] - a[0], vy = c[1] - a[1], vz = c[2] - a[2];
        const float nx = uy * vz - uz * vy, ny = uz * vx - ux * vz, nz = ux * vy - uy * vx;
        const float len = std::sqrt(nx * nx + ny * ny + nz * nz);
        if (len < 1e-9f || std::fabs(ny) / len < 0.57f) continue;
        const float den = (b[2] - c[2]) * (a[0] - c[0]) + (c[0] - b[0]) * (a[2] - c[2]);
        if (std::fabs(den) < 1e-9f) continue;
        const int i0 = std::max(0, static_cast<int>((std::min({a[0], b[0], c[0]}) - x0) / kCell));
        const int i1 = std::min(n - 1, static_cast<int>((std::max({a[0], b[0], c[0]}) - x0) / kCell));
        const int j0 = std::max(0, static_cast<int>((std::min({a[2], b[2], c[2]}) - z0) / kCell));
        const int j1 = std::min(n - 1, static_cast<int>((std::max({a[2], b[2], c[2]}) - z0) / kCell));
        for (int j = j0; j <= j1; ++j)
            for (int i = i0; i <= i1; ++i) {
                const float px = x0 + (i + 0.5f) * kCell, pz = z0 + (j + 0.5f) * kCell;
                const float w0 = ((b[2] - c[2]) * (px - c[0]) + (c[0] - b[0]) * (pz - c[2])) / den;
                const float w1 = ((c[2] - a[2]) * (px - c[0]) + (a[0] - c[0]) * (pz - c[2])) / den;
                const float w2 = 1 - w0 - w1;
                if (w0 < -0.05f || w1 < -0.05f || w2 < -0.05f) continue;
                const float h = w0 * a[1] + w1 * b[1] + w2 * c[1];
                const std::size_t cell = static_cast<std::size_t>(j) * n + i;
                auto& list = layers[cell];
                auto& k = count[cell];
                bool merged = false;
                for (int l = 0; l < k && !merged; ++l)
                    if (std::fabs(list[l] - h) < 0.25f) {
                        list[l] = std::max(list[l], h);
                        merged = true;
                    }
                if (!merged && k < kLayers) list[k++] = h;
            }
    }
}

WorldStreamer::Ground WorldStreamer::HeightField::Query(float x, float z, float max_y, float& out) const {
    const int i = static_cast<int>(std::floor(x - x0)), j = static_cast<int>(std::floor(z - z0));
    if (n == 0 || i < 0 || j < 0 || i >= n || j >= n) return Ground::kNoData;
    const std::size_t cell = static_cast<std::size_t>(j) * n + i;
    bool found = false;
    for (int l = 0; l < count[cell]; ++l) {
        const float h = layers[cell][l];
        if (h <= max_y && (!found || h > out)) {
            out = h;
            found = true;
        }
    }
    if (found) return Ground::kFound;
    return count[cell] ? Ground::kOnlyAbove : Ground::kNoData;
}

WorldStreamer::Ground WorldStreamer::GroundHeight(float x, float z, float max_y, float& out) const {
    std::lock_guard lock(mutex_);
    Ground result = Ground::kNoData;
    for (const auto& t : tiles_) {
        if (t.state != State::Resident) continue;
        float h;
        const Ground g = t.ground.Query(x, z, max_y, h);
        if (g == Ground::kFound) {
            if (result != Ground::kFound || h > out) out = h;
            result = Ground::kFound;
        } else if (g == Ground::kOnlyAbove && result == Ground::kNoData) {
            result = Ground::kOnlyAbove;
        }
    }
    return result;
}

void WorldStreamer::Worker() {
    while (!quit_) {
        std::size_t job = tiles_.size();
        {
            std::unique_lock lock(mutex_);
            wake_.wait_for(lock, std::chrono::milliseconds(100));
            if (quit_) return;
            float best = 1e30f;
            for (std::size_t i = 0; i < tiles_.size(); ++i) {
                if (tiles_[i].state != State::Wanted) continue;
                const float dx = tiles_[i].x - eye_[0], dz = tiles_[i].z - eye_[2];
                const float d = dx * dx + dz * dz;
                if (d < best) { best = d; job = i; }
            }
            if (job == tiles_.size()) continue;
            tiles_[job].state = State::Loading;
        }
        SceneMesh mesh;
        HeightField ground;
        WallField walls;
        std::shared_ptr<xpps::Pack> pack;
        const auto t0 = std::chrono::steady_clock::now();
        const bool ok = LoadTileMesh(tiles_[job], mesh, ground, walls, pack);  // name/cell are immutable
        const auto t1 = std::chrono::steady_clock::now();
        std::shared_ptr<void> user;
        if (ok && pack && prepare_) user = prepare_(*pack, tiles_[job].name);
        {
            // Debug aid (INFAMOUS_STREAM_LOG=<file>): per-tile load and prepare times.
            static const std::string log_path = [] {
                char p[260];
                std::size_t n = 0;
                return getenv_s(&n, p, sizeof(p), "INFAMOUS_STREAM_LOG") == 0 && n > 1 ? std::string(p) : std::string();
            }();
            if (!log_path.empty()) {
                const auto t2 = std::chrono::steady_clock::now();
                std::ofstream log(log_path, std::ios::app);
                std::string name;
                for (const wchar_t c : tiles_[job].name) name += static_cast<char>(c);  // tile names are ASCII
                log << name << " ok " << ok << " load "
                    << std::chrono::duration<double>(t1 - t0).count() << " prepare "
                    << std::chrono::duration<double>(t2 - t1).count() << '\n';
            }
        }
        std::lock_guard lock(mutex_);
        Tile& t = tiles_[job];
        if (ok) {
            t.pack = std::move(pack);
            t.user = std::move(user);
            t.mesh = std::move(mesh);
            t.ground = std::move(ground);
            t.walls = std::move(walls);
            t.state = State::CpuReady;
        } else {
            t.failed = true;  // never retried
            t.state = State::Unloaded;
        }
    }
}

void WorldStreamer::Update(const std::array<float, 3>& eye) {
    std::lock_guard lock(mutex_);
    eye_ = eye;
    const float keep = radius_m_ + 100.0f;  // hysteresis before unloading
    bool uploaded = false;
    for (auto& t : tiles_) {
        const float dx = t.x - eye[0], dz = t.z - eye[2];
        const float d = std::sqrt(dx * dx + dz * dz);
        switch (t.state) {
        case State::Unloaded:
            if (d < radius_m_ && !t.failed) t.state = State::Wanted;
            break;
        case State::Wanted:
            if (d > keep) t.state = State::Unloaded;
            break;
        case State::CpuReady:
            if (d > keep) {
                t.mesh = {};
                t.pack.reset();
                t.user.reset();
                t.state = State::Unloaded;
            } else if (keep_packs_) {
                t.mesh = {};  // the caller uploads the pack itself
                t.state = State::Resident;
            } else if (!uploaded) {
                // Upload one tile per frame to bound frame-time spikes.
                const bool ok = CreateBuffers(device_, t.mesh.vertices, t.mesh.indices, t.vb, t.ib);
                t.mesh.vertices = {};
                t.mesh.indices = {};
                t.state = ok ? State::Resident : State::Unloaded;
                uploaded = true;
            }
            break;
        case State::Resident:
            if (d > keep) {
                t.vb.Reset();
                t.ib.Reset();
                t.mesh = {};
                t.ground = {};
                t.walls = {};
                t.pack.reset();
                t.user.reset();
                t.state = State::Unloaded;
            }
            break;
        case State::Loading:
            break;
        }
    }
    wake_.notify_one();
}

void WorldStreamer::Draw(ID3D11DeviceContext* context, const BatchFallbacks& fallbacks, bool textured, float cull_x,
                         float cull_z, float cull_radius) {
    constexpr UINT stride = sizeof(StreamVertex), offset = 0;
    // Tiles reach about 75 m from their origin; cells are 100 m.
    auto in_range = [&](float x, float z, float reach) {
        if (cull_radius <= 0) return true;
        const float dx = x - cull_x, dz = z - cull_z, r = cull_radius + reach;
        return dx * dx + dz * dz <= r * r;
    };
    std::lock_guard lock(mutex_);
    for (const auto& t : tiles_) {
        if (t.state != State::Resident || !in_range(t.x, t.z, 75.0f)) continue;
        ID3D11Buffer* vb = t.vb.Get();
        context->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
        context->IASetIndexBuffer(t.ib.Get(), DXGI_FORMAT_R32_UINT, 0);
        for (const auto& b : t.mesh.batches) {
            BindBatch(context, b, fallbacks, textured);
            context->DrawIndexed(b.count, b.start, 0);
        }
    }
    for (const auto& p : props_) {
        ID3D11Buffer* pvb = p.vb.Get();
        context->IASetVertexBuffers(0, 1, &pvb, &stride, &offset);
        context->IASetIndexBuffer(p.ib.Get(), DXGI_FORMAT_R32_UINT, 0);
        for (const auto& b : p.batches) {
            BindBatch(context, b, fallbacks, textured);
            context->DrawIndexed(b.count, b.start, 0);
        }
    }
    if (!backdrop_vb_) return;
    ID3D11Buffer* vb = backdrop_vb_.Get();
    context->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
    context->IASetIndexBuffer(backdrop_ib_.Get(), DXGI_FORMAT_R32_UINT, 0);
    BindBatch(context, DrawBatch{}, fallbacks, false);
    for (const auto& [cell, range] : backdrop_cells_) {
        const auto it = tile_by_cell_.find(cell);
        if (it != tile_by_cell_.end() && tiles_[it->second].state == State::Resident) continue;
        // Viewer x = resource x, viewer z = resource y.
        if (!in_range(cell.first * kCellCm * kMetres, cell.second * kCellCm * kMetres, 71.0f)) continue;
        context->DrawIndexed(range.count, range.start, 0);
    }
}

bool WorldStreamer::AddProp(const SceneMesh& mesh) {
    Prop prop;
    if (!CreateBuffers(device_, mesh.vertices, mesh.indices, prop.vb, prop.ib)) return false;
    prop.batches = mesh.batches;
    std::lock_guard lock(mutex_);
    props_.push_back(std::move(prop));
    return true;
}

bool WorldStreamer::TileOrigin(const std::wstring& tile, std::array<float, 3>& out) const {
    for (const auto& t : tiles_) {
        if (t.name == tile) {
            out = {t.x, t.dz_cm * kMetres, t.z};
            return true;
        }
    }
    return false;
}

std::wstring WorldStreamer::Status() const {
    std::lock_guard lock(mutex_);
    int resident = 0, pending = 0;
    for (const auto& t : tiles_) {
        if (t.state == State::Resident) ++resident;
        else if (t.state == State::Wanted || t.state == State::Loading || t.state == State::CpuReady) ++pending;
    }
    wchar_t buffer[160];
    swprintf_s(buffer, L"streaming %zu placed tiles: %d resident, %d loading (radius %.0f m)", tiles_.size(),
               resident, pending, radius_m_);
    return buffer;
}
