// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"

/// inFAMOUS: skipping its pre-rendered cutscenes (art/movies/cutscene/*.bsf, raw H.264 the game
/// streams from disk and decodes with sceVideodec; their sound plays alongside). A prompt shows
/// in the bottom-right corner for the first seconds of a movie and while Tab is held; holding Tab
/// fills a ring, and once full the movie reads as ended, so the game's player finishes it. The
/// picture and sound fade out, the game's own movie stop ends the movie (InstallMovieHook), and
/// the game clock runs 16x while it's black, so cutscenes the game plays itself (the opening's
/// story text, scenes in the engine: the player's control taken and the UI hidden) run to their
/// end too; picture and sound come back once the cutscene is over. Splash logos
/// (splash_*.bsf) are left alone.
namespace Core::CutsceneSkip {

/// Before the eboot's entry runs: the hook in the game's movie manager that stops the playing
/// movie the game's own way when a skip asks for it.
void InstallMovieHook(VAddr eboot_base, u64 eboot_size);

/// The file system, as a cutscene movie opens / closes.
void MovieOpened();
void MovieClosed();
/// Reads of a cutscene movie return nothing (its end) from now on.
bool ReadsEnded();
/// A cutscene movie's file is open (it may not play yet: the opening's story text).
bool MovieOpen();

/// hotkey_skip_cutscene (Tab) down / up.
void SetKeyHeld(bool held);
/// The pad's skip button (Circle / B) down / up: counts only where a skip is offered.
void SetPadHeld(bool held);
/// Escape, Enter or Space down / up: skips the opening's story text, as Tab does.
void SetStoryKeyHeld(bool held);
/// The opening's story text is on screen.
bool StoryTextShown();

/// A scene in the engine holds the player's control. The karma choices show their prompts in such
/// a scene, and it waits there for the choice.
bool InEngineScene();
/// A left click now may be a karma choice's R2: a scene holds the player's control. Logs the
/// game's hands-off and hide-UI counts when they change between clicks.
bool InChoiceScene();

/// A mouse button or the R key was pressed in gameplay: it may have been a scene's choice, so
/// the scene can be skipped again.
void NoteChoiceInput();

/// Every frame, on the ImGui thread: the prompt, its ring and the fade (picture and sound).
void Draw();

/// The game clock's timeline scales C, B, A and D (1 while playing; the pause menu stops the
/// game's time). False before the game's code was checked.
bool ReadTimelineScales(float out[4]);

} // namespace Core::CutsceneSkip
