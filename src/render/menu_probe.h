// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <optional>
#include <span>
#include <vector>

#include "common/types.h"

/// Reads the rows of the game's list pages (Options and the like) off its picture, so the mouse can
/// work them: the game has no pointer and doesn't say where its rows are or which one is picked.
/// While the pause menu shows, the presenter copies the list's part of the display buffer back
/// every other frame; Analyse finds the text lines in it, which of them are items (indented under
/// a heading) and which one is gold (the selection), in the game's 1920x1080 frame.
namespace Render::MenuProbe {

/// Where the list sits in the game's 1920x1080 frame (its OPTIONS page, measured): labels from
/// x 412 (headings from 384), values right-aligned at 981, rows 35 apart from y 296 to 976.
/// The whole frame is copied: the list, the controller diagram on the Options page and the
/// prompt boxes around the edges.
constexpr u32 RegionLeft = 0;
constexpr u32 RegionTop = 0;
constexpr u32 RegionRight = 1920;
constexpr u32 RegionBottom = 1080;
constexpr u32 ListLeft = 330;
constexpr u32 ListTop = 230;
constexpr u32 ListBottom = 1000;
/// The list ends here; right of it, on the Options page, the PS4 controller diagram with its
/// labels (ZOOM ... TURN).
constexpr u32 ListRight = 1010;
/// Labels and values are told apart by this x.
constexpr u32 ValueColumn = 690;
/// The list's scroll bar (measured on the PC Settings page, 11-06): thumb columns, the band a
/// pointer grabs it in and how far it travels.
constexpr u32 ThumbLeft = 1026;
constexpr u32 ThumbRight = 1039;
constexpr float BarGrabLeft = 1010.0f;
constexpr float BarGrabRight = 1056.0f;
constexpr u32 TrackTop = 222;
constexpr u32 TrackBottom = 990;

struct Item {
    float top;    ///< 1080p y of the text line
    float bottom;
    bool has_value; ///< Text or a bar in the value column (a setting to change, not a button).
    float value_left = 0.0f; ///< Where its value is drawn (1080p x), 0 if none.
    float value_right = 0.0f;
    int ordinal;    ///< Its place among the page's lines, headings included.
};

/// The pause screens' prompt boxes, clickable (1080p rects, measured on the game's pages).
enum class Zone : u8 { PageLeft, PageRight, Details, OptionsAndSaves, Back, Count };
struct ZoneRect {
    u32 x0, y0, x1, y1;
};
constexpr ZoneRect ZoneRects[] = {
    {0, 30, 262, 95},        // "RMB" (L2): the page to the left
    {1656, 30, 1920, 95},    // "LMB" (R2): the page to the right
    {0, 990, 268, 1047},     // "Spc Details" (Cross)
    {1541, 990, 1916, 1047}, // "[G] Options and Saves" (Triangle)
    {1636, 938, 1912, 996},  // "[E] Back" (Circle)
};

/// The pause screen's two stacked cards right of the front one (the focused card, left): upper
/// (behind) and lower (in front), measured with the map in front. Their top parts, which neither
/// covers, give each card's colours (CardColours): the cards are told apart by them.
struct CardRect {
    u32 x0, y0, x1, y1;
};
constexpr CardRect CardSamples[2] = {{1220, 250, 1550, 450}, {1265, 460, 1660, 660}};
constexpr int CardCells = 32; ///< 8 x 4 cells
using CardColours = std::array<std::array<float, 3>, CardCells>;

/// The POWERS page (skill tree) left of its info panel. The selected node has four gold corner
/// brackets around it, each with a small solid triangle in its inner corner (~10 px); the nodes
/// are grey panels (measured on one screenshot, 2026-11-02).
constexpr u32 TreeLeft = 40;
constexpr u32 TreeTop = 120;
constexpr u32 TreeRight = 1270;
constexpr u32 TreeBottom = 1010;
struct Rect {
    u32 x0, y0, x1, y1;
    bool Contains(float x, float y, float margin = 0.0f) const {
        return x >= static_cast<float>(x0) - margin && x < static_cast<float>(x1) + margin &&
               y >= static_cast<float>(y0) - margin && y < static_cast<float>(y1) + margin;
    }
};

struct Layout {
    std::vector<Item> items;
    /// The skill tree's selected node (its brackets' outer corners), when the page shows.
    std::optional<Rect> tree_selected;
    /// Mean colour of each cell of CardSamples (0-255).
    CardColours cards[2] = {};
    int selected = -1; ///< The gold item, -1 when none is.
    /// The Options page's controller diagram is on screen (its labels on both sides).
    bool diagram = false;
    /// Which prompt boxes have text in them.
    bool zones[static_cast<int>(Zone::Count)] = {};
    /// The pause screen's right prompt bar (y 990-1047): its text runs left to right ("[G] Options
    /// and Saves", "[P] PC Settings", "LMB Abandon Mission"), split where the gap is wider than
    /// between words.
    std::vector<std::pair<u32, u32>> bar_runs;
    /// The list's scroll bar thumb (grey, x 1026-1038 in its dark track, y 222-990), 1080p rows;
    /// -1 when the page has none.
    float thumb_top = -1.0f;
    float thumb_bottom = -1.0f;
    std::chrono::steady_clock::time_point taken;
};

/// The pause menu is on screen and no overlay covers it: the presenter copies the list back.
inline std::atomic<bool> g_wanted{false};

/// The presenter, with the copied region (RegionLeft..Right x RegionTop..Bottom scaled to the
/// display buffer's size): 4 bytes a pixel, blue first when `bgra`.
void Analyse(std::span<const u8> pixels, u32 width, u32 height, u32 pitch_pixels, bool bgra,
             float scale_x, float scale_y);

/// The newest rows found, if any were in the last half second.
std::optional<Layout> Latest();

} // namespace Render::MenuProbe
