// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "SDL3/SDL.h"
#include "common/types.h"

namespace Input {

enum MouseMode {
    Off = 0,
    Joystick,
    Gyro,
    Touchpad,
};

bool ToggleMouseModeTo(MouseMode m);
/// Graffiti: the mouse aims the spray can (turns the virtual controller) and left click sprays.
bool SprayAimActive();
/// Turns spray-can aiming on or off; off gives the mouse back to the camera.
void SetSprayAim(GameController* controller, bool on);
/// Graffiti with a pad: the right stick (-1..1 each way) aims the can like the mouse does.
void SetPadCanAim(float x, float y);
void SetMouseToJoystick(int joystick);
void SetMouseParams(float mouse_deadzone_offset, float mouse_speed, float mouse_speed_offset);
float GetMouseSpeed();
void SetMouseSpeed(float mouse_speed);
void SetMouseGyroRollMode(bool mode);
/// The mouse turns the game's camera 1:1 (Core::MouseAim) instead of tilting the right stick.
bool MouseAimActive();
/// T held (sdl_window.cpp): the mouse places a finger on the touchpad and turns nothing else.
void SetFingerHeld(bool held);

void EmulateJoystick(GameController* controller, u32 interval);
void EmulateGyro(GameController* controller, u32 interval);
bool HandleTouchpadMouseEvent(GameController* controller, const SDL_Event& event);

void ApplyMouseInputBlockers();

// Polls the mouse for changes
Uint32 MousePolling(void* param, Uint32 id, Uint32 interval);

} // namespace Input
