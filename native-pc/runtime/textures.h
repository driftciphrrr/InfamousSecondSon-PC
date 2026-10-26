#pragma once

// Loads game textures by name hash using data/texture_index.csv (built by
// tools/index_textures.py). Texel data is read straight from the .xpps file,
// de-tiled (GCN tiling index 13, 1D thin micro tiles), and uploaded as a
// native BC1-BC7 or RGBA8 D3D11 texture with its full mip chain.
// Thread-safe: Get() may be called from loader threads.

#include <d3d11.h>
#include <wrl/client.h>

#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <unordered_map>

class TextureLibrary {
public:
    bool Load(const std::filesystem::path& index_csv, const std::filesystem::path& cache_dir);

    // Returns nullptr when the hash is unknown or the format is unsupported.
    // The view stays owned by the library.
    ID3D11ShaderResourceView* Get(ID3D11Device* device, std::uint64_t hash);

    std::size_t size() const { return entries_.size(); }

private:
    struct Entry {
        std::wstring file;
        std::uint64_t offset = 0;
        std::uint32_t width = 0, height = 0, pitch = 0, dfmt = 0, last_level = 0, tiling = 0;
    };

    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> Create(ID3D11Device* device, const Entry& e) const;

    std::filesystem::path cache_;
    std::unordered_map<std::uint64_t, Entry> entries_;
    std::mutex mutex_;
    std::unordered_map<std::uint64_t, Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>> loaded_;
};
