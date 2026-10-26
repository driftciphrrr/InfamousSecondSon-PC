// register_tiles: estimate each city tile's world translation by matching its
// top-surface heightmap against the whole-city low-detail mesh in
// world_seaport.xpps. Read-only; prints CSV: tile,dx_cm,dy_cm,dz_cm,rms_m,
// coverage,runner_up_ratio.
//
// Usage: register_tiles <world.xpps> <tile.xpps>...

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "../../runtime/xpps.h"

namespace {

constexpr float kNone = -std::numeric_limits<float>::infinity();

struct Grid {
    float cell = 400.0f;  // centimetres
    float x0 = 0, y0 = 0;
    int w = 0, h = 0;
    std::vector<float> z;
    float& at(int x, int y) { return z[static_cast<size_t>(y) * w + x]; }
    float get(int x, int y) const { return z[static_cast<size_t>(y) * w + x]; }
};

using Tri = std::array<std::array<float, 3>, 3>;

void Rasterize(const std::vector<Tri>& tris, float cell, Grid& g) {
    float minx = 1e30f, miny = 1e30f, maxx = -1e30f, maxy = -1e30f;
    for (const auto& t : tris)
        for (const auto& p : t) {
            minx = std::min(minx, p[0]); maxx = std::max(maxx, p[0]);
            miny = std::min(miny, p[1]); maxy = std::max(maxy, p[1]);
        }
    g.cell = cell;
    g.x0 = std::floor(minx / cell) * cell;
    g.y0 = std::floor(miny / cell) * cell;
    g.w = static_cast<int>((maxx - g.x0) / cell) + 1;
    g.h = static_cast<int>((maxy - g.y0) / cell) + 1;
    if (tris.empty() || static_cast<double>(g.w) * g.h > 64e6) {
        throw std::runtime_error("geometry extent too large for a heightmap");
    }
    g.z.assign(static_cast<size_t>(g.w) * g.h, kNone);
    for (const auto& t : tris) {
        const float ax = t[0][0], ay = t[0][1], bx = t[1][0], by = t[1][1], cx = t[2][0], cy = t[2][1];
        const float den = (by - cy) * (ax - cx) + (cx - bx) * (ay - cy);
        const int x0 = std::max(0, static_cast<int>((std::min({ax, bx, cx}) - g.x0) / cell));
        const int x1 = std::min(g.w - 1, static_cast<int>((std::max({ax, bx, cx}) - g.x0) / cell));
        const int y0 = std::max(0, static_cast<int>((std::min({ay, by, cy}) - g.y0) / cell));
        const int y1 = std::min(g.h - 1, static_cast<int>((std::max({ay, by, cy}) - g.y0) / cell));
        for (int y = y0; y <= y1; ++y)
            for (int x = x0; x <= x1; ++x) {
                const float px = g.x0 + (x + 0.5f) * cell, py = g.y0 + (y + 0.5f) * cell;
                float zv;
                if (std::fabs(den) < 1e-6f) {
                    zv = std::max({t[0][2], t[1][2], t[2][2]});  // degenerate in XY (vertical face)
                    if (x0 != x1 || y0 != y1) continue;
                } else {
                    const float w0 = ((by - cy) * (px - cx) + (cx - bx) * (py - cy)) / den;
                    const float w1 = ((cy - ay) * (px - cx) + (ax - cx) * (py - cy)) / den;
                    const float w2 = 1 - w0 - w1;
                    if (w0 < -0.01f || w1 < -0.01f || w2 < -0.01f) continue;
                    zv = w0 * t[0][2] + w1 * t[1][2] + w2 * t[2][2];
                }
                float& slot = g.at(x, y);
                slot = std::max(slot, zv);
            }
    }
}

void AppendRecord(const xpps::DrawRecord& r, const float* m, std::vector<Tri>& out) {
    for (size_t i = 0; i + 2 < r.indices.size(); i += 3) {
        Tri t;
        for (int k = 0; k < 3; ++k) {
            const auto& v = r.positions[r.indices[i + k]];
            if (m) {
                for (int a = 0; a < 3; ++a) t[k][a] = m[4 * a] * v[0] + m[4 * a + 1] * v[1] + m[4 * a + 2] * v[2] + m[4 * a + 3];
            } else {
                t[k] = v;
            }
        }
        out.push_back(t);
    }
}

std::vector<Tri> TileTriangles(const xpps::Pack& pack) {
    std::vector<Tri> tris;
    for (const auto& inst : pack.instances) {
        const auto& r = pack.records[inst.record];
        if (inst.flags || r.stream_count < 2) continue;
        if (r.indices.size() <= 6) continue;  // skip quads (cards, proxy planes)
        AppendRecord(r, inst.matrix.data(), tris);
    }
    return tris;
}

struct Match { int ox, oy; double rms, dz, coverage, dz_mode = 0; };

// Height residual between `tile` placed at world-grid offset (ox, oy) and
// `world`; both grids share a cell size. `dz_mode` is the most common
// difference (1 cm bins): streets match exactly in both meshes while
// rooftops differ between the low-detail city and the tile, so the mode is
// the tile's vertical offset where the mean is not.
Match ScoreAt(const Grid& world, const Grid& tile, int ox, int oy) {
    double sum = 0, sum2 = 0;
    int n = 0, cells = 0;
    std::map<long, int> bins;
    for (int y = 0; y < tile.h; ++y)
        for (int x = 0; x < tile.w; ++x) {
            const float tz = tile.get(x, y);
            if (tz == kNone) continue;
            ++cells;
            const int wx = x + ox, wy = y + oy;
            if (wx < 0 || wy < 0 || wx >= world.w || wy >= world.h) continue;
            const float wz = world.get(wx, wy);
            if (wz == kNone) continue;
            const double d = wz - tz;
            sum += d; sum2 += d * d; ++n;
            ++bins[std::lround(d)];
        }
    if (!n) return {ox, oy, 1e30, 0, 0};
    const double mean = sum / n;
    long mode = 0;
    int best = -1;
    for (const auto& [bin, count] : bins)
        if (count > best) { best = count; mode = bin; }
    return {ox, oy, std::sqrt(std::max(0.0, sum2 / n - mean * mean)), mean, static_cast<double>(n) / cells,
            static_cast<double>(mode)};
}

// Score every integer cell offset; returns the best and the best match whose
// offset is at least `sep` cells away (to judge ambiguity).
std::pair<Match, Match> Search(const Grid& world, const Grid& tile, int sep) {
    std::vector<std::pair<int, int>> cells;
    for (int y = 0; y < tile.h; ++y)
        for (int x = 0; x < tile.w; ++x)
            if (tile.get(x, y) != kNone) cells.emplace_back(x, y);
    Match best{0, 0, 1e30, 0, 0}, second{0, 0, 1e30, 0, 0};
    std::vector<Match> all;
    for (int oy = -tile.h; oy < world.h; ++oy)
        for (int ox = -tile.w; ox < world.w; ++ox) {
            double s = 0, s2 = 0;
            int n = 0;
            for (const auto& [x, y] : cells) {
                const int wx = x + ox, wy = y + oy;
                if (wx < 0 || wy < 0 || wx >= world.w || wy >= world.h) continue;
                const float wz = world.get(wx, wy);
                if (wz == kNone) continue;
                const double d = wz - tile.get(x, y);
                s += d; s2 += d * d; ++n;
            }
            const double coverage = static_cast<double>(n) / cells.size();
            if (coverage < 0.6) continue;
            const double mean = s / n;
            const double rms = std::sqrt(std::max(0.0, s2 / n - mean * mean));
            all.push_back({ox, oy, rms, mean, coverage});
        }
    std::sort(all.begin(), all.end(), [](const Match& a, const Match& b) { return a.rms < b.rms; });
    if (all.empty()) return {best, second};
    best = all.front();
    for (const auto& m : all)
        if (std::abs(m.ox - best.ox) >= sep || std::abs(m.oy - best.oy) >= sep) { second = m; break; }
    return {best, second};
}

// Paints a placed tile's occupied cells into the overlay: bright for
// confident matches, dim otherwise; cells claimed twice are marked 60
// (drawn red) to expose overlapping placements.
void PaintFootprint(const Grid& tc, float dx, float dy, bool confident, const Grid& wc,
                    std::vector<unsigned char>& overlay) {
    const unsigned char shade = confident ? 255 : 120;
    for (int y = 0; y < tc.h; ++y)
        for (int x = 0; x < tc.w; ++x) {
            if (tc.get(x, y) == kNone) continue;
            const int wx = static_cast<int>(std::floor((tc.x0 + (x + 0.5f) * tc.cell + dx - wc.x0) / wc.cell));
            const int wy = static_cast<int>(std::floor((tc.y0 + (y + 0.5f) * tc.cell + dy - wc.y0) / wc.cell));
            if (wx < 0 || wy < 0 || wx >= wc.w || wy >= wc.h) continue;
            auto& o = overlay[static_cast<size_t>(wy) * wc.w + wx];
            o = o ? 60 : shade;
        }
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: register_tiles <world.xpps> <tile.xpps>...\n");
        return 2;
    }
    std::string error;
    xpps::Pack world;
    if (!xpps::Load(argv[1], world, error)) {
        std::fprintf(stderr, "world: %s\n", error.c_str());
        return 1;
    }
    // world_seaport records are in world coordinates. Keep city-scale ones:
    // every vertex within 2.5 km of the origin (drops far terrain and sky).
    std::vector<Tri> wtris;
    for (const auto& r : world.records) {
        if (r.stream_count < 2) continue;
        bool near = true;
        for (const auto& p : r.positions)
            if (std::fabs(p[0]) > 250000.0f || std::fabs(p[1]) > 250000.0f) { near = false; break; }
        if (near) AppendRecord(r, nullptr, wtris);
    }
    constexpr float kCoarse = 400.0f, kFine = 100.0f;
    Grid wc, wf;
    Rasterize(wtris, kCoarse, wc);
    Rasterize(wtris, kFine, wf);
    std::fprintf(stderr, "world: %zu tris, coarse grid %dx%d at (%.0f, %.0f) cm\n", wtris.size(), wc.w, wc.h,
                 wc.x0, wc.y0);
    char* pgm = nullptr;
    size_t pgm_len = 0;
    if (_dupenv_s(&pgm, &pgm_len, "REGISTER_TILES_PGM") == 0 && pgm) {
        // Top-down heightmap for visual checks: brighter = higher, black = empty.
        float lo = 1e30f, hi = -1e30f;
        for (float v : wc.z) if (v != kNone) { lo = std::min(lo, v); hi = std::max(hi, v); }
        FILE* f = nullptr;
        if (fopen_s(&f, pgm, "wb") == 0 && f) {
            std::fprintf(f, "P5 %d %d 255\n", wc.w, wc.h);
            for (int y = wc.h - 1; y >= 0; --y)
                for (int x = 0; x < wc.w; ++x) {
                    const float v = wc.get(x, y);
                    const int c = v == kNone ? 0 : 40 + static_cast<int>(215.0f * (v - lo) / std::max(1.0f, hi - lo));
                    std::fputc(std::clamp(c, 0, 255), f);
                }
            std::fclose(f);
        }
        std::free(pgm);
    }
    std::vector<unsigned char> overlay(wc.z.size(), 0);
    float grid_cm = 0;
    if (char* g = nullptr; _dupenv_s(&g, &pgm_len, "REGISTER_TILES_GRID_CM") == 0 && g) {
        grid_cm = static_cast<float>(std::atof(g));
        std::free(g);
    }
    // Optional candidates file: "tile x y x y ..." per line, in grid units.
    std::map<std::string, std::vector<std::pair<int, int>>> candidates;
    if (char* c = nullptr; _dupenv_s(&c, &pgm_len, "REGISTER_TILES_CANDIDATES") == 0 && c) {
        std::ifstream in(c);
        std::string line;
        while (std::getline(in, line)) {
            std::istringstream row(line);
            std::string tile;
            int x, y;
            row >> tile;
            while (row >> x >> y) candidates[tile].emplace_back(x, y);
        }
        std::free(c);
    }
    // Candidates mode adds dz_mode_cm (see ScoreAt).
    std::printf(candidates.empty() ? "tile,dx_cm,dy_cm,dz_cm,rms_m,coverage,runner_up_ratio\n"
                                   : "tile,dx_cm,dy_cm,dz_cm,rms_m,coverage,runner_up_ratio,dz_mode_cm\n");
    for (int i = 2; i < argc; ++i) {
        xpps::Pack tile;
        const std::string name = std::filesystem::path(argv[i]).stem().string();
        if (!xpps::Load(argv[i], tile, error) || tile.instances.empty()) {
            std::printf("%s,,,,,,\n", name.c_str());
            continue;
        }
        try {
        const auto ttris = TileTriangles(tile);
        Grid tc;
        Rasterize(ttris, kCoarse, tc);
        if (grid_cm > 0) {
            // Grid mode: tiles sit on a regular grid (100 m in world_seaport),
            // so only score translations that are multiples of the spacing.
            // With a candidates file, only the listed grid cells are scored.
            Grid tf;
            Rasterize(ttris, kFine, tf);
            std::vector<std::pair<float, float>> positions;
            if (const auto it = candidates.find(name); it != candidates.end()) {
                for (const auto& [cx, cy] : it->second) positions.emplace_back(cx * grid_cm, cy * grid_cm);
            } else if (!candidates.empty()) {
                continue;  // candidates mode: only listed tiles
            } else {
                for (float ty = std::floor(wf.y0 / grid_cm) * grid_cm; ty < wf.y0 + wf.h * kFine; ty += grid_cm)
                    for (float tx = std::floor(wf.x0 / grid_cm) * grid_cm; tx < wf.x0 + wf.w * kFine; tx += grid_cm)
                        positions.emplace_back(tx, ty);
            }
            std::vector<Match> cands;
            for (const auto& [tx, ty] : positions) {
                const int ox = static_cast<int>(std::lround((tf.x0 + tx - wf.x0) / kFine));
                const int oy = static_cast<int>(std::lround((tf.y0 + ty - wf.y0) / kFine));
                Match m = ScoreAt(wf, tf, ox, oy);
                if (m.coverage >= 0.6) { m.ox = static_cast<int>(tx); m.oy = static_cast<int>(ty); cands.push_back(m); }
            }
            if (!candidates.empty()) {
                // Candidates mode: report every scored cell (ratio column = -1)
                // so callers can solve an order-preserving assignment.
                for (const auto& m : cands)
                    std::printf("%s,%d,%d,%.0f,%.2f,%.2f,-1,%.0f\n", name.c_str(), m.ox, m.oy, m.dz, m.rms / 100.0,
                                m.coverage, m.dz_mode);
                std::fflush(stdout);
                continue;
            }
            std::sort(cands.begin(), cands.end(), [](const Match& a, const Match& b) { return a.rms < b.rms; });
            if (cands.empty()) { std::printf("%s,,,,,,\n", name.c_str()); continue; }
            const auto& g0 = cands[0];
            const double ratio = cands.size() > 1 ? g0.rms / cands[1].rms : 0.0;
            std::printf("%s,%d,%d,%.0f,%.2f,%.2f,%.2f\n", name.c_str(), g0.ox, g0.oy, g0.dz, g0.rms / 100.0,
                        g0.coverage, ratio);
            std::fflush(stdout);
            PaintFootprint(tc, static_cast<float>(g0.ox), static_cast<float>(g0.oy), ratio < 0.8, wc, overlay);
            continue;
        }
        // Coarse: anchor the tile grid to the world grid by snapping x0/y0.
        const auto [b, s] = Search(wc, tc, 8);
        // Fine refinement in a +/-2 coarse-cell window around the best match.
        Grid tf;
        Rasterize(ttris, kFine, tf);
        const float cx = wc.x0 + b.ox * kCoarse - tc.x0;  // coarse translation (cm)
        const float cy = wc.y0 + b.oy * kCoarse - tc.y0;
        Match fb{0, 0, 1e30, 0, 0};
        float fdx = cx, fdy = cy;
        const int base_ox = static_cast<int>(std::lround((tf.x0 + cx - wf.x0) / kFine));
        const int base_oy = static_cast<int>(std::lround((tf.y0 + cy - wf.y0) / kFine));
        for (int dy = -8; dy <= 8; ++dy)
            for (int dx = -8; dx <= 8; ++dx) {
                const int ox = base_ox + dx, oy = base_oy + dy;
                double sum = 0, sum2 = 0;
                int n = 0, cells = 0;
                for (int y = 0; y < tf.h; ++y)
                    for (int x = 0; x < tf.w; ++x) {
                        const float tz = tf.get(x, y);
                        if (tz == kNone) continue;
                        ++cells;
                        const int wx = x + ox, wy = y + oy;
                        if (wx < 0 || wy < 0 || wx >= wf.w || wy >= wf.h) continue;
                        const float wz = wf.get(wx, wy);
                        if (wz == kNone) continue;
                        const double d = wz - tz;
                        sum += d; sum2 += d * d; ++n;
                    }
                if (!n || static_cast<double>(n) / cells < 0.5) continue;
                const double mean = sum / n;
                const double rms = std::sqrt(std::max(0.0, sum2 / n - mean * mean));
                if (rms < fb.rms) {
                    fb = {ox, oy, rms, mean, static_cast<double>(n) / cells};
                    fdx = wf.x0 + ox * kFine - tf.x0;
                    fdy = wf.y0 + oy * kFine - tf.y0;
                }
            }
        const double ratio = s.rms > 0 && s.rms < 1e29 ? b.rms / s.rms : 0.0;
        std::printf("%s,%.0f,%.0f,%.0f,%.2f,%.2f,%.2f\n", name.c_str(), fdx, fdy, fb.dz, fb.rms / 100.0,
                    fb.coverage, ratio);
        std::fflush(stdout);
        PaintFootprint(tc, fdx, fdy, ratio < 0.8, wc, overlay);
        } catch (const std::exception& e) {
            std::fprintf(stderr, "%s: %s\n", name.c_str(), e.what());
            std::printf("%s,,,,,,\n", name.c_str());
        }
    }
    if (char* path = nullptr; _dupenv_s(&path, &pgm_len, "REGISTER_TILES_OVERLAY") == 0 && path) {
        FILE* f = nullptr;
        if (fopen_s(&f, path, "wb") == 0 && f) {
            // RGB: world height in red/green/blue base, tile footprints in green.
            std::fprintf(f, "P6 %d %d 255\n", wc.w, wc.h);
            float lo = 1e30f, hi = -1e30f;
            for (float v : wc.z) if (v != kNone) { lo = std::min(lo, v); hi = std::max(hi, v); }
            for (int y = wc.h - 1; y >= 0; --y)
                for (int x = 0; x < wc.w; ++x) {
                    const float v = wc.get(x, y);
                    const int g = v == kNone ? 0 : 30 + static_cast<int>(120.0f * (v - lo) / std::max(1.0f, hi - lo));
                    const unsigned char o = overlay[static_cast<size_t>(y) * wc.w + x];
                    const int r = o == 60 ? 255 : g, gg = o ? std::max<int>(g, o) : g, b = o == 60 ? 0 : g;
                    std::fputc(std::clamp(r, 0, 255), f);
                    std::fputc(std::clamp(gg, 0, 255), f);
                    std::fputc(std::clamp(o && o != 60 ? g / 2 : b, 0, 255), f);
                }
            std::fclose(f);
        }
        std::free(path);
    }
    return 0;
}
