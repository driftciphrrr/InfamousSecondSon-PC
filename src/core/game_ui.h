// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <chrono>
#include <optional>
#include <string>
#include <vector>

#include "common/types.h"

/// The game's own menus, from the inside. Every list the game shows with the pad (pause menu,
/// Options, confirm dialogs, powers) is a CMenu object: a sorted list of items, a focused item
/// key and a table of actions (button + focused item -> new focus, or a script event). A hook on
/// CMenu's per-frame input update (vtable slot 0x280) publishes the top menu's items and moves the
/// focus with the game's own setter, on the game's thread, when the pointer asks for an item.
/// docs/RE_UI.md has the layout. INFAMOUS_GAME_UI=0 leaves the game's code alone.
namespace Core::GameUi {

/// Patches the CMenu vtable once the eboot is loaded, before its entry runs.
void Install(VAddr eboot_base, u64 eboot_size);

/// The hook is in (the game's code matched).
bool Installed();

struct Item {
    s64 key;
    float left, top, right, bottom; ///< The item's rect (CUi +0x214), not yet calibrated.
    bool focused;
    bool reachable; ///< The D-pad can get here from the focused item.
};

/// The top menu as last seen by the hook. Plain data: never guest pointers to follow.
struct Snapshot {
    u64 menu = 0;       ///< Identity only.
    u32 generation = 0; ///< Bumped when the menu or its item list changes.
    u64 name = 0;       ///< The menu object's name hash.
    s64 focus = -1;
    bool pause_menu = false; ///< IS_PAUSE_MENU.
    bool accepts_input = false; ///< Active, not frozen, not in a transition.
    bool story_scrolls = false; ///< The title's menu, with the opening's story text on it.
    bool hub_actions = false;   ///< Has the actions only the pause screen's three cards have.
    std::vector<Item> items;
    std::chrono::steady_clock::time_point taken;
};

/// The latest snapshot, if the hook saw a top menu in the last quarter second.
std::optional<Snapshot> Latest();

/// The game's pause menu object is the top menu (any of its pages).
bool PauseMenuUp();
/// The title screen's menu is the top menu, its story text not started.
bool TitleMenuUp();
/// No menu of the game's is up but the title's (its story text counts), or none at all.
bool OnlyTitleOrNone();
/// The title screen's menu is the top menu, its story text too.
bool OnTitle();
/// The top menu is the pause screen itself (its cards, or one opened).
bool OnPauseScreen();
/// The pause screen with its three cards, no card opened.
bool OnPauseHub();
/// The top menu is a page under the pause screen (Options, PC Settings): back is Circle there.
bool OnSubPage();

/// The PC Settings page is ready: the game's Options page built with our rows only (its builder
/// was found and copied).
bool OptionsRowsReady();

/// The next Options page the game builds is the PC Settings page (until it closes).
void RequestPcPage();

/// The PC Settings page shows: every row of its list is a setting with values.
bool PcPageShown();

/// How many setting rows the PC Settings page has.
int PcRowCount();

/// What each line of the PC Settings page is set to, as shown, by the page's line number (see
/// OptionsSelection): empty for its headings.
struct PcValue {
    std::string text;
    bool locked = false; ///< The rules hold this row just now: dim, and its text says why.
};
std::vector<PcValue> PcValueTexts();

/// The setting row on a line of the PC Settings page, -1 for a heading.
int PcRowOfLine(int line);

/// The Options or PC Settings page's selected line (headings count), if it can be read: the
/// page's script keeps it. See SetDownStep.
std::optional<int> OptionsSelection();

/// How many lines the next Down press moves the selection on those pages: the script's handler
/// adds this literal to the selected line, so one press goes straight to a line, the highlight,
/// sound and scrolling all done by the game. 1 is the game's own. Whether it could be set.
bool SetDownStep(int step);

/// The mouse pressed left or right (`step`) on row `row` of the PC Settings page. A change the game
/// shows is seen by its text; if none comes soon this one is applied anyway.
void PcStepAsked(int row, int step);

/// The pause screen's own prompt bar shows "[P] PC Settings" (no prompt of ours to draw).
bool PcPromptInGame();

/// Every frame (overlay thread): arms the script trace while the pause menu shows and writes it
/// when the menu closes (diagnostic, ui_trace_N.bin in the log folder).
void OnFrame(bool menu_visible, u64 frame_number);

/// A key pressed while the trace runs, logged with its frame number to pair it with the trace.
void OnMenuKey(const char* key, u64 frame_number);

/// Focus `key` in the menu of snapshot (`menu`, `generation`) at its next update, if it's still
/// that menu and the D-pad could reach the item.
void RequestFocus(u64 menu, u32 generation, s64 key);

} // namespace Core::GameUi
