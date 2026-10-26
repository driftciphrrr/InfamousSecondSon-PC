#include "light_probes.h"

#include <algorithm>
#include <cstring>

namespace probes {
namespace {

constexpr std::uint64_t kVolumeClass = 0xb26a3a7156dd5caeull;
constexpr int kGrid = 16;

template <typename T>
T Get(const xpps::Pack& pack, std::uint64_t off) {
    T value{};
    if (off <= pack.data_size && sizeof(T) <= pack.data_size - off)
        std::memcpy(&value, pack.raw.data() + pack.data_start + off, sizeof(T));
    return value;
}

}  // namespace

bool FindVolume(const xpps::Pack& pack, Volume& v) {
    const auto objects = xpps::ObjectsOfClass(pack, kVolumeClass);
    if (objects.empty()) return false;
    const std::uint64_t obj = objects.front();
    v.positions_at = Get<std::uint64_t>(pack, obj + 0x80);
    v.probe_count = Get<std::uint32_t>(pack, obj + 0x88);
    v.hull_normals_at = Get<std::uint64_t>(pack, obj + 0x90);
    v.hull_count = Get<std::uint32_t>(pack, obj + 0x98);
    v.tets_at = Get<std::uint64_t>(pack, obj + 0xa0);
    v.tet_count = Get<std::uint32_t>(pack, obj + 0xa8);
    const std::uint64_t chunks_at = Get<std::uint64_t>(pack, obj + 0xb0);
    const std::uint32_t chunk_count = Get<std::uint32_t>(pack, obj + 0xb8);
    if (chunk_count == 0 || chunk_count > 64) return false;
    v.matrix_chunks.resize(chunk_count);
    for (std::uint32_t i = 0; i < chunk_count; ++i) v.matrix_chunks[i] = Get<std::uint64_t>(pack, chunks_at + 8ull * i);
    for (int i = 0; i < 16; ++i) v.sh_id[i] = Get<std::uint8_t>(pack, obj + 0xe8 + i);
    for (int k = 0; k < 3; ++k) {
        v.scale[k] = Get<float>(pack, obj + 0x100 + 4 * k);
        v.bias[k] = Get<float>(pack, obj + 0x110 + 4 * k);
    }
    const std::uint64_t grid_at = Get<std::uint64_t>(pack, obj + 0x120);
    const std::uint32_t grid_count = Get<std::uint32_t>(pack, obj + 0x128);
    const std::uint64_t end = pack.data_size;
    if (v.probe_count == 0 || v.tet_count == 0 || grid_count != kGrid * kGrid * kGrid ||
        v.positions_at + 12ull * v.probe_count > end || v.tets_at + 16ull * v.tet_count > end ||
        static_cast<std::uint64_t>(kMatricesPerChunk) * v.matrix_chunks.size() < v.tet_count ||
        grid_at + 2ull * grid_count > end)
        return false;
    for (std::size_t c = 0; c < v.matrix_chunks.size(); ++c) {
        const std::uint64_t n = std::min<std::uint64_t>(kMatricesPerChunk, v.tet_count - kMatricesPerChunk * c);
        if (v.matrix_chunks[c] + 48ull * n > end) return false;
    }
    v.grid.resize(grid_count);
    for (std::uint32_t i = 0; i < grid_count; ++i) v.grid[i] = Get<std::uint16_t>(pack, grid_at + 2ull * i);
    v.positions.resize(v.probe_count);
    for (std::uint32_t i = 0; i < v.probe_count; ++i)
        v.positions[i] = Get<std::array<float, 3>>(pack, v.positions_at + 12ull * i);
    v.tets.resize(v.tet_count);
    v.rows.resize(v.tet_count);
    for (std::uint32_t i = 0; i < v.tet_count; ++i) {
        v.tets[i] = Get<std::array<std::uint16_t, 8>>(pack, v.tets_at + 16ull * i);
        v.rows[i] = Get<std::array<float, 12>>(
            pack, v.matrix_chunks[i / kMatricesPerChunk] + 48ull * (i % kMatricesPerChunk));
        for (int j = 0; j < 4; ++j) {
            const auto p = v.tets[i][j], n = v.tets[i][4 + j];
            if ((p != kGhost && p >= v.probe_count) || n >= v.tet_count) return false;
        }
    }
    return true;
}

std::uint32_t Volume::Locate(const std::array<float, 3>& p) const {
    int c[3];
    for (int k = 0; k < 3; ++k)
        c[k] = std::clamp(static_cast<int>(p[k] * scale[k] + bias[k]), 0, kGrid - 1);
    std::uint32_t t = grid[(c[2] * kGrid + c[1]) * kGrid + c[0]];
    // Walk towards p, leaving through the face p is furthest outside of. (The
    // cycles once seen here came from reading only the first matrix chunk.)
    // A step cap keeps the tetrahedron that came closest to containing p.
    std::uint32_t best = t;
    float best_min = -3.4e38f;
    for (int step = 0; step < 512; ++step) {
        if (std::find(tets[t].begin(), tets[t].begin() + 4, kGhost) != tets[t].begin() + 4) return t;
        const auto& r = rows[t];
        float b[4];
        for (int i = 0; i < 3; ++i) b[i] = r[4 * i] * p[0] + r[4 * i + 1] * p[1] + r[4 * i + 2] * p[2] + r[4 * i + 3];
        b[3] = 1.0f - b[0] - b[1] - b[2];
        const int j = static_cast<int>(std::min_element(b, b + 4) - b);
        if (b[j] >= -1e-6f) return t;
        if (b[j] > best_min) {
            best_min = b[j];
            best = t;
        }
        t = tets[t][4 + j];
    }
    return best;
}

bool FindSh(const xpps::Pack& sh_pack, const std::array<std::uint8_t, 16>& id, std::uint64_t& offset,
            std::uint32_t& count) {
    // Object: {u64 0, u64 data pointer, u64 probe count, 16-byte id, u64 ?},
    // data directly after it.
    if (sh_pack.relocations.empty()) return false;
    for (const std::uint64_t site : sh_pack.relocations[0]) {
        if (site < 8 || site + 0x28 > sh_pack.data_size || Get<std::uint64_t>(sh_pack, site - 8) != 0) continue;
        const auto ptr = Get<std::uint64_t>(sh_pack, site);
        const auto n = Get<std::uint64_t>(sh_pack, site + 8);
        if (ptr != site + 0x28 || n == 0 || n >= (1u << 20) || ptr + 56 * n > sh_pack.data_size) continue;
        if (std::memcmp(sh_pack.raw.data() + sh_pack.data_start + site + 0x10, id.data(), 16) != 0) continue;
        offset = ptr;
        count = static_cast<std::uint32_t>(n);
        return true;
    }
    return false;
}

}  // namespace probes
