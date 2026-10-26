#include "xpps.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <functional>
#include <unordered_map>
#include <unordered_set>

namespace xpps {
namespace {

template <typename T>
bool Read(const std::vector<std::uint8_t>& raw, std::uint64_t offset, T& out) {
    if (offset + sizeof(T) > raw.size()) return false;
    std::memcpy(&out, raw.data() + offset, sizeof(T));
    return true;
}

float HalfToFloat(std::uint16_t h) {
    const std::uint32_t sign = (h & 0x8000u) << 16, exp = (h >> 10) & 0x1F, mant = h & 0x3FF;
    std::uint32_t bits;
    if (exp == 0) {
        if (mant == 0) {
            bits = sign;
        } else {  // subnormal: normalise
            int e = -1;
            std::uint32_t m = mant;
            do { m <<= 1; ++e; } while ((m & 0x400) == 0);
            bits = sign | static_cast<std::uint32_t>(127 - 15 - e) << 23 | (m & 0x3FF) << 13;
        }
    } else if (exp == 31) {
        bits = sign | 0x7F800000u | mant << 13;
    } else {
        bits = sign | (exp + 112) << 23 | mant << 13;
    }
    float f;
    std::memcpy(&f, &bits, sizeof(f));
    return f;
}

class View {
public:
    explicit View(const Pack& pack) : pack_(pack) {}
    bool InData(std::uint64_t off, std::uint64_t len) const {
        return off <= pack_.data_size && len <= pack_.data_size - off;
    }
    template <typename T>
    T Get(std::uint64_t off) const {
        T value{};
        if (InData(off, sizeof(T))) Read(pack_.raw, pack_.data_start + off, value);
        return value;
    }

private:
    const Pack& pack_;
};

bool ParseLinkSection(Pack& pack, const Section& sec, std::string& error);

bool ParseLinks(Pack& pack, std::string& error) {
    pack.relocations.assign(8, {});
    // Large packs split link data over several type-2 sections; each is a
    // separate chunk stream terminated by END.
    for (const Section& sec : pack.sections) {
        if (sec.type != 2) continue;
        if (!ParseLinkSection(pack, sec, error)) return false;
    }
    return true;
}

bool ParseLinkSection(Pack& pack, const Section& sec, std::string& error) {
    std::uint64_t pos = std::uint64_t{pack.data_start} + sec.offset;
    const std::uint64_t end = pos + sec.size;
    while (pos + 8 <= end) {
        std::array<char, 4> tag{};
        std::uint32_t size = 0;
        Read(pack.raw, pos, tag);
        Read(pack.raw, pos + 4, size);
        if (std::memcmp(tag.data(), " DNE", 4) == 0) return true;
        if (std::memcmp(tag.data(), "KNLI", 4) == 0) {
            // u32 group count, (u32 kind, u32 count) per group, then u16 site
            // streams in 4-byte units; 0xC000|page selects a 128 KiB page.
            std::uint32_t groups = 0;
            Read(pack.raw, pos + 8, groups);
            std::uint64_t words = pos + 12 + std::uint64_t{groups} * 8;
            for (std::uint32_t g = 0; g < groups; ++g) {
                std::uint32_t kind = 0, count = 0;
                Read(pack.raw, pos + 12 + g * 8, kind);
                Read(pack.raw, pos + 16 + g * 8, count);
                std::uint64_t page = 0;
                for (std::uint32_t i = 0; i < count; ++i) {
                    std::uint16_t w = 0;
                    if (!Read(pack.raw, words + i * 2ull, w)) {
                        error = "relocation table is truncated";
                        return false;
                    }
                    if ((w & 0xC000) == 0xC000) {
                        page = w & 0x3FFF;
                    } else if (kind < pack.relocations.size()) {
                        pack.relocations[kind].push_back(((page << 15) | w) * 4);
                    }
                }
                words += count * 2ull;
            }
        }
        pos += 8ull + size;
    }
    return true;
}

void FindDrawRecords(Pack& pack) {
    const View v(pack);
    const std::unordered_set<std::uint64_t> kind2(pack.relocations[2].begin(), pack.relocations[2].end());
    const std::unordered_set<std::uint64_t> kind3(pack.relocations[3].begin(), pack.relocations[3].end());
    for (const std::uint64_t site : pack.relocations[0]) {
        if (site < 0x60 || !v.InData(site, 8)) continue;
        const auto vsharps = v.Get<std::uint64_t>(site);
        if (!kind2.count(vsharps) || !kind3.count(site - 8)) continue;
        const std::uint64_t rec = site - 0x60;
        const auto tris = v.Get<std::uint16_t>(rec + 0x18);
        const auto ib = v.Get<std::uint64_t>(rec + 0x58);
        const auto index_count = v.Get<std::uint32_t>(rec + 0x68);
        const auto streams = v.Get<std::uint32_t>(rec + 0x70);
        if (index_count != 3u * tris || streams == 0 || streams > 16) continue;

        // Stream 0 is the position V#: base, stride<<16, count, format word.
        const auto base = v.Get<std::uint32_t>(vsharps) |
                          (std::uint64_t{v.Get<std::uint32_t>(vsharps + 4) & 0xFFF} << 32);
        const auto stride = (v.Get<std::uint32_t>(vsharps + 4) >> 16) & 0x3FFF;
        const auto count = v.Get<std::uint32_t>(vsharps + 8);
        const auto format = v.Get<std::uint32_t>(vsharps + 12);
        const auto dfmt = (format >> 15) & 0xF, nfmt = (format >> 12) & 7;
        if (dfmt != 12 || nfmt != 6 || stride < 6 || count == 0) continue;
        if (!v.InData(base, std::uint64_t{stride} * count) || !v.InData(ib, index_count * 2ull)) continue;

        // Dequantization: local = snorm16 / 32768 * scale + offset, with the
        // float3 offset at +0x38 and the scale at +0x44.
        const float ox = v.Get<float>(rec + 0x38), oy = v.Get<float>(rec + 0x3c), oz = v.Get<float>(rec + 0x40);
        const float scale = v.Get<float>(rec + 0x44);
        DrawRecord r{rec, count, streams, {}, {}};
        r.material = v.Get<std::uint64_t>(rec + 0x10);
        r.vsharps = vsharps;
        r.index_buffer = ib;
        r.index_count = index_count;
        r.dequant_offset = {ox, oy, oz};
        r.dequant_scale = scale;
        r.positions.reserve(count);
        for (std::uint32_t i = 0; i < count; ++i) {
            const std::uint64_t p = base + std::uint64_t{i} * stride;
            r.positions.push_back({v.Get<std::int16_t>(p) / 32768.0f * scale + ox,
                                   v.Get<std::int16_t>(p + 2) / 32768.0f * scale + oy,
                                   v.Get<std::int16_t>(p + 4) / 32768.0f * scale + oz});
        }
        // UVs: first stream with 16_16 float format and a matching count.
        for (std::uint32_t s = 1; s < streams; ++s) {
            const std::uint64_t vs = vsharps + s * 16ull;
            const auto w1 = v.Get<std::uint32_t>(vs + 4), n = v.Get<std::uint32_t>(vs + 8);
            const auto w3 = v.Get<std::uint32_t>(vs + 12);
            if (((w3 >> 15) & 0xF) != 5 || ((w3 >> 12) & 7) != 7 || n != count) continue;
            const std::uint64_t ubase = v.Get<std::uint32_t>(vs) | (std::uint64_t{w1 & 0xFFF} << 32);
            const std::uint32_t ustride = (w1 >> 16) & 0x3FFF;
            if (ustride < 4 || !v.InData(ubase, std::uint64_t{ustride} * count)) break;
            r.uvs.reserve(count);
            for (std::uint32_t i = 0; i < count; ++i) {
                const std::uint64_t p = ubase + std::uint64_t{i} * ustride;
                r.uvs.push_back({HalfToFloat(v.Get<std::uint16_t>(p)), HalfToFloat(v.Get<std::uint16_t>(p + 2))});
            }
            break;
        }
        // Skinning: bone indices are a 16_16_16_16 SINT stream; weights are
        // the 8_8_8_8 UNORM stream right after it. Only three weights are
        // stored: the first bone's weight is 255 minus their sum. A record
        // whose bytes are all 255 has no weights in that stream: rigid.
        for (std::uint32_t s = 1; s + 1 < streams; ++s) {
            const std::uint64_t bs = vsharps + s * 16ull, ws = bs + 16;
            const auto bw3 = v.Get<std::uint32_t>(bs + 12), ww3 = v.Get<std::uint32_t>(ws + 12);
            if (((bw3 >> 15) & 0xF) != 12 || ((bw3 >> 12) & 7) != 5) continue;
            if (((ww3 >> 15) & 0xF) != 10 || ((ww3 >> 12) & 7) != 0) break;
            const auto bw1 = v.Get<std::uint32_t>(bs + 4), ww1 = v.Get<std::uint32_t>(ws + 4);
            const std::uint64_t bbase = v.Get<std::uint32_t>(bs) | (std::uint64_t{bw1 & 0xFFF} << 32);
            const std::uint64_t wbase = v.Get<std::uint32_t>(ws) | (std::uint64_t{ww1 & 0xFFF} << 32);
            const std::uint32_t bstride = (bw1 >> 16) & 0x3FFF, wstride = (ww1 >> 16) & 0x3FFF;
            if (v.Get<std::uint32_t>(bs + 8) != count || v.Get<std::uint32_t>(ws + 8) != count) break;
            if (!v.InData(bbase, std::uint64_t{bstride} * count) || !v.InData(wbase, std::uint64_t{wstride} * count))
                break;
            r.bones.resize(count);
            r.weights.resize(count);
            for (std::uint32_t i = 0; i < count; ++i) {
                for (int k = 0; k < 4; ++k)
                    r.bones[i][k] = v.Get<std::uint16_t>(bbase + std::uint64_t{i} * bstride + 2 * k);
                const std::uint64_t wp = wbase + std::uint64_t{i} * wstride;
                const std::uint8_t b0 = v.Get<std::uint8_t>(wp), b1 = v.Get<std::uint8_t>(wp + 1);
                const std::uint8_t b2 = v.Get<std::uint8_t>(wp + 2), b3 = v.Get<std::uint8_t>(wp + 3);
                const int stored = b0 + b1 + b2;
                if (b3 != 0 || stored > 255) {
                    r.weights[i] = {255, 0, 0, 0};
                } else {
                    r.weights[i] = {static_cast<std::uint8_t>(255 - stored), b0, b1, b2};
                }
            }
            break;
        }
        // Albedo: the material (+0x10) lists 0x30-byte texture bindings at
        // +0x30 (count +0x38): u64 texture name hash, ..., u32 slot at +0x18.
        // Slot 1 holds the colour texture (BC1/BC3/RGBA8).
        if (const auto mat = v.Get<std::uint64_t>(rec + 0x10); mat && v.InData(mat, 0x40)) {
            const auto list = v.Get<std::uint64_t>(mat + 0x30);
            const auto n = v.Get<std::uint32_t>(mat + 0x38);
            if (n <= 32 && v.InData(list, n * 0x30ull)) {
                // Slot 1 = albedo, 3 = normal map, 4 = gloss/cavity mask.
                for (std::uint32_t i = 0; i < n; ++i) {
                    const auto slot = v.Get<std::uint32_t>(list + i * 0x30ull + 0x18);
                    const auto hash = v.Get<std::uint64_t>(list + i * 0x30ull);
                    r.textures.push_back(hash);
                    if (slot == 1 && !r.albedo_hash) r.albedo_hash = hash;
                    if (slot == 3 && !r.normal_hash) r.normal_hash = hash;
                    if (slot == 4 && !r.mask_hash) r.mask_hash = hash;
                }
            }
        }
        r.indices.reserve(index_count);
        bool valid = true;
        for (std::uint32_t i = 0; i < index_count; ++i) {
            const auto idx = v.Get<std::uint16_t>(ib + i * 2ull);
            if (idx >= count) { valid = false; break; }
            r.indices.push_back(idx);
        }
        if (valid) pack.records.push_back(std::move(r));
    }
    std::sort(pack.records.begin(), pack.records.end(),
              [](const DrawRecord& a, const DrawRecord& b) { return a.offset < b.offset; });
}

void FindMeshObjects(Pack& pack) {
    const View v(pack);
    std::unordered_map<std::uint64_t, std::size_t> by_offset;
    for (std::size_t i = 0; i < pack.records.size(); ++i) by_offset[pack.records[i].offset] = i;
    // Mesh object: +0x58 pointer to an array of record pointers, +0x60 count.
    for (const std::uint64_t site : pack.relocations[0]) {
        const auto array = v.Get<std::uint64_t>(site);
        const auto n = v.Get<std::uint32_t>(site + 8);
        if (site < 0x58 || n == 0 || n > 4096 || !v.InData(array, n * 8ull)) continue;
        MeshObject obj{site - 0x58, {}};
        for (std::uint32_t i = 0; i < n; ++i) {
            const auto it = by_offset.find(v.Get<std::uint64_t>(array + i * 8ull));
            if (it == by_offset.end()) { obj.records.clear(); break; }
            obj.records.push_back(it->second);
        }
        if (!obj.records.empty()) pack.objects.push_back(std::move(obj));
    }
    // Records not listed by any mesh object (e.g. skinned character parts)
    // are collected into one synthetic object so they stay viewable.
    std::vector<bool> used(pack.records.size(), false);
    for (const auto& obj : pack.objects)
        for (auto r : obj.records) used[r] = true;
    MeshObject loose{~0ull, {}};
    for (std::size_t i = 0; i < used.size(); ++i)
        if (!used[i]) loose.records.push_back(i);
    if (!loose.records.empty()) pack.objects.push_back(std::move(loose));
}

void FindInstances(Pack& pack) {
    const View v(pack);
    std::unordered_map<std::uint64_t, std::size_t> by_offset;
    for (std::size_t i = 0; i < pack.records.size(); ++i) by_offset[pack.records[i].offset] = i;
    // Root node: in section 0, the u64 at data+0x08 reappears followed by
    // u32 0x0100ffff; (ptr, count) pairs for instances, matrices, and draw
    // slots follow at node+0x78.
    const auto anchor = v.Get<std::uint64_t>(0x8);
    const std::uint64_t limit = std::min<std::uint64_t>(pack.sections.front().size, 0x1000);
    std::uint64_t node = 0;
    for (std::uint64_t o = 0x10; o + 12 <= limit; o += 8) {
        if (v.Get<std::uint64_t>(o) == anchor && v.Get<std::uint32_t>(o + 8) == 0x0100FFFFu) { node = o; break; }
    }
    if (!node) return;
    // Light blocks (render data, 0xf0 bytes): type 1-3 at +0x74, two sRGB
    // colours in [0, 1] at +0x7c/+0x88, fade start < end at +0xc4/+0xc8.
    auto is_light = [&](std::uint64_t o) {
        if (!v.InData(o, 0xf0)) return false;
        const Section* sec = nullptr;
        for (const auto& s : pack.sections)
            if (o >= s.offset && o < std::uint64_t{s.offset} + s.size) sec = &s;
        if (!sec || sec->type != 0) return false;
        const auto kind = v.Get<std::uint32_t>(o + 0x74);
        if (kind < 1 || kind > 3) return false;
        for (int k = 0; k < 6; ++k) {
            const float c = v.Get<float>(o + 0x7c + 4 * k);
            if (!(c >= 0.0f && c <= 1.0f)) return false;
        }
        return v.Get<float>(o + 0xc4) < v.Get<float>(o + 0xc8);
    };
    using M34 = std::array<float, 12>;
    auto mul = [](const M34& a, const M34& b) {
        M34 r;
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 4; ++j)
                r[4 * i + j] = a[4 * i] * b[j] + a[4 * i + 1] * b[4 + j] + a[4 * i + 2] * b[8 + j] + (j == 3 ? a[4 * i + 3] : 0.0f);
        return r;
    };
    std::vector<Instance> out;
    std::vector<PlacedLight> lights;
    // A model node's tables: 8-byte instances {u16 flags, u16 joint, u16
    // (slot << 2 | 1), u16 key}, 3x4 joint matrices, and draw-slot pointers.
    // Each draw is placed by `world` x joint. A draw block's name hash is its
    // u64 at +0x00; `lamp_of` maps it to a signal lamp (or -1).
    auto add_node = [&](std::uint64_t n, const M34& world, std::int32_t stoplight = -1,
                        const std::function<std::int32_t(std::uint64_t)>& lamp_of = {}, bool crosswalk = false) {
        const std::uint64_t t = n + 0x78;
        const auto inst_p = v.Get<std::uint64_t>(t), inst_n = v.Get<std::uint64_t>(t + 8);
        const auto mat_p = v.Get<std::uint64_t>(t + 0x10), mat_n = v.Get<std::uint64_t>(t + 0x18);
        const auto draw_p = v.Get<std::uint64_t>(t + 0x20), draw_n = v.Get<std::uint64_t>(t + 0x28);
        constexpr std::uint64_t kMax = 1u << 20;
        if (!inst_n || !mat_n || !draw_n || inst_n > kMax || mat_n > kMax || draw_n > kMax) return;
        if (!v.InData(inst_p, inst_n * 8) || !v.InData(mat_p, mat_n * 48) || !v.InData(draw_p, draw_n * 8)) return;
        const auto out_size = out.size();
        const auto lights_size = lights.size();
        for (std::uint64_t i = 0; i < inst_n; ++i) {
            const auto w0 = v.Get<std::uint32_t>(inst_p + i * 8), w1 = v.Get<std::uint32_t>(inst_p + i * 8 + 4);
            const std::uint64_t m = w0 >> 16, slot = (w1 & 0xFFFF) >> 2;
            if (m >= mat_n || slot >= draw_n) {  // not an instance table after all
                out.resize(out_size);
                lights.resize(lights_size);
                return;
            }
            const auto target = v.Get<std::uint64_t>(draw_p + slot * 8);
            M34 joint;
            for (int k = 0; k < 12; ++k) joint[k] = v.Get<float>(mat_p + m * 48 + k * 4);
            const M34 matrix = mul(world, joint);
            Lamp lamp{};
            if (lamp_of && v.InData(target, 8)) {
                lamp.lamp = lamp_of(v.Get<std::uint64_t>(target));
                if (lamp.lamp >= 0) {
                    lamp.stoplight = stoplight;
                    lamp.crosswalk = crosswalk;
                }
            }
            const auto it = by_offset.find(target);
            if (it == by_offset.end()) {
                if (is_light(target)) lights.push_back({matrix, target, lamp});
                continue;  // otherwise a draw provided by another pack
            }
            out.push_back({matrix, static_cast<std::uint16_t>(w0 & 0xFFFF), it->second, lamp});
        }
    };
    const M34 identity = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
    add_node(node, identity);

    // The scene graph (the type-14 section) places the pack's other objects.
    // Header +0x10: (ptr, count) of 0x20-byte entities, then of 0x48-byte
    // placements: u64 handle (a slot in the type-6 handle table whose value
    // is the object's data - 0x10), i16 entity, i16 parent placement, ...,
    // float3 position at +0x14, quaternion (x, y, z, w) at +0x20, scale at
    // +0x30. A placement is relative to its parent: world = parent x T R S.
    // Objects with a model node (+0x20, u32 0x0100ffff at +8) draw their
    // tables like the root. Handle 0 names an object in another pack.
    const Section* graph = nullptr;
    for (const auto& s : pack.sections)
        if (s.type == 14) { graph = &s; break; }
    if (graph && v.InData(graph->offset, 0x30)) {
        const auto pl_p = v.Get<std::uint64_t>(graph->offset + 0x20), pl_n = v.Get<std::uint64_t>(graph->offset + 0x28);
        if (pl_n && pl_n < (1u << 16) && v.InData(pl_p, pl_n * 0x48)) {
            std::vector<M34> world(pl_n);
            std::vector<std::uint8_t> state(pl_n, 0);  // 0 todo, 1 busy, 2 done
            std::function<const M34&(std::uint64_t)> resolve = [&](std::uint64_t i) -> const M34& {
                if (state[i] == 2) return world[i];
                const std::uint64_t o = pl_p + i * 0x48;
                const float x = v.Get<float>(o + 0x20), y = v.Get<float>(o + 0x24), z = v.Get<float>(o + 0x28),
                            w = v.Get<float>(o + 0x2c);
                const float s[3] = {v.Get<float>(o + 0x30), v.Get<float>(o + 0x34), v.Get<float>(o + 0x38)};
                const float r[9] = {1 - 2 * (y * y + z * z), 2 * (x * y - z * w),     2 * (x * z + y * w),
                                    2 * (x * y + z * w),     1 - 2 * (x * x + z * z), 2 * (y * z - x * w),
                                    2 * (x * z - y * w),     2 * (y * z + x * w),     1 - 2 * (x * x + y * y)};
                M34 local;
                for (int a = 0; a < 3; ++a) {
                    for (int b = 0; b < 3; ++b) local[4 * a + b] = r[3 * a + b] * s[b];
                    local[4 * a + 3] = v.Get<float>(o + 0x14 + 4 * a);
                }
                state[i] = 1;
                const auto parent = v.Get<std::int16_t>(o + 0xa);
                world[i] = (parent >= 0 && static_cast<std::uint64_t>(parent) < pl_n && state[parent] != 1)
                               ? mul(resolve(parent), local)
                               : local;
                state[i] = 2;
                return world[i];
            };
            // Traffic signals (RESEARCH_NOTES "Traffic signals"). ROAD_NETWORK
            // data (CID class 0xcc1e1b4e27707355, data base = CID offset -
            // 0x10) holds at +0x2d8 a blob: +0x10/+0x14 count and offset of
            // 0x100-byte intersections, +0x18/+0x1c count and offset of the
            // u64 entity ids of its STOPLIGHTs (0x543bd0 collects them in
            // that order). Intersection: +0xd0 type (3 = signalised), +0xf0 /
            // +0xf4 count and offset of 0x20-byte approaches {+4 stoplight
            // index, +0x10 direction}, +0xf8 green and +0xfc amber seconds.
            constexpr std::uint64_t kRoadNetworkData = 0xcc1e1b4e27707355ull;
            std::unordered_map<std::uint64_t, std::int32_t> stoplight_of_id;
            for (const auto obj : ObjectsOfClass(pack, kRoadNetworkData)) {
                const auto blob = v.Get<std::uint64_t>(obj - 0x10 + 0x2d8);
                if (obj < 0x10 || !v.InData(blob, 0x20)) continue;
                const auto ids_n = v.Get<std::int32_t>(blob + 0x18), ids_at = v.Get<std::int32_t>(blob + 0x1c);
                const auto base = static_cast<std::int32_t>(pack.stoplight_count);
                if (ids_n < 0 || ids_n > 256 || !v.InData(blob + ids_at, ids_n * 8ull)) continue;
                for (std::int32_t k = 0; k < ids_n; ++k)
                    stoplight_of_id.emplace(v.Get<std::uint64_t>(blob + ids_at + 8ull * k), base + k);
                pack.stoplight_count += ids_n;
                const auto in_n = v.Get<std::int32_t>(blob + 0x10), in_at = v.Get<std::int32_t>(blob + 0x14);
                for (std::int32_t k = 0; k < in_n && k < 4096; ++k) {
                    const std::uint64_t r = blob + in_at + 0x100ull * k;
                    if (!v.InData(r, 0x100) || v.Get<std::int32_t>(r + 0xd0) != 3) continue;
                    Intersection x;
                    x.green = v.Get<float>(r + 0xf8);
                    x.amber = v.Get<float>(r + 0xfc);
                    const auto ap_n = v.Get<std::int32_t>(r + 0xf0), ap_at = v.Get<std::int32_t>(r + 0xf4);
                    for (std::int32_t j = 0; j < ap_n && j < 64; ++j) {
                        const std::uint64_t a = r + ap_at + 0x20ull * j;
                        if (!v.InData(a, 0x20)) break;
                        x.directions.push_back({v.Get<float>(a + 0x10), v.Get<float>(a + 0x14), v.Get<float>(a + 0x18)});
                        const auto s = v.Get<std::int32_t>(a + 4);
                        x.stoplights.push_back(s >= 0 && s < ids_n ? base + s : -1);
                    }
                    pack.intersections.push_back(std::move(x));
                }
            }
            // A placement's entity (i16 at +8) indexes the 0x20-byte entity
            // table (header +0x10); the entity id is at +8.
            const auto ent_p = v.Get<std::uint64_t>(graph->offset + 0x10), ent_n = v.Get<std::uint64_t>(graph->offset + 0x18);
            std::vector<std::int32_t> stoplight_of(pl_n, -1);
            for (std::uint64_t i = 0; i < pl_n && !stoplight_of_id.empty(); ++i) {
                const auto e = v.Get<std::int16_t>(pl_p + i * 0x48 + 8);
                if (e < 0 || static_cast<std::uint64_t>(e) >= ent_n || !v.InData(ent_p + e * 0x20ull, 0x20)) continue;
                const auto it = stoplight_of_id.find(v.Get<std::uint64_t>(ent_p + e * 0x20ull + 8));
                if (it != stoplight_of_id.end()) stoplight_of[i] = it->second;
            }
            // A signal head is a model under a stoplight whose script (node
            // +0x10 -> S, *S = table T: +8 default data block, +0x18 / +0x20
            // entries {u64 hash, u32 offset, u32 kind}) has the set-lamp
            // method 0x28d1e734f2155c0d. That method shows element [state] and
            // hides the old one in two name arrays (kind 0x8007: block + offset
            // -> {u64 ptr, u32 count}): the lens meshes and the lamp lights.
            auto lamp_names = [&](std::uint64_t n) {
                std::vector<std::vector<std::uint64_t>> arrays;
                const auto S = v.Get<std::uint64_t>(n + 0x10);
                const auto T = v.InData(S, 8) ? v.Get<std::uint64_t>(S) : 0;
                if (!T || !v.InData(T, 0x28)) return arrays;
                const auto block = v.Get<std::uint64_t>(T + 8), ents = v.Get<std::uint64_t>(T + 0x18);
                const auto count = v.Get<std::uint32_t>(T + 0x20);
                bool has_method = false;
                for (std::uint32_t k = 0; k < count && k < 256 && v.InData(ents + 0x18ull * k, 0x18); ++k) {
                    const std::uint64_t e = ents + 0x18ull * k;
                    const auto kind = v.Get<std::uint32_t>(e + 0xc);
                    if (v.Get<std::uint64_t>(e) == 0x28d1e734f2155c0dull && kind == 0x11) has_method = true;
                    if (kind != 0x8007 || !v.InData(block + v.Get<std::uint32_t>(e + 8), 8)) continue;
                    const auto hdr = v.Get<std::uint64_t>(block + v.Get<std::uint32_t>(e + 8));
                    if (!v.InData(hdr, 0x10)) continue;
                    const auto p = v.Get<std::uint64_t>(hdr);
                    const auto c = v.Get<std::uint32_t>(hdr + 8);
                    if (c > 16 || !v.InData(p, c * 8ull)) continue;
                    std::vector<std::uint64_t> names(c);
                    for (std::uint32_t j = 0; j < c; ++j) names[j] = v.Get<std::uint64_t>(p + 8ull * j);
                    arrays.push_back(std::move(names));
                }
                if (!has_method) arrays.clear();
                return arrays;
            };
            // A crosswalk signal's script handles the state event
            // 0x10d899696c3b67b1 (kind 0x11: the block holds the code address).
            // Each case of its switch pushes a mesh name (op 0x01, an 8-byte
            // literal) and toggles that mesh (op 0x1b, native selector 1).
            // Instruction lengths follow the interpreter 0x1aeae0.
            auto crosswalk_names = [&](std::uint64_t n) {
                std::vector<std::uint64_t> names;
                const auto S = v.Get<std::uint64_t>(n + 0x10);
                const auto T = v.InData(S, 8) ? v.Get<std::uint64_t>(S) : 0;
                if (!T || !v.InData(T, 0x28)) return names;
                const auto block = v.Get<std::uint64_t>(T + 8), ents = v.Get<std::uint64_t>(T + 0x18);
                std::uint64_t pc = 0;
                for (std::uint32_t k = 0, count = v.Get<std::uint32_t>(T + 0x20);
                     k < count && k < 256 && v.InData(ents + 0x18ull * k, 0x18); ++k) {
                    const std::uint64_t e = ents + 0x18ull * k;
                    if (v.Get<std::uint64_t>(e) == 0x10d899696c3b67b1ull && v.Get<std::uint32_t>(e + 0xc) == 0x11 &&
                        v.InData(block + v.Get<std::uint32_t>(e + 8), 8))
                        pc = v.Get<std::uint64_t>(block + v.Get<std::uint32_t>(e + 8));
                }
                auto a8 = [](std::uint64_t x) { return (x + 7) & ~7ull; };
                std::uint64_t literal = 0;
                for (int steps = 0; pc && steps < 256 && v.InData(pc, 4); ++steps) {
                    const auto op = v.Get<std::uint8_t>(pc);
                    const std::uint64_t next = pc + 4;
                    if (op == 0x26) break;  // return
                    switch (op) {
                    case 0x00: case 0x0d: case 0x20: case 0x21: case 0x28: pc = next; break;
                    case 0x07: pc += 8; break;
                    case 0x08: pc = a8(next) + 0xc; break;
                    case 0x10: pc = a8(pc + 8) + 16; break;
                    case 0x01: {  // literal {size, align}
                        const std::uint64_t size = v.Get<std::uint8_t>(pc + 1), align = std::max<std::uint8_t>(1, v.Get<std::uint8_t>(pc + 2));
                        const std::uint64_t at = (next + align - 1) & ~(align - 1);
                        if (size == 8 && v.InData(at, 8)) literal = v.Get<std::uint64_t>(at);
                        pc = (at + size + 3) & ~3ull;
                        break;
                    }
                    case 0x1b:  // native call {u32 selector, u64 function}
                        if (v.Get<std::uint32_t>(a8(next)) == 1 && literal) names.push_back(literal);
                        literal = 0;
                        pc = a8(next) + 16;
                        break;
                    case 0xae: {  // switch: i32 count, (count - 1) x {u64 case, s16 jump}, s16 default
                        const std::uint64_t at = (next + 3) & ~3ull;
                        const auto cases = v.Get<std::int32_t>(at);
                        std::uint64_t p = at + 4;
                        for (std::int32_t c = 0; c + 1 < cases && c < 64; ++c) p = ((a8(p) + 8 + 1) & ~1ull) + 2;
                        pc = (((p + 1) & ~1ull) + 2 + 3) & ~3ull;
                        break;
                    }
                    default: return std::vector<std::uint64_t>{};  // not the handler this reads
                    }
                }
                return names;
            };
            for (std::uint64_t i = 0; i < pl_n; ++i) {
                const auto handle = v.Get<std::uint64_t>(pl_p + i * 0x48);
                if (!handle || !v.InData(handle, 8)) continue;
                const std::uint64_t n = v.Get<std::uint64_t>(handle) + 0x30;  // object data + 0x20
                if (n == node || !v.InData(n, 0xa8) || v.Get<std::uint32_t>(n + 8) != 0x0100FFFFu) continue;
                const auto parent = v.Get<std::int16_t>(pl_p + i * 0x48 + 0xa);
                const std::int32_t stoplight =
                    parent >= 0 && static_cast<std::uint64_t>(parent) < pl_n ? stoplight_of[parent] : -1;
                if (stoplight >= 0) {
                    const auto arrays = lamp_names(n);
                    if (!arrays.empty()) {
                        add_node(n, resolve(i), stoplight, [&arrays](std::uint64_t name) {
                            for (const auto& a : arrays)
                                for (std::size_t j = 0; j < a.size(); ++j)
                                    if (a[j] == name) return static_cast<std::int32_t>(j);
                            return -1;
                        });
                        continue;
                    }
                    const auto toggled = crosswalk_names(n);
                    if (!toggled.empty()) {
                        add_node(n, resolve(i), stoplight, [&toggled](std::uint64_t name) {
                            return std::find(toggled.begin(), toggled.end(), name) != toggled.end() ? 0 : -1;
                        }, true);
                        continue;
                    }
                }
                add_node(n, resolve(i));
            }
        }
    }
    pack.instances = std::move(out);
    pack.lights = std::move(lights);
}

}  // namespace

std::vector<std::uint64_t> ObjectsOfClass(const Pack& pack, std::uint64_t class_id) {
    // CID chunk (in the type-2 chunk stream): u32 tag, u32 size, u32 count,
    // u32 0, then count x {u64 object data offset, u64 class id}.
    std::vector<std::uint64_t> out;
    for (const auto& sec : pack.sections) {
        if (sec.type != 2) continue;
        std::uint64_t pos = std::uint64_t{pack.data_start} + sec.offset;
        const std::uint64_t end = pos + sec.size;
        while (pos + 8 <= end && pos + 8 <= pack.raw.size()) {
            std::uint32_t size = 0;
            std::memcpy(&size, pack.raw.data() + pos + 4, 4);
            if (std::memcmp(pack.raw.data() + pos, " DNE", 4) == 0) break;
            if (std::memcmp(pack.raw.data() + pos, " DIC", 4) == 0 && pos + 16 <= pack.raw.size()) {
                std::uint32_t count = 0;
                std::memcpy(&count, pack.raw.data() + pos + 8, 4);
                for (std::uint32_t i = 0; i < count && pos + 32 + 16ull * i <= pack.raw.size(); ++i) {
                    std::uint64_t entry[2];
                    std::memcpy(entry, pack.raw.data() + pos + 16 + 16ull * i, 16);
                    if (entry[1] == class_id) out.push_back(entry[0]);
                }
            }
            pos += 8ull + size;
        }
    }
    return out;
}

std::vector<std::int32_t> StoplightPhases(const Pack& pack, double seconds) {
    // 0x54ead0. The most opposed pair of approaches (smallest direction dot
    // product) is axis A. With t = time / (green + amber), the approaches on
    // A's side of the cycle (floor(t) % 2 == (on A != approach 0 on A)) are
    // green for the first green / (green + amber) of the period and amber for
    // the rest; the others are red. Game time is seconds (0x12a160 keeps the
    // clock at 1440 units per second; 0x54ead0 scales it by 1/1440).
    std::vector<std::int32_t> phase(pack.stoplight_count, -1);
    for (const auto& x : pack.intersections) {
        const int n = static_cast<int>(x.directions.size());
        int ai = -1, aj = -1;
        float best = 3.4028234663852886e38f;
        for (int i = 0; i + 1 < n; ++i)
            for (int j = i + 1; j < n; ++j) {
                const auto& p = x.directions[i];
                const auto& q = x.directions[j];
                const float d = p[0] * q[0] + p[1] * q[1] + p[2] * q[2];
                if (d < best) { best = d; ai = i; aj = j; }
            }
        const float period = x.green + x.amber;
        if (n <= 0 || !(period > 0.0f)) continue;
        const float t = static_cast<float>(seconds) / period;
        const float whole = std::floor(t);
        const float frac = t - whole;
        const bool ref = ai == 0 || aj == 0;
        for (int k = 0; k < n; ++k) {
            const auto s = x.stoplights[k];
            if (s < 0 || static_cast<std::size_t>(s) >= phase.size()) continue;
            const bool on_a = k == ai || k == aj;
            std::int32_t state = 0;
            if (static_cast<int>(whole) % 2 == static_cast<int>(on_a != ref)) state = frac < x.green / period ? 2 : 1;
            phase[s] = state;
        }
    }
    return phase;
}

namespace {

void FindSkin(Pack& pack) {
    // The skin object points at the rig (type 0x15) section; 0x60 further on
    // it holds pointers to the global-bind palette (4x4 floats, row-vector,
    // translation in the last row) and the inverse-bind palette (3x4). The
    // bone count is the distance between them / 64.
    const View v(pack);
    const Section* rig = nullptr;
    for (const auto& s : pack.sections)
        if (s.type == 0x15) rig = &s;
    if (!rig) return;
    for (const std::uint64_t site : pack.relocations[0]) {
        if (v.Get<std::uint64_t>(site) != rig->offset) continue;
        const auto bind = v.Get<std::uint64_t>(site + 0x60), inverse = v.Get<std::uint64_t>(site + 0x68);
        if (inverse <= bind || (inverse - bind) % 64 != 0) continue;
        const std::uint64_t n = (inverse - bind) / 64;
        if (n == 0 || n > 4096 || !v.InData(bind, n * 64) || !v.InData(inverse, n * 48)) continue;
        pack.skin.bind.resize(n);
        for (std::uint64_t i = 0; i < n; ++i)
            for (int k = 0; k < 16; ++k) pack.skin.bind[i][k] = v.Get<float>(bind + i * 64 + k * 4);
        return;
    }
}


}  // namespace

bool Load(const std::filesystem::path& path, Pack& pack, std::string& error, bool data_only) {
    pack = Pack{};
    std::ifstream in(path, std::ios::binary);
    if (!in) { error = "cannot open file"; return false; }
    pack.raw.assign(std::istreambuf_iterator<char>(in), {});
    if (pack.raw.size() < 0x98 || std::memcmp(pack.raw.data(), "KCAP", 4) != 0) {
        error = "not a KCAP container";
        return false;
    }
    std::uint16_t family = 0;
    Read(pack.raw, 6, family);
    pack.family = family;
    Read(pack.raw, 0x28, pack.data_start);
    Read(pack.raw, 0x2c, pack.data_size);
    if (std::uint64_t{pack.data_start} + pack.data_size != pack.raw.size()) {
        error = "data block does not end at file end";
        return false;
    }
    std::uint32_t nsec = 0;
    Read(pack.raw, 0xb0, nsec);
    if (nsec == 0) { error = "resource has no sections"; return false; }
    const std::uint64_t table = std::uint64_t{pack.data_start} - 0x10 - std::uint64_t{nsec} * 12;
    if (table < 0x98 || table > pack.data_start) { error = "bad section table"; return false; }
    for (std::uint32_t i = 0; i < nsec; ++i) {
        Section s{};
        Read(pack.raw, table + i * 12ull, s.size);
        Read(pack.raw, table + i * 12ull + 4, s.offset);
        Read(pack.raw, table + i * 12ull + 8, s.align);
        Read(pack.raw, table + i * 12ull + 10, s.type);
        // Some sections (e.g. type 9 in world tiles) extend past the file:
        // they are runtime-only allocations with no stored bytes, so keep them.
        if (s.offset > pack.data_size) { error = "section out of range"; return false; }
        pack.sections.push_back(s);
    }
    for (const Section& s : pack.sections) {
        if (s.type == 2 && std::uint64_t{s.offset} + s.size > pack.data_size) {
            error = "link section out of range";
            return false;
        }
    }
    if (!ParseLinks(pack, error)) return false;
    if (data_only) return true;
    FindDrawRecords(pack);
    FindMeshObjects(pack);
    FindInstances(pack);
    FindSkin(pack);
    if (pack.records.empty()) { error = "no decodable draw records in this resource"; return false; }
    return true;
}

}  // namespace xpps
