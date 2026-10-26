#pragma once

// CPU-side mesh built from a pack's placed instances, grouped into one draw
// batch per albedo texture. Viewer space is left-handed Y-up: resource
// (x, y, z) maps to (x, z, y). Units are chosen by the caller via `scale`
// (0.01 for metres).

#include <d3d11.h>

#include <cstdint>
#include <vector>

#include "xpps.h"

class TextureLibrary;

struct StreamVertex {
    float position[3];
    float normal[3];
    float uv[2];
};

struct DrawBatch {
    UINT start = 0, count = 0;
    std::uint64_t albedo_hash = 0, normal_hash = 0, mask_hash = 0;
    // Owned by TextureLibrary; null means "use the fallback".
    ID3D11ShaderResourceView* albedo = nullptr;
    ID3D11ShaderResourceView* normal = nullptr;
    ID3D11ShaderResourceView* mask = nullptr;
};

// Neutral textures bound when a batch lacks one: white albedo, flat normal,
// mid-grey mask.
struct BatchFallbacks {
    ID3D11ShaderResourceView* albedo = nullptr;
    ID3D11ShaderResourceView* normal = nullptr;
    ID3D11ShaderResourceView* mask = nullptr;
};

// Binds a batch's albedo/normal/mask to t0..t2 (fallbacks where missing).
// `textured` false binds only fallbacks.
void BindBatch(ID3D11DeviceContext* context, const DrawBatch& batch, const BatchFallbacks& fallbacks, bool textured);

// Resolves the batch's texture views from its hashes.
void ResolveBatch(DrawBatch& batch, TextureLibrary* textures, ID3D11Device* device);

struct SceneMesh {
    std::vector<StreamVertex> vertices;
    std::vector<std::uint32_t> indices;
    std::vector<DrawBatch> batches;
};

// Appends every placed, non-joint-driven instance of `pack`, translated by
// (ox_cm, oy_cm) in resource space and converted to viewer space, scaled by
// `scale`. Huge 2-triangle proxy quads are skipped when `hide_proxy_quads`.
// When `textures` is set, batch albedo views are resolved immediately.
void AppendPackInstances(const xpps::Pack& pack, float ox_cm, float oy_cm, float scale, bool hide_proxy_quads,
                         TextureLibrary* textures, ID3D11Device* device, SceneMesh& out);

// Finds a spot to stand on near (cx, cz) in viewer space: rasterizes the
// mesh's top surface into `cell`-sized columns within `radius`, then returns
// the lowest flat column (street level rather than rooftops). Viewer units.
bool FindStandingSpot(const SceneMesh& mesh, float cx, float cz, float radius, float cell, float& x, float& y,
                      float& z);

// Appends one record without a placement matrix (e.g. world-space records).
void AppendRecord(const xpps::DrawRecord& record, const float* matrix, float ox_cm, float oy_cm, float scale,
                  std::vector<StreamVertex>& vertices, std::vector<std::uint32_t>& indices);
