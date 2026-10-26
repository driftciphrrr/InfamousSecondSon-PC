#include "renderer.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace {

using Microsoft::WRL::ComPtr;

// Presets loosely follow the game's named world lighting variants
// (blustery, hazy_sunset, dismal, night). Values are hand-tuned here.
const Weather kWeathers[] = {
    {L"blustery day", 42.0f, 35.0f, {3.1f, 2.95f, 2.7f}, {0.16f, 0.33f, 0.72f}, {0.62f, 0.74f, 0.88f},
     {0.32f, 0.42f, 0.58f}, {0.16f, 0.15f, 0.13f}, 0.0028f, 0.85f, 1.0f, 0.0f},
    {L"hazy sunset", 7.0f, 250.0f, {3.2f, 1.75f, 0.85f}, {0.20f, 0.24f, 0.45f}, {0.98f, 0.62f, 0.38f},
     {0.30f, 0.27f, 0.33f}, {0.18f, 0.12f, 0.09f}, 0.0045f, 0.9f, 1.1f, 0.0f},
    {L"overcast (dismal)", 60.0f, 80.0f, {0.75f, 0.76f, 0.78f}, {0.46f, 0.49f, 0.53f}, {0.60f, 0.62f, 0.64f},
     {0.62f, 0.64f, 0.68f}, {0.28f, 0.27f, 0.26f}, 0.0095f, 0.3f, 1.05f, 0.0f},
    {L"night", 38.0f, 150.0f, {0.30f, 0.38f, 0.62f}, {0.006f, 0.010f, 0.030f}, {0.035f, 0.045f, 0.085f},
     {0.05f, 0.065f, 0.11f}, {0.03f, 0.03f, 0.035f}, 0.0035f, 0.75f, 1.6f, 1.0f},
};

constexpr char kShaderSource[] = R"(
cbuffer Frame : register(b0) {
    row_major float4x4 view_proj;
    row_major float4x4 light_view_proj;
    float4 camera_pos;      // xyz, w = shadow texel size (world units)
    float4 sun_dir;         // toward the sun, w = shadow strength
    float4 sun_color;       // rgb, w = exposure
    float4 sky_zenith;      // rgb, w = stars
    float4 sky_horizon;     // rgb, w = fog density per scene unit
    float4 ambient_sky;     // rgb, w = shadows enabled
    float4 ambient_ground;
    float4 cam_right;       // xyz, w = tan(half fov) * aspect
    float4 cam_up;          // xyz, w = tan(half fov)
    float4 cam_fwd;
}
Texture2D albedo_map : register(t0);
Texture2D normal_map : register(t1);
Texture2D mask_map   : register(t2);
Texture2D<float> shadow_map : register(t3);
SamplerState linear_wrap : register(s0);
SamplerComparisonState shadow_cmp : register(s1);

struct VIn { float3 position : POSITION; float3 normal : NORMAL; float2 uv : TEXCOORD; };
struct VOut { float4 position : SV_POSITION; float3 world : WORLD; float3 normal : NORMAL; float2 uv : TEXCOORD; };

float3 ToLinear(float3 c) { return pow(max(c, 0.0), 2.2); }
float3 Aces(float3 x) { return saturate(x * (2.51 * x + 0.03) / (x * (2.43 * x + 0.59) + 0.14)); }

float3 SkyColor(float3 dir) {
    float h = dir.y;
    float3 sky = lerp(sky_horizon.rgb, sky_zenith.rgb, pow(saturate(h), 0.45));
    sky = lerp(sky, sky_horizon.rgb * 0.55, saturate(-h * 4.0));  // below horizon: darker haze
    float s = saturate(dot(dir, sun_dir.xyz));
    sky += sun_color.rgb * (pow(s, 6.0) * 0.08 + pow(s, 64.0) * 0.3);  // glow around the sun
    return sky;
}

VOut VSScene(VIn input) {
    VOut o;
    o.position = mul(float4(input.position, 1.0), view_proj);
    o.world = input.position;
    o.normal = input.normal;
    o.uv = input.uv;
    return o;
}

float Shadow(float3 world, float3 n) {
    if (ambient_sky.w < 0.5) return 1.0;
    // Normal offset of ~1.5 shadow texels (camera_pos.w = texel in world units).
    float4 lp = mul(float4(world + n * camera_pos.w * 1.5, 1.0), light_view_proj);
    float2 uv = float2(lp.x * 0.5 + 0.5, 0.5 - lp.y * 0.5);
    if (any(uv < 0.0) || any(uv > 1.0) || lp.z > 1.0) return 1.0;
    float lit = 0.0;
    const float step_uv = 1.0 / 4096.0;
    [unroll] for (int y = -1; y <= 1; ++y)
        [unroll] for (int x = -1; x <= 1; ++x)
            lit += shadow_map.SampleCmpLevelZero(shadow_cmp, uv + float2(x, y) * step_uv, lp.z - 0.0003);
    // Fade out toward the edge of the shadow volume.
    float2 edge = abs(uv * 2.0 - 1.0);
    float fade = saturate((max(edge.x, edge.y) - 0.85) / 0.15);
    return lerp(lit / 9.0, 1.0, fade);
}

float4 PSScene(VOut input, bool front : SV_IsFrontFace) : SV_TARGET {
    float4 tex = albedo_map.Sample(linear_wrap, input.uv);
    clip(tex.a - 0.3);  // alpha-tested decals and foliage
    float3 albedo = ToLinear(tex.rgb);
    float3 v = normalize(camera_pos.xyz - input.world);
    float3 n = normalize(input.normal);
    if (dot(n, v) < 0.0) n = -n;  // two-sided; source winding varies
    // Normal map in a per-pixel cotangent frame (no tangent stream needed).
    float3 dp1 = ddx(input.world), dp2 = ddy(input.world);
    float2 duv1 = ddx(input.uv), duv2 = ddy(input.uv);
    float3 dp2perp = cross(dp2, n), dp1perp = cross(n, dp1);
    float3 t = dp2perp * duv1.x + dp1perp * duv2.x;
    float3 b = dp2perp * duv1.y + dp1perp * duv2.y;
    float tb = max(dot(t, t), dot(b, b));
    if (tb > 1e-20) {
        float inv = rsqrt(tb);
        float2 xy = normal_map.Sample(linear_wrap, input.uv).rg * 2.0 - 1.0;
        float3 nts = float3(xy, sqrt(saturate(1.0 - dot(xy, xy))));
        float3 mapped = normalize(t * inv * nts.x + b * inv * nts.y + n * nts.z);
        if (all(isfinite(mapped))) n = mapped;
    }
    float gloss = mask_map.Sample(linear_wrap, input.uv).r;
    float3 l = sun_dir.xyz;
    float ndl = saturate(dot(n, l));
    float shadow = lerp(1.0, Shadow(input.world, n), sun_dir.w);
    float3 h = normalize(l + v);
    float power = exp2(gloss * 9.0 + 2.0);
    float spec = pow(saturate(dot(n, h)), power) * (power + 8.0) / 25.0 * 0.04 * gloss;
    float3 ambient = lerp(ambient_ground.rgb, ambient_sky.rgb, n.y * 0.5 + 0.5) * (0.55 + 0.45 * gloss);
    float3 color = albedo * (ambient + sun_color.rgb * ndl * shadow) + sun_color.rgb * spec * ndl * shadow;
    // Distance fog toward the sky colour in the view direction.
    float dist = length(camera_pos.xyz - input.world);
    float fog = 1.0 - exp(-dist * sky_horizon.w);
    color = lerp(color, SkyColor(-v), fog);
    return float4(pow(Aces(color * sun_color.w), 1.0 / 2.2), 1.0);
}

struct SOut { float4 position : SV_POSITION; float2 uv : TEXCOORD; };
SOut VSShadow(VIn input) {
    SOut o;
    o.position = mul(float4(input.position, 1.0), light_view_proj);
    o.uv = input.uv;
    return o;
}
void PSShadow(SOut input) { clip(albedo_map.Sample(linear_wrap, input.uv).a - 0.3); }

struct KOut { float4 position : SV_POSITION; float2 ndc : NDC; };
KOut VSSky(uint id : SV_VertexID) {
    KOut o;
    float2 p = float2((id << 1) & 2, id & 2) * 2.0 - 1.0;  // fullscreen triangle
    o.position = float4(p, 1.0, 1.0);
    o.ndc = p;
    return o;
}
float Hash(float3 p) { return frac(sin(dot(p, float3(12.9898, 78.233, 37.719))) * 43758.5453); }
float4 PSSky(KOut input) : SV_TARGET {
    float3 dir = normalize(cam_fwd.xyz + input.ndc.x * cam_right.w * cam_right.xyz +
                           input.ndc.y * cam_up.w * cam_up.xyz);
    float3 color = SkyColor(dir);
    float s = saturate(dot(dir, sun_dir.xyz));
    color += sun_color.rgb * smoothstep(0.9994, 0.9998, s) * 4.0;  // sun / moon disc
    if (sky_zenith.w > 0.0 && dir.y > 0.0) {  // stars
        float3 cell = floor(dir * 300.0);
        float star = step(0.9975, Hash(cell)) * saturate(dir.y * 3.0);
        color += star * sky_zenith.w * 0.8;
    }
    return float4(pow(Aces(color * sun_color.w), 1.0 / 2.2), 1.0);
}

struct PIn { float3 position : POSITION; float2 uv : TEXCOORD0; float4 color : COLOR; float glow : TEXCOORD1; };
struct POut { float4 position : SV_POSITION; float3 world : WORLD; float2 uv : TEXCOORD0; float4 color : COLOR;
              float glow : TEXCOORD1; };
POut VSParticle(PIn input) {
    POut o;
    o.position = mul(float4(input.position, 1.0), view_proj);
    o.world = input.position;
    o.uv = input.uv;
    o.color = input.color;
    o.glow = input.glow;
    return o;
}
float4 PSParticle(POut input) : SV_TARGET {
    float2 d = input.uv * 2.0 - 1.0;
    float r2 = dot(d, d);
    // Smoke: soft gaussian puff. Embers: small hot core.
    float shape = input.glow > 0.5 ? pow(saturate(1.0 - r2), 3.0) : exp(-r2 * 3.5) * saturate(1.0 - r2) * 1.15;
    float a = saturate(shape) * input.color.a;
    float3 albedo = ToLinear(input.color.rgb);
    float3 lit = albedo * (lerp(ambient_ground.rgb, ambient_sky.rgb, 0.7) + sun_color.rgb * 0.4);
    float3 c = lerp(lit, albedo * 3.0, input.glow);
    float dist = length(camera_pos.xyz - input.world);
    c = lerp(c, SkyColor(normalize(input.world - camera_pos.xyz)), 1.0 - exp(-dist * sky_horizon.w));
    c = pow(Aces(c * sun_color.w), 1.0 / 2.2);
    return float4(c * a, a);  // premultiplied alpha
}
)";

struct ParticleVertex {
    float position[3];
    float uv[2];
    float color[4];
    float glow;
};

bool Compile(ID3D11Device* device, const char* entry, const char* target, ComPtr<ID3DBlob>& blob) {
    ComPtr<ID3DBlob> errors;
    if (FAILED(D3DCompile(kShaderSource, sizeof(kShaderSource) - 1, "renderer.hlsl", nullptr, nullptr, entry, target,
                          D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, blob.GetAddressOf(), errors.GetAddressOf()))) {
        if (errors) OutputDebugStringA(static_cast<const char*>(errors->GetBufferPointer()));
        return false;
    }
    (void)device;
    return true;
}

ComPtr<ID3D11ShaderResourceView> SolidTexture(ID3D11Device* device, std::uint32_t rgba) {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = desc.Height = desc.MipLevels = desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    const D3D11_SUBRESOURCE_DATA init{&rgba, 4, 0};
    ComPtr<ID3D11Texture2D> tex;
    ComPtr<ID3D11ShaderResourceView> view;
    if (FAILED(device->CreateTexture2D(&desc, &init, tex.GetAddressOf())) ||
        FAILED(device->CreateShaderResourceView(tex.Get(), nullptr, view.GetAddressOf())))
        return nullptr;
    return view;
}

}  // namespace

struct Renderer::Constants {
    float view_proj[16];
    float light_view_proj[16];
    float camera_pos[4];
    float sun_dir[4];
    float sun_color[4];
    float sky_zenith[4];
    float sky_horizon[4];
    float ambient_sky[4];
    float ambient_ground[4];
    float cam_right[4];
    float cam_up[4];
    float cam_fwd[4];
};

bool Renderer::Initialize(ID3D11Device* device) {
    device_ = device;
    ComPtr<ID3DBlob> vs, ps, svs, sps, kvs, kps;
    if (!Compile(device, "VSScene", "vs_5_0", vs) || !Compile(device, "PSScene", "ps_5_0", ps) ||
        !Compile(device, "VSShadow", "vs_5_0", svs) || !Compile(device, "PSShadow", "ps_5_0", sps) ||
        !Compile(device, "VSSky", "vs_5_0", kvs) || !Compile(device, "PSSky", "ps_5_0", kps))
        return false;
    if (FAILED(device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, scene_vs_.GetAddressOf())) ||
        FAILED(device->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, scene_ps_.GetAddressOf())) ||
        FAILED(device->CreateVertexShader(svs->GetBufferPointer(), svs->GetBufferSize(), nullptr, shadow_vs_.GetAddressOf())) ||
        FAILED(device->CreatePixelShader(sps->GetBufferPointer(), sps->GetBufferSize(), nullptr, shadow_ps_.GetAddressOf())) ||
        FAILED(device->CreateVertexShader(kvs->GetBufferPointer(), kvs->GetBufferSize(), nullptr, sky_vs_.GetAddressOf())) ||
        FAILED(device->CreatePixelShader(kps->GetBufferPointer(), kps->GetBufferSize(), nullptr, sky_ps_.GetAddressOf())))
        return false;
    const D3D11_INPUT_ELEMENT_DESC layout[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 24, D3D11_INPUT_PER_VERTEX_DATA, 0},
    };
    if (FAILED(device->CreateInputLayout(layout, 3, vs->GetBufferPointer(), vs->GetBufferSize(),
                                         input_layout_.GetAddressOf())))
        return false;
    D3D11_BUFFER_DESC cb{};
    cb.Usage = D3D11_USAGE_DEFAULT;
    cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cb.ByteWidth = sizeof(Constants);
    if (FAILED(device->CreateBuffer(&cb, nullptr, constants_.GetAddressOf()))) return false;

    D3D11_SAMPLER_DESC s{};
    s.Filter = D3D11_FILTER_ANISOTROPIC;
    s.MaxAnisotropy = 8;
    s.AddressU = s.AddressV = s.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
    s.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(device->CreateSamplerState(&s, linear_wrap_.GetAddressOf()))) return false;
    s = {};
    s.Filter = D3D11_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT;
    s.AddressU = s.AddressV = s.AddressW = D3D11_TEXTURE_ADDRESS_BORDER;
    s.BorderColor[0] = s.BorderColor[1] = s.BorderColor[2] = s.BorderColor[3] = 1.0f;
    s.ComparisonFunc = D3D11_COMPARISON_LESS_EQUAL;
    s.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(device->CreateSamplerState(&s, shadow_cmp_.GetAddressOf()))) return false;

    D3D11_RASTERIZER_DESC r{};
    r.FillMode = D3D11_FILL_SOLID;
    r.CullMode = D3D11_CULL_NONE;
    r.DepthClipEnable = TRUE;
    r.DepthBias = 200;
    r.SlopeScaledDepthBias = 2.0f;
    if (FAILED(device->CreateRasterizerState(&r, shadow_raster_.GetAddressOf()))) return false;
    D3D11_DEPTH_STENCIL_DESC d{};
    d.DepthEnable = FALSE;
    d.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    if (FAILED(device->CreateDepthStencilState(&d, no_depth_.GetAddressOf()))) return false;
    d.DepthEnable = TRUE;
    d.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    d.DepthFunc = D3D11_COMPARISON_LESS;
    if (FAILED(device->CreateDepthStencilState(&d, depth_on_.GetAddressOf()))) return false;

    D3D11_TEXTURE2D_DESC t{};
    t.Width = t.Height = kShadowSize;
    t.MipLevels = t.ArraySize = 1;
    t.Format = DXGI_FORMAT_R32_TYPELESS;
    t.SampleDesc.Count = 1;
    t.Usage = D3D11_USAGE_DEFAULT;
    t.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device->CreateTexture2D(&t, nullptr, shadow_tex_.GetAddressOf()))) return false;
    D3D11_DEPTH_STENCIL_VIEW_DESC dsv{};
    dsv.Format = DXGI_FORMAT_D32_FLOAT;
    dsv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
    if (FAILED(device->CreateDepthStencilView(shadow_tex_.Get(), &dsv, shadow_dsv_.GetAddressOf()))) return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = DXGI_FORMAT_R32_FLOAT;
    srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srv.Texture2D.MipLevels = 1;
    if (FAILED(device->CreateShaderResourceView(shadow_tex_.Get(), &srv, shadow_srv_.GetAddressOf()))) return false;

    ComPtr<ID3DBlob> pvs, pps;
    if (!Compile(device, "VSParticle", "vs_5_0", pvs) || !Compile(device, "PSParticle", "ps_5_0", pps)) return false;
    if (FAILED(device->CreateVertexShader(pvs->GetBufferPointer(), pvs->GetBufferSize(), nullptr,
                                          particle_vs_.GetAddressOf())) ||
        FAILED(device->CreatePixelShader(pps->GetBufferPointer(), pps->GetBufferSize(), nullptr,
                                         particle_ps_.GetAddressOf())))
        return false;
    const D3D11_INPUT_ELEMENT_DESC particle_layout[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 20, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 1, DXGI_FORMAT_R32_FLOAT, 0, 36, D3D11_INPUT_PER_VERTEX_DATA, 0},
    };
    if (FAILED(device->CreateInputLayout(particle_layout, 4, pvs->GetBufferPointer(), pvs->GetBufferSize(),
                                         particle_layout_.GetAddressOf())))
        return false;
    D3D11_BLEND_DESC blend{};
    blend.RenderTarget[0].BlendEnable = TRUE;
    blend.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
    blend.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    blend.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    blend.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    blend.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    blend.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    blend.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(device->CreateBlendState(&blend, premultiplied_.GetAddressOf()))) return false;
    d.DepthEnable = TRUE;
    d.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    d.DepthFunc = D3D11_COMPARISON_LESS;
    if (FAILED(device->CreateDepthStencilState(&d, depth_read_.GetAddressOf()))) return false;

    white_ = SolidTexture(device, 0xFFFFFFFFu);
    flat_normal_ = SolidTexture(device, 0xFFFF8080u);  // (0.5, 0.5, 1, 1): +Z in tangent space
    grey_ = SolidTexture(device, 0xFF404040u);         // low gloss
    if (!white_ || !flat_normal_ || !grey_) return false;
    fallbacks_ = {white_.Get(), flat_normal_.Get(), grey_.Get()};
    return true;
}

int Renderer::WeatherCount() { return static_cast<int>(std::size(kWeathers)); }
void Renderer::SetWeather(int index) { weather_ = std::clamp(index, 0, WeatherCount() - 1); }
const Weather& Renderer::weather() const { return kWeathers[weather_]; }

std::array<float, 3> Renderer::SunDirection() const {
    const Weather& w = weather();
    const float el = w.sun_elevation_deg * 3.14159265f / 180.0f, az = w.sun_azimuth_deg * 3.14159265f / 180.0f;
    return {std::cos(el) * std::cos(az), std::sin(el), std::cos(el) * std::sin(az)};
}

void Renderer::RenderShadows(ID3D11DeviceContext* context, const std::array<float, 3>& center, float half_extent,
                             float depth, const std::function<void()>& draw) {
    // Light basis: f looks from the sun toward the scene.
    const auto L = SunDirection();
    const std::array<float, 3> f{-L[0], -L[1], -L[2]};
    std::array<float, 3> up{0, 1, 0};
    if (std::fabs(f[1]) > 0.99f) up = {1, 0, 0};
    std::array<float, 3> r{up[1] * f[2] - up[2] * f[1], up[2] * f[0] - up[0] * f[2], up[0] * f[1] - up[1] * f[0]};
    const float rl = std::sqrt(r[0] * r[0] + r[1] * r[1] + r[2] * r[2]);
    for (auto& c : r) c /= rl;
    const std::array<float, 3> u{f[1] * r[2] - f[2] * r[1], f[2] * r[0] - f[0] * r[2], f[0] * r[1] - f[1] * r[0]};
    auto dot = [](const std::array<float, 3>& a, const std::array<float, 3>& b) {
        return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
    };
    // Snap the centre to whole shadow texels so shadows do not shimmer.
    const float texel = 2.0f * half_extent / kShadowSize;
    const float cr = std::floor(dot(center, r) / texel) * texel, cu = std::floor(dot(center, u) / texel) * texel;
    const float cf = dot(center, f);
    const float h = half_extent;
    const float m[16] = {
        r[0] / h, u[0] / h, f[0] / depth, 0,
        r[1] / h, u[1] / h, f[1] / depth, 0,
        r[2] / h, u[2] / h, f[2] / depth, 0,
        -cr / h,  -cu / h,  (-cf + depth * 0.5f) / depth, 1,
    };
    std::memcpy(light_view_proj_, m, sizeof(m));
    shadow_texel_ = texel;  // world units, for the normal-offset bias

    Constants c{};
    std::memcpy(c.light_view_proj, light_view_proj_, sizeof(m));
    context->UpdateSubresource(constants_.Get(), 0, nullptr, &c, 0, 0);
    ID3D11ShaderResourceView* none[4] = {};
    context->PSSetShaderResources(0, 4, none);  // shadow map may still be bound for reading
    context->OMSetRenderTargets(0, nullptr, shadow_dsv_.Get());
    context->ClearDepthStencilView(shadow_dsv_.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0);
    const D3D11_VIEWPORT vp{0, 0, static_cast<float>(kShadowSize), static_cast<float>(kShadowSize), 0, 1};
    context->RSSetViewports(1, &vp);
    context->RSSetState(shadow_raster_.Get());
    context->OMSetDepthStencilState(depth_on_.Get(), 0);
    context->IASetInputLayout(input_layout_.Get());
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->VSSetShader(shadow_vs_.Get(), nullptr, 0);
    context->PSSetShader(shadow_ps_.Get(), nullptr, 0);
    ID3D11Buffer* cbs[] = {constants_.Get()};
    context->VSSetConstantBuffers(0, 1, cbs);
    context->PSSetConstantBuffers(0, 1, cbs);
    ID3D11SamplerState* samplers[] = {linear_wrap_.Get(), shadow_cmp_.Get()};
    context->PSSetSamplers(0, 2, samplers);
    draw();
}

void Renderer::FillConstants(Constants& c, const Camera& cam, float fog_scale, bool shadows) const {
    const Weather& w = weather();
    const auto L = SunDirection();
    std::memcpy(c.view_proj, cam.view_proj, sizeof(c.view_proj));
    std::memcpy(c.light_view_proj, light_view_proj_, sizeof(c.light_view_proj));
    c.camera_pos[0] = cam.position[0]; c.camera_pos[1] = cam.position[1]; c.camera_pos[2] = cam.position[2];
    c.camera_pos[3] = shadow_texel_;
    c.sun_dir[0] = L[0]; c.sun_dir[1] = L[1]; c.sun_dir[2] = L[2]; c.sun_dir[3] = w.shadow_strength;
    for (int i = 0; i < 3; ++i) {
        c.sun_color[i] = w.sun_color[i];
        c.sky_zenith[i] = w.sky_zenith[i];
        c.sky_horizon[i] = w.sky_horizon[i];
        c.ambient_sky[i] = w.ambient_sky[i];
        c.ambient_ground[i] = w.ambient_ground[i];
        c.cam_right[i] = cam.right[i];
        c.cam_up[i] = cam.up[i];
        c.cam_fwd[i] = cam.forward[i];
    }
    c.sun_color[3] = w.exposure;
    c.sky_zenith[3] = w.stars;
    c.sky_horizon[3] = w.fog_density * fog_scale;
    c.ambient_sky[3] = shadows ? 1.0f : 0.0f;
    c.cam_right[3] = cam.tan_half_fov * cam.aspect;
    c.cam_up[3] = cam.tan_half_fov;
}

void Renderer::BeginScene(ID3D11DeviceContext* context, const Camera& camera, float fog_scale, bool shadows) {
    Constants c{};
    FillConstants(c, camera, fog_scale, shadows);
    context->UpdateSubresource(constants_.Get(), 0, nullptr, &c, 0, 0);
    ID3D11Buffer* cbs[] = {constants_.Get()};
    context->VSSetConstantBuffers(0, 1, cbs);
    context->PSSetConstantBuffers(0, 1, cbs);
    ID3D11SamplerState* samplers[] = {linear_wrap_.Get(), shadow_cmp_.Get()};
    context->PSSetSamplers(0, 2, samplers);
    // Sky: fullscreen triangle, no depth.
    context->OMSetDepthStencilState(no_depth_.Get(), 0);
    context->IASetInputLayout(nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->VSSetShader(sky_vs_.Get(), nullptr, 0);
    context->PSSetShader(sky_ps_.Get(), nullptr, 0);
    context->Draw(3, 0);
    // Scene state.
    context->OMSetDepthStencilState(depth_on_.Get(), 0);
    context->IASetInputLayout(input_layout_.Get());
    context->VSSetShader(scene_vs_.Get(), nullptr, 0);
    context->PSSetShader(scene_ps_.Get(), nullptr, 0);
    ID3D11ShaderResourceView* shadow = shadow_srv_.Get();
    context->PSSetShaderResources(3, 1, &shadow);
}

void Renderer::DrawParticles(ID3D11DeviceContext* context, const Camera& camera, std::vector<Particle> particles) {
    if (particles.empty()) return;
    auto depth = [&](const Particle& p) {
        return (p.position[0] - camera.position[0]) * camera.forward[0] +
               (p.position[1] - camera.position[1]) * camera.forward[1] +
               (p.position[2] - camera.position[2]) * camera.forward[2];
    };
    std::sort(particles.begin(), particles.end(),
              [&](const Particle& a, const Particle& b) { return depth(a) > depth(b); });
    const UINT needed = static_cast<UINT>(particles.size() * 6);
    if (needed > particle_capacity_) {
        particle_capacity_ = std::max(needed, particle_capacity_ * 2);
        D3D11_BUFFER_DESC desc{};
        desc.Usage = D3D11_USAGE_DYNAMIC;
        desc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        desc.ByteWidth = particle_capacity_ * sizeof(ParticleVertex);
        if (FAILED(device_->CreateBuffer(&desc, nullptr, particle_vb_.ReleaseAndGetAddressOf()))) {
            particle_capacity_ = 0;
            return;
        }
    }
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context->Map(particle_vb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return;
    auto* v = static_cast<ParticleVertex*>(mapped.pData);
    constexpr float corners[6][2] = {{-1, -1}, {-1, 1}, {1, 1}, {-1, -1}, {1, 1}, {1, -1}};
    for (const auto& p : particles) {
        for (const auto& c : corners) {
            ParticleVertex& out = *v++;
            for (int a = 0; a < 3; ++a)
                out.position[a] = p.position[a] + (c[0] * camera.right[a] + c[1] * camera.up[a]) * p.size;
            out.uv[0] = c[0] * 0.5f + 0.5f;
            out.uv[1] = 0.5f - c[1] * 0.5f;
            out.color[0] = p.color[0];
            out.color[1] = p.color[1];
            out.color[2] = p.color[2];
            out.color[3] = p.alpha;
            out.glow = p.glow;
        }
    }
    context->Unmap(particle_vb_.Get(), 0);
    constexpr UINT stride = sizeof(ParticleVertex), offset = 0;
    ID3D11Buffer* vb = particle_vb_.Get();
    context->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
    context->IASetInputLayout(particle_layout_.Get());
    context->VSSetShader(particle_vs_.Get(), nullptr, 0);
    context->PSSetShader(particle_ps_.Get(), nullptr, 0);
    context->OMSetBlendState(premultiplied_.Get(), nullptr, 0xFFFFFFFFu);
    context->OMSetDepthStencilState(depth_read_.Get(), 0);
    context->Draw(needed, 0);
    // Back to the opaque scene state.
    context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
    context->OMSetDepthStencilState(depth_on_.Get(), 0);
    context->IASetInputLayout(input_layout_.Get());
    context->VSSetShader(scene_vs_.Get(), nullptr, 0);
    context->PSSetShader(scene_ps_.Get(), nullptr, 0);
}

void Renderer::EndScene(ID3D11DeviceContext* context) {
    ID3D11ShaderResourceView* none = nullptr;
    context->PSSetShaderResources(3, 1, &none);
}
