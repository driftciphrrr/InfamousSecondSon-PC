#include "textures.h"

#include <algorithm>
#include <fstream>
#include <sstream>
#include <vector>

namespace {

struct FormatInfo {
    DXGI_FORMAT dxgi;
    std::uint32_t elem_bytes;  // bytes per 4x4 block (BC) or per texel
    bool block;
};

// GCN image data formats used for colour textures.
bool Describe(std::uint32_t dfmt, FormatInfo& out) {
    switch (dfmt) {
    case 35: out = {DXGI_FORMAT_BC1_UNORM, 8, true}; return true;
    case 36: out = {DXGI_FORMAT_BC2_UNORM, 16, true}; return true;
    case 37: out = {DXGI_FORMAT_BC3_UNORM, 16, true}; return true;
    case 38: out = {DXGI_FORMAT_BC4_UNORM, 8, true}; return true;
    case 39: out = {DXGI_FORMAT_BC5_UNORM, 16, true}; return true;
    case 40: out = {DXGI_FORMAT_BC6H_UF16, 16, true}; return true;  // HDR (sky panoramas, environment maps)
    case 41: out = {DXGI_FORMAT_BC7_UNORM, 16, true}; return true;
    case 10: out = {DXGI_FORMAT_R8G8B8A8_UNORM, 4, false}; return true;
    default: return false;
    }
}

// Element index inside an 8x8 thin micro tile: bits x0 y0 x1 y1 x2 y2.
std::uint32_t ThinMicroIndex(std::uint32_t x, std::uint32_t y) {
    return (x & 1) | ((y & 1) << 1) | ((x & 2) << 1) | ((y & 2) << 2) | ((x & 4) << 2) | ((y & 4) << 3);
}

}  // namespace

bool TextureLibrary::Load(const std::filesystem::path& index_csv, const std::filesystem::path& cache_dir) {
    cache_ = cache_dir;
    std::ifstream in(index_csv);
    if (!in) return false;
    std::string line;
    std::getline(in, line);  // header
    while (std::getline(in, line)) {
        // hash,file,site,format,width,height,tiling,file_offset,pitch,dfmt,nfmt,last_level
        std::vector<std::string> f;
        std::stringstream row(line);
        for (std::string cell; std::getline(row, cell, ',');) f.push_back(cell);
        if (f.size() < 12) continue;
        Entry e;
        e.file.assign(f[1].begin(), f[1].end());
        e.width = static_cast<std::uint32_t>(std::stoul(f[4]));
        e.height = static_cast<std::uint32_t>(std::stoul(f[5]));
        e.tiling = static_cast<std::uint32_t>(std::stoul(f[6]));
        e.offset = std::stoull(f[7]);
        e.pitch = static_cast<std::uint32_t>(std::stoul(f[8]));
        e.dfmt = static_cast<std::uint32_t>(std::stoul(f[9]));
        e.last_level = static_cast<std::uint32_t>(std::stoul(f[11]));
        const std::uint64_t hash = std::stoull(f[0], nullptr, 16);
        // The same texture appears in several packs (low- and high-res);
        // keep the largest copy.
        auto [it, inserted] = entries_.try_emplace(hash, e);
        if (!inserted && e.width * e.height > it->second.width * it->second.height) it->second = e;
    }
    return !entries_.empty();
}

ID3D11ShaderResourceView* TextureLibrary::Get(ID3D11Device* device, std::uint64_t hash) {
    if (!hash) return nullptr;
    std::lock_guard lock(mutex_);
    if (const auto it = loaded_.find(hash); it != loaded_.end()) return it->second.Get();
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> view;
    if (const auto it = entries_.find(hash); it != entries_.end()) view = Create(device, it->second);
    loaded_[hash] = view;  // cache misses too
    return view.Get();
}

Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> TextureLibrary::Create(ID3D11Device* device, const Entry& e) const {
    FormatInfo fi;
    if (e.tiling != 13 || !Describe(e.dfmt, fi) || e.width == 0 || e.height == 0) return nullptr;
    if (fi.block && (e.width % 4 || e.height % 4)) return nullptr;  // D3D11 needs 4-aligned BC top levels
    // Mip chain: levels are consecutive, each padded to whole 8x8-element
    // micro tiles with pitch max(1, pitch >> level).
    std::vector<std::vector<std::uint8_t>> levels;
    std::vector<D3D11_SUBRESOURCE_DATA> init;
    std::ifstream file(cache_ / e.file, std::ios::binary);
    if (!file) return nullptr;
    file.seekg(static_cast<std::streamoff>(e.offset));
    const std::uint32_t mips = e.last_level + 1;
    for (std::uint32_t l = 0; l < mips; ++l) {
        const std::uint32_t w = std::max(1u, e.width >> l), h = std::max(1u, e.height >> l);
        const std::uint32_t p = std::max(1u, e.pitch >> l);
        if (fi.block && (w < 4 || h < 4) && l > 0) {
            // Stop before levels smaller than one block: keep it simple.
            break;
        }
        const std::uint32_t ew = fi.block ? (w + 3) / 4 : w, eh = fi.block ? (h + 3) / 4 : h;
        const std::uint32_t ep = fi.block ? (p + 3) / 4 : p;
        const std::uint32_t tiles_x = (ep + 7) / 8, tiles_y = (eh + 7) / 8;
        const std::size_t tile_bytes = 64ull * fi.elem_bytes;
        std::vector<std::uint8_t> tiled(tiles_x * tiles_y * tile_bytes);
        if (!file.read(reinterpret_cast<char*>(tiled.data()), static_cast<std::streamsize>(tiled.size()))) {
            if (l == 0) return nullptr;
            break;
        }
        std::vector<std::uint8_t> linear(std::size_t{ew} * eh * fi.elem_bytes);
        for (std::uint32_t y = 0; y < eh; ++y)
            for (std::uint32_t x = 0; x < ew; ++x) {
                const std::size_t src = (std::size_t{y / 8} * tiles_x + x / 8) * tile_bytes +
                                        ThinMicroIndex(x % 8, y % 8) * fi.elem_bytes;
                std::copy_n(tiled.data() + src, fi.elem_bytes, linear.data() + (std::size_t{y} * ew + x) * fi.elem_bytes);
            }
        levels.push_back(std::move(linear));
        init.push_back({levels.back().data(), ew * fi.elem_bytes, 0});
    }
    // Pointers stay valid: `levels` is not resized after this point.
    for (std::size_t i = 0; i < init.size(); ++i) init[i].pSysMem = levels[i].data();
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = e.width;
    desc.Height = e.height;
    desc.MipLevels = static_cast<UINT>(init.size());
    desc.ArraySize = 1;
    desc.Format = fi.dxgi;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
    if (FAILED(device->CreateTexture2D(&desc, init.data(), texture.GetAddressOf()))) return nullptr;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> view;
    if (FAILED(device->CreateShaderResourceView(texture.Get(), nullptr, view.GetAddressOf()))) return nullptr;
    return view;
}
