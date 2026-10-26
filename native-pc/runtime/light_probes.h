#pragma once

// Baked ambient light probes of a city tile (see tools/xpps_probes.py and
// RESEARCH_NOTES "Baked ambient = tetrahedral SH light probes"). The tile
// stores probe positions, a tetrahedral mesh with neighbours, the
// per-tetrahedron barycentric matrices, hull normals and a 16^3 grid of
// start tetrahedra; the SH values live in sh-world_<region>(<weather>).xpps.
// The only thing the engine derives at load is each vertex's tetrahedron,
// which Locate() reproduces with the stored grid and neighbour walk.

#include <array>
#include <cstdint>
#include <vector>

#include "xpps.h"

namespace probes {

constexpr std::uint16_t kGhost = 0xFFFF;  // the point at infinity closing the hull
// The tetrahedron matrices are stored in 1 MiB chunks (+0xb0 lists them).
constexpr std::uint32_t kMatricesPerChunk = 0x100000 / 48;

struct Volume {
    // Data-block offsets of the lists the world vertex shaders read.
    std::uint64_t positions_at = 0, hull_normals_at = 0, tets_at = 0;
    std::vector<std::uint64_t> matrix_chunks;
    std::uint32_t probe_count = 0, hull_count = 0, tet_count = 0;
    std::array<std::uint8_t, 16> sh_id{};  // asset id of the matching sh- object
    std::array<float, 3> scale{}, bias{};  // grid cell = p * scale + bias
    std::vector<std::uint16_t> grid;       // 16 x 16 x 16, x fastest
    std::vector<std::array<float, 3>> positions;
    std::vector<std::array<std::uint16_t, 8>> tets;  // probe[4], neighbour[4]
    std::vector<std::array<float, 12>> rows;         // three float4 rows each

    // Tetrahedron containing p (tile space, cm); a ghost tetrahedron when p
    // is outside the hull.
    std::uint32_t Locate(const std::array<float, 3>& p) const;
};

// Finds the tile's probe volume object (CID class 0xb26a3a7156dd5cae).
bool FindVolume(const xpps::Pack& pack, Volume& volume);

// Finds an sh- object by asset id: data offset (7 x half4 per probe) and count.
bool FindSh(const xpps::Pack& sh_pack, const std::array<std::uint8_t, 16>& id, std::uint64_t& offset,
            std::uint32_t& count);

}  // namespace probes
