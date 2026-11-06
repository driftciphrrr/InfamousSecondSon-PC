// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"

/// The mouse on the game's own list pages (Options and the like), as on the PC settings page:
/// the selection follows the pointer; a click on the selected row confirms it (Cross), on its
/// value changes it (left click forward, right click back); a click on another row only selects
/// it; right click elsewhere goes back. The game has no
/// pointer, so this reads its rows off the picture (render/menu_probe.h) and presses the
/// D-pad, Cross and Circle for the player.
namespace ImGui::GameMenuMouse {

void Register();
void Unregister();

/// The pointer is over a row of a list page / over a row's value (sdl_window, menu mode).
bool OverList();
bool OverValue();
/// A left click here would confirm (Cross): off the list, or on the selected row's label, or on
/// the "Details" / "Options and Saves" boxes. ClickGoesBack: on the "[E] Back" box.
bool ClickConfirms();
bool ClickGoesBack();
/// The skill tree shows: the mouse drives its cursor (captured, no pointer).
bool CapturesMouse();

/// A left or right arrow key changed the selected row's value, on the PC Settings page.
void NoteValueKey(int step);

/// sdl_window, left button in menu mode: true when handled here (a value stepped, or a click on
/// a row not selected yet, which only selects it); the release of a press handled here is too.
/// False: Cross, as before.
bool OnLeftDown();
bool OnLeftUp();
/// sdl_window, right button over a list: the selected row's value stepped back, or Circle (back)
/// pressed off the values.
void OnRightDown();

/// The wheel or keys moved the selection: the pointer stops pulling it.
void CancelFollow();

/// Menu mode ended: taps still to send, a pending value step and a press or drag are dropped.
void Cancel();

/// sdl_window, a left press OnLeftDown didn't take (off the lists and prompt boxes) and its
/// release: a click is Cross on release, a long press holds Cross, a drag pans the map with the
/// left stick. OnMotion: pointer movement in menu mode, in 1080p pixels.
void PressDown();
void PressUp();
void OnMotion(float dx, float dy);

/// A pad button pressed for the game for a moment (released by a timer).
void Tap(u32 button);
/// A pad button held for a key: pressed now, released HoldMs after the key so a short press
/// still spans one of the game's frames.
void Hold(u32 button, bool down);

/// The presenter, each flip: reads whether the game's clock stands (its pause menu) and ends
/// the window's menu mode when the menu closed some way Escape didn't tell.
void SyncPause();

} // namespace ImGui::GameMenuMouse
