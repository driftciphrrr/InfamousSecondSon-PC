#pragma once

// Draws draw records with the game's own shaders: the main-pass VS/PS of
// each material's shader object, translated from GCN to HLSL and compiled
// by tools/build_shader_cache.py into a local cache (never committed).
//
// Resources are bound the way the shader's usage table describes them:
// textures by API slot (material texture i -> t8+i), the material constant
// buffer (cb13) from the material's V#, vertex streams from the record's
// V#s, all straight from the pack's data block uploaded as one raw buffer.
// The engine's per-instance record (VS buffer 0x11) is filled in the
// layout the vertex shaders read: normal rows at bytes 0/12/24, the
// position matrix rows (x, y, z, constant) at 36/52/68/84, the tile-space
// rows at 100/116/132/148, a UV offset at 172, and the probe fields at
// 180 (< 0xffff enables the probe path), 184 (volume record) and 188
// (first vertex-tetrahedron entry). Engine inputs not reversed yet are
// bound as zero buffers and counted. Output goes to the 5-target G-buffer.

#include <d3d11.h>
#include <wrl/client.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "lights.h"
#include "xpps.h"

class TextureLibrary;

class GameShaderRenderer {
public:
    bool Initialize(ID3D11Device* device, const std::filesystem::path& cache_dir, std::wstring& failure);

    // One pack on the GPU: its data block (uploaded as the GPU would see it),
    // its material -> shader table (<cache>/packs/<stem>.materials) and its
    // baked light probes. Several can be resident at once (world mode); the
    // single-pack calls below use the attached one.
    struct PackGpu;
    std::shared_ptr<PackGpu> CreatePack(const xpps::Pack& pack, const std::wstring& stem, std::wstring& failure);

    // Uploads the pack's data block and reads <cache>/packs/<stem>.materials.
    bool AttachPack(const xpps::Pack& pack, const std::wstring& stem, std::wstring& failure);

    void Resize(UINT width, UINT height);
    void BeginFrame(ID3D11DeviceContext* context);

    // Baked ambient light probes, read by the world vertex shaders through
    // the extended user-data table (see light_probes.h): tetrahedra (0x24),
    // probe positions (0x26), hull normals (0x27), SH (0x28), the volume
    // record (0x29), each vertex's tetrahedron (0x2a) and the tetrahedron
    // matrices (0x23). List offsets address the attached pack.
    struct ProbeInputs {
        std::uint64_t tets_at = 0, positions_at = 0, hull_normals_at = 0;
        std::uint32_t tet_count = 0, probe_count = 0, hull_count = 0;
        std::vector<std::uint8_t> sh;            // 7 x half4 per probe, from the sh- pack
        std::vector<std::uint8_t> matrices;      // 3 x float4 per tetrahedron, chunks joined
        std::vector<std::uint32_t> vertex_tets;  // per drawn vertex, instance by instance
    };
    bool SetProbes(const ProbeInputs& probes);
    bool SetProbes(PackGpu& gpu, const ProbeInputs& probes);

    // `position_rows` map a record's normalized vertex position n (-1..1)
    // to clip space (x, y, z, constant); `world_rows` map it to tile space
    // (cm, z up) for the probe lookup. `normal_rows` are the world/view
    // images of the local x/y/z axes. `probe_base` is the instance's first
    // entry in ProbeInputs::vertex_tets (kNoProbes skips the probe path).
    static constexpr std::uint32_t kNoProbes = 0xFFFFFFFFu;
    bool Draw(ID3D11DeviceContext* context, const xpps::Pack& pack, const xpps::DrawRecord& record,
              const std::array<std::array<float, 4>, 4>& position_rows,
              const std::array<std::array<float, 3>, 4>& world_rows,
              const std::array<std::array<float, 3>, 3>& normal_rows, std::uint32_t probe_base,
              TextureLibrary* textures);
    bool Draw(ID3D11DeviceContext* context, PackGpu& gpu, const xpps::Pack& pack, const xpps::DrawRecord& record,
              const std::array<std::array<float, 4>, 4>& position_rows,
              const std::array<std::array<float, 3>, 4>& world_rows,
              const std::array<std::array<float, 3>, 3>& normal_rows, std::uint32_t probe_base,
              TextureLibrary* textures);

    // How the game draws a record's main pass (RESEARCH_NOTES "Decals"):
    // - kGBuffer: opaque G-buffer pass.
    // - kDecal: G-buffer decal; its PS reads the G-buffer at its own pixel
    //   through T# API slots 18-21 (MRT0-3) and blends in the shader, so it
    //   is drawn after every kGBuffer draw (BeginDecals).
    // - kForward: a forward-lit pass (2 exports: lit colour + one more)
    //   drawn after lighting in the game; not drawn yet.
    enum class DrawClass { kGBuffer, kDecal, kForward, kNoShader };
    DrawClass Classify(PackGpu& gpu, const xpps::DrawRecord& record);
    DrawClass Classify(const xpps::DrawRecord& record);  // the attached pack
    // Snapshots MRT0-3 for the decal draws that follow (on the PS4 they read
    // the targets being rendered; D3D11 cannot bind a target as both).
    void BeginDecals(ID3D11DeviceContext* context);
    void EndDecals(ID3D11DeviceContext* context);

    // Sun shadows (RESEARCH_NOTES "Sun shadow mask"). Per cascade:
    // BeginShadowCascade clears and binds that cascade's 2048^2 depth map
    // (reversed: cleared to 0, nearer the light = larger, depth clip off),
    // then DrawShadow draws casters with each material's shadow pass;
    // `shadow_rows` map the record's normalized position to the cascade's
    // clip space. RunShadowResolve then accumulates every cascade's
    // screen-space pass (all_shaders f090e8019f3d6a5e passes 3 / 4) into the
    // shadow mask R[9], which the lighting pass reads as T#19.
    // cb4 rows (+64/+80/+96/+112) map (u, v, depth, 1) to tile space; cb5
    // +80 is the sun direction; each cascade brings its cb6.
    static constexpr int kShadowMapSize = 2048;
    void BeginShadowCascade(ID3D11DeviceContext* context, int cascade);
    bool DrawShadow(ID3D11DeviceContext* context, const xpps::Pack& pack, const xpps::DrawRecord& record,
                    const std::array<std::array<float, 4>, 4>& shadow_rows, TextureLibrary* textures);
    bool DrawShadow(ID3D11DeviceContext* context, PackGpu& gpu, const xpps::Pack& pack,
                    const xpps::DrawRecord& record, const std::array<std::array<float, 4>, 4>& shadow_rows,
                    TextureLibrary* textures);
    struct ShadowResolve {
        int cascade = 0;
        bool last = false;
        std::array<float, 204> cb6{};
    };
    bool RunShadowResolve(ID3D11DeviceContext* context, const std::vector<ShadowResolve>& cascades,
                          const std::array<float, 44>& cb4, const std::array<float, 28>& cb5);
    void ClearShadows() { shadow_valid_ = false; }

    // The game's tiled deferred lighting compute shader (all_shaders, object
    // 0xc7cc8f984a9b099d, cached as shaders/lighting.*) on the G-buffer.
    // `cb0` is its 256-byte constant block, laid out as the game fills it
    // (0x16ad87.., see RESEARCH_NOTES "Lighting cb0 fill found").
    // Inputs not reversed yet are bound to labelled placeholders (see
    // game_shaders.cpp). Returns false if the shader is not in the cache.
    // cb0: lights::kCb0Bytes; the records feed the CS's buffers 9 (0xb0) and 10 (0x50).
    bool RunLighting(ID3D11DeviceContext* context, const std::vector<std::uint32_t>& cb0, const lights::Records& lights);
    bool lighting_available() { return GetShader("lighting") != nullptr; }

    // The sky (RESEARCH_NOTES "The sky"): the weather's sky pack material
    // drawn as a full-screen quad at the far plane into the HDR scene target
    // before lighting (0x46ca80), from shaders/packs data written by
    // build_shader_cache.py (packs/sky_<weather>.sky).
    bool LoadSky(const std::wstring& weather);
    struct SkyView {
        // Unprojection at the far plane in tile space (z up): the view ray of
        // clip (x, y) is x * rows[0] + y * rows[1] + rows[2].
        std::array<std::array<float, 3>, 3> rows{};
        std::array<float, 3> sun_dir{0, 0, -1};  // LIGHT +0x160 (light travel direction)
        float time = 0.0f;                        // seconds (the material UV animation clock)
    };
    void DrawSky(ID3D11DeviceContext* context, const SkyView& view, TextureLibrary* textures);

    // Bloom (RESEARCH_NOTES "Bloom"): bright pass of the lit scene into level 0
    // (0x193e30 / 0x1a8830), 7-tap separable blur per level and 2:1 copies down
    // a 5-level chain (0x192050), then the combine of levels 1-4 into level 0
    // (0x1a7d60), which the tone map adds (its T#9). Settings: the weather's
    // BLOOM_SCALE, _SKY, THRESHOLD, _SKY, TOE, _SKY (TIME_OF_DAY +0x2f4..+0x308).
    bool RunBloom(ID3D11DeviceContext* context, const std::array<float, 6>& settings);

    // Exposure, as the game computes it each frame (RESEARCH_NOTES "Exposure
    // and tone map"): base = 2^(EXPOSURE + 10) (0x195370); the metering
    // compute shader (shaders/luminance.*, dispatched like 0x1713e0) measures
    // the base-exposed scene per 128x72 tile; one frame later the CPU sums the
    // tiles, exp() gives the weighted geometric mean (0x171610), a 10-frame
    // history averages it, and 0x192df0 adapts toward
    // base * clamp(0.17 * 2^MID_GREY / mean, 2^MIN, 2^MAX) at SPEED * dt.
    // Settings are the weather's TIME_OF_DAY_PARAMS +0x2d0..+0x2e4.
    struct ExposureSettings {
        float exposure = 0.0f, mid_grey = 0.0f, adapt_min = 0.0f, adapt_max = 0.0f, adapt_speed = 0.0f;
        bool adapt = false;
    };
    void UpdateExposure(ID3D11DeviceContext* context, const ExposureSettings& settings, float dt);
    float exposure() const { return exposure_; }
    bool tonemap_available() { return GetShader("tonemap_vs") && GetShader("tonemap_ps"); }

    // Shows a G-buffer target (0..4) or a lighting output (5..7) in the
    // bound back buffer. The final lighting output (view 5) goes through the
    // game's own post pass when it is in the cache (DrawTonemap); otherwise
    // HDR outputs are scaled by `exposure` and mapped with x / (1 + x).
    static constexpr int kViews = 8, kLitView = 5;
    void Present(ID3D11DeviceContext* context, ID3D11RenderTargetView* target, const D3D11_VIEWPORT& viewport,
                 int index, float exposure = 1.0f);

    struct Stats {
        int drawn = 0, no_shader = 0, unsupported_inputs = 0, zero_bound = 0, decals = 0, forward = 0;
    };
    const Stats& stats() const { return stats_; }

private:
    struct Binding {
        std::string kind;
        int reg = 0, loc = -1;
        bool array = false;
    };
    struct Usage {
        int type = 0, slot = 0, loc = 0, flags = 0;
    };
    struct Shader {
        bool vertex = false, compute = false;
        std::array<UINT, 3> threads{1, 1, 1};
        Microsoft::WRL::ComPtr<ID3D11ComputeShader> cs;
        int user_sgprs = 0;
        int targets = 0;  // pixel shaders: render-target outputs (SV_Target count)
        std::vector<Binding> bindings;
        std::vector<Usage> usage;
        Microsoft::WRL::ComPtr<ID3D11VertexShader> vs;
        Microsoft::WRL::ComPtr<ID3D11PixelShader> ps;
    };

    const Shader* GetShader(const std::string& hash);
    // Draws a record with a VS/PS pair, binding resources by their usage
    // tables; `instance_view` is the per-instance record (VS 0x11 / 0x1a).
    void DrawRecordWith(ID3D11DeviceContext* context, PackGpu& gpu, const xpps::Pack& pack,
                        const xpps::DrawRecord& record, const Shader& vs, const Shader& ps, bool probes,
                        ID3D11ShaderResourceView* instance_view, TextureLibrary* textures);
    // The final post pass (pass 1 of the post shader object, constants as
    // 0x1a67d0 binds them) from the final lighting output into `target`.
    void DrawTonemap(ID3D11DeviceContext* context, ID3D11RenderTargetView* target, const D3D11_VIEWPORT& viewport);
    // Binds a game shader's resources by usage location: `views` / `samplers`
    // map locations to objects; textures default to black, buffers to zero.
    void BindByLocation(const Shader& s, const std::map<int, ID3D11ShaderResourceView*>& views,
                        ID3D11SamplerState* sampler, std::vector<ID3D11ShaderResourceView*>& srvs,
                        std::vector<ID3D11SamplerState*>& samplers,
                        const std::map<int, ID3D11SamplerState*>* samplers_by_location = nullptr);
    ID3D11ShaderResourceView* PackRange(PackGpu& gpu, std::uint64_t offset, std::uint64_t size);
    void UpdateBuffer(ID3D11Buffer* buffer, const void* data, std::size_t size);

    ID3D11Device* device_ = nullptr;
    std::filesystem::path cache_;
    std::map<std::string, std::unique_ptr<Shader>> shaders_;
    std::shared_ptr<PackGpu> current_;  // the attached pack (single-pack mode)

    // Sun shadows: cascade depth maps, the mask R[9], their states and the
    // shadow passes' instance record and constant blocks.
    static constexpr int kShadowCascades = 4;  // manager slots; slot 0 (special mode) stays unused
    std::array<Microsoft::WRL::ComPtr<ID3D11DepthStencilView>, kShadowCascades> shadow_dsv_;
    std::array<Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>, kShadowCascades> shadow_srv_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> mask_tex_;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> mask_rtv_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> mask_srv_;
    Microsoft::WRL::ComPtr<ID3D11RasterizerState> shadow_raster_;
    Microsoft::WRL::ComPtr<ID3D11BlendState> additive_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> shadow_instance_, shadow_cb4_, shadow_cb5_, shadow_cb6_, shadow_ext_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> shadow_instance_srv_, shadow_cb4_srv_, shadow_cb5_srv_,
        shadow_cb6_srv_, shadow_ext_srv_;
    bool shadow_valid_ = false;

    // Per-draw data: user SGPRs (b0) for each stage, V#s of the vertex
    // streams (b1), extended user-data tables, the instance record.
    Microsoft::WRL::ComPtr<ID3D11Buffer> vs_user_, ps_user_, vsharp_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> vs_ext_, ps_ext_, instance_, zero_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> vs_ext_srv_, ps_ext_srv_, instance_srv_, zero_srv_, white_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> sampler_, sampler_cmp_;
    Microsoft::WRL::ComPtr<ID3D11RasterizerState> raster_;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> depth_;

    // G-buffer: five targets (the game's main-pass colour exports) + depth.
    static constexpr int kTargets = 5;
    std::array<Microsoft::WRL::ComPtr<ID3D11Texture2D>, kTargets> rt_tex_;
    std::array<Microsoft::WRL::ComPtr<ID3D11RenderTargetView>, kTargets> rtv_;
    std::array<Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>, kTargets> rt_srv_;
    // Decal pass: MRT0-3 as they were after the opaque draws, bound at T#
    // API slots 18-21 of decal pixel shaders.
    static constexpr int kDecalCopySlot = 18, kDecalCopies = 4;
    std::array<Microsoft::WRL::ComPtr<ID3D11Texture2D>, kDecalCopies> decal_copy_tex_;
    std::array<Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>, kDecalCopies> decal_copy_srv_;
    bool decal_pass_ = false;
    Microsoft::WRL::ComPtr<ID3D11Query> decal_query_;
    // Decal write masks by the copies a decal reads (bit k: slot 18 + k).
    std::array<Microsoft::WRL::ComPtr<ID3D11BlendState>, 8> decal_blend_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> depth_tex_;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilView> dsv_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> depth_srv_;
    // Lighting pass: outputs (UAV 0/2 and the extra copy), the light-list
    // buffer, its constant block, descriptor table, and placeholders.
    std::array<Microsoft::WRL::ComPtr<ID3D11Texture2D>, 3> lit_tex_;
    std::array<Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView>, 3> lit_uav_;
    std::array<Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>, 3> lit_srv_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> light_list_, light_cb_, light_ext_, cs_user_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> light_list_uav_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> light_cb_srv_, light_ext_srv_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> light_full_, light_cull_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> light_full_srv_, light_cull_srv_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> black_, lut_, white_array_, black_array_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> clamp_;
    bool lit_valid_ = false;
    // Sky: the HDR scene target (lighting output 0) as a render target, the
    // far-plane depth test, and the weather's sky material.
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> scene_rtv_;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> sky_depth_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> sky_engine_, sky_material_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> sky_engine_srv_, sky_material_srv_;
    struct SkyParam {
        int buffer = 0, offset = 0, rows = 0, type = 0;
    };
    struct Sky {
        std::string vs, ps;
        std::vector<std::uint64_t> textures;
        std::vector<float> material, params;
        std::vector<int> kinds;
        std::map<std::uint64_t, SkyParam> table;
        std::map<int, Microsoft::WRL::ComPtr<ID3D11SamplerState>> samplers;  // by S# slot
    };
    std::unique_ptr<Sky> sky_;
    // Engine post passes from shaders/<name>.params (build_shader_cache.py).
    struct PostPass {
        std::string vs, ps;
        std::map<std::uint64_t, SkyParam> table;
        std::map<int, Microsoft::WRL::ComPtr<ID3D11SamplerState>> samplers;  // by S# slot
        bool ok = false;
    };
    std::map<std::string, PostPass> posts_;
    const PostPass* GetPost(const std::string& name);
    void DrawPost(ID3D11DeviceContext* context, const PostPass& pass, ID3D11RenderTargetView* target, UINT width,
                  UINT height, const std::array<float, 64>& engine, const std::map<int, ID3D11ShaderResourceView*>& textures);
    static void PutParam(std::array<float, 64>& block, const std::map<std::uint64_t, SkyParam>& table, std::uint64_t hash,
                         const float* rows, int count);
    static constexpr int kBloomLevels = 5;
    struct BloomLevel {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> tex[2];  // the level and its blur partner
        Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv[2];
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv[2];
        UINT width = 0, height = 0;
    };
    std::array<BloomLevel, kBloomLevels> bloom_;
    bool bloom_valid_ = false;
    Microsoft::WRL::ComPtr<ID3D11Buffer> post_engine_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> post_engine_srv_;
    bool sky_drawn_ = false;
    // Exposure state (the post object 0xe682b0: +0x17260 base, +0x17264
    // adapted, +0x1eb48.. luminance history) and the metering buffers.
    static constexpr int kHistory = 10;  // ring capacity, set by 0x18ddd0
    float base_exposure_ = 1.0f, exposure_ = 1.0f;
    std::array<float, kHistory> history_{};
    int history_count_ = 0, history_index_ = -1, warmup_ = 2, metered_ = 0;
    float history_sum_ = 0.0f;
    std::array<Microsoft::WRL::ComPtr<ID3D11Buffer>, 2> lum_buffer_, lum_staging_;
    std::array<Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView>, 2> lum_uav_;
    std::array<UINT, 2> lum_tiles_{};
    Microsoft::WRL::ComPtr<ID3D11Buffer> lum_cb_, lum_ext_, post_cb0_, post_params_, post_quad_, post_ext_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> lum_cb_srv_, lum_ext_srv_, post_cb0_srv_, post_params_srv_,
        post_quad_srv_, post_ext_srv_, identity_lut_, grey_;
    Microsoft::WRL::ComPtr<ID3D11VertexShader> blit_vs_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> blit_ps_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> blit_cb_;
    UINT width_ = 0, height_ = 0;
    Stats stats_;
};
