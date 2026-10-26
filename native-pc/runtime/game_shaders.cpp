#include "game_shaders.h"

#include <d3dcompiler.h>
#include <d3d11shader.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fstream>
#include <sstream>

#include "textures.h"

using Microsoft::WRL::ComPtr;

struct GameShaderRenderer::PackGpu {
    struct MaterialShaders {
        std::string vs, ps, shadow_vs, shadow_ps;  // main pass; shadow-caster pass (may be empty)
    };
    std::unordered_map<std::uint64_t, MaterialShaders> materials;  // by material offset
    ComPtr<ID3D11Buffer> buffer;  // the data block
    std::uint64_t size = 0;
    std::map<std::pair<std::uint64_t, std::uint64_t>, ComPtr<ID3D11ShaderResourceView>> ranges;
    // Probe buffers by VS buffer slot: V# words (base 0) and the view.
    struct ProbeSlot {
        std::array<std::uint32_t, 4> vsharp{};
        ID3D11ShaderResourceView* view = nullptr;
    };
    std::map<int, ProbeSlot> probe_slots;
    ComPtr<ID3D11Buffer> probe_sh, probe_matrices, probe_record, probe_vertex_tets;
    ComPtr<ID3D11ShaderResourceView> probe_sh_srv, probe_matrices_srv, probe_record_srv, probe_vertex_tets_srv;
};

namespace {

// Usage types (see tools/xpps_material.py).
constexpr int kResource = 0x00, kSampler = 0x01, kConstantBuffer = 0x02, kExtTable = 0x1b;
// VS buffers holding the per-instance record (same layout in all): 0x11,
// 0x1a in the main world shaders, 0 in decal shaders (and in 3 shadow-pass
// shaders, which read the shadow record there).
bool IsInstanceSlot(int slot) { return slot == 0x11 || slot == 0x1a || slot == 0; }
constexpr int kMaterialCbSlot = 13;   // material constants (material +0x50 V#)
constexpr int kVertexLoc = 1000;      // binding loc for vertex buffer k: 1000 + k
constexpr std::uint32_t kFloat4Format = 0x20077fac;  // 32_32_32_32 float, xyzw (as in material V#s)
constexpr UINT kExtDwords = 256, kInstanceBytes = 256, kZeroBytes = 65536;

std::vector<char> ReadFile(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::vector<char>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

ComPtr<ID3D11Buffer> MakeBuffer(ID3D11Device* device, UINT size, UINT bind, bool raw, const void* init = nullptr) {
    D3D11_BUFFER_DESC desc{};
    desc.ByteWidth = (size + 15) & ~15u;
    desc.BindFlags = bind;
    if (raw) desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
    if (init) {
        desc.Usage = D3D11_USAGE_IMMUTABLE;
    } else {
        desc.Usage = D3D11_USAGE_DYNAMIC;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    }
    D3D11_SUBRESOURCE_DATA data{init, 0, 0};
    ComPtr<ID3D11Buffer> buffer;
    device->CreateBuffer(&desc, init ? &data : nullptr, buffer.GetAddressOf());
    return buffer;
}

ComPtr<ID3D11ShaderResourceView> RawView(ID3D11Device* device, ID3D11Buffer* buffer, UINT first_dword, UINT dwords) {
    D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
    desc.Format = DXGI_FORMAT_R32_TYPELESS;
    desc.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
    desc.BufferEx.FirstElement = first_dword;
    desc.BufferEx.NumElements = std::max(dwords, 1u);
    desc.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
    ComPtr<ID3D11ShaderResourceView> view;
    device->CreateShaderResourceView(buffer, &desc, view.GetAddressOf());
    return view;
}

constexpr char kBlit[] = R"(
Texture2D<float4> src : register(t0);
cbuffer Blit : register(b0) { uint mode; float exposure; uint2 pad; };
float4 VSMain(uint id : SV_VertexID) : SV_Position {
    float2 p = float2((id << 1) & 2, id & 2);
    return float4(p * float2(2, -2) + float2(-1, 1), 0, 1);
}
float4 PSMain(float4 pos : SV_Position) : SV_Target {
    float4 c = src.Load(int3(pos.xy, 0));
    if (mode == 1) {  // HDR lighting output: placeholder exposure + x/(1+x)
        float3 x = max(c.rgb, 0) * exposure;
        return float4(pow(x / (1 + x), 1 / 2.2), 1);
    }
    return float4(saturate(c.rgb), 1);
}
)";

ComPtr<ID3D11ShaderResourceView> SolidTexture(ID3D11Device* device, std::uint32_t rgba, bool array) {
    D3D11_TEXTURE2D_DESC t{};
    t.Width = t.Height = t.MipLevels = t.ArraySize = 1;
    t.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    t.SampleDesc.Count = 1;
    t.Usage = D3D11_USAGE_IMMUTABLE;
    t.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{&rgba, 4, 0};
    ComPtr<ID3D11Texture2D> tex;
    device->CreateTexture2D(&t, &init, tex.GetAddressOf());
    ComPtr<ID3D11ShaderResourceView> view;
    D3D11_SHADER_RESOURCE_VIEW_DESC d{};
    d.Format = t.Format;
    if (array) {
        d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
        d.Texture2DArray.MipLevels = 1;
        d.Texture2DArray.ArraySize = 1;
    } else {
        d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        d.Texture2D.MipLevels = 1;
    }
    if (tex) device->CreateShaderResourceView(tex.Get(), &d, view.GetAddressOf());
    return view;
}

// A D3D11 sampler from a GCN S#: word 0 clamp x/y/z (bits 0-8, 0 wrap, 1
// mirror, 2 clamp, 3 mirror once, 4/5 clamp to half border, 6/7 border),
// max anisotropy ratio (9-11); word 1 min/max LOD (u4.8); word 2 mag/min
// filter (20-23: point, bilinear, aniso point, aniso linear) and mip filter
// (26-27: none, point, linear); word 3 border colour type (30-31).
ComPtr<ID3D11SamplerState> GcnSampler(ID3D11Device* device, const std::array<std::uint32_t, 4>& w) {
    auto address = [](std::uint32_t m) {
        switch (m) {
        case 0: return D3D11_TEXTURE_ADDRESS_WRAP;
        case 1: return D3D11_TEXTURE_ADDRESS_MIRROR;
        case 3: return D3D11_TEXTURE_ADDRESS_MIRROR_ONCE;
        case 6: case 7: return D3D11_TEXTURE_ADDRESS_BORDER;
        default: return D3D11_TEXTURE_ADDRESS_CLAMP;
        }
    };
    D3D11_SAMPLER_DESC d{};
    d.AddressU = address(w[0] & 7);
    d.AddressV = address((w[0] >> 3) & 7);
    d.AddressW = address((w[0] >> 6) & 7);
    const std::uint32_t mag = (w[2] >> 20) & 3, min = (w[2] >> 22) & 3, mip = (w[2] >> 26) & 3;
    if (mag >= 2 || min >= 2) {
        d.Filter = D3D11_FILTER_ANISOTROPIC;
        d.MaxAnisotropy = std::clamp(1u << ((w[0] >> 9) & 7), 1u, 16u);
    } else {
        d.Filter = static_cast<D3D11_FILTER>((min ? 0x10 : 0) | (mag ? 0x4 : 0) | (mip == 2 ? 0x1 : 0));
    }
    d.MinLOD = static_cast<float>(w[1] & 0xFFF) / 256.0f;
    d.MaxLOD = mip == 0 ? d.MinLOD : static_cast<float>((w[1] >> 12) & 0xFFF) / 256.0f;
    const std::uint32_t border = w[3] >> 30;  // 0 transparent black, 1 opaque black, 2 opaque white
    d.BorderColor[0] = d.BorderColor[1] = d.BorderColor[2] = border == 2 ? 1.0f : 0.0f;
    d.BorderColor[3] = border == 0 ? 0.0f : 1.0f;
    // Depth compare function (bits 12-14): never, less, equal, lequal,
    // greater, notequal, gequal, always.
    const std::uint32_t cmp = (w[0] >> 12) & 7;
    d.ComparisonFunc = static_cast<D3D11_COMPARISON_FUNC>(D3D11_COMPARISON_NEVER + cmp);
    if (cmp) d.Filter = static_cast<D3D11_FILTER>(d.Filter | 0x80);  // comparison filter
    ComPtr<ID3D11SamplerState> s;
    device->CreateSamplerState(&d, s.GetAddressOf());
    return s;
}

}  // namespace

bool GameShaderRenderer::Initialize(ID3D11Device* device, const std::filesystem::path& cache_dir,
                                    std::wstring& failure) {
    device_ = device;
    cache_ = cache_dir;
    if (!std::filesystem::exists(cache_ / L"shaders")) {
        failure = L"No game shader cache at " + cache_.wstring() + L" (run tools/build_shader_cache.py).";
        return false;
    }
    vs_user_ = MakeBuffer(device, 64, D3D11_BIND_CONSTANT_BUFFER, false);
    ps_user_ = MakeBuffer(device, 64, D3D11_BIND_CONSTANT_BUFFER, false);
    vsharp_ = MakeBuffer(device, 256, D3D11_BIND_CONSTANT_BUFFER, false);
    vs_ext_ = MakeBuffer(device, kExtDwords * 4, D3D11_BIND_SHADER_RESOURCE, true);
    ps_ext_ = MakeBuffer(device, kExtDwords * 4, D3D11_BIND_SHADER_RESOURCE, true);
    instance_ = MakeBuffer(device, kInstanceBytes, D3D11_BIND_SHADER_RESOURCE, true);
    std::vector<std::uint8_t> zeros(kZeroBytes, 0);
    zero_ = MakeBuffer(device, kZeroBytes, D3D11_BIND_SHADER_RESOURCE, true, zeros.data());
    if (!vs_user_ || !ps_user_ || !vsharp_ || !vs_ext_ || !ps_ext_ || !instance_ || !zero_) {
        failure = L"Could not create game shader buffers.";
        return false;
    }
    vs_ext_srv_ = RawView(device, vs_ext_.Get(), 0, kExtDwords);
    ps_ext_srv_ = RawView(device, ps_ext_.Get(), 0, kExtDwords);
    instance_srv_ = RawView(device, instance_.Get(), 0, kInstanceBytes / 4);
    zero_srv_ = RawView(device, zero_.Get(), 0, kZeroBytes / 4);

    // Neutral stand-ins until the game's own sampler states and engine
    // textures are decoded.
    D3D11_SAMPLER_DESC s{};
    s.Filter = D3D11_FILTER_ANISOTROPIC;
    s.MaxAnisotropy = 8;
    s.AddressU = s.AddressV = s.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
    s.MaxLOD = D3D11_FLOAT32_MAX;
    device->CreateSamplerState(&s, sampler_.GetAddressOf());
    s.Filter = D3D11_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT;
    s.ComparisonFunc = D3D11_COMPARISON_LESS_EQUAL;
    s.AddressU = s.AddressV = s.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    device->CreateSamplerState(&s, sampler_cmp_.GetAddressOf());
    {
        const std::uint32_t texel = 0xFFFFFFFFu;
        D3D11_TEXTURE2D_DESC t{};
        t.Width = t.Height = t.MipLevels = t.ArraySize = 1;
        t.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        t.SampleDesc.Count = 1;
        t.Usage = D3D11_USAGE_IMMUTABLE;
        t.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA init{&texel, 4, 0};
        ComPtr<ID3D11Texture2D> tex;
        device->CreateTexture2D(&t, &init, tex.GetAddressOf());
        device->CreateShaderResourceView(tex.Get(), nullptr, white_.GetAddressOf());
    }
    D3D11_RASTERIZER_DESC r{};
    r.FillMode = D3D11_FILL_SOLID;
    r.CullMode = D3D11_CULL_NONE;
    r.DepthClipEnable = TRUE;
    device->CreateRasterizerState(&r, raster_.GetAddressOf());
    D3D11_DEPTH_STENCIL_DESC d{};
    d.DepthEnable = TRUE;
    d.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    // Reversed-Z, as the game (see main.cpp BuildViewProjection); the main
    // pass compares GreaterEqual with z-write on (0x1edfb0: Gnm
    // DepthStencilControl (1, 6)), so coplanar later draws win.
    d.DepthFunc = D3D11_COMPARISON_GREATER_EQUAL;
    device->CreateDepthStencilState(&d, depth_.GetAddressOf());

    ComPtr<ID3DBlob> vs, ps, errors;
    if (FAILED(D3DCompile(kBlit, sizeof(kBlit) - 1, nullptr, nullptr, nullptr, "VSMain", "vs_5_0", 0, 0,
                          vs.GetAddressOf(), errors.GetAddressOf())) ||
        FAILED(D3DCompile(kBlit, sizeof(kBlit) - 1, nullptr, nullptr, nullptr, "PSMain", "ps_5_0", 0, 0,
                          ps.GetAddressOf(), errors.GetAddressOf()))) {
        failure = L"Could not compile the G-buffer view shader.";
        return false;
    }
    device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, blit_vs_.GetAddressOf());
    device->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, blit_ps_.GetAddressOf());
    blit_cb_ = MakeBuffer(device, 16, D3D11_BIND_CONSTANT_BUFFER, false);

    // Lighting pass resources.
    black_ = SolidTexture(device, 0xFF000000u, false);
    lut_ = SolidTexture(device, 0xFF0000FFu, false);  // (1, 0): environment-BRDF scale 1, bias 0
    white_array_ = SolidTexture(device, 0xFFFFFFFFu, true);
    black_array_ = SolidTexture(device, 0xFF000000u, true);
    light_cb_ = MakeBuffer(device, lights::kCb0Bytes, D3D11_BIND_SHADER_RESOURCE, true);
    light_ext_ = MakeBuffer(device, kExtDwords * 4, D3D11_BIND_SHADER_RESOURCE, true);
    cs_user_ = MakeBuffer(device, 64, D3D11_BIND_CONSTANT_BUFFER, false);
    light_cb_srv_ = RawView(device, light_cb_.Get(), 0, lights::kCb0Bytes / 4);
    // Deferred lights (0xe17f90 +0x330 / +0x338): up to 2,000 plus the terminator.
    light_full_ = MakeBuffer(device, (lights::kMaxLights + 1) * lights::kFullDwords * 4, D3D11_BIND_SHADER_RESOURCE, true);
    light_cull_ = MakeBuffer(device, (lights::kMaxLights + 1) * lights::kCullDwords * 4, D3D11_BIND_SHADER_RESOURCE, true);
    if (light_full_) light_full_srv_ = RawView(device, light_full_.Get(), 0, (lights::kMaxLights + 1) * lights::kFullDwords);
    if (light_cull_) light_cull_srv_ = RawView(device, light_cull_.Get(), 0, (lights::kMaxLights + 1) * lights::kCullDwords);
    light_ext_srv_ = RawView(device, light_ext_.Get(), 0, kExtDwords);
    {
        D3D11_BUFFER_DESC b{};
        b.ByteWidth = 1 << 20;
        b.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        b.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
        device->CreateBuffer(&b, nullptr, light_list_.GetAddressOf());
        D3D11_UNORDERED_ACCESS_VIEW_DESC u{};
        u.Format = DXGI_FORMAT_R32_TYPELESS;
        u.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        u.Buffer.NumElements = b.ByteWidth / 4;
        u.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
        if (light_list_) device->CreateUnorderedAccessView(light_list_.Get(), &u, light_list_uav_.GetAddressOf());
    }
    D3D11_SAMPLER_DESC c{};
    c.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    c.AddressU = c.AddressV = c.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    c.MaxLOD = D3D11_FLOAT32_MAX;
    device->CreateSamplerState(&c, clamp_.GetAddressOf());

    // Exposure metering and the final post pass.
    lum_cb_ = MakeBuffer(device, 64, D3D11_BIND_SHADER_RESOURCE, true);
    lum_ext_ = MakeBuffer(device, kExtDwords * 4, D3D11_BIND_SHADER_RESOURCE, true);
    post_cb0_ = MakeBuffer(device, 256, D3D11_BIND_SHADER_RESOURCE, true);
    post_params_ = MakeBuffer(device, 256, D3D11_BIND_SHADER_RESOURCE, true);
    post_ext_ = MakeBuffer(device, kExtDwords * 4, D3D11_BIND_SHADER_RESOURCE, true);
    // The post VS reads 4 positions then 4 UVs (float4 each) from its vertex
    // buffer: a full-screen quad, drawn as a strip.
    const float quad[32] = {-1, 1, 0, 1,  1, 1, 0, 1,  -1, -1, 0, 1,  1, -1, 0, 1,
                            0, 0, 0, 0,   1, 0, 0, 0,  0, 1, 0, 0,    1, 1, 0, 0};
    post_quad_ = MakeBuffer(device, sizeof(quad), D3D11_BIND_SHADER_RESOURCE, true, quad);
    if (lum_cb_) lum_cb_srv_ = RawView(device, lum_cb_.Get(), 0, 16);
    if (lum_ext_) lum_ext_srv_ = RawView(device, lum_ext_.Get(), 0, kExtDwords);
    if (post_cb0_) post_cb0_srv_ = RawView(device, post_cb0_.Get(), 0, 64);
    if (post_params_) post_params_srv_ = RawView(device, post_params_.Get(), 0, 64);
    if (post_ext_) post_ext_srv_ = RawView(device, post_ext_.Get(), 0, kExtDwords);
    if (post_quad_) post_quad_srv_ = RawView(device, post_quad_.Get(), 0, 32);
    {
        // The engine's default colour-grade LUT (0x1956d0): 4x4x4 RGBA8 from
        // the table at 0x999550, i.e. the identity (r fastest, steps of 0x55).
        std::array<std::uint32_t, 64> texels{};
        for (std::uint32_t z = 0; z < 4; ++z)
            for (std::uint32_t y = 0; y < 4; ++y)
                for (std::uint32_t x = 0; x < 4; ++x) texels[16 * z + 4 * y + x] = 0x55u * x | 0x55u * y << 8 | 0x55u * z << 16;
        D3D11_TEXTURE3D_DESC t{};
        t.Width = t.Height = t.Depth = 4;
        t.MipLevels = 1;
        t.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        t.Usage = D3D11_USAGE_IMMUTABLE;
        t.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA init{texels.data(), 16, 64};
        ComPtr<ID3D11Texture3D> tex;
        if (SUCCEEDED(device->CreateTexture3D(&t, &init, tex.GetAddressOf())))
            device->CreateShaderResourceView(tex.Get(), nullptr, identity_lut_.GetAddressOf());
    }
    grey_ = SolidTexture(device, 0xFF808080u, false);
    // Sky: drawn at the far plane (reversed-Z depth 0) where nothing else was.
    D3D11_DEPTH_STENCIL_DESC sd{};
    sd.DepthEnable = TRUE;
    sd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    sd.DepthFunc = D3D11_COMPARISON_GREATER_EQUAL;
    device->CreateDepthStencilState(&sd, sky_depth_.GetAddressOf());
    sky_engine_ = MakeBuffer(device, 256, D3D11_BIND_SHADER_RESOURCE, true);
    sky_material_ = MakeBuffer(device, 1024, D3D11_BIND_SHADER_RESOURCE, true);
    if (sky_engine_) sky_engine_srv_ = RawView(device, sky_engine_.Get(), 0, 64);
    if (sky_material_) sky_material_srv_ = RawView(device, sky_material_.Get(), 0, 256);
    post_engine_ = MakeBuffer(device, 256, D3D11_BIND_SHADER_RESOURCE, true);
    if (post_engine_) post_engine_srv_ = RawView(device, post_engine_.Get(), 0, 64);

    // Sun shadows. Cascade depth maps for slots 1..3 (slot 0 is the special
    // mode, not used): D32, cleared to 0, larger = nearer the light.
    for (int i = 1; i < kShadowCascades; ++i) {
        D3D11_TEXTURE2D_DESC t{};
        t.Width = t.Height = kShadowMapSize;
        t.MipLevels = t.ArraySize = 1;
        t.Format = DXGI_FORMAT_R32_TYPELESS;
        t.SampleDesc.Count = 1;
        t.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
        ComPtr<ID3D11Texture2D> tex;
        if (FAILED(device->CreateTexture2D(&t, nullptr, tex.GetAddressOf()))) continue;
        D3D11_DEPTH_STENCIL_VIEW_DESC dv{};
        dv.Format = DXGI_FORMAT_D32_FLOAT;
        dv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        device->CreateDepthStencilView(tex.Get(), &dv, shadow_dsv_[i].GetAddressOf());
        D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = DXGI_FORMAT_R32_FLOAT;
        sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sv.Texture2D.MipLevels = 1;
        device->CreateShaderResourceView(tex.Get(), &sv, shadow_srv_[i].GetAddressOf());
    }
    // Casters beyond the cascade's depth range toward the light clamp to
    // the near side instead of being clipped (0x439ab0 sets the view's
    // clip control while drawing them).
    // Casters are offset away from the light (0x589a50): polygon offset
    // front and back from the cascade's +0x90 / +0x94 = (-100, -1000), i.e.
    // PA_SU_POLY_OFFSET_*_SCALE (slope x 16) and _OFFSET (float-depth units).
    D3D11_RASTERIZER_DESC sr = r;
    sr.DepthClipEnable = FALSE;
    sr.DepthBias = -1000;
    sr.SlopeScaledDepthBias = -100.0f / 16.0f;
    device->CreateRasterizerState(&sr, shadow_raster_.GetAddressOf());
    // The resolve passes add their windowed cascades into the mask.
    D3D11_BLEND_DESC bd{};
    bd.RenderTarget[0].BlendEnable = TRUE;
    bd.RenderTarget[0].SrcBlend = bd.RenderTarget[0].DestBlend = D3D11_BLEND_ONE;
    bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].SrcBlendAlpha = bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
    bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    device->CreateBlendState(&bd, additive_.GetAddressOf());
    shadow_instance_ = MakeBuffer(device, kInstanceBytes, D3D11_BIND_SHADER_RESOURCE, true);
    shadow_cb4_ = MakeBuffer(device, 0xb0, D3D11_BIND_SHADER_RESOURCE, true);
    shadow_cb5_ = MakeBuffer(device, 0x70, D3D11_BIND_SHADER_RESOURCE, true);
    shadow_cb6_ = MakeBuffer(device, 0x330, D3D11_BIND_SHADER_RESOURCE, true);
    shadow_ext_ = MakeBuffer(device, kExtDwords * 4, D3D11_BIND_SHADER_RESOURCE, true);
    if (shadow_instance_) shadow_instance_srv_ = RawView(device, shadow_instance_.Get(), 0, kInstanceBytes / 4);
    if (shadow_cb4_) shadow_cb4_srv_ = RawView(device, shadow_cb4_.Get(), 0, 0xb0 / 4);
    if (shadow_cb5_) shadow_cb5_srv_ = RawView(device, shadow_cb5_.Get(), 0, 0x70 / 4);
    if (shadow_cb6_) shadow_cb6_srv_ = RawView(device, shadow_cb6_.Get(), 0, 0x330 / 4);
    if (shadow_ext_) shadow_ext_srv_ = RawView(device, shadow_ext_.Get(), 0, kExtDwords);
    return true;
}

void GameShaderRenderer::BeginShadowCascade(ID3D11DeviceContext* context, int cascade) {
    if (cascade <= 0 || cascade >= kShadowCascades || !shadow_dsv_[cascade]) return;
    ID3D11ShaderResourceView* none[128] = {};
    context->PSSetShaderResources(0, 128, none);
    context->OMSetRenderTargets(0, nullptr, shadow_dsv_[cascade].Get());
    context->ClearDepthStencilView(shadow_dsv_[cascade].Get(), D3D11_CLEAR_DEPTH, 0.0f, 0);  // 0x301410
    const D3D11_VIEWPORT vp{0, 0, static_cast<float>(kShadowMapSize), static_cast<float>(kShadowMapSize), 0, 1};
    context->RSSetViewports(1, &vp);
    context->RSSetState(shadow_raster_.Get());
    context->OMSetDepthStencilState(depth_.Get(), 0);
    context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
    context->IASetInputLayout(nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
}

bool GameShaderRenderer::RunShadowResolve(ID3D11DeviceContext* context, const std::vector<ShadowResolve>& cascades,
                                          const std::array<float, 44>& cb4, const std::array<float, 28>& cb5) {
    shadow_valid_ = false;
    if (!mask_rtv_ || cascades.empty()) return false;
    context->OMSetRenderTargets(0, nullptr, nullptr);
    const float clear[4] = {};
    context->ClearRenderTargetView(mask_rtv_.Get(), clear);  // 0x3012b0: shadows on, cleared to 0
    UpdateBuffer(shadow_cb4_.Get(), cb4.data(), sizeof(cb4));
    UpdateBuffer(shadow_cb5_.Get(), cb5.data(), sizeof(cb5));
    for (const auto& c : cascades) {
        const PostPass* pass = GetPost(c.last ? "shadow_resolve_last" : "shadow_resolve");
        if (!pass || c.cascade <= 0 || c.cascade >= kShadowCascades || !shadow_srv_[c.cascade]) continue;
        const Shader* vs = GetShader(pass->vs);
        const Shader* ps = GetShader(pass->ps);
        UpdateBuffer(shadow_cb6_.Get(), c.cb6.data(), sizeof(c.cb6));
        // VS: user SGPRs 0..3 = the view block's V# (cb4), 4..7 = the quad's
        // (4 positions then 4 UVs, float4 each).
        const std::array<std::uint32_t, 16> vs_user{0u, 16u << 16, 11u, kFloat4Format, 0u, 16u << 16, 8u, kFloat4Format};
        UpdateBuffer(vs_user_.Get(), vs_user.data(), sizeof(vs_user));
        const std::array<std::uint32_t, 16> ps_user{};
        UpdateBuffer(ps_user_.Get(), ps_user.data(), sizeof(ps_user));
        // PS by usage: T#0 cascade depth map, T#8 depth, T#9 stencil (bit 2 =
        // back-lit; no stencil here), T#10 MRT1 (normals); cb4/5/6; S#8 the
        // compare sampler, S#9.
        std::array<std::uint32_t, kExtDwords> ext{};
        std::map<int, ID3D11ShaderResourceView*> ps_views{{12, shadow_ext_srv_.Get()}};
        std::map<int, ID3D11SamplerState*> ps_samplers;
        for (const auto& u : ps->usage) {
            if (u.type == kResource && u.flags == 3) {
                ps_views[u.loc] = u.slot == 0    ? shadow_srv_[c.cascade].Get()
                                  : u.slot == 8  ? depth_srv_.Get()
                                  : u.slot == 10 ? rt_srv_[1].Get()
                                                 : black_.Get();
            } else if (u.type == kConstantBuffer) {
                ps_views[u.loc] = u.slot == 4 ? shadow_cb4_srv_.Get()
                                  : u.slot == 5 ? shadow_cb5_srv_.Get()
                                  : u.slot == 6 ? shadow_cb6_srv_.Get()
                                                : zero_srv_.Get();
                if (u.loc >= 16 && u.loc - 16 + 4 <= static_cast<int>(kExtDwords)) {
                    ext[u.loc - 16 + 1] = 16u << 16;
                    ext[u.loc - 16 + 2] = 0x330 / 16;
                    ext[u.loc - 16 + 3] = kFloat4Format;
                }
            } else if (u.type == kSampler) {
                const auto it = pass->samplers.find(u.slot);
                if (it != pass->samplers.end()) ps_samplers[u.loc] = it->second.Get();
            }
        }
        UpdateBuffer(shadow_ext_.Get(), ext.data(), sizeof(ext));
        std::vector<ID3D11ShaderResourceView*> vs_srv, ps_srv;
        std::vector<ID3D11SamplerState*> vs_smp, ps_smp;
        BindByLocation(*vs, {{0, shadow_cb4_srv_.Get()}, {4, post_quad_srv_.Get()}}, clamp_.Get(), vs_srv, vs_smp);
        BindByLocation(*ps, ps_views, clamp_.Get(), ps_srv, ps_smp, &ps_samplers);
        const D3D11_VIEWPORT viewport{0, 0, static_cast<float>(width_), static_cast<float>(height_), 0, 1};
        ID3D11RenderTargetView* target = mask_rtv_.Get();
        context->OMSetRenderTargets(1, &target, nullptr);
        context->RSSetViewports(1, &viewport);
        context->RSSetState(raster_.Get());
        context->OMSetDepthStencilState(nullptr, 0);
        context->OMSetBlendState(additive_.Get(), nullptr, 0xFFFFFFFFu);
        context->IASetInputLayout(nullptr);
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        context->VSSetShader(vs->vs.Get(), nullptr, 0);
        context->PSSetShader(ps->ps.Get(), nullptr, 0);
        context->VSSetConstantBuffers(0, 1, vs_user_.GetAddressOf());
        context->PSSetConstantBuffers(0, 1, ps_user_.GetAddressOf());
        if (!vs_srv.empty()) context->VSSetShaderResources(0, static_cast<UINT>(vs_srv.size()), vs_srv.data());
        if (!ps_srv.empty()) context->PSSetShaderResources(0, static_cast<UINT>(ps_srv.size()), ps_srv.data());
        if (!ps_smp.empty()) context->PSSetSamplers(0, static_cast<UINT>(ps_smp.size()), ps_smp.data());
        context->Draw(4, 0);
        std::vector<ID3D11ShaderResourceView*> none(std::max(vs_srv.size(), ps_srv.size()), nullptr);
        if (!vs_srv.empty()) context->VSSetShaderResources(0, static_cast<UINT>(vs_srv.size()), none.data());
        if (!ps_srv.empty()) context->PSSetShaderResources(0, static_cast<UINT>(ps_srv.size()), none.data());
        shadow_valid_ = true;
    }
    context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
    context->OMSetRenderTargets(0, nullptr, nullptr);
    return shadow_valid_;
}

std::shared_ptr<GameShaderRenderer::PackGpu> GameShaderRenderer::CreatePack(const xpps::Pack& pack,
                                                                          const std::wstring& stem,
                                                                          std::wstring& failure) {
    std::ifstream list(cache_ / L"packs" / (stem + L".materials"));
    if (!list) {
        failure = L"Shader cache has no materials for " + stem + L" (run tools/build_shader_cache.py on it).";
        return nullptr;
    }
    auto gpu = std::make_shared<PackGpu>();
    std::string line;
    while (std::getline(list, line)) {
        std::istringstream row(line);
        std::string offset, vs, ps, shadow_vs, shadow_ps;
        if (row >> offset >> vs >> ps) {
            row >> shadow_vs >> shadow_ps;  // optional: the shadow-caster pass
            gpu->materials[std::stoull(offset, nullptr, 16)] = {vs, ps, shadow_vs, shadow_ps};
        }
    }
    // The pack's data block, as the GPU would see it: vertex streams, index
    // buffers and constant buffers all address into it.
    gpu->size = pack.data_size;
    gpu->buffer = MakeBuffer(device_, pack.data_size, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_INDEX_BUFFER, true,
                             pack.raw.data() + pack.data_start);
    if (!gpu->buffer) {
        failure = L"Could not upload the pack data block.";
        return nullptr;
    }
    return gpu;
}

bool GameShaderRenderer::AttachPack(const xpps::Pack& pack, const std::wstring& stem, std::wstring& failure) {
    current_ = CreatePack(pack, stem, failure);
    return current_ != nullptr;
}

bool GameShaderRenderer::SetProbes(const ProbeInputs& p) { return current_ && SetProbes(*current_, p); }

bool GameShaderRenderer::SetProbes(PackGpu& gpu, const ProbeInputs& p) {
    // V# word 3: dst_sel x/y/z/w, num_format (bits 12..14), data_format (15..18).
    constexpr std::uint32_t kU16x4 = 0x20000fac | (4u << 12) | (12u << 15);
    constexpr std::uint32_t kF16x4 = 0x20000fac | (7u << 12) | (12u << 15);
    constexpr std::uint32_t kF32x3 = 0x20000fac | (7u << 12) | (13u << 15);
    constexpr std::uint32_t kU32 = 0x20000004 | (4u << 12) | (4u << 15);
    constexpr std::uint32_t kRecordBytes = 80;
    gpu.probe_slots.clear();
    if (p.sh.empty() || p.vertex_tets.empty() || p.matrices.size() != 48ull * p.tet_count) return false;
    gpu.probe_sh = MakeBuffer(device_, static_cast<UINT>(p.sh.size()), D3D11_BIND_SHADER_RESOURCE, true, p.sh.data());
    gpu.probe_matrices =
        MakeBuffer(device_, static_cast<UINT>(p.matrices.size()), D3D11_BIND_SHADER_RESOURCE, true, p.matrices.data());
    gpu.probe_vertex_tets = MakeBuffer(device_, static_cast<UINT>(4 * p.vertex_tets.size()),
                                       D3D11_BIND_SHADER_RESOURCE, true, p.vertex_tets.data());
    // Volume record: tile -> probe space columns x/y/z and translation
    // (identity: the probes are in tile space), then the tetrahedron, SH
    // and probe bases.
    std::array<std::uint32_t, kRecordBytes / 4> record{};
    const float one = 1.0f;
    for (int k = 0; k < 3; ++k) std::memcpy(&record[5 * k], &one, 4);
    gpu.probe_record = MakeBuffer(device_, kRecordBytes, D3D11_BIND_SHADER_RESOURCE, true, record.data());
    if (!gpu.probe_sh || !gpu.probe_matrices || !gpu.probe_vertex_tets || !gpu.probe_record) return false;
    gpu.probe_sh_srv = RawView(device_, gpu.probe_sh.Get(), 0, static_cast<UINT>(p.sh.size() / 4));
    gpu.probe_matrices_srv = RawView(device_, gpu.probe_matrices.Get(), 0, static_cast<UINT>(p.matrices.size() / 4));
    gpu.probe_vertex_tets_srv =
        RawView(device_, gpu.probe_vertex_tets.Get(), 0, static_cast<UINT>(p.vertex_tets.size()));
    gpu.probe_record_srv = RawView(device_, gpu.probe_record.Get(), 0, kRecordBytes / 4);
    auto slot = [&](int s, std::uint32_t stride, std::uint32_t count, std::uint32_t format,
                    ID3D11ShaderResourceView* view) { gpu.probe_slots[s] = {{0u, stride << 16, count, format}, view}; };
    slot(0x23, 48, p.tet_count, kF32x3, gpu.probe_matrices_srv.Get());
    slot(0x24, 16, p.tet_count, kU16x4, PackRange(gpu, p.tets_at, 16ull * p.tet_count));
    slot(0x26, 12, p.probe_count, kF32x3, PackRange(gpu, p.positions_at, 12ull * p.probe_count));
    slot(0x27, 12, p.hull_count, kF32x3, PackRange(gpu, p.hull_normals_at, 12ull * p.hull_count));
    slot(0x28, 8, static_cast<std::uint32_t>(p.sh.size() / 8), kF16x4, gpu.probe_sh_srv.Get());
    slot(0x29, kRecordBytes, 1, kF32x3, gpu.probe_record_srv.Get());
    slot(0x2a, 4, static_cast<std::uint32_t>(p.vertex_tets.size()), kU32, gpu.probe_vertex_tets_srv.Get());
    return true;
}

const GameShaderRenderer::Shader* GameShaderRenderer::GetShader(const std::string& hash) {
    auto it = shaders_.find(hash);
    if (it != shaders_.end()) return it->second.get();
    auto shader = std::make_unique<Shader>();
    const auto base = cache_ / L"shaders" / std::filesystem::path(hash);
    std::ifstream bind(std::filesystem::path(base).concat(L".bind"));
    std::string line;
    while (std::getline(bind, line)) {
        std::istringstream row(line);
        std::string tag;
        row >> tag;
        if (tag == "stage") {
            std::string s;
            row >> s;
            shader->vertex = s == "vertex";
            shader->compute = s == "compute";
        } else if (tag == "threads") {
            row >> shader->threads[0] >> shader->threads[1] >> shader->threads[2];
        } else if (tag == "user_sgprs") {
            row >> shader->user_sgprs;
        } else if (tag == "binding") {
            Binding b;
            std::string loc;
            int array = 0;
            row >> b.kind >> b.reg >> loc >> array;
            b.loc = loc == "-" ? -1 : std::stoi(loc);
            b.array = array != 0;
            shader->bindings.push_back(b);
        } else if (tag == "usage") {
            Usage u;
            row >> u.type >> u.slot >> u.loc >> u.flags;
            shader->usage.push_back(u);
        }
    }
    const auto code = ReadFile(std::filesystem::path(base).concat(L".cso"));
    bool ok = !code.empty();
    if (ok && shader->compute) {
        ok = SUCCEEDED(device_->CreateComputeShader(code.data(), code.size(), nullptr, shader->cs.GetAddressOf()));
    } else if (ok && shader->vertex) {
        ok = SUCCEEDED(device_->CreateVertexShader(code.data(), code.size(), nullptr, shader->vs.GetAddressOf()));
    } else if (ok) {
        ok = SUCCEEDED(device_->CreatePixelShader(code.data(), code.size(), nullptr, shader->ps.GetAddressOf()));
        ComPtr<ID3D11ShaderReflection> reflection;
        D3D11_SHADER_DESC desc{};
        if (ok && SUCCEEDED(D3DReflect(code.data(), code.size(), IID_PPV_ARGS(reflection.GetAddressOf()))) &&
            SUCCEEDED(reflection->GetDesc(&desc))) {
            for (UINT i = 0; i < desc.OutputParameters; ++i) {
                D3D11_SIGNATURE_PARAMETER_DESC p{};
                if (SUCCEEDED(reflection->GetOutputParameterDesc(i, &p)) && p.SystemValueType == D3D_NAME_TARGET)
                    ++shader->targets;
            }
        }
    }
    if (!ok) shader.reset();
    return (shaders_[hash] = std::move(shader)).get();
}

ID3D11ShaderResourceView* GameShaderRenderer::PackRange(PackGpu& gpu, std::uint64_t offset, std::uint64_t size) {
    // Streams interleaved into another stream's records can start off a
    // dword boundary; the view starts at the dword below and the vertex
    // fetch adds the V# base's low two bits.
    size += offset & 3;
    offset &= ~std::uint64_t{3};
    if (offset >= gpu.size) return zero_srv_.Get();
    size = std::min((size + 3) & ~std::uint64_t{3}, gpu.size - offset);
    auto& view = gpu.ranges[{offset, size}];
    if (view) return view.Get();
    if (offset % D3D11_RAW_UAV_SRV_BYTE_ALIGNMENT == 0) {
        view = RawView(device_, gpu.buffer.Get(), static_cast<UINT>(offset / 4), static_cast<UINT>(size / 4));
    } else {
        // Raw views must start on a 16-byte boundary, so view creation fails
        // for e.g. the 16-bit stream interleaved at +6 into the position
        // records (and it read as zeros). Copy such ranges into their own buffer.
        D3D11_BUFFER_DESC b{};
        b.ByteWidth = static_cast<UINT>(size);
        b.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        b.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
        ComPtr<ID3D11Buffer> copy;
        if (FAILED(device_->CreateBuffer(&b, nullptr, copy.GetAddressOf()))) return zero_srv_.Get();
        ComPtr<ID3D11DeviceContext> context;
        device_->GetImmediateContext(context.GetAddressOf());
        const D3D11_BOX box{static_cast<UINT>(offset), 0, 0, static_cast<UINT>(offset + size), 1, 1};
        context->CopySubresourceRegion(copy.Get(), 0, 0, 0, 0, gpu.buffer.Get(), 0, &box);
        view = RawView(device_, copy.Get(), 0, static_cast<UINT>(size / 4));
    }
    if (!view) view = zero_srv_;
    return view.Get();
}

void GameShaderRenderer::UpdateBuffer(ID3D11Buffer* buffer, const void* data, std::size_t size) {
    ComPtr<ID3D11DeviceContext> context;
    device_->GetImmediateContext(context.GetAddressOf());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (SUCCEEDED(context->Map(buffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        std::memcpy(mapped.pData, data, size);
        context->Unmap(buffer, 0);
    }
}

void GameShaderRenderer::Resize(UINT width, UINT height) {
    if (width == width_ && height == height_) return;
    width_ = width;
    height_ = height;
    for (int i = 0; i < kTargets; ++i) {
        D3D11_TEXTURE2D_DESC t{};
        t.Width = width;
        t.Height = height;
        t.MipLevels = t.ArraySize = 1;
        t.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;  // the PS exports are FP16/UNORM16 per channel
        t.SampleDesc.Count = 1;
        t.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        rt_tex_[i].Reset();
        rtv_[i].Reset();
        rt_srv_[i].Reset();
        device_->CreateTexture2D(&t, nullptr, rt_tex_[i].GetAddressOf());
        device_->CreateRenderTargetView(rt_tex_[i].Get(), nullptr, rtv_[i].GetAddressOf());
        device_->CreateShaderResourceView(rt_tex_[i].Get(), nullptr, rt_srv_[i].GetAddressOf());
        if (i < kDecalCopies) {
            t.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            decal_copy_tex_[i].Reset();
            decal_copy_srv_[i].Reset();
            device_->CreateTexture2D(&t, nullptr, decal_copy_tex_[i].GetAddressOf());
            device_->CreateShaderResourceView(decal_copy_tex_[i].Get(), nullptr, decal_copy_srv_[i].GetAddressOf());
        }
    }
    // Depth is also read by the lighting pass (T#0).
    D3D11_TEXTURE2D_DESC d{};
    d.Width = width;
    d.Height = height;
    d.MipLevels = d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R32_TYPELESS;
    d.SampleDesc.Count = 1;
    d.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
    depth_tex_.Reset();
    dsv_.Reset();
    depth_srv_.Reset();
    device_->CreateTexture2D(&d, nullptr, depth_tex_.GetAddressOf());
    D3D11_DEPTH_STENCIL_VIEW_DESC dv{};
    dv.Format = DXGI_FORMAT_D32_FLOAT;
    dv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
    device_->CreateDepthStencilView(depth_tex_.Get(), &dv, dsv_.GetAddressOf());
    D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = DXGI_FORMAT_R32_FLOAT;
    sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sv.Texture2D.MipLevels = 1;
    device_->CreateShaderResourceView(depth_tex_.Get(), &sv, depth_srv_.GetAddressOf());
    for (int i = 0; i < 3; ++i) {
        D3D11_TEXTURE2D_DESC t{};
        t.Width = width;
        t.Height = height;
        t.MipLevels = t.ArraySize = 1;
        t.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        t.SampleDesc.Count = 1;
        t.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        lit_tex_[i].Reset();
        lit_uav_[i].Reset();
        lit_srv_[i].Reset();
        device_->CreateTexture2D(&t, nullptr, lit_tex_[i].GetAddressOf());
        device_->CreateUnorderedAccessView(lit_tex_[i].Get(), nullptr, lit_uav_[i].GetAddressOf());
        device_->CreateShaderResourceView(lit_tex_[i].Get(), nullptr, lit_srv_[i].GetAddressOf());
    }
    lit_valid_ = false;
    // The sun shadow mask R[9] (T#19 of the lighting pass): one FP16 channel.
    {
        D3D11_TEXTURE2D_DESC t{};
        t.Width = width;
        t.Height = height;
        t.MipLevels = t.ArraySize = 1;
        t.Format = DXGI_FORMAT_R16_FLOAT;
        t.SampleDesc.Count = 1;
        t.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        mask_tex_.Reset();
        mask_rtv_.Reset();
        mask_srv_.Reset();
        if (SUCCEEDED(device_->CreateTexture2D(&t, nullptr, mask_tex_.GetAddressOf()))) {
            device_->CreateRenderTargetView(mask_tex_.Get(), nullptr, mask_rtv_.GetAddressOf());
            device_->CreateShaderResourceView(mask_tex_.Get(), nullptr, mask_srv_.GetAddressOf());
        }
        shadow_valid_ = false;
    }
    // Lighting output 0 is the HDR scene target the sky draws into first.
    scene_rtv_.Reset();
    if (lit_tex_[0]) device_->CreateRenderTargetView(lit_tex_[0].Get(), nullptr, scene_rtv_.GetAddressOf());
    // Metering output: one float per 128x72 tile, double-buffered as the
    // game does (0xe5e908 / 0xe5e910), plus staging copies for the readback.
    const UINT tiles = ((width + 127) / 128) * ((height + 71) / 72);
    for (int i = 0; i < 2; ++i) {
        D3D11_BUFFER_DESC b{};
        b.ByteWidth = tiles * 4;
        b.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        b.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
        lum_buffer_[i].Reset();
        lum_uav_[i].Reset();
        lum_staging_[i].Reset();
        device_->CreateBuffer(&b, nullptr, lum_buffer_[i].GetAddressOf());
        D3D11_UNORDERED_ACCESS_VIEW_DESC u{};
        u.Format = DXGI_FORMAT_R32_TYPELESS;
        u.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        u.Buffer.NumElements = tiles;
        u.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
        if (lum_buffer_[i]) device_->CreateUnorderedAccessView(lum_buffer_[i].Get(), &u, lum_uav_[i].GetAddressOf());
        b.BindFlags = 0;
        b.MiscFlags = 0;
        b.Usage = D3D11_USAGE_STAGING;
        b.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        device_->CreateBuffer(&b, nullptr, lum_staging_[i].GetAddressOf());
        lum_tiles_[i] = 0;
    }
    metered_ = 0;
    // Bloom chain: level 0 at a quarter of the screen (taps of the bright pass
    // are +-1/4 of its texel, i.e. a 4x4 box of the scene; the size itself is
    // inferred), each further level half the previous.
    for (int i = 0; i < kBloomLevels; ++i) {
        BloomLevel& b = bloom_[i];
        b.width = std::max(1u, ((width + 3) / 4) >> i);
        b.height = std::max(1u, ((height + 3) / 4) >> i);
        for (int k = 0; k < 2; ++k) {
            D3D11_TEXTURE2D_DESC t{};
            t.Width = b.width;
            t.Height = b.height;
            t.MipLevels = t.ArraySize = 1;
            t.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            t.SampleDesc.Count = 1;
            t.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            b.tex[k].Reset();
            b.rtv[k].Reset();
            b.srv[k].Reset();
            device_->CreateTexture2D(&t, nullptr, b.tex[k].GetAddressOf());
            if (!b.tex[k]) continue;
            device_->CreateRenderTargetView(b.tex[k].Get(), nullptr, b.rtv[k].GetAddressOf());
            device_->CreateShaderResourceView(b.tex[k].Get(), nullptr, b.srv[k].GetAddressOf());
        }
    }
    bloom_valid_ = false;
}

bool GameShaderRenderer::RunLighting(ID3D11DeviceContext* context, const std::vector<std::uint32_t>& cb0,
                                     const lights::Records& lights) {
    const Shader* s = GetShader("lighting");
    if (!s || !s->cs || !depth_srv_) return false;
    // Unbind the G-buffer as render targets so it can be read.
    context->OMSetRenderTargets(0, nullptr, nullptr);
    UpdateBuffer(light_cb_.Get(), cb0.data(), std::min<std::size_t>(cb0.size() * 4, lights::kCb0Bytes));
    const std::uint32_t records = std::min<std::uint32_t>(lights.count + 1, lights::kMaxLights + 1);
    if (!lights.full.empty()) UpdateBuffer(light_full_.Get(), lights.full.data(), records * lights::kFullDwords * 4);
    if (!lights.cull.empty()) UpdateBuffer(light_cull_.Get(), lights.cull.data(), records * lights::kCullDwords * 4);
    // Descriptor table: the CS reads buffer V#s (stride/count) from it.
    // Buffers 9-12/15 (lights) at 0x240.., the light list at 0x290, cb0
    // at 0x2a0. Textures and samplers are bound by register instead.
    std::array<std::uint32_t, kExtDwords> ext{};
    auto vsharp = [&](int byte_off, std::uint32_t stride, std::uint32_t count) {
        ext[byte_off / 4 + 1] = stride << 16;
        ext[byte_off / 4 + 2] = count;
        ext[byte_off / 4 + 3] = kFloat4Format;
    };
    vsharp(0x240, 0xb0, records);  // buffer 9: shading records
    vsharp(0x250, 0x50, records);  // buffer 10: cull records
    // Buffers 11 (0x60-byte volumes, count cb0+220), 12 and 15 (shadowed
    // lights): not ported yet, empty.
    vsharp(0x260, 0x60, 0);
    vsharp(0x270, 0x10, 0);
    vsharp(0x280, 0x10, 0);
    vsharp(0x290, 4, (1 << 20) / 4);
    vsharp(0x2a0, 16, lights::kCb0Bytes / 16);
    UpdateBuffer(light_ext_.Get(), ext.data(), sizeof(ext));
    std::array<std::uint32_t, 16> user{};
    UpdateBuffer(cs_user_.Get(), user.data(), sizeof(user));

    // T# API slot -> view. Reversed: 0 depth, 2 albedo (MRT0), 3 normal
    // (MRT1), 4 material (MRT2), 5 baked ambient (MRT4). Placeholders (what
    // the game binds, from 0x16ac40): 8 = colour 0 of the depth's render
    // target set, added to the result (black); 1 = the depth's stencil
    // (black); 19 = the sun shadow mask, 20 = render-target set 10 colour 0
    // (white = fully lit); 6/7 (white); 14 = BRDF LUT (1, 0); 13/16/17/18
    // probe and shadow arrays (black).
    auto texture_for = [&](int slot) -> ID3D11ShaderResourceView* {
        switch (slot) {
        case 0: return depth_srv_.Get();
        case 2: return rt_srv_[0].Get();
        case 3: return rt_srv_[1].Get();
        case 4: return rt_srv_[2].Get();
        case 5: return rt_srv_[4].Get();
        case 8: return black_.Get();  // light accumulated by earlier passes: PLACEHOLDER (black)
        case 1: return black_.Get();
        case 14: return lut_.Get();
        case 19: return shadow_valid_ ? mask_srv_.Get() : white_.Get();  // sun shadow mask R[9]
        case 6: case 7: return white_.Get();
        case 20: return white_array_.Get();
        default: return black_array_.Get();
        }
    };
    std::vector<ID3D11ShaderResourceView*> srvs;
    std::vector<ID3D11SamplerState*> samplers;
    ID3D11UnorderedAccessView* uavs[4] = {light_list_uav_.Get(), lit_uav_[1].Get(), lit_uav_[0].Get(), lit_uav_[2].Get()};
    for (const auto& b : s->bindings) {
        if (b.kind == "sampler" || b.kind == "sampler_cmp") {
            if (samplers.size() <= static_cast<std::size_t>(b.reg)) samplers.resize(b.reg + 1, nullptr);
            samplers[b.reg] = clamp_.Get();
            continue;
        }
        if (b.kind == "uav" || b.kind == "rwraw") continue;  // fixed registers u0..u3 above
        if (srvs.size() <= static_cast<std::size_t>(b.reg)) srvs.resize(b.reg + 1, nullptr);
        ID3D11ShaderResourceView* view = zero_srv_.Get();
        const Usage* u = nullptr;
        for (const auto& x : s->usage)
            if (x.loc == b.loc) u = &x;
        if (b.kind == "texture") {
            view = u ? texture_for(u->slot) : (b.array ? black_array_.Get() : black_.Get());
            if (b.array && view != white_array_.Get() && view != black_array_.Get()) view = black_array_.Get();
        } else if (b.loc == 12 || b.loc < 0) {
            view = light_ext_srv_.Get();  // the descriptor table itself
        } else if (u && u->type == kConstantBuffer) {
            view = light_cb_srv_.Get();
        } else if (u && b.kind == "raw" && u->slot == 9) {
            view = light_full_srv_.Get();
        } else if (u && b.kind == "raw" && u->slot == 10) {
            view = light_cull_srv_.Get();
        }
        srvs[b.reg] = view;
    }
    context->CSSetShader(s->cs.Get(), nullptr, 0);
    ID3D11Buffer* cbs[] = {cs_user_.Get()};
    context->CSSetConstantBuffers(0, 1, cbs);
    if (!srvs.empty()) context->CSSetShaderResources(0, static_cast<UINT>(srvs.size()), srvs.data());
    if (!samplers.empty()) context->CSSetSamplers(0, static_cast<UINT>(samplers.size()), samplers.data());
    // The CS writes only geometry pixels (depth != 0); clear so sky pixels
    // don't keep earlier frames (the game's sky pass covers them later).
    const float clear[4] = {};
    for (int i = 0; i < 3; ++i)
        if (i != 0 || !sky_drawn_) context->ClearUnorderedAccessViewFloat(lit_uav_[i].Get(), clear);
    sky_drawn_ = false;
    context->CSSetUnorderedAccessViews(0, 4, uavs, nullptr);
    context->Dispatch((width_ + s->threads[0] - 1) / s->threads[0], (height_ + s->threads[1] - 1) / s->threads[1], 1);
    // Release everything the next frame writes or presents.
    std::vector<ID3D11ShaderResourceView*> none(srvs.size(), nullptr);
    if (!none.empty()) context->CSSetShaderResources(0, static_cast<UINT>(none.size()), none.data());
    ID3D11UnorderedAccessView* no_uav[4] = {};
    context->CSSetUnorderedAccessViews(0, 4, no_uav, nullptr);
    lit_valid_ = true;
    // Debug aid: INFAMOUS_LIGHTING_DEBUG=<file> logs output statistics once,
    // on the 60th lighting pass (textures stream in over the first frames;
    // INFAMOUS_LIGHTING_DEBUG_SECONDS=<s> also waits that long, e.g. for
    // world tiles to stream in).
    static bool logged = false;
    static int passes = 0;
    static const auto first = std::chrono::steady_clock::now();
    static const double wait_s = [] {
        char v[16];
        std::size_t n = 0;
        return getenv_s(&n, v, sizeof(v), "INFAMOUS_LIGHTING_DEBUG_SECONDS") == 0 && n > 1 ? std::atof(v) : 0.0;
    }();
    char path[260];
    std::size_t plen = 0;
    if (!logged && ++passes >= 60 &&
        std::chrono::duration<double>(std::chrono::steady_clock::now() - first).count() >= wait_s && getenv_s(&plen, path, sizeof(path), "INFAMOUS_LIGHTING_DEBUG") == 0 && plen > 1) {
        logged = true;
        std::ofstream log(path);
        auto stats = [&](ID3D11Texture2D* tex, const char* name) {
            D3D11_TEXTURE2D_DESC d{};
            tex->GetDesc(&d);
            d.Usage = D3D11_USAGE_STAGING;
            d.BindFlags = 0;
            d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            d.MiscFlags = 0;
            ComPtr<ID3D11Texture2D> staging;
            if (FAILED(device_->CreateTexture2D(&d, nullptr, staging.GetAddressOf()))) return;
            context->CopyResource(staging.Get(), tex);
            D3D11_MAPPED_SUBRESOURCE m{};
            if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) return;
            std::size_t nonzero[4] = {}, nan[4] = {}, total = 0;
            float maxv[4] = {};
            const bool f16 = d.Format == DXGI_FORMAT_R16G16B16A16_FLOAT;
            const int channels = f16 ? 4 : d.Format == DXGI_FORMAT_R16_FLOAT ? 0 : 1;  // R16: raw dump only
            for (UINT y = 0; y < d.Height; y += 4)
                for (UINT x = 0; x < d.Width; x += 4) {
                    const auto* row = static_cast<const std::uint8_t*>(m.pData) + y * m.RowPitch;
                    ++total;
                    for (int c = 0; c < channels; ++c) {
                        float v = 0;
                        if (f16) {
                            std::uint16_t h;
                            std::memcpy(&h, row + x * 8 + 2 * c, 2);
                            const std::uint32_t e = (h >> 10) & 31, f = h & 1023;
                            v = e == 31 ? (f ? NAN : INFINITY)
                                        : std::ldexp(static_cast<float>(e ? (f | 1024) : f), static_cast<int>(e ? e : 1) - 25);
                            if (h & 0x8000) v = -v;
                        } else {
                            std::memcpy(&v, row + x * 4, 4);
                        }
                        if (v != v) ++nan[c];
                        else if (v != 0) { ++nonzero[c]; maxv[c] = std::max(maxv[c], std::abs(v)); }
                    }
                }
            // Raw copy next to the log: u32 width, height, row pitch, then the rows.
            std::ofstream raw(std::string(path) + "." + name + ".bin", std::ios::binary);
            const std::uint32_t head[3] = {d.Width, d.Height, m.RowPitch};
            raw.write(reinterpret_cast<const char*>(head), sizeof(head));
            raw.write(static_cast<const char*>(m.pData), std::streamsize{m.RowPitch} * d.Height);
            context->Unmap(staging.Get(), 0);
            log << name << ": samples " << total;
            for (int c = 0; c < channels; ++c)
                log << " | c" << c << " nonzero " << nonzero[c] << " nan " << nan[c] << " max " << maxv[c];
            log << "\n";        };
        stats(depth_tex_.Get(), "depth");
        for (int i = 0; i < kTargets; ++i) stats(rt_tex_[i].Get(), ("mrt" + std::to_string(i)).c_str());
        for (int i = 0; i < 3; ++i) stats(lit_tex_[i].Get(), ("lit" + std::to_string(i)).c_str());
        if (shadow_valid_ && mask_tex_) stats(mask_tex_.Get(), "mask");  // R16_FLOAT: use the raw dump
        if (bloom_[0].tex[0]) stats(bloom_[0].tex[0].Get(), "bloom0");  // previous frame's bloom
        if (bloom_[1].tex[0]) stats(bloom_[1].tex[0].Get(), "bloom1");
    }
    return true;
}

GameShaderRenderer::DrawClass GameShaderRenderer::Classify(const xpps::DrawRecord& record) {
    return current_ ? Classify(*current_, record) : DrawClass::kNoShader;
}

GameShaderRenderer::DrawClass GameShaderRenderer::Classify(PackGpu& gpu, const xpps::DrawRecord& record) {
    const auto mat = gpu.materials.find(record.material);
    if (mat == gpu.materials.end()) return DrawClass::kNoShader;
    const Shader* ps = GetShader(mat->second.ps);
    if (!ps || !ps->ps) return DrawClass::kNoShader;
    // Forward-lit materials export lit colour plus one more target (PS
    // COL_FORMAT 0x44) and sample the shadow maps and light lists.
    if (ps->targets == 2) return DrawClass::kForward;
    // Decals: texture slots past the material's own textures that are
    // engine G-buffer copies (always slots 18-21, always read with Load at
    // the pixel; 175 of 175 such materials in c17/c24/c31/c32/c37).
    std::vector<int> slots;
    for (const auto& u : ps->usage)
        if (u.type == kResource && u.flags == 3) slots.push_back(u.slot);
    std::sort(slots.begin(), slots.end());
    for (std::size_t i = record.textures.size(); i < slots.size(); ++i)
        if (slots[i] >= kDecalCopySlot && slots[i] < kDecalCopySlot + kDecalCopies) return DrawClass::kDecal;
    return DrawClass::kGBuffer;
}

void GameShaderRenderer::BeginDecals(ID3D11DeviceContext* context) {
    for (int i = 0; i < kDecalCopies; ++i)
        if (decal_copy_tex_[i] && rt_tex_[i]) context->CopyResource(decal_copy_tex_[i].Get(), rt_tex_[i].Get());
    decal_pass_ = true;
    // Debug aid (INFAMOUS_DECAL_QUERY=1): samples the decal pass writes,
    // printed to the debugger output by EndDecals.
    static const bool query = [] {
        char v[4];
        std::size_t n = 0;
        return getenv_s(&n, v, sizeof(v), "INFAMOUS_DECAL_QUERY") == 0 && n > 1;
    }();
    if (query) {
        D3D11_QUERY_DESC q{D3D11_QUERY_OCCLUSION, 0};
        decal_query_.Reset();
        if (SUCCEEDED(device_->CreateQuery(&q, decal_query_.GetAddressOf()))) context->Begin(decal_query_.Get());
    }
}

void GameShaderRenderer::EndDecals(ID3D11DeviceContext* context) {
    context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
    decal_pass_ = false;
    if (!decal_query_) return;
    context->End(decal_query_.Get());
    UINT64 samples = 0;
    while (context->GetData(decal_query_.Get(), &samples, sizeof(samples), 0) == S_FALSE) {}
    char line[96];
    sprintf_s(line, "decal pass: %d draws, %llu samples\n", stats_.decals, samples);
    OutputDebugStringA(line);
    std::ofstream("decal_query.txt", std::ios::app) << line;
    decal_query_.Reset();
}

void GameShaderRenderer::BeginFrame(ID3D11DeviceContext* context) {
    stats_ = {};
    decal_pass_ = false;
    ID3D11ShaderResourceView* none[128] = {};
    context->PSSetShaderResources(0, 128, none);
    ID3D11RenderTargetView* targets[kTargets];
    for (int i = 0; i < kTargets; ++i) {
        targets[i] = rtv_[i].Get();
        const float clear[4] = {0, 0, 0, 0};
        context->ClearRenderTargetView(rtv_[i].Get(), clear);
    }
    context->ClearDepthStencilView(dsv_.Get(), D3D11_CLEAR_DEPTH, 0.0f, 0);
    context->OMSetRenderTargets(kTargets, targets, dsv_.Get());
    const D3D11_VIEWPORT vp{0, 0, static_cast<float>(width_), static_cast<float>(height_), 0, 1};
    context->RSSetViewports(1, &vp);
    context->RSSetState(raster_.Get());
    context->OMSetDepthStencilState(depth_.Get(), 0);
    context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
    context->IASetInputLayout(nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
}

bool GameShaderRenderer::Draw(ID3D11DeviceContext* context, const xpps::Pack& pack, const xpps::DrawRecord& record,
                              const std::array<std::array<float, 4>, 4>& position_rows,
                              const std::array<std::array<float, 3>, 4>& world_rows,
                              const std::array<std::array<float, 3>, 3>& normal_rows, std::uint32_t probe_base,
                              TextureLibrary* textures) {
    if (!current_) return false;
    return Draw(context, *current_, pack, record, position_rows, world_rows, normal_rows, probe_base, textures);
}

bool GameShaderRenderer::Draw(ID3D11DeviceContext* context, PackGpu& gpu, const xpps::Pack& pack,
                              const xpps::DrawRecord& record,
                              const std::array<std::array<float, 4>, 4>& position_rows,
                              const std::array<std::array<float, 3>, 4>& world_rows,
                              const std::array<std::array<float, 3>, 3>& normal_rows, std::uint32_t probe_base,
                              TextureLibrary* textures) {
    const bool probes = probe_base != kNoProbes && !gpu.probe_slots.empty();
    const auto mat = gpu.materials.find(record.material);
    if (mat == gpu.materials.end()) {
        ++stats_.no_shader;
        return false;
    }
    const Shader* vs = GetShader(mat->second.vs);
    const Shader* ps = GetShader(mat->second.ps);
    if (!vs || !ps || !vs->vs || !ps->ps) {
        ++stats_.no_shader;
        return false;
    }
    // Engine inputs provided so far: the per-instance record and the
    // material constants (cb13). Others are zero-bound and counted.
    for (const auto& u : vs->usage) {
        const bool known = u.type == kExtTable || u.type == 0x17 ||
                           (u.type == kResource && u.flags == 0 && IsInstanceSlot(u.slot)) ||
                           (u.type == kResource && u.flags == 0 && probes && gpu.probe_slots.count(u.slot)) ||
                           (u.type == kConstantBuffer && u.slot == kMaterialCbSlot);
        if (!known) {
            ++stats_.unsupported_inputs;
            break;
        }
    }
    // Instance record in the layout the vertex shaders read.
    std::array<float, kInstanceBytes / 4> instance{};
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c) instance[3 * r + c] = normal_rows[r][c];
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) instance[9 + 4 * r + c] = position_rows[r][c];
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 3; ++c) instance[25 + 4 * r + c] = world_rows[r][c];
    const std::uint32_t probe_fields[3] = {probes ? 0u : 0xFFFFu, 0u, probes ? probe_base : 0u};
    std::memcpy(&instance[45], probe_fields, sizeof(probe_fields));  // bytes 180/184/188
    UpdateBuffer(instance_.Get(), instance.data(), sizeof(instance));
    DrawRecordWith(context, gpu, pack, record, *vs, *ps, probes, instance_srv_.Get(), textures);
    ++stats_.drawn;
    if (decal_pass_) ++stats_.decals;
    return true;
}

bool GameShaderRenderer::DrawShadow(ID3D11DeviceContext* context, const xpps::Pack& pack,
                                    const xpps::DrawRecord& record,
                                    const std::array<std::array<float, 4>, 4>& shadow_rows, TextureLibrary* textures) {
    return current_ && DrawShadow(context, *current_, pack, record, shadow_rows, textures);
}

bool GameShaderRenderer::DrawShadow(ID3D11DeviceContext* context, PackGpu& gpu, const xpps::Pack& pack,
                                    const xpps::DrawRecord& record,
                                    const std::array<std::array<float, 4>, 4>& shadow_rows, TextureLibrary* textures) {
    const auto mat = gpu.materials.find(record.material);
    if (mat == gpu.materials.end() || mat->second.shadow_vs.empty()) return false;
    const Shader* vs = GetShader(mat->second.shadow_vs);
    const Shader* ps = GetShader(mat->second.shadow_ps);
    if (!vs || !ps || !vs->vs || !ps->ps) return false;
    // The shadow passes' instance record (VS buffers 0x11 / 0x1a): position
    // rows to the cascade's clip space at 0/16/32/48, the UV offset at 64.
    std::array<float, kInstanceBytes / 4> instance{};
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) instance[4 * r + c] = shadow_rows[r][c];
    UpdateBuffer(shadow_instance_.Get(), instance.data(), sizeof(instance));
    DrawRecordWith(context, gpu, pack, record, *vs, *ps, false, shadow_instance_srv_.Get(), textures);
    return true;
}

void GameShaderRenderer::DrawRecordWith(ID3D11DeviceContext* context, PackGpu& gpu, const xpps::Pack& pack,
                                        const xpps::DrawRecord& record, const Shader& vs_shader,
                                        const Shader& ps_shader, bool probes, ID3D11ShaderResourceView* instance_view,
                                        TextureLibrary* textures) {
    const Shader* vs = &vs_shader;
    const Shader* ps = &ps_shader;
    auto get32 = [&](std::uint64_t at) {
        std::uint32_t v = 0;
        if (at + 4 <= pack.data_size) std::memcpy(&v, pack.raw.data() + pack.data_start + at, 4);
        return v;
    };
    // Material constant buffer V# (material +0x50).
    std::array<std::uint32_t, 4> material_vsharp{};
    for (int i = 0; i < 4; ++i) material_vsharp[i] = get32(record.material + 0x50 + 4 * i);
    const std::uint64_t mat_base = material_vsharp[0] | (std::uint64_t{material_vsharp[1] & 0xFFF} << 32);
    const std::uint32_t mat_stride = (material_vsharp[1] >> 16) & 0x3FFF;
    const std::uint64_t mat_size = std::uint64_t{material_vsharp[2]} * std::max(mat_stride, 1u);

    // Vertex stream V#s (b1).
    std::array<std::uint32_t, 64> vsharp{};
    for (std::uint32_t k = 0; k < std::min(record.stream_count, 16u); ++k)
        for (int i = 0; i < 4; ++i) vsharp[4 * k + i] = get32(record.vsharps + 16 * k + i * 4);
    UpdateBuffer(vsharp_.Get(), vsharp.data(), sizeof(vsharp));

    auto prepare = [&](const Shader& s, ID3D11Buffer* user_cb, ID3D11Buffer* ext, ID3D11ShaderResourceView* ext_srv,
                       std::vector<ID3D11ShaderResourceView*>& srvs, std::vector<ID3D11SamplerState*>& samplers) {
        std::array<std::uint32_t, 16> user{};
        std::array<std::uint32_t, kExtDwords> table{};
        auto put = [&](int loc, const std::array<std::uint32_t, 4>& words) {
            for (int i = 0; i < 4; ++i) {
                const int at = loc + i;
                if (at < 16) user[at] = words[i];
                else if (at - 16 < static_cast<int>(kExtDwords)) table[at - 16] = words[i];
            }
        };
        std::vector<int> texture_slots;
        for (const auto& u : s.usage) {
            if (u.type == kResource && u.flags == 3) texture_slots.push_back(u.slot);
            if ((u.type == kResource && u.flags == 0) || u.type == kConstantBuffer) {
                if (u.type == kConstantBuffer && u.slot == kMaterialCbSlot) {
                    put(u.loc, material_vsharp);
                } else if (u.type == kResource && IsInstanceSlot(u.slot) && s.vertex) {
                    put(u.loc, {0u, kInstanceBytes << 16, 1u, kFloat4Format});
                } else if (u.type == kResource && s.vertex && probes && gpu.probe_slots.count(u.slot)) {
                    put(u.loc, gpu.probe_slots.at(u.slot).vsharp);
                } else {
                    put(u.loc, {0u, 16u << 16, kZeroBytes / 16, kFloat4Format});
                    ++stats_.zero_bound;
                }
            }
        }
        std::sort(texture_slots.begin(), texture_slots.end());
        UpdateBuffer(user_cb, user.data(), sizeof(user));
        UpdateBuffer(ext, table.data(), sizeof(table));
        auto usage_at = [&](int loc) -> const Usage* {
            for (const auto& u : s.usage)
                if (u.loc == loc) return &u;
            return nullptr;
        };
        for (const auto& b : s.bindings) {
            if (b.kind == "sampler" || b.kind == "sampler_cmp") {
                if (samplers.size() <= static_cast<std::size_t>(b.reg)) samplers.resize(b.reg + 1, nullptr);
                samplers[b.reg] = b.kind == "sampler" ? sampler_.Get() : sampler_cmp_.Get();
                continue;
            }
            if (srvs.size() <= static_cast<std::size_t>(b.reg)) srvs.resize(b.reg + 1, nullptr);
            ID3D11ShaderResourceView* view = zero_srv_.Get();
            const Usage* u = b.loc >= 0 ? usage_at(b.loc) : nullptr;
            if (b.kind == "texture") {
                view = b.array ? nullptr : white_.Get();
                if (u && !b.array) {
                    // Material texture i -> the i-th texture slot the shader uses.
                    const auto rank = std::find(texture_slots.begin(), texture_slots.end(), u->slot) -
                                      texture_slots.begin();
                    if (rank < static_cast<std::ptrdiff_t>(record.textures.size()) && textures) {
                        if (auto* t = textures->Get(device_, record.textures[rank])) view = t;
                    } else if (decal_pass_ && !s.vertex && u->slot >= kDecalCopySlot &&
                               u->slot < kDecalCopySlot + kDecalCopies) {
                        view = decal_copy_srv_[u->slot - kDecalCopySlot].Get();  // MRT0-3 copy
                    }
                }
            } else if (b.loc >= kVertexLoc) {
                const std::uint32_t k = b.loc - kVertexLoc;
                const std::uint64_t at = record.vsharps + 16ull * k;
                const std::uint64_t base = get32(at) | (std::uint64_t{get32(at + 4) & 0xFFF} << 32);
                const std::uint32_t stride = (get32(at + 4) >> 16) & 0x3FFF, count = get32(at + 8);
                view = PackRange(gpu, base, std::uint64_t{stride} * count);
            } else if (u && u->type == kExtTable) {
                view = ext_srv;
            } else if (u && u->type == kConstantBuffer && u->slot == kMaterialCbSlot) {
                view = PackRange(gpu, mat_base, mat_size);
            } else if (u && u->type == kResource && IsInstanceSlot(u->slot) && s.vertex) {
                view = instance_view;
            } else if (u && u->type == kResource && s.vertex && probes && gpu.probe_slots.count(u->slot)) {
                view = gpu.probe_slots.at(u->slot).view;
            }
            srvs[b.reg] = view;
        }
    };
    std::vector<ID3D11ShaderResourceView*> vs_srv, ps_srv;
    std::vector<ID3D11SamplerState*> vs_smp, ps_smp;
    prepare(*vs, vs_user_.Get(), vs_ext_.Get(), vs_ext_srv_.Get(), vs_srv, vs_smp);
    prepare(*ps, ps_user_.Get(), ps_ext_.Get(), ps_ext_srv_.Get(), ps_srv, ps_smp);

    if (decal_pass_) {
        // A decal PS blends in the shader: it reads MRT0 rgb (slot 18), the
        // MRT1 xy normal (19) and MRT2 zw (20) at its pixel and exports the
        // blended values, with constant zeros in every other channel (MRT1
        // zw, MRT2 xy, all of MRT3). Those zeros never reach the G-buffer in
        // the game (decals would black out the lighting otherwise), so only
        // the channels a decal blends are written.
        int reads = 0;
        std::vector<int> slots;
        for (const auto& u : ps->usage)
            if (u.type == kResource && u.flags == 3) slots.push_back(u.slot);
        std::sort(slots.begin(), slots.end());
        for (std::size_t i = record.textures.size(); i < slots.size(); ++i)
            if (slots[i] >= kDecalCopySlot && slots[i] < kDecalCopySlot + 3) reads |= 1 << (slots[i] - kDecalCopySlot);
        auto& state = decal_blend_[reads];
        if (!state) {
            D3D11_BLEND_DESC bd{};
            bd.IndependentBlendEnable = TRUE;
            for (auto& rt : bd.RenderTarget) {
                rt.SrcBlend = rt.SrcBlendAlpha = D3D11_BLEND_ONE;
                rt.DestBlend = rt.DestBlendAlpha = D3D11_BLEND_ZERO;
                rt.BlendOp = rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
                rt.RenderTargetWriteMask = 0;
            }
            if (reads & 1) bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED |
                                                                      D3D11_COLOR_WRITE_ENABLE_GREEN |
                                                                      D3D11_COLOR_WRITE_ENABLE_BLUE;
            if (reads & 2) bd.RenderTarget[1].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED |
                                                                      D3D11_COLOR_WRITE_ENABLE_GREEN;
            if (reads & 4) bd.RenderTarget[2].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_BLUE |
                                                                      D3D11_COLOR_WRITE_ENABLE_ALPHA;
            device_->CreateBlendState(&bd, state.GetAddressOf());
        }
        context->OMSetBlendState(state.Get(), nullptr, 0xFFFFFFFFu);
    }

    context->VSSetShader(vs->vs.Get(), nullptr, 0);
    context->PSSetShader(ps->ps.Get(), nullptr, 0);
    ID3D11Buffer* vs_cbs[] = {vs_user_.Get(), vsharp_.Get()};
    context->VSSetConstantBuffers(0, 2, vs_cbs);
    ID3D11Buffer* ps_cbs[] = {ps_user_.Get()};
    context->PSSetConstantBuffers(0, 1, ps_cbs);
    if (!vs_srv.empty()) context->VSSetShaderResources(0, static_cast<UINT>(vs_srv.size()), vs_srv.data());
    if (!ps_srv.empty()) context->PSSetShaderResources(0, static_cast<UINT>(ps_srv.size()), ps_srv.data());
    if (!vs_smp.empty()) context->VSSetSamplers(0, static_cast<UINT>(vs_smp.size()), vs_smp.data());
    if (!ps_smp.empty()) context->PSSetSamplers(0, static_cast<UINT>(ps_smp.size()), ps_smp.data());
    context->IASetIndexBuffer(gpu.buffer.Get(), DXGI_FORMAT_R16_UINT, static_cast<UINT>(record.index_buffer));
    context->DrawIndexed(record.index_count, 0, 0);
}

void GameShaderRenderer::Present(ID3D11DeviceContext* context, ID3D11RenderTargetView* target,
                                 const D3D11_VIEWPORT& viewport, int index, float exposure) {
    const bool lit = index >= kTargets && lit_valid_;
    if (lit && index == kLitView && tonemap_available()) {
        DrawTonemap(context, target, viewport);
        return;
    }
    struct { std::uint32_t mode; float exposure; std::uint32_t pad[2]; } blit{lit ? 1u : 0u, exposure, {}};
    UpdateBuffer(blit_cb_.Get(), &blit, sizeof(blit));
    context->PSSetConstantBuffers(0, 1, blit_cb_.GetAddressOf());
    context->OMSetRenderTargets(1, &target, nullptr);
    context->RSSetViewports(1, &viewport);
    context->OMSetDepthStencilState(nullptr, 0);
    context->IASetInputLayout(nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->VSSetShader(blit_vs_.Get(), nullptr, 0);
    context->PSSetShader(blit_ps_.Get(), nullptr, 0);
    // 5 = HLSL uav2 / UAV0 (final: lighting + T#8, lit_[0] on u2),
    // 6 = uav1 / UAV2 (lit_[1] on u1), 7 = uav3, the extra copy (u3).
    static constexpr int kLitOrder[3] = {0, 1, 2};
    ID3D11ShaderResourceView* srv = lit ? lit_srv_[kLitOrder[std::clamp(index - kTargets, 0, 2)]].Get()
                                        : rt_srv_[std::clamp(index, 0, kTargets - 1)].Get();
    context->PSSetShaderResources(0, 1, &srv);
    context->Draw(3, 0);
    ID3D11ShaderResourceView* none = nullptr;
    context->PSSetShaderResources(0, 1, &none);
}

void GameShaderRenderer::BindByLocation(const Shader& s, const std::map<int, ID3D11ShaderResourceView*>& views,
                                        ID3D11SamplerState* sampler, std::vector<ID3D11ShaderResourceView*>& srvs,
                                        std::vector<ID3D11SamplerState*>& samplers,
                                        const std::map<int, ID3D11SamplerState*>* samplers_by_location) {
    for (const auto& b : s.bindings) {
        if (b.kind == "sampler" || b.kind == "sampler_cmp") {
            if (samplers.size() <= static_cast<std::size_t>(b.reg)) samplers.resize(b.reg + 1, nullptr);
            samplers[b.reg] = sampler;
            if (samplers_by_location) {
                const auto it = samplers_by_location->find(b.loc);
                if (it != samplers_by_location->end()) samplers[b.reg] = it->second;
            }
            continue;
        }
        if (b.kind == "uav" || b.kind == "rwraw") continue;  // bound by the caller
        if (srvs.size() <= static_cast<std::size_t>(b.reg)) srvs.resize(b.reg + 1, nullptr);
        const auto it = views.find(b.loc);
        srvs[b.reg] = it != views.end()     ? it->second
                      : b.kind == "texture" ? (b.array ? black_array_.Get() : black_.Get())
                                            : zero_srv_.Get();
    }
}

void GameShaderRenderer::UpdateExposure(ID3D11DeviceContext* context, const ExposureSettings& e, float dt) {
    // 0x195370: base = 2^(EXPOSURE + 10 + G[0x1b8]), G[0x1b8] = 0 (0x1bc430).
    base_exposure_ = std::exp2(e.exposure + 10.0f);

    // 0x171610: sum the tiles of the previous metering pass (the game skips
    // its first two), exp() of the sum is the weighted geometric mean.
    const int cur = metered_ & 1, prev = cur ^ 1;
    bool measured = false;
    float mean = 0.0f;
    if (metered_ >= 2 && lum_tiles_[prev]) {
        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(context->Map(lum_staging_[prev].Get(), 0, D3D11_MAP_READ, 0, &m))) {
            const auto* tiles = static_cast<const float*>(m.pData);
            float sum = 0.0f;
            for (UINT i = 0; i < lum_tiles_[prev]; ++i) sum += tiles[i];
            context->Unmap(lum_staging_[prev].Get(), 0);
            mean = std::exp(sum);
            measured = std::isfinite(mean);
        }
    }

    // 0x1713e0: meter this frame's lit scene (T#0) with the base exposure.
    const Shader* s = GetShader("luminance");
    if (s && s->cs && lit_valid_ && lum_uav_[cur] && width_ && height_) {
        const UINT tx = (width_ - 1 + 0x80) >> 7, ty = (height_ - 1 + 0x48) / 0x48;  // as 0x171610
        struct {
            float weights[4], exposed[4];
            std::int32_t width, height;
            float inv[2], tile[2], area;
            std::uint32_t tiles_x;
        } cb{};
        constexpr float kWeights[4] = {0.3086f, 0.6094f, 0.082f, 0.0f};  // 0x998000
        const float w = static_cast<float>(width_), h = static_cast<float>(height_);
        for (int i = 0; i < 4; ++i) {
            cb.weights[i] = kWeights[i];
            cb.exposed[i] = kWeights[i] * base_exposure_;
        }
        cb.width = static_cast<std::int32_t>(width_);
        cb.height = static_cast<std::int32_t>(height_);
        cb.inv[0] = 1.0f / w;  // 0x998070 = 1
        cb.inv[1] = 1.0f / h;
        cb.tile[0] = 17280.0f / w;  // 0x998074
        cb.tile[1] = 17280.0f / h;
        cb.area = 2073600.0f / (w * h);  // 0x998078
        cb.tiles_x = tx;
        UpdateBuffer(lum_cb_.Get(), &cb, sizeof(cb));
        // Descriptor table: the output buffer's V# (location 24) and the
        // constant block's (28); the CS reads stride and count from them.
        std::array<std::uint32_t, kExtDwords> ext{};
        ext[8 + 1] = 4u << 16;
        ext[8 + 2] = tx * ty;
        ext[8 + 3] = kFloat4Format;
        ext[12 + 1] = 16u << 16;
        ext[12 + 2] = 4;
        ext[12 + 3] = kFloat4Format;
        UpdateBuffer(lum_ext_.Get(), ext.data(), sizeof(ext));
        std::array<std::uint32_t, 16> user{};
        UpdateBuffer(cs_user_.Get(), user.data(), sizeof(user));
        // T#0 = the lit scene; T#1 (a second HDR source, not identified) black.
        std::vector<ID3D11ShaderResourceView*> srvs;
        std::vector<ID3D11SamplerState*> samplers;
        BindByLocation(*s, {{0, lit_srv_[0].Get()}, {16, black_.Get()}, {12, lum_ext_srv_.Get()}, {28, lum_cb_srv_.Get()}},
                       clamp_.Get(), srvs, samplers);
        context->CSSetShader(s->cs.Get(), nullptr, 0);
        context->CSSetConstantBuffers(0, 1, cs_user_.GetAddressOf());
        if (!srvs.empty()) context->CSSetShaderResources(0, static_cast<UINT>(srvs.size()), srvs.data());
        if (!samplers.empty()) context->CSSetSamplers(0, static_cast<UINT>(samplers.size()), samplers.data());
        context->CSSetUnorderedAccessViews(0, 1, lum_uav_[cur].GetAddressOf(), nullptr);
        context->Dispatch(tx, ty, 1);
        std::vector<ID3D11ShaderResourceView*> none(srvs.size(), nullptr);
        if (!none.empty()) context->CSSetShaderResources(0, static_cast<UINT>(none.size()), none.data());
        ID3D11UnorderedAccessView* no_uav = nullptr;
        context->CSSetUnorderedAccessViews(0, 1, &no_uav, nullptr);
        context->CopyResource(lum_staging_[cur].Get(), lum_buffer_[cur].Get());
        lum_tiles_[cur] = tx * ty;
        ++metered_;
    }

    // 0x192df0: 10-frame history of the mean, then adapt.
    if (measured) {
        int next = history_index_ + 1;
        if (next == kHistory) next = 0;
        if (history_count_ != kHistory) ++history_count_;
        else history_sum_ -= history_[next];
        history_sum_ += mean;
        history_[next] = mean;
        history_index_ = next;
    }
    if (!e.adapt) {
        exposure_ = base_exposure_;
        return;
    }
    if (warmup_ > 0) {  // +0x1eb6c: two frames, then the history restarts
        if (--warmup_ == 0) {
            history_count_ = 0;
            history_index_ = -1;
            history_sum_ = 0.0f;
        }
        exposure_ = base_exposure_;
        return;
    }
    if (history_count_ == 0) return;
    const float average = history_sum_ / static_cast<float>(history_count_);
    const float target = std::min(std::max(std::exp2(e.mid_grey) * 0.17f / average, std::exp2(e.adapt_min)),
                                  std::exp2(e.adapt_max));  // 0x999474 = 0.17
    const float rate = e.adapt_speed * dt * (static_cast<float>(history_count_) / kHistory);
    exposure_ += rate * (target * base_exposure_ - exposure_);
}

void GameShaderRenderer::DrawTonemap(ID3D11DeviceContext* context, ID3D11RenderTargetView* target,
                                     const D3D11_VIEWPORT& viewport) {
    const Shader* vs = GetShader("tonemap_vs");
    const Shader* ps = GetShader("tonemap_ps");
    if (!vs || !ps) return;
    // Parameter constants (cb 12) at the dword offsets of the shader's
    // parameter table, valued as 0x1a67d0 computes them. G is the render
    // tuning block with its defaults from 0x1bc430.
    constexpr float kG1a0 = 0.0f, kG1a4 = 0.0f, kG1a8 = 0.0f, kG1ac = 1.0f, kG1b0 = 1.0f, kG1b4 = -2.5f,
                    kG1bc = 0.0f;
    constexpr float kDesaturate = 0.99f;  // 0xda085c
    constexpr float kDistortion = 0.02f;  // 0xda0858
    constexpr float kLutWidth = 4.0f;     // the default LUT (0x1956d0); weathers set none but early_morning
    std::array<float, 64> p{};
    const float pivot = std::exp2(kG1b4) * 0.17f;  // expf(G * ln 2) * 0.17
    p[0] = exposure_;                              // 0xe7f514: the adapted exposure
    p[1] = pivot;
    p[2] = kG1ac;
    p[3] = std::pow(pivot, 1.0f - kG1ac);
    p[4] = kG1b0;
    p[5] = std::pow(pivot, 1.0f - kG1b0);
    p[6] = kG1bc;
    p[7] = 1.0f - kDesaturate;
    p[8] = kDistortion;
    p[10] = 0.0f;  // second LUT weight: no colour-grade volumes (0xe870a0)
    for (int k = 0; k < 2; ++k) {
        p[12 + 2 * k] = (kLutWidth - 1.0f) / kLutWidth;
        p[13 + 2 * k] = 0.5f / kLutWidth;
    }
    p[16] = 2.0f * kG1a0;
    p[17] = 2.0f * kG1a4;
    p[19] = 1.0f / std::max(1e-4f, kG1a8);
    p[18] = -p[19];
    UpdateBuffer(post_params_.Get(), p.data(), sizeof(p));
    // Engine view constants read by the pass: +176 texel size (for the
    // stencil fetch), +184 the dither texture's UV scale.
    std::array<float, 64> view{};
    view[44] = 1.0f / static_cast<float>(width_);
    view[45] = 1.0f / static_cast<float>(height_);
    view[46] = view[47] = 1.0f;
    UpdateBuffer(post_cb0_.Get(), view.data(), sizeof(view));
    std::array<std::uint32_t, kExtDwords> ext{};
    UpdateBuffer(post_ext_.Get(), ext.data(), sizeof(ext));
    // VS: the quad's V# in user SGPRs 0..3; PS descriptors are bound by register.
    const std::array<std::uint32_t, 16> vs_user{0u, 16u << 16, 8u, kFloat4Format};
    UpdateBuffer(vs_user_.Get(), vs_user.data(), sizeof(vs_user));
    const std::array<std::uint32_t, 16> ps_user{};
    UpdateBuffer(ps_user_.Get(), ps_user.data(), sizeof(ps_user));

    // T#8 scene (the final lighting output), T#9 bloom level 0 (RunBloom),
    // T#10 distortion (black: no offset), T#11 dither noise (PLACEHOLDER
    // mid-grey: no offset), T#12/13 colour-grade LUTs, T#14 stencil (black).
    std::vector<ID3D11ShaderResourceView*> vs_srv, ps_srv;
    std::vector<ID3D11SamplerState*> vs_smp, ps_smp;
    BindByLocation(*vs, {{0, post_quad_srv_.Get()}}, clamp_.Get(), vs_srv, vs_smp);
    BindByLocation(*ps,
                   {{0, lit_srv_[0].Get()}, {16, bloom_valid_ ? bloom_[0].srv[0].Get() : black_.Get()}, {24, black_.Get()}, {32, grey_.Get()},
                    {40, identity_lut_.Get()}, {48, identity_lut_.Get()}, {56, black_.Get()},
                    {12, post_ext_srv_.Get()}, {72, post_cb0_srv_.Get()}, {76, post_params_srv_.Get()}},
                   clamp_.Get(), ps_srv, ps_smp);
    context->OMSetRenderTargets(1, &target, nullptr);
    context->RSSetViewports(1, &viewport);
    context->RSSetState(nullptr);
    context->OMSetDepthStencilState(nullptr, 0);
    context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
    context->IASetInputLayout(nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    context->VSSetShader(vs->vs.Get(), nullptr, 0);
    context->PSSetShader(ps->ps.Get(), nullptr, 0);
    context->VSSetConstantBuffers(0, 1, vs_user_.GetAddressOf());
    context->PSSetConstantBuffers(0, 1, ps_user_.GetAddressOf());
    if (!vs_srv.empty()) context->VSSetShaderResources(0, static_cast<UINT>(vs_srv.size()), vs_srv.data());
    if (!ps_srv.empty()) context->PSSetShaderResources(0, static_cast<UINT>(ps_srv.size()), ps_srv.data());
    if (!ps_smp.empty()) context->PSSetSamplers(0, static_cast<UINT>(ps_smp.size()), ps_smp.data());
    context->Draw(4, 0);
    std::vector<ID3D11ShaderResourceView*> none(std::max(vs_srv.size(), ps_srv.size()), nullptr);
    if (!vs_srv.empty()) context->VSSetShaderResources(0, static_cast<UINT>(vs_srv.size()), none.data());
    if (!ps_srv.empty()) context->PSSetShaderResources(0, static_cast<UINT>(ps_srv.size()), none.data());

    // Debug aid (INFAMOUS_LIGHTING_DEBUG=<file>): log the exposure for the
    // first 120 frames to <file>.exposure.txt and write the presented image
    // of frame 90 raw to <file>.final.bin (u32 width, height, pitch, RGBA8 rows;
    // no earlier than INFAMOUS_LIGHTING_DEBUG_SECONDS after the first frame).
    static int frames = 0;
    static bool final_done = false;
    static const auto first = std::chrono::steady_clock::now();
    static const double wait_s = [] {
        char v[16];
        std::size_t n = 0;
        return getenv_s(&n, v, sizeof(v), "INFAMOUS_LIGHTING_DEBUG_SECONDS") == 0 && n > 1 ? std::atof(v) : 0.0;
    }();
    char path[260];
    std::size_t plen = 0;
    if (final_done || getenv_s(&plen, path, sizeof(path), "INFAMOUS_LIGHTING_DEBUG") != 0 || plen <= 1) return;
    if (++frames <= 120) {
        std::ofstream log(std::string(path) + ".exposure.txt", frames == 1 ? std::ios::trunc : std::ios::app);
        const float average = history_count_ ? history_sum_ / static_cast<float>(history_count_) : 0.0f;
        log << "frame " << frames << " base " << base_exposure_ << " history " << history_count_ << " average "
            << average << " exposure " << exposure_ << "\n";
    }
    if (frames < 90 || std::chrono::duration<double>(std::chrono::steady_clock::now() - first).count() < wait_s) return;
    final_done = true;
    ComPtr<ID3D11Resource> res;
    target->GetResource(res.GetAddressOf());
    ComPtr<ID3D11Texture2D> tex;
    if (FAILED(res.As(&tex))) return;
    D3D11_TEXTURE2D_DESC d{};
    tex->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    d.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(device_->CreateTexture2D(&d, nullptr, staging.GetAddressOf()))) return;
    context->CopyResource(staging.Get(), tex.Get());
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) return;
    std::ofstream raw(std::string(path) + ".final.bin", std::ios::binary);
    const std::uint32_t head[3] = {d.Width, d.Height, m.RowPitch};
    raw.write(reinterpret_cast<const char*>(head), sizeof(head));
    raw.write(static_cast<const char*>(m.pData), std::streamsize{m.RowPitch} * d.Height);
    context->Unmap(staging.Get(), 0);
}

bool GameShaderRenderer::LoadSky(const std::wstring& weather) {
    sky_.reset();
    std::ifstream in(cache_ / L"packs" / (L"sky_" + weather + L".sky"));
    if (!in) return false;
    auto sky = std::make_unique<Sky>();
    std::string line;
    while (std::getline(in, line)) {
        std::istringstream row(line);
        std::string key, word;
        row >> key;
        if (key == "vs") {
            row >> sky->vs;
        } else if (key == "ps") {
            row >> sky->ps;
        } else if (key == "textures") {
            while (row >> word) sky->textures.push_back(std::stoull(word, nullptr, 16));
        } else if (key == "material" || key == "params") {
            auto& dst = key == "material" ? sky->material : sky->params;
            while (row >> word) dst.push_back(std::stof(word));
        } else if (key == "kinds") {
            while (row >> word) sky->kinds.push_back(std::stoi(word));
        } else if (key == "sampler") {
            int slot = 0;
            std::array<std::uint32_t, 4> w{};
            row >> slot;
            for (auto& x : w) {
                row >> word;
                x = static_cast<std::uint32_t>(std::stoul(word, nullptr, 16));
            }
            sky->samplers[slot] = GcnSampler(device_, w);
        } else if (key == "param") {
            SkyParam p;
            row >> word >> p.buffer >> p.offset >> p.rows >> p.type;
            sky->table[std::stoull(word, nullptr, 16)] = p;
        }
    }
    if (!GetShader(sky->vs) || !GetShader(sky->ps)) return false;
    sky_ = std::move(sky);
    return true;
}

void GameShaderRenderer::DrawSky(ID3D11DeviceContext* context, const SkyView& view, TextureLibrary* textures) {
    const float black[4] = {};
    if (scene_rtv_) context->ClearRenderTargetView(scene_rtv_.Get(), black);
    const Shader* vs = sky_ ? GetShader(sky_->vs) : nullptr;
    const Shader* ps = sky_ ? GetShader(sky_->ps) : nullptr;
    if (!vs || !ps || !scene_rtv_ || !dsv_) return;

    // The engine block (cb 12 of the sky shader), as 0x46ca80 and the
    // material parameter binder 0x450460 fill it; entries go where the
    // shader's parameter table puts them.
    std::array<float, 64> engine{};
    auto put = [&](std::uint64_t hash, const float* rows, int count) {
        const auto it = sky_->table.find(hash);
        if (it == sky_->table.end() || it->second.buffer != 1) return;
        const SkyParam& p = it->second;
        for (int r = 0; r < std::min(count, p.rows); ++r)
            for (int c = 0; c <= p.type && c < 4; ++c)
                if (p.offset + 4 * r + c < 64) engine[p.offset + 4 * r + c] = rows[4 * r + c];
    };
    // View rays (b819...): rows for clip x, y and the constant (w); z is unused.
    const float rays[16] = {view.rows[0][0], view.rows[0][1], view.rows[0][2], 0, view.rows[1][0], view.rows[1][1],
                            view.rows[1][2], 0, 0, 0, 0, 0, view.rows[2][0], view.rows[2][1], view.rows[2][2], 0};
    put(0xb819d74f88547222ull, rays, 4);
    // Sun basis (36b9...), 0x600d90: v = toward the sun, horizontal (or the
    // default (1, 0.5) without a sun), rows of [v, z x v, z] transposed. The
    // material's extra angles (parameter kind 0xb) are 0 in the packs.
    float vx = -view.sun_dir[0], vy = -view.sun_dir[1];
    float len = std::sqrt(vx * vx + vy * vy);
    if (len <= 0.0f) {
        vx = 1.0f;
        vy = 0.5f;
        len = std::sqrt(1.25f);
    }
    vx /= len;
    vy /= len;
    // 0x600b90: the material's extra rotation A from parameter kind 0xb
    // (yaw p1 = -k[1] about z, then pitch p2 = k[2]); the rows are
    // transpose(A * B), B = [v, z x v, z].
    float k0 = 0.0f, p1 = 0.0f, p2 = 0.0f;
    {
        std::size_t k = 0;
        for (int kind : sky_->kinds) {
            if (kind == 11 && k + 3 <= sky_->params.size()) {
                k0 = sky_->params[k];
                p1 = -sky_->params[k + 1];
                p2 = sky_->params[k + 2];
            }
            k += kind >= 0 && kind < 18 ? std::array<int, 18>{6, 8, 2, 4, 1, 8, 0, 1, 1, 0, 0, 3, 4, 4, 2, 1, 2, 5}[kind] : 0;
        }
    }
    const float c1 = std::cos(p1), s1 = std::sin(p1), c2 = std::cos(p2), s2 = std::sin(p2);
    const float A[3][3] = {{c1 * c2, s1 * c2, s2}, {-s1, c1, 0}, {-c1 * s2, -s1 * s2, c2}};
    const float B[3][3] = {{vx, vy, 0}, {-vy, vx, 0}, {0, 0, 1}};
    float C[3][3] = {};
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j)
            for (int m = 0; m < 3; ++m) C[i][j] += A[i][m] * B[m][j];
    float basis[12] = {};
    for (int k = 0; k < 3; ++k)
        for (int i = 0; i < 3; ++i) basis[4 * k + i] = C[i][k];
    put(0x36b97a8622237611ull, basis, 3);
    // Sun/moon disc scale (9f23...): 0.5 / tan(0.5 * angular size), size =
    // parameter kind 0xb [0] (0x46ca80; the import is taken to be tanf).
    const float disc[4] = {0.5f / std::tan(0.5f * k0)};
    put(0x9f239bea86bc0b9aull, disc, 1);
    const float one[4] = {1.0f};  // G[0xac]
    put(0x55e5cc9620085d30ull, one, 1);
    const float zero[4] = {};  // G[0xb0..0xb8], G[0xc0]; DESAT_SKY_FOR_BAKE only in the bake pass
    put(0x6331a3dc665c7cecull, zero, 1);
    put(0x26ee377da54215a5ull, zero, 1);
    put(0x860c2386e058d6b5ull, zero, 1);
    // Cloud UV transforms (parameter kinds 0xc / 0xd, 0x450460): scale s,
    // scroll (u, v), rotation speed w about z: rows s*R0, -s*R1,
    // (0.5 + t*u, 0.5 + t*v).
    static constexpr int kKindDwords[18] = {6, 8, 2, 4, 1, 8, 0, 1, 1, 0, 0, 3, 4, 4, 2, 1, 2, 5};  // 0xaeadc0
    std::size_t at = 0;
    for (int kind : sky_->kinds) {
        if ((kind == 12 || kind == 13) && at + 4 <= sky_->params.size()) {
            const float s = sky_->params[at], u = sky_->params[at + 1], v = sky_->params[at + 2];
            const float angle = view.time * sky_->params[at + 3];
            const float c = std::cos(angle), sn = std::sin(angle);
            const float m[12] = {s * c, s * sn, 0, 0, s * sn, -s * c, 0, 0, 0.5f + view.time * u, 0.5f + view.time * v, 0, 1};
            put(kind == 12 ? 0xa85641e14fd2c85eull : 0xa85641e14fd2c85full, m, 3);
        }
        at += kind >= 0 && kind < 18 ? kKindDwords[kind] : 0;
    }
    UpdateBuffer(sky_engine_.Get(), engine.data(), sizeof(engine));
    std::array<float, 256> material{};
    std::copy_n(sky_->material.begin(), std::min<std::size_t>(sky_->material.size(), material.size()), material.begin());
    UpdateBuffer(sky_material_.Get(), material.data(), sizeof(material));

    // VS: quad V# in user SGPRs 0..3, the engine block's V# in 4..7.
    const std::array<std::uint32_t, 16> vs_user{0u, 16u << 16, 8u, kFloat4Format, 0u, 16u << 16, 16u, kFloat4Format};
    UpdateBuffer(vs_user_.Get(), vs_user.data(), sizeof(vs_user));
    const std::array<std::uint32_t, 16> ps_user{};
    UpdateBuffer(ps_user_.Get(), ps_user.data(), sizeof(ps_user));
    std::array<std::uint32_t, kExtDwords> ext{};
    UpdateBuffer(post_ext_.Get(), ext.data(), sizeof(ext));
    // PS: material texture i -> the i-th texture slot the shader uses;
    // cb 12 = the engine block, cb 13 = the material constants.
    std::map<int, ID3D11ShaderResourceView*> ps_views{{12, post_ext_srv_.Get()}};
    std::vector<Usage> slots;
    for (const auto& u : ps->usage) {
        if (u.type == kResource && u.flags == 3) slots.push_back(u);
        if (u.type == kConstantBuffer) ps_views[u.loc] = u.slot == 12 ? sky_engine_srv_.Get() : sky_material_srv_.Get();
    }
    std::sort(slots.begin(), slots.end(), [](const Usage& a, const Usage& b) { return a.slot < b.slot; });
    for (std::size_t i = 0; i < slots.size(); ++i) {
        ID3D11ShaderResourceView* t = i < sky_->textures.size() && textures ? textures->Get(device_, sky_->textures[i]) : nullptr;
        ps_views[slots[i].loc] = t ? t : black_.Get();
    }
    std::vector<ID3D11ShaderResourceView*> vs_srv, ps_srv;
    std::vector<ID3D11SamplerState*> vs_smp, ps_smp;
    BindByLocation(*vs, {{0, post_quad_srv_.Get()}, {4, sky_engine_srv_.Get()}}, sampler_.Get(), vs_srv, vs_smp);
    // Samplers: the ones the shader declares, by S# slot -> usage location.
    std::map<int, ID3D11SamplerState*> ps_samplers;
    for (const auto& u : ps->usage)
        if (u.type == kSampler) {
            const auto it = sky_->samplers.find(u.slot);
            if (it != sky_->samplers.end()) ps_samplers[u.loc] = it->second.Get();
        }
    BindByLocation(*ps, ps_views, sampler_.Get(), ps_srv, ps_smp, &ps_samplers);

    D3D11_VIEWPORT viewport{0, 0, static_cast<float>(width_), static_cast<float>(height_), 0, 1};
    context->OMSetRenderTargets(1, scene_rtv_.GetAddressOf(), dsv_.Get());
    context->RSSetViewports(1, &viewport);
    context->RSSetState(raster_.Get());
    context->OMSetDepthStencilState(sky_depth_.Get(), 0);
    context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
    context->IASetInputLayout(nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    context->VSSetShader(vs->vs.Get(), nullptr, 0);
    context->PSSetShader(ps->ps.Get(), nullptr, 0);
    context->VSSetConstantBuffers(0, 1, vs_user_.GetAddressOf());
    context->PSSetConstantBuffers(0, 1, ps_user_.GetAddressOf());
    if (!vs_srv.empty()) context->VSSetShaderResources(0, static_cast<UINT>(vs_srv.size()), vs_srv.data());
    if (!ps_srv.empty()) context->PSSetShaderResources(0, static_cast<UINT>(ps_srv.size()), ps_srv.data());
    if (!ps_smp.empty()) context->PSSetSamplers(0, static_cast<UINT>(ps_smp.size()), ps_smp.data());
    context->Draw(4, 0);
    std::vector<ID3D11ShaderResourceView*> none(std::max(vs_srv.size(), ps_srv.size()), nullptr);
    if (!vs_srv.empty()) context->VSSetShaderResources(0, static_cast<UINT>(vs_srv.size()), none.data());
    if (!ps_srv.empty()) context->PSSetShaderResources(0, static_cast<UINT>(ps_srv.size()), none.data());
    context->OMSetRenderTargets(0, nullptr, nullptr);
    sky_drawn_ = true;
}
void GameShaderRenderer::PutParam(std::array<float, 64>& block, const std::map<std::uint64_t, SkyParam>& table,
                                  std::uint64_t hash, const float* rows, int count) {
    const auto it = table.find(hash);
    if (it == table.end() || it->second.buffer != 1) return;
    const SkyParam& p = it->second;
    for (int r = 0; r < std::min(count, p.rows); ++r)
        for (int c = 0; c <= p.type && c < 4; ++c)
            if (p.offset + 4 * r + c < 64) block[p.offset + 4 * r + c] = rows[4 * r + c];
}

const GameShaderRenderer::PostPass* GameShaderRenderer::GetPost(const std::string& name) {
    auto found = posts_.find(name);
    if (found != posts_.end()) return found->second.ok ? &found->second : nullptr;
    PostPass& pass = posts_[name];
    std::ifstream in(cache_ / L"shaders" / std::filesystem::path(name + ".params"));
    std::string line;
    while (std::getline(in, line)) {
        std::istringstream row(line);
        std::string key, word;
        row >> key;
        if (key == "vs") row >> pass.vs;
        else if (key == "ps") row >> pass.ps;
        else if (key == "param") {
            SkyParam p;
            row >> word >> p.buffer >> p.offset >> p.rows >> p.type;
            pass.table[std::stoull(word, nullptr, 16)] = p;
        } else if (key == "sampler") {
            int slot = 0;
            std::array<std::uint32_t, 4> w{};
            row >> slot;
            for (auto& x : w) {
                row >> word;
                x = static_cast<std::uint32_t>(std::stoul(word, nullptr, 16));
            }
            pass.samplers[slot] = GcnSampler(device_, w);
        }
    }
    pass.ok = !pass.vs.empty() && GetShader(pass.vs) && GetShader(pass.ps);
    return pass.ok ? &pass : nullptr;
}

void GameShaderRenderer::DrawPost(ID3D11DeviceContext* context, const PostPass& pass, ID3D11RenderTargetView* target,
                                  UINT width, UINT height, const std::array<float, 64>& engine,
                                  const std::map<int, ID3D11ShaderResourceView*>& textures) {
    const Shader* vs = GetShader(pass.vs);
    const Shader* ps = GetShader(pass.ps);
    if (!vs || !ps || !target) return;
    UpdateBuffer(post_engine_.Get(), engine.data(), sizeof(engine));
    // VS: the quad's V# (user SGPRs 0..3) and the engine block's (4..7); PS:
    // cb 12 = the engine block, textures by T# slot, samplers by S# slot.
    const std::array<std::uint32_t, 16> vs_user{0u, 16u << 16, 8u, kFloat4Format, 0u, 16u << 16, 16u, kFloat4Format};
    UpdateBuffer(vs_user_.Get(), vs_user.data(), sizeof(vs_user));
    const std::array<std::uint32_t, 16> ps_user{};
    UpdateBuffer(ps_user_.Get(), ps_user.data(), sizeof(ps_user));
    // Descriptor table: the engine block's V# where the shader loads it (its
    // constant-buffer usage), for fetches that read stride/format from it.
    std::array<std::uint32_t, kExtDwords> ext{};
    for (const auto& u : ps->usage)
        if (u.type == kConstantBuffer && u.loc >= 16 && u.loc - 16 + 4 <= static_cast<int>(kExtDwords)) {
            ext[u.loc - 16 + 1] = 16u << 16;
            ext[u.loc - 16 + 2] = 16u;
            ext[u.loc - 16 + 3] = kFloat4Format;
        }
    UpdateBuffer(post_ext_.Get(), ext.data(), sizeof(ext));
    std::map<int, ID3D11ShaderResourceView*> ps_views{{12, post_ext_srv_.Get()}};
    std::map<int, ID3D11SamplerState*> ps_samplers;
    for (const auto& u : ps->usage) {
        if (u.type == kResource && u.flags == 3) {
            const auto it = textures.find(u.slot);
            ps_views[u.loc] = it != textures.end() && it->second ? it->second : black_.Get();
        } else if (u.type == kConstantBuffer) {
            ps_views[u.loc] = post_engine_srv_.Get();
        } else if (u.type == kSampler) {
            const auto it = pass.samplers.find(u.slot);
            if (it != pass.samplers.end()) ps_samplers[u.loc] = it->second.Get();
        }
    }
    std::vector<ID3D11ShaderResourceView*> vs_srv, ps_srv;
    std::vector<ID3D11SamplerState*> vs_smp, ps_smp;
    BindByLocation(*vs, {{0, post_quad_srv_.Get()}, {4, post_engine_srv_.Get()}}, clamp_.Get(), vs_srv, vs_smp);
    BindByLocation(*ps, ps_views, clamp_.Get(), ps_srv, ps_smp, &ps_samplers);
    const D3D11_VIEWPORT viewport{0, 0, static_cast<float>(width), static_cast<float>(height), 0, 1};
    context->OMSetRenderTargets(1, &target, nullptr);
    context->RSSetViewports(1, &viewport);
    context->RSSetState(raster_.Get());
    context->OMSetDepthStencilState(nullptr, 0);
    context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
    context->IASetInputLayout(nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    context->VSSetShader(vs->vs.Get(), nullptr, 0);
    context->PSSetShader(ps->ps.Get(), nullptr, 0);
    context->VSSetConstantBuffers(0, 1, vs_user_.GetAddressOf());
    context->PSSetConstantBuffers(0, 1, ps_user_.GetAddressOf());
    if (!vs_srv.empty()) context->VSSetShaderResources(0, static_cast<UINT>(vs_srv.size()), vs_srv.data());
    if (!ps_srv.empty()) context->PSSetShaderResources(0, static_cast<UINT>(ps_srv.size()), ps_srv.data());
    if (!ps_smp.empty()) context->PSSetSamplers(0, static_cast<UINT>(ps_smp.size()), ps_smp.data());
    context->Draw(4, 0);
    std::vector<ID3D11ShaderResourceView*> none(std::max(vs_srv.size(), ps_srv.size()), nullptr);
    if (!vs_srv.empty()) context->VSSetShaderResources(0, static_cast<UINT>(vs_srv.size()), none.data());
    if (!ps_srv.empty()) context->PSSetShaderResources(0, static_cast<UINT>(ps_srv.size()), none.data());
    context->OMSetRenderTargets(0, nullptr, nullptr);
}

bool GameShaderRenderer::RunBloom(ID3D11DeviceContext* context, const std::array<float, 6>& b) {
    bloom_valid_ = false;
    const PostPass* bright = GetPost("bloom_bright");
    const PostPass* copy = GetPost("bloom_copy");
    const PostPass* blur = GetPost("bloom_blur");
    const PostPass* combine = GetPost("bloom_combine");
    if (!bright || !copy || !blur || !combine || !lit_valid_ || !bloom_[0].rtv[0]) return false;
    const float E = exposure_;  // the adapted exposure (0xe7f514)
    const BloomLevel& l0 = bloom_[0];
    const float vw = static_cast<float>(l0.width), vh = static_cast<float>(l0.height);
    const float sw = static_cast<float>(width_), sh = static_cast<float>(height_);

    // Bright pass (0x1a8830): 4 taps at +-1/4 target texel; 5 threshold
    // vectors from geometry a = (E*SCALE, THRESHOLD/E, TOE/E, 0) to sky
    // b = (E*SCALE_SKY, THRESHOLD_SKY/E, TOE_SKY/E, 1) at 0, 1/4, 1/2, 3/4, 1.
    std::array<float, 64> e{};
    const float taps[16] = {-0.25f / vw, 0.25f / vh, 0, 0, 0.25f / vw, 0.25f / vh, 0, 0,
                            0.25f / vw, -0.25f / vh, 0, 0, -0.25f / vw, -0.25f / vh, 0, 0};
    PutParam(e, bright->table, 0x0f9f0c16ad6e9703ull, taps, 4);
    const float a[4] = {E * b[0], b[2] / E, b[4] / E, 0.0f}, s[4] = {E * b[1], b[3] / E, b[5] / E, 1.0f};
    float thresholds[20];
    for (int k = 0; k < 5; ++k)
        for (int c = 0; c < 4; ++c) thresholds[4 * k + c] = a[c] + (s[c] - a[c]) * (0.25f * static_cast<float>(k));
    PutParam(e, bright->table, 0xa6933ee512908f73ull, thresholds, 5);
    const float scale[4] = {sw / vw, sh / vh}, inv[4] = {1.0f / sw, 1.0f / sh};
    const float norm[4] = {1.0f / (scale[0] * 0.25f * scale[1])};
    PutParam(e, bright->table, 0xf702db7572c3238full, scale, 1);
    PutParam(e, bright->table, 0x0f9f1cb1572af4b7ull, inv, 1);
    PutParam(e, bright->table, 0xf71e960fb5b6c1ceull, norm, 1);
    DrawPost(context, *bright, l0.rtv[0].Get(), l0.width, l0.height, e, {{8, lit_srv_[0].Get()}, {9, depth_srv_.Get()}});

    // 0x192050: per level a separable 7-tap blur (0x191ac0, taps in texels),
    // then a copy down to the next level (0x455f00).
    static constexpr std::uint32_t kWeights[7] = {0x3c95182b, 0x3dda511a, 0x3e918fc5, 0x3eb10cb3,
                                                  0x3e44b5dd, 0x3d4710cb, 0x3b902de0};
    static constexpr float kOffsets[7] = {-5.243f, -3.3267f, -1.4231f, 0.4742f, 2.3737f, 4.283f, 6.0f};  // 0x99944c
    for (int i = 0; i < kBloomLevels; ++i) {
        const BloomLevel& l = bloom_[i];
        for (int axis = 0; axis < 2; ++axis) {
            std::array<float, 64> t{};
            float rows[28];
            for (int k = 0; k < 7; ++k) {
                float w;
                std::memcpy(&w, &kWeights[k], 4);
                rows[4 * k] = axis == 0 ? kOffsets[k] / static_cast<float>(l.width) : 0.0f;
                rows[4 * k + 1] = axis == 1 ? kOffsets[k] / static_cast<float>(l.height) : 0.0f;
                rows[4 * k + 2] = w;
                rows[4 * k + 3] = 0.0f;
            }
            PutParam(t, blur->table, 0x000000fe5fb26d68ull, rows, 7);
            DrawPost(context, *blur, l.rtv[axis == 0 ? 1 : 0].Get(), l.width, l.height, t,
                     {{8, l.srv[axis == 0 ? 0 : 1].Get()}});
        }
        if (i + 1 < kBloomLevels) {
            const BloomLevel& next = bloom_[i + 1];
            DrawPost(context, *copy, next.rtv[0].Get(), next.width, next.height, {}, {{8, l.srv[0].Get()}});
        }
    }

    // Combine (0x1a7d60): levels 1-4 (sizes, weights S+0x310 = 1, strength
    // S[0x30c] = 1, the TIME_OF_DAY defaults) into level 0.
    std::array<float, 64> c{};
    float sizes[16], weights[16] = {1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0};
    for (int k = 0; k < 4; ++k) {
        sizes[4 * k] = static_cast<float>(bloom_[k + 1].width);
        sizes[4 * k + 1] = static_cast<float>(bloom_[k + 1].height);
        sizes[4 * k + 2] = sizes[4 * k + 3] = 0.0f;
    }
    const float strength[4] = {1.0f};
    PutParam(c, combine->table, 0x000000fe5faff8f4ull, sizes, 4);
    PutParam(c, combine->table, 0x0000645bc148aa0aull, weights, 4);
    PutParam(c, combine->table, 0x00279863c8c1ee11ull, strength, 1);
    DrawPost(context, *combine, l0.rtv[0].Get(), l0.width, l0.height, c,
             {{8, bloom_[1].srv[0].Get()}, {9, bloom_[2].srv[0].Get()}, {10, bloom_[3].srv[0].Get()},
              {11, bloom_[4].srv[0].Get()}});
    bloom_valid_ = true;
    return true;
}