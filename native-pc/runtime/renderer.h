#pragma once

// Frame rendering for the native runtime: procedural sky, a sun shadow map,
// and the lit scene shader (albedo + normal map + gloss mask, sky/ground
// ambient, Blinn-Phong specular, PCF shadows, height-independent distance
// fog, ACES tonemapping). Weather/time-of-day presets drive the lighting.
// These are original shaders that use the game's decoded textures; the
// game's own (compiled PS4) shaders are not used.

#include <d3d11.h>
#include <wrl/client.h>

#include <array>
#include <functional>
#include <vector>

#include "scene_mesh.h"

struct Weather {
    const wchar_t* name;
    float sun_elevation_deg, sun_azimuth_deg;
    std::array<float, 3> sun_color;  // linear, includes intensity
    std::array<float, 3> sky_zenith, sky_horizon;
    std::array<float, 3> ambient_sky, ambient_ground;
    float fog_density;      // per metre
    float shadow_strength;  // 0 = no shadowing, 1 = full
    float exposure;
    float stars;  // 0..1
};

struct Camera {
    float view_proj[16];  // row-vector, mul(float4(p, 1), M)
    std::array<float, 3> position, right, up, forward;
    float tan_half_fov, aspect;
};

// Camera-facing soft particle (smoke puffs, embers). Colour is sRGB; `glow`
// 1 makes it self-lit (embers), 0 lets the sun and sky light it (smoke).
struct Particle {
    std::array<float, 3> position;
    float size;  // half width, scene units
    std::array<float, 3> color;
    float alpha;
    float glow;
};

class Renderer {
public:
    bool Initialize(ID3D11Device* device);

    static int WeatherCount();
    void SetWeather(int index);
    const Weather& weather() const;

    // Renders the shadow map: an orthographic sun view centred on `center`
    // covering +/-`half_extent` with `depth` range, all in scene units.
    // `draw` must issue the scene geometry (batches bound via BindBatch).
    void RenderShadows(ID3D11DeviceContext* context, const std::array<float, 3>& center, float half_extent,
                       float depth, const std::function<void()>& draw);

    // Sky into the bound render target (no depth), then sets up the scene
    // shaders, constants, samplers and shadow map for drawing geometry.
    // `fog_scale` converts scene units to metres for fog (0 disables fog).
    void BeginScene(ID3D11DeviceContext* context, const Camera& camera, float fog_scale, bool shadows);
    void EndScene(ID3D11DeviceContext* context);

    // Between BeginScene and EndScene, after opaque geometry: sorts the
    // particles back to front and draws them alpha-blended (no depth write).
    void DrawParticles(ID3D11DeviceContext* context, const Camera& camera, std::vector<Particle> particles);

    const BatchFallbacks& fallbacks() const { return fallbacks_; }
    ID3D11InputLayout* input_layout() const { return input_layout_.Get(); }

private:
    struct Constants;
    void FillConstants(Constants& c, const Camera& camera, float fog_scale, bool shadows) const;
    std::array<float, 3> SunDirection() const;

    ID3D11Device* device_ = nullptr;
    int weather_ = 0;
    Microsoft::WRL::ComPtr<ID3D11VertexShader> scene_vs_, shadow_vs_, sky_vs_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> scene_ps_, shadow_ps_, sky_ps_;
    Microsoft::WRL::ComPtr<ID3D11InputLayout> input_layout_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> constants_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> linear_wrap_, shadow_cmp_;
    Microsoft::WRL::ComPtr<ID3D11RasterizerState> shadow_raster_;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> no_depth_, depth_on_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> shadow_tex_;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilView> shadow_dsv_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> shadow_srv_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> white_, flat_normal_, grey_;
    BatchFallbacks fallbacks_;
    Microsoft::WRL::ComPtr<ID3D11VertexShader> particle_vs_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> particle_ps_;
    Microsoft::WRL::ComPtr<ID3D11InputLayout> particle_layout_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> particle_vb_;
    UINT particle_capacity_ = 0;  // vertices
    Microsoft::WRL::ComPtr<ID3D11BlendState> premultiplied_;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> depth_read_;
    float light_view_proj_[16] = {};
    float shadow_texel_ = 0.0f;
    static constexpr UINT kShadowSize = 4096;
};
