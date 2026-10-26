#pragma once

// Native reader for KCAP (.xpps) resources: container, relocation table, and
// GCN-style draw records. See tools/xpps_pack.py and tools/xpps_mesh.py for the
// documented layout; this is an independent C++ implementation of the same
// observations. Files are only read.

#include <array>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace xpps {

struct Section {
    std::uint32_t size;
    std::uint32_t offset;  // relative to the data block
    std::uint16_t align;
    std::uint16_t type;
};

struct DrawRecord {
    std::uint64_t offset;  // record offset in the data block
    std::uint32_t vertex_count;
    std::uint32_t stream_count;
    std::vector<std::array<float, 3>> positions;  // local space, centimetres
    std::vector<std::uint32_t> indices;
    std::vector<std::array<float, 2>> uvs;  // first 16_16 float stream; empty if none
    std::uint64_t albedo_hash = 0;          // material binding slot 1 (0 = none)
    std::uint64_t normal_hash = 0;          // slot 3: tangent-space normal map (BC5)
    std::uint64_t mask_hash = 0;            // slot 4: gloss/cavity mask (BC4)
    // Skinning (characters): four palette bone indices per vertex and their
    // weights (0-255; the first weight is implicit, see xpps.cpp). Empty for
    // rigid meshes.
    std::vector<std::array<std::uint16_t, 4>> bones;
    std::vector<std::array<std::uint8_t, 4>> weights;
    // Raw GPU-facing data for drawing with the game's own shaders (data
    // block offsets): material, the V# array (16 bytes per stream), the u16
    // index buffer, dequantisation, and the material's textures in list order.
    std::uint64_t material = 0, vsharps = 0, index_buffer = 0;
    std::uint32_t index_count = 0;
    std::array<float, 3> dequant_offset{};
    float dequant_scale = 1.0f;
    std::vector<std::uint64_t> textures;
};

// Skin palette of a character pack: global bind-pose matrix for every bone
// index used by vertices (an inverse-bind palette sits right after it).
struct Skin {
    // Row-vector 4x4 (translation in elements 12..14), resource space, cm.
    std::vector<std::array<float, 16>> bind;
};

// One placed draw: local positions are mapped by a row-major 3x4 matrix
// (translation in the fourth column). Non-zero flags mark joint-driven
// instances (e.g. vehicle wheels) whose placement needs the skeleton.
// A draw that belongs to a traffic-signal head: shown only while its
// stoplight's phase equals `lamp` (0 red, 1 amber, 2 green). -1: not a lamp.
struct Lamp {
    std::int32_t stoplight = -1;  // index into Pack::stoplight_count
    std::int32_t lamp = -1;
    // A crosswalk signal mesh its script toggles on every crosswalk state
    // change (RESEARCH_NOTES "Crosswalk signals"); `lamp` is 0.
    bool crosswalk = false;
};

struct Instance {
    std::array<float, 12> matrix;
    std::uint16_t flags;
    std::size_t record;  // index into Pack::records
    Lamp lamp{};
};

// A light the root instance table places: its draw slot points at a
// 0xf0-byte light block (tools/xpps_lights.py) instead of a draw record.
struct PlacedLight {
    std::array<float, 12> matrix;
    std::uint64_t block;  // data block offset
    Lamp lamp{};
};

// A signalised ROAD_NETWORK intersection (record type 3): approach
// directions and the stoplight each approach drives (-1 for none).
struct Intersection {
    float green = 0.0f, amber = 0.0f;  // seconds
    std::vector<std::array<float, 3>> directions;
    std::vector<std::int32_t> stoplights;
};

// A mesh object lists draw records that share one normalized space
// (e.g. a vehicle body, one door, one wheel).
struct MeshObject {
    std::uint64_t offset;
    std::vector<std::size_t> records;  // indices into Pack::records
};

struct Pack {
    std::vector<std::uint8_t> raw;
    std::uint32_t family = 0;
    std::uint32_t data_start = 0;
    std::uint32_t data_size = 0;
    std::vector<Section> sections;
    std::vector<std::vector<std::uint64_t>> relocations;  // by kind (0..7)
    std::vector<DrawRecord> records;
    std::vector<MeshObject> objects;
    std::vector<Instance> instances;
    std::vector<PlacedLight> lights;
    std::vector<Intersection> intersections;
    std::size_t stoplight_count = 0;
    Skin skin;  // empty unless the pack has a skeleton (type 0x15 rig section)
};

// Object data offsets of every CID object of the given class.
std::vector<std::uint64_t> ObjectsOfClass(const Pack& pack, std::uint64_t class_id);

// Phase of every stoplight at game time `seconds` (0x54ead0): 0 red, 1 amber,
// 2 green; -1 for a stoplight no signalised intersection drives.
std::vector<std::int32_t> StoplightPhases(const Pack& pack, double seconds);

// True when the draw is visible for the given phases.
inline bool LampOn(const Lamp& l, const std::vector<std::int32_t>& phases) {
    if (l.stoplight < 0 || l.lamp < 0 || static_cast<std::size_t>(l.stoplight) >= phases.size()) return true;
    const auto p = phases[l.stoplight];
    return p < 0 || p == l.lamp;
}

// Returns false with a message in `error` when the file is not a recognised
// KCAP container. Draw records that fail validation are skipped. With
// `data_only`, only the container and relocations are read (data packs such
// as the sh- light probes have no draw records).
bool Load(const std::filesystem::path& path, Pack& pack, std::string& error, bool data_only = false);

}  // namespace xpps
