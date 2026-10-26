#pragma once

// Streams placed city tiles around the camera on a worker thread and draws a
// whole-city low-detail backdrop (world_seaport records) for cells whose
// tile is not resident. World space is metres, Y-up.

#include <d3d11.h>
#include <wrl/client.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "scene_mesh.h"

class TextureLibrary;
namespace xpps {
struct Pack;
}

class WorldStreamer {
public:
    ~WorldStreamer();

    // Reads the placements CSV, builds the backdrop from `world_xpps` (if it
    // exists), and starts the loader thread. `textures` may be null. With a
    // `prepare` function, resident tiles keep their whole pack (for the
    // game's own shaders, which read the data block) and no stand-in GPU mesh
    // is made (the CPU mesh still feeds the ground and wall fields);
    // `prepare` runs on the loader thread for each loaded tile and its result
    // starts the tile's user slot (see ForEachResident).
    using Prepare = std::function<std::shared_ptr<void>(const xpps::Pack& pack, const std::wstring& name)>;
    bool Initialize(ID3D11Device* device, const std::filesystem::path& layout_csv,
                    const std::filesystem::path& cache_dir, const std::filesystem::path& world_xpps,
                    float radius_m, TextureLibrary* textures, std::wstring& failure, Prepare prepare = {});

    // keep_packs mode: visits every resident tile with its pack, its origin
    // in the shared tile space (cm, z up: tile cm + origin) and a slot the
    // caller owns for its own per-tile data (cleared when the tile unloads).
    struct ResidentTile {
        const std::wstring& name;
        std::array<float, 3> origin_cm;
        const xpps::Pack& pack;
        std::shared_ptr<void>& user;
    };
    void ForEachResident(const std::function<void(ResidentTile&)>& visit);

    // Per frame: pick tiles to keep/load around `eye` (metres, Y-up) and
    // upload at most one finished tile.
    void Update(const std::array<float, 3>& eye);

    // Issues draw calls; the caller has bound shaders, input layout,
    // constants, and samplers. Batches bind t0..t2 (fallbacks where a texture
    // is missing). With `cull_radius` > 0, only tiles and backdrop cells
    // within that many metres of `cull_center` (x, z) are drawn.
    void Draw(ID3D11DeviceContext* context, const BatchFallbacks& fallbacks, bool textured, float cull_x = 0,
              float cull_z = 0, float cull_radius = 0);

    // World position (metres, Y-up) of a tile's origin, if placed.
    bool TileOrigin(const std::wstring& tile, std::array<float, 3>& out) const;

    // Adds an always-resident mesh in world space (e.g. a posed character).
    bool AddProp(const SceneMesh& mesh);

    enum class Ground { kFound, kOnlyAbove, kNoData };
    // Highest walkable surface at (x, z) that is not above `max_y` (metres),
    // from resident tiles. kOnlyAbove: loaded surfaces exist there but all
    // are higher (a ledge or raised platform); kNoData: nothing loaded.
    Ground GroundHeight(float x, float z, float max_y, float& out) const;

    // True when a wall (steep geometry) occupies any height between y_lo and
    // y_hi in the 0.5 m column containing (x, z). Metres.
    bool Blocked(float x, float z, float y_lo, float y_hi) const;

    std::wstring Status() const;

private:
    enum class State { Unloaded, Wanted, Loading, CpuReady, Resident };

    // Walkable surface heights per 1 m column (up to kLayers per column).
    struct HeightField {
        static constexpr int kLayers = 6;
        float x0 = 0, z0 = 0;
        int n = 0;
        std::vector<std::array<float, kLayers>> layers;
        std::vector<std::uint8_t> count;
        void Build(const SceneMesh& mesh, float cx, float cz, float half);
        // Returns kFound / kOnlyAbove / kNoData as for GroundHeight.
        Ground Query(float x, float z, float max_y, float& out) const;
    };

    // Height intervals occupied by steep (wall-like) geometry per 0.5 m column.
    struct WallField {
        static constexpr int kSpans = 4;
        static constexpr float kCell = 0.5f;
        float x0 = 0, z0 = 0;
        int n = 0;
        std::vector<std::array<std::array<float, 2>, kSpans>> spans;
        std::vector<std::uint8_t> count;
        void Build(const SceneMesh& mesh, float cx, float cz, float half);
        bool Blocked(float x, float z, float y_lo, float y_hi) const;
    };

    struct Tile {
        HeightField ground;
        WallField walls;
        std::wstring name;
        int cell_x = 0, cell_y = 0;  // 100 m grid cell
        float x = 0, z = 0;          // origin in viewer space (metres)
        float dz_cm = 0;             // vertical offset (resource z, cm; layout dz_cm)
        bool failed = false;
        State state = State::Unloaded;
        SceneMesh mesh;  // CPU data until uploaded; batches kept afterwards
        Microsoft::WRL::ComPtr<ID3D11Buffer> vb, ib;
        std::shared_ptr<xpps::Pack> pack;  // keep_packs mode
        std::shared_ptr<void> user;
    };

    struct BackdropCell {
        UINT start = 0, count = 0;
    };

    void Worker();
    void BuildBackdrop(const std::filesystem::path& world_xpps);
    bool LoadTileMesh(const Tile& tile, SceneMesh& mesh, HeightField& ground, WallField& walls,
                      std::shared_ptr<xpps::Pack>& kept) const;

    bool keep_packs_ = false;
    Prepare prepare_;
    ID3D11Device* device_ = nullptr;
    TextureLibrary* textures_ = nullptr;
    std::filesystem::path cache_;
    float radius_m_ = 300.0f;
    std::vector<Tile> tiles_;
    std::map<std::pair<int, int>, std::size_t> tile_by_cell_;

    struct Prop {
        std::vector<DrawBatch> batches;
        Microsoft::WRL::ComPtr<ID3D11Buffer> vb, ib;
    };
    std::vector<Prop> props_;

    Microsoft::WRL::ComPtr<ID3D11Buffer> backdrop_vb_, backdrop_ib_;
    std::map<std::pair<int, int>, BackdropCell> backdrop_cells_;

    mutable std::mutex mutex_;
    std::condition_variable wake_;
    std::array<float, 3> eye_{};
    std::atomic<bool> quit_{false};
    std::vector<std::thread> workers_;
};
