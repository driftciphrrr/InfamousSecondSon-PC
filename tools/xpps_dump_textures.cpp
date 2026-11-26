// SPDX-License-Identifier: GPL-2.0-or-later
// Dumps every block-compressed 2D texture in the game's .xpps archives, named as the texture
// replacer names them (<XXH3-64 of the guest bytes>_<W>x<H>_<format>.dds), without playing.
//   clang-cl /O2 /std:c++20 /EHsc /I externals\xxhash tools\xpps_dump_textures.cpp
//   xpps_dump_textures <art\cache> <out folder> [list.csv]
// A KCAP archive's texture data starts at header u32 +40 and is as laid out in guest memory.
// Each texture record holds its T#, with the offset into that data as the address.
#define XXH_INLINE_ALL
#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <xxhash.h>
namespace fs = std::filesystem;
using u8 = uint8_t; using u32 = uint32_t; using u64 = uint64_t;

static u32 rd(const std::vector<u8>& d, size_t o) { u32 v; std::memcpy(&v, &d[o], 4); return v; }
struct Fmt { const char* name; u32 dxgi; u32 block; };
static Fmt format(u32 dfmt, u32 nfmt) {
    const bool srgb = nfmt == 9, snorm = nfmt == 1;
    if (nfmt != 0 && !srgb && !snorm) return {};
    switch (dfmt) {
    case 35: return srgb ? Fmt{"Bc1RgbaSrgbBlock", 72, 8} : Fmt{"Bc1RgbaUnormBlock", 71, 8};
    case 36: return srgb ? Fmt{"Bc2SrgbBlock", 75, 16} : Fmt{"Bc2UnormBlock", 74, 16};
    case 37: return srgb ? Fmt{"Bc3SrgbBlock", 78, 16} : Fmt{"Bc3UnormBlock", 77, 16};
    case 38: return snorm ? Fmt{"Bc4SnormBlock", 81, 8} : Fmt{"Bc4UnormBlock", 80, 8};
    case 39: return snorm ? Fmt{"Bc5SnormBlock", 84, 16} : Fmt{"Bc5UnormBlock", 83, 16};
    case 41: return srgb ? Fmt{"Bc7SrgbBlock", 99, 16} : Fmt{"Bc7UnormBlock", 98, 16};
    }
    return {};
}
struct Level { u64 offset; u32 pitch; u32 w, h; }; // pitch, w, h in blocks
/// As ComputeImageSize does for Thin1DThin.
static u64 layout(u32 pitch, u32 height, u32 width, u32 levels, u32 bytes, bool pow2, std::vector<Level>& out) {
    u64 size = 0;
    for (u32 m = 0; m < levels; ++m) {
        u32 w = std::max(((pitch >> m) + 3) / 4, 1u), h = std::max(((height >> m) + 3) / 4, 1u);
        if (pow2) { w = std::bit_ceil(w); h = std::bit_ceil(h); }
        u32 pa = (w + 7) & ~7u; const u32 ha = (h + 7) & ~7u;
        while ((u64(pa) * ha * bytes) % 256) pa += 8;
        out.push_back({size, pa, (std::max(width >> m, 1u) + 3) / 4, (std::max(height >> m, 1u) + 3) / 4});
        size += u64(pa) * ha * bytes;
    }
    return size;
}
int main(int argc, char** argv) {
    if (argc < 3) { std::puts("xpps_dump_textures <art\\cache> <out> [list.csv]"); return 1; }
    const fs::path out_dir = argv[2];
    fs::create_directories(out_dir);
    std::vector<fs::path> files;
    for (auto& e : fs::recursive_directory_iterator(argv[1]))
        if (e.path().extension() == ".xpps") files.push_back(e.path());
    std::mutex mutex;
    struct Seen { std::string row; u32 uses; };
    std::map<u64, Seen> seen;
    std::atomic<size_t> next{0}, records{0}, written{0}, outside{0}, other_tiling{0};
    std::vector<std::thread> threads;
    for (u32 t = 0; t < 8; ++t) threads.emplace_back([&] {
        for (size_t i; (i = next++) < files.size();) {
            std::ifstream f(files[i], std::ios::binary | std::ios::ate);
            std::vector<u8> d(size_t(f.tellg()));
            f.seekg(0); f.read((char*)d.data(), d.size());
            if (d.size() < 160 || std::memcmp(d.data(), "KCAP", 4)) continue;
            const u64 base = rd(d, 40);
            std::map<std::pair<u64,u64>, u8> here;
            for (size_t o = 0; o + 96 <= d.size(); o += 4) {
                if ((d[o + 15] >> 4) != 9) continue;
                const u32 w1 = rd(d, o + 4);
                if (w1 & 0xff) continue;               // an unrelocated offset is under 4 GB
                const Fmt fmt = format((w1 >> 20) & 63, (w1 >> 26) & 15);
                if (!fmt.name) continue;
                const u32 w2 = rd(d, o + 8), w3 = rd(d, o + 12), w4 = rd(d, o + 16);
                const u32 w = (w2 & 0x3fff) + 1, h = ((w2 >> 14) & 0x3fff) + 1;
                const u32 pitch = ((w4 >> 13) & 0x3fff) + 1, levels = ((w3 >> 16) & 15) + 1;
                if (w < 4 || h < 4 || w > 8192 || h > 8192 || pitch < w || pitch > w * 2 + 64 ||
                    (w4 & 0x1fff) || levels > u32(std::bit_width(std::max(w, h))) || ((w3 >> 12) & 15)) continue;
                if (rd(d, o + 20) & 0x3ffffff) continue; // array slices
                if (((w3 >> 20) & 31) != 13) { ++other_tiling; continue; }
                std::vector<Level> lv;
                const u64 size = layout(pitch, h, w, levels, fmt.block, (w3 >> 25) & 1, lv);
                const u64 at = base + rd(d, o);
                if (at + size > d.size()) { ++outside; continue; }
                if (!here.emplace(std::pair{at, size}, 1).second) continue;
                ++records;
                const u64 hash = XXH3_64bits(&d[at], size);
                char name[128], row[300];
                std::snprintf(name, sizeof name, "%016llx_%ux%u_%s.dds", (unsigned long long)hash, w, h, fmt.name);
                std::snprintf(row, sizeof row, "%s,%u,%08x,%08x,%08x,%08x,%03x,%s", name, levels,
                              rd(d, o + 32), rd(d, o + 36), rd(d, o + 40), rd(d, o + 56), w3 & 0xfff,
                              files[i].filename().string().c_str());
                {
                    std::scoped_lock lock(mutex);
                    auto [it, fresh] = seen.emplace(hash, Seen{row, 0});
                    ++it->second.uses;
                    if (!fresh) continue;
                }
                std::vector<u8> px;
                for (const auto& l : lv)
                    for (u32 y = 0; y < l.h; ++y)
                        for (u32 x = 0; x < l.w; ++x) {
                            u32 m = 0;
                            for (u32 b = 0; b < 3; ++b)
                                m |= ((x >> b) & 1) << (2 * b) | ((y >> b) & 1) << (2 * b + 1);
                            const u64 tile = u64(y / 8) * (l.pitch / 8) + x / 8;
                            const u8* s = &d[at + l.offset + (tile * 64 + m) * fmt.block];
                            px.insert(px.end(), s, s + fmt.block);
                        }
                u32 hd[37]{};
                hd[0] = 0x20534444; hd[1] = 124; hd[2] = 0xA1007; hd[3] = h; hd[4] = w;
                hd[5] = lv[0].w * lv[0].h * fmt.block; hd[7] = levels; hd[19] = 32; hd[20] = 4;
                hd[21] = 0x30315844; hd[27] = 0x1000 | (levels > 1 ? 0x400008 : 0);
                hd[32] = fmt.dxgi; hd[33] = 3; hd[35] = 1;
                std::ofstream of(out_dir / name, std::ios::binary);
                of.write((char*)hd, 148); of.write((char*)px.data(), px.size());
                ++written;
            }
        }
    });
    for (auto& t : threads) t.join();
    if (argc > 3) {
        std::ofstream csv(argv[3]);
        csv << "file,levels,name_lo,name_hi,kind,extra,swizzle,archive,uses\n";
        for (auto& [h, s] : seen) csv << s.row << ',' << s.uses << '\n';
    }
    std::printf("%zu archives, %zu records, %zu unique written, %zu outside, %zu other tiling\n",
                files.size(), records.load(), written.load(), outside.load(), other_tiling.load());
}
