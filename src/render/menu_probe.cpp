// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <mutex>

#include <fmt/format.h>

#include "common/logging/log.h"
#include "render/menu_probe.h"

namespace Render::MenuProbe {

namespace {

std::mutex g_mutex;
Layout g_layout;
bool g_have = false;
/// What was logged last (rows, selection, diagram), so a line goes out only when it changes.
int g_logged_items = -1, g_logged_selected = -2;
bool g_logged_diagram = false;
u32 g_log_lines = 0;

/// A text line of the list: its rows and what is in it.
struct Band {
    u32 top = 0, bottom = 0; ///< 1080p rows, inclusive
    u32 left = ~0u;          ///< leftmost bright pixel of the label column (1080p x)
    u32 bright = 0, gold = 0, value = 0;
    u32 value_left = ~0u, value_right = 0; ///< the value column's ink, 1080p x
};

/// The skill tree's selected node (Layout::tree_selected) from the gold of each 1080p pixel.
template <typename IsGold>
void FindTree(Layout& layout, IsGold is_gold) {
    constexpr u32 W = TreeRight - TreeLeft;
    constexpr u32 H = TreeBottom - TreeTop;
    static std::vector<u8> gold;
    gold.assign(size_t{W} * H, 0);
    for (u32 y = 0; y < H; ++y) {
        for (u32 x = 0; x < W; ++x) {
            gold[size_t{y} * W + x] = is_gold(TreeLeft + x, TreeTop + y) ? 1 : 0;
        }
    }
    // Solid gold: 3x3 all gold. Lines and panel borders are thinner; the bracket triangles,
    // the link squares and the emblem's bits are solid. Gathered into blobs.
    std::vector<Rect> blobs;
    u32 solid_count = 0;
    for (u32 y = 0; y + 2 < H; ++y) {
        for (u32 x = 0; x + 2 < W; ++x) {
            bool solid = true;
            for (u32 j = 0; j < 3 && solid; ++j) {
                for (u32 i = 0; i < 3 && solid; ++i) {
                    solid = gold[size_t{y + j} * W + x + i] != 0;
                }
            }
            if (!solid) {
                continue;
            }
            if (++solid_count > 20000) {
                return; // a gold picture, not the tree
            }
            const u32 px = TreeLeft + x, py = TreeTop + y;
            bool merged = false;
            for (Rect& b : blobs) {
                if (px + 8 >= b.x0 && px <= b.x1 + 8 && py + 8 >= b.y0 && py <= b.y1 + 8) {
                    b.x0 = std::min(b.x0, px);
                    b.y0 = std::min(b.y0, py);
                    b.x1 = std::max(b.x1, px + 3);
                    b.y1 = std::max(b.y1, py + 3);
                    merged = true;
                    break;
                }
            }
            if (!merged) {
                if (blobs.size() >= 256) {
                    return; // a gold picture, not the tree
                }
                blobs.push_back(Rect{px, py, px + 3, py + 3});
            }
        }
    }
    std::erase_if(blobs, [](const Rect& b) { return b.x1 - b.x0 > 16 || b.y1 - b.y0 > 16; });
    // Four (or three) small blobs on the corners of a node-sized rectangle.
    const auto near = [](u32 a, u32 b) { return (a > b ? a - b : b - a) <= 6; };
    int best_corners = 0;
    Rect best{};
    for (const Rect& tl : blobs) {
        for (const Rect& br : blobs) {
            if (br.x0 < tl.x0 + 60 || br.x0 > tl.x0 + 700 || br.y0 < tl.y0 + 40 ||
                br.y0 > tl.y0 + 320) {
                continue;
            }
            int corners = 2;
            for (const Rect& b : blobs) {
                corners += (near(b.x0, br.x0) && near(b.y0, tl.y0)) ||
                                   (near(b.x0, tl.x0) && near(b.y0, br.y0))
                               ? 1
                               : 0;
            }
            if (corners > best_corners) {
                best_corners = corners;
                best = Rect{tl.x0, tl.y0, br.x1, br.y1};
            }
        }
    }
    if (best_corners < 3) {
        return;
    }
    // The brackets' arms reach ~6 px beyond their triangles.
    best.x0 = best.x0 >= 6 ? best.x0 - 6 : 0;
    best.y0 = best.y0 >= 6 ? best.y0 - 6 : 0;
    best.x1 += 6;
    best.y1 += 6;
    layout.tree_selected = best;
}

} // Anonymous namespace

void Analyse(std::span<const u8> pixels, u32 width, u32 height, u32 pitch_pixels, bool bgra,
             float scale_x, float scale_y) {
    if (width == 0 || height == 0 || pixels.size() < size_t{pitch_pixels} * height * 4) {
        return;
    }
    // The pixel at a 1080p position (nearest): the game's white (~236) or gold (244, 182, 24)
    // text; the panels behind are dark.
    enum Kind { None, White, Gold };
    const auto at = [&](u32 x, u32 y) {
        const u32 px = std::min(width - 1, static_cast<u32>(x * scale_x));
        const u32 py = std::min(height - 1, static_cast<u32>(y * scale_y));
        const u8* p = pixels.data() + (size_t{py} * pitch_pixels + px) * 4;
        const int r = bgra ? p[2] : p[0];
        const int g = p[1];
        const int b = bgra ? p[0] : p[2];
        if (r >= 170 && g >= 110 && g <= 215 && b <= 110 && r - b >= 100) {
            return Gold;
        }
        return std::min({r, g, b}) >= 150 ? White : None;
    };
    const auto count = [&](u32 x0, u32 y0, u32 x1, u32 y1) {
        u32 n = 0;
        for (u32 y = y0; y < y1; ++y) {
            for (u32 x = x0; x < x1; ++x) {
                n += at(x, y) != None ? 1 : 0;
            }
        }
        return n;
    };
    // Per 1080p row of the list: bright label pixels, gold ones, bright value pixels and the
    // leftmost bright label pixel.
    constexpr u32 Rows = ListBottom - ListTop;
    std::vector<Band> rows(Rows);
    for (u32 ry = 0; ry < Rows; ++ry) {
        Band& row = rows[ry];
        const u32 y = ListTop + ry;
        for (u32 x = ListLeft; x < ListRight; ++x) {
            const Kind kind = at(x, y);
            if (kind == None) {
                continue;
            }
            if (x >= ValueColumn) {
                ++row.value;
                row.value_left = std::min(row.value_left, x);
                row.value_right = std::max(row.value_right, x);
                continue;
            }
            ++row.bright;
            row.gold += kind == Gold ? 1 : 0;
            row.left = std::min(row.left, x);
        }
    }
    // The diagram's labels: ZOOM / SPECIAL POWER on the left (x 1106, y 408 and 461), MAIN
    // ATTACK ... MELEE right-aligned at 1793 (y 406 to 643).
    const u32 diagram_left = count(1100, 395, 1250, 480);
    const u32 diagram_right = count(1650, 395, 1800, 660);
    // Lines of text: rows with label pixels, with gaps of up to 3 rows inside (dots, thin
    // strokes). Value-only lines (no label) aren't rows of the list.
    std::vector<Band> bands;
    Band current;
    u32 gap = 0;
    bool open = false;
    const auto close = [&] {
        const u32 h = current.bottom - current.top + 1;
        if (open && h >= 8 && h <= 48 && current.bright >= 12) {
            bands.push_back(current);
        }
        open = false;
    };
    for (u32 ry = 0; ry < Rows; ++ry) {
        const Band& row = rows[ry];
        const u32 y = ListTop + ry;
        if (row.bright >= 2) {
            if (!open) {
                current = Band{.top = y, .bottom = y};
                open = true;
            }
            current.bottom = y;
            current.left = std::min(current.left, row.left);
            current.bright += row.bright;
            current.gold += row.gold;
            current.value += row.value;
            current.value_left = std::min(current.value_left, row.value_left);
            current.value_right = std::max(current.value_right, row.value_right);
            gap = 0;
        } else if (open) {
            current.value += row.value;
            current.value_left = std::min(current.value_left, row.value_left);
            current.value_right = std::max(current.value_right, row.value_right);
            if (++gap > 3) {
                close();
            }
        }
    }
    close();

    Layout layout;
    layout.taken = std::chrono::steady_clock::now();
    layout.diagram = diagram_left >= 30 && diagram_right >= 150;
    for (int z = 0; z < static_cast<int>(Zone::Count); ++z) {
        const ZoneRect& r = ZoneRects[z];
        // Sampled every other pixel: a short word fills ~60 of them.
        u32 n = 0;
        for (u32 y = r.y0; y < r.y1; y += 2) {
            for (u32 x = r.x0; x < r.x1; x += 2) {
                n += at(x, y) != None ? 1 : 0;
            }
        }
        layout.zones[z] = n >= 40;
    }
    for (int c = 0; c < 2; ++c) {
        const CardRect& r = CardSamples[c];
        for (int cell = 0; cell < CardCells; ++cell) {
            const u32 cx0 = r.x0 + (r.x1 - r.x0) * (cell % 8) / 8;
            const u32 cx1 = r.x0 + (r.x1 - r.x0) * (cell % 8 + 1) / 8;
            const u32 cy0 = r.y0 + (r.y1 - r.y0) * (cell / 8) / 4;
            const u32 cy1 = r.y0 + (r.y1 - r.y0) * (cell / 8 + 1) / 4;
            float sum[3] = {};
            u32 n = 0;
            for (u32 y = cy0; y < cy1; y += 3) {
                for (u32 x = cx0; x < cx1; x += 3) {
                    const u32 px = std::min(width - 1, static_cast<u32>(x * scale_x));
                    const u32 py = std::min(height - 1, static_cast<u32>(y * scale_y));
                    const u8* p = pixels.data() + (size_t{py} * pitch_pixels + px) * 4;
                    sum[0] += bgra ? p[2] : p[0];
                    sum[1] += p[1];
                    sum[2] += bgra ? p[0] : p[2];
                    ++n;
                }
            }
            for (int k = 0; k < 3; ++k) {
                layout.cards[c][cell][k] = n ? sum[k] / static_cast<float>(n) : 0.0f;
            }
        }
    }
    {
        constexpr u32 BarX0 = 700, BarX1 = 1920, BarY0 = 1002, BarY1 = 1036;
        constexpr u32 RunGap = 22; ///< wider than a space between words at this size
        u32 run_start = 0, last_ink = 0;
        bool in_run = false;
        for (u32 x = BarX0; x < BarX1; ++x) {
            bool ink = false;
            for (u32 y = BarY0; y < BarY1 && !ink; y += 2) {
                ink = at(x, y) != None;
            }
            if (ink) {
                if (!in_run) {
                    in_run = true;
                    run_start = x;
                }
                last_ink = x;
            } else if (in_run && x - last_ink > RunGap) {
                layout.bar_runs.emplace_back(run_start, last_ink + 1);
                in_run = false;
            }
        }
        if (in_run) {
            layout.bar_runs.emplace_back(run_start, last_ink + 1);
        }
    }
    {
        // The scroll bar's thumb: neutral grey (79 on the 11-06 shot) on its darker track, across
        // the thumb's columns, the panel left of it darker still. The longest such run of rows.
        const auto rgb = [&](u32 x, u32 y) {
            const u32 px = std::min(width - 1, static_cast<u32>(x * scale_x));
            const u32 py = std::min(height - 1, static_cast<u32>(y * scale_y));
            const u8* p = pixels.data() + (size_t{py} * pitch_pixels + px) * 4;
            return std::array<int, 3>{bgra ? p[2] : p[0], p[1], bgra ? p[0] : p[2]};
        };
        const auto grey = [&](u32 x, u32 y, int& low) {
            const auto c = rgb(x, y);
            low = std::min({c[0], c[1], c[2]});
            const int high = std::max({c[0], c[1], c[2]});
            return low >= 45 && high <= 185 && high - low <= 20;
        };
        u32 run_start = 0, run = 0, best_start = 0, best = 0;
        for (u32 y = TrackTop; y < TrackBottom; ++y) {
            int a = 0, b = 0, c = 0;
            const auto panel = rgb(1016, y);
            const int panel_high = std::max({panel[0], panel[1], panel[2]});
            const bool thumb = grey(ThumbLeft + 3, y, a) && grey((ThumbLeft + ThumbRight) / 2, y, b) &&
                               grey(ThumbRight - 3, y, c) &&
                               panel_high + 20 <= std::min({a, b, c});
            if (thumb) {
                if (run++ == 0) {
                    run_start = y;
                }
                if (run > best) {
                    best = run;
                    best_start = run_start;
                }
            } else {
                run = 0;
            }
        }
        if (best >= 8) {
            layout.thumb_top = static_cast<float>(best_start);
            layout.thumb_bottom = static_cast<float>(best_start + best);
        }
    }
    // A list's gold text can read as brackets, so this doesn't take the rows away: the menu mouse
    // uses each only on the page it belongs to.
    FindTree(layout, [&](u32 x, u32 y) { return at(x, y) == Gold; });
    int ordinal = -1;
    for (const Band& band : bands) {
        if (band.left >= 370 && band.left <= 445) {
            ++ordinal; // a heading or an item: the page's own list holds both
        }
        // Items are indented under their headings (x 412 against 384).
        if (band.left < 400 || band.left > 445) {
            continue;
        }
        if (band.gold * 2 >= band.bright && band.gold >= 6) {
            layout.selected = static_cast<int>(layout.items.size());
        }
        layout.items.push_back(Item{
            .top = static_cast<float>(band.top),
            .bottom = static_cast<float>(band.bottom),
            .has_value = band.value >= 6,
            .value_left = band.value >= 6 ? static_cast<float>(band.value_left) : 0.0f,
            .value_right = band.value >= 6 ? static_cast<float>(band.value_right + 1) : 0.0f,
            .ordinal = ordinal,
        });
    }
    // What was found, when it changes (the thresholds come from one screenshot of the page).
    if (g_log_lines < 300 &&
        (static_cast<int>(layout.items.size()) != g_logged_items ||
         layout.selected != g_logged_selected || layout.diagram != g_logged_diagram)) {
        ++g_log_lines;
        g_logged_items = static_cast<int>(layout.items.size());
        g_logged_selected = layout.selected;
        g_logged_diagram = layout.diagram;
        std::string lines;
        for (size_t i = 0; i < bands.size() && i < 16; ++i) {
            lines += fmt::format(" [y{} h{} x{} b{} g{} v{}]", bands[i].top,
                                 bands[i].bottom - bands[i].top + 1, bands[i].left,
                                 bands[i].bright, bands[i].gold, bands[i].value);
        }
        LOG_INFO(Render_Vulkan,
                 "Menu probe: {}x{} {} copy, {} text lines, {} rows, row {} selected, diagram "
                 "{} ({}/{}), scroll thumb y {}-{}:{}",
                 width, height, bgra ? "BGRA" : "RGBA", bands.size(), layout.items.size(),
                 layout.selected, layout.diagram, diagram_left, diagram_right, layout.thumb_top,
                 layout.thumb_bottom, lines);
        LOG_INFO(Render_Vulkan, "Menu probe: prompt boxes L2 {} R2 {} details {} options {} back {}",
                 layout.zones[0], layout.zones[1], layout.zones[2], layout.zones[3],
                 layout.zones[4]);
    }
    {
        // The skill tree, when it comes or goes.
        static bool logged_tree = false;
        static u32 tree_lines = 0;
        if (tree_lines < 100 && layout.tree_selected.has_value() != logged_tree) {
            ++tree_lines;
            logged_tree = layout.tree_selected.has_value();
            const Rect sel = layout.tree_selected.value_or(Rect{});
            LOG_INFO(Render_Vulkan, "Menu probe: tree selected {} [{},{} {}x{}]", logged_tree, sel.x0,
                     sel.y0, sel.x1 - sel.x0, sel.y1 - sel.y0);
        }
    }
    if (layout.items.size() < 3) {
        // No list on this page: the prompt boxes still count.
        layout.items.clear();
        layout.selected = -1;
    }
    std::scoped_lock lock{g_mutex};
    g_layout = std::move(layout);
    g_have = true;
}

std::optional<Layout> Latest() {
    std::scoped_lock lock{g_mutex};
    if (!g_have ||
        std::chrono::steady_clock::now() - g_layout.taken > std::chrono::milliseconds{500}) {
        return std::nullopt;
    }
    return g_layout;
}

} // namespace Render::MenuProbe
