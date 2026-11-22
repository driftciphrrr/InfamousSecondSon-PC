// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <cmath>

#include "common/assert.h"
#include "common/types.h"
#include "core/mouse_aim.h"
#include "imgui/kbm_help_layer.h"
#include "input/controller.h"
#include "input/input_handler.h"
#include "input/test_script.h"
#include "input_mouse.h"

#include <common/singleton.h>
#include "common/elf_info.h"
#include "common/game_serial.h"
#include <emulator.h>
#include "SDL3/SDL.h"

extern Frontend::WindowSDL* g_window;

namespace Input {

/// SDL's relative motion since the last call (drained either way), none in a scripted run.
static void RelativeMouseState(float* x, float* y) {
    SDL_GetRelativeMouseState(x, y);
    if (ScriptedInputOnly()) {
        *x = 0.0f;
        *y = 0.0f;
    }
}

extern std::list<std::pair<InputEvent, bool>> pressed_keys;

int mouse_joystick_binding = 0;
float mouse_deadzone_offset = 0.5, mouse_speed = 1, mouse_speed_offset = 0.1250;
bool mouse_gyro_roll_mode = false;
Uint32 mouse_polling_id = 0;
MouseMode mouse_mode = MouseMode::Off;
bool touchpad_dragging = false;
float touchpad_x = 0.5f;
float touchpad_y = 0.5f;

// Switches mouse to a set mode or turns mouse emulation off if it was already in that mode.
// Returns whether the mode is turned on.
bool ToggleMouseModeTo(MouseMode m) {
    if (mouse_mode == MouseMode::Touchpad && m != MouseMode::Touchpad) {
        touchpad_dragging = false;
        touchpad_x = 0.5f;
        touchpad_y = 0.5f;
        ImGui::KbmHelp::SetTouchpadDebug(false, 0.5f, 0.5f);
    }
    if (mouse_mode == m) {
        mouse_mode = MouseMode::Off;
    } else {
        mouse_mode = m;
    }
    return mouse_mode == m;
}

bool SprayAimActive() {
    return mouse_mode == MouseMode::Touchpad;
}

void SetSprayAim(GameController* controller, bool on) {
    if (on == SprayAimActive()) {
        return;
    }
    ToggleMouseModeTo(on ? MouseMode::Touchpad : MouseMode::Joystick);
    if (!on) {
        controller->SetTouchpadState(0, false, 0.5f, 0.5f);
        controller->Axis(Axis::TriggerRight, 0, false);
        constexpr float stopped_rotation[3] = {0.0f, 0.0f, 0.0f};
        controller->SetEmulatedRotationRate(stopped_rotation);
    }
}

std::atomic<float> pad_can_x{0.0f};
std::atomic<float> pad_can_y{0.0f};

void SetPadCanAim(float x, float y) {
    pad_can_x.store(x, std::memory_order_relaxed);
    pad_can_y.store(y, std::memory_order_relaxed);
}

void SetMouseToJoystick(int joystick) {
    mouse_joystick_binding = joystick;
}

void SetMouseParams(float mdo, float ms, float mso) {
    mouse_deadzone_offset = mdo;
    mouse_speed = ms;
    mouse_speed_offset = mso;
}

float GetMouseSpeed() {
    return mouse_speed;
}

void SetMouseSpeed(float speed) {
    mouse_speed = speed;
}

void SetMouseGyroRollMode(bool mode) {
    mouse_gyro_roll_mode = mode;
}

std::atomic<bool> finger_held{false};

void SetFingerHeld(bool held) {
    finger_held.store(held, std::memory_order_relaxed);
}

bool MouseAimActive() {
    return Core::MouseAim::Installed() && Core::MouseAim::Enabled() &&
           mouse_mode == MouseMode::Joystick &&
           mouse_joystick_binding != 1;
}

void EmulateJoystick(GameController* controller, u32 interval) {
    if (MouseAimActive()) {
        // The mouse turns the camera itself (Core::MouseAim, from the window's motion events);
        // SDL's relative motion is drained so another mouse mode doesn't start with a jump.
        float dx = 0, dy = 0;
        RelativeMouseState(&dx, &dy);
        return;
    }

    Axis axis_x, axis_y;
    switch (mouse_joystick_binding) {
    case 1:
        axis_x = Axis::LeftX;
        axis_y = Axis::LeftY;
        break;
    case 2:
        axis_x = Axis::RightX;
        axis_y = Axis::RightY;
        break;
    default:
        return; // no update needed
    }

    float d_x = 0, d_y = 0;
    RelativeMouseState(&d_x, &d_y);

    float output_speed =
        SDL_clamp(sqrt(d_x * d_x + d_y * d_y) * mouse_speed + mouse_speed_offset * 128,
                  mouse_deadzone_offset * 128, 128.0);

    float angle = atan2(d_y, d_x);
    float a_x = cos(angle) * output_speed, a_y = sin(angle) * output_speed;

    if (d_x != 0 || d_y != 0) {
        controller->Axis(axis_x, GetAxis(-0x80, 0x7f, a_x), false);
        controller->Axis(axis_y, GetAxis(-0x80, 0x7f, a_y), false);
    } else {
        controller->Axis(axis_x, GetAxis(-0x80, 0x7f, 0), false);
        controller->Axis(axis_y, GetAxis(-0x80, 0x7f, 0), false);
    }
}

void EmulateGyro(GameController* controller, u32 interval) {
    float d_x = 0, d_y = 0;
    RelativeMouseState(&d_x, &d_y);
    float gyro_from_mouse[3] = {-d_y / 100, -d_x / 100, 0.0f};
    if (mouse_gyro_roll_mode) {
        gyro_from_mouse[1] = 0.0f;
        gyro_from_mouse[2] = -d_x / 100;
    }
    controller->SetEmulatedRotationRate(gyro_from_mouse);
}

bool HandleTouchpadMouseEvent(GameController* controller, const SDL_Event& event) {
    if (mouse_mode != MouseMode::Touchpad) {
        return false;
    }

    switch (event.type) {
    case SDL_EVENT_MOUSE_MOTION:
        // Relative deltas are consumed by MousePolling and converted to
        // virtual controller rotation for graffiti nozzle aiming.
        break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP:
        if (event.button.button == SDL_BUTTON_LEFT) {
            touchpad_dragging = event.type == SDL_EVENT_MOUSE_BUTTON_DOWN;
            if (touchpad_dragging) {
                touchpad_x = 0.5f;
                touchpad_y = 0.5f;
            }
        } else if (event.button.button != SDL_BUTTON_RIGHT) {
            return false;
        }
        break;
    default:
        return false;
    }

    controller->Axis(Axis::TriggerRight, touchpad_dragging ? 0x7f : 0, false);
    controller->SetTouchpadState(0, false, touchpad_x, touchpad_y);
    if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN || event.type == SDL_EVENT_MOUSE_BUTTON_UP) {
        if (event.button.button == SDL_BUTTON_RIGHT) {
            controller->Button(Libraries::Pad::OrbisPadButtonDataOffset::TouchPad,
                               event.type == SDL_EVENT_MOUSE_BUTTON_DOWN);
        }
    }
    return true;
}

void EmulateTouchpad(GameController* controller, u32 interval) {
    if (Common::IsInfamousSecondSonTitle(Common::ElfInfo::Instance().GameSerial())) {
        // The mouse always turns the virtual controller, which moves the game's own nozzle
        // cursor, so it can be aimed before spraying; left click sprays (R2) where it points.
        float delta_x = 0.0f;
        float delta_y = 0.0f;
        RelativeMouseState(&delta_x, &delta_y);
        const float sensitivity = GetInfamousMouseSensitivity() / 25.0f;
        // 0.004 swung the nozzle across the board in a short flick (tester, 11-13).
        const float radians_per_pixel = 0.0015f * sensitivity;
        const float sample_seconds = std::max(interval, 1u) / 1000.0f;
        // A pad's right stick turns the can at up to 1.4 rad/s, finer near the middle
        // (pads without motion sensors: sdl_window.cpp's HandlePadCanMode).
        const auto stick = [](float v) {
            constexpr float Dead = 0.15f;
            const float a = std::abs(v);
            if (a < Dead) {
                return 0.0f;
            }
            const float t = (a - Dead) / (1.0f - Dead);
            return std::copysign(t * t * 1.4f, v);
        };
        const float pad_x = stick(pad_can_x.load(std::memory_order_relaxed));
        const float pad_y = stick(pad_can_y.load(std::memory_order_relaxed));
        const float world_rate[3] = {-delta_y * radians_per_pixel / sample_seconds - pad_y,
                                     -delta_x * radians_per_pixel / sample_seconds - pad_x, 0.0f};
        controller->SetEmulatedRotationRate(world_rate);
        controller->SetTouchpadState(0, false, touchpad_x, touchpad_y);
        // Only when the left button changes: written every poll, it held a pad's own R2 at 0
        // and the pad couldn't spray (sdl_window.cpp's pad can mode).
        static bool last_dragging = false;
        if (touchpad_dragging != last_dragging) {
            last_dragging = touchpad_dragging;
            controller->Axis(Axis::TriggerRight, touchpad_dragging ? 0x7f : 0, false);
        }
        return;
    }

    float x, y;
    SDL_MouseButtonFlags mouse_buttons = SDL_GetMouseState(&x, &y);
    if (ScriptedInputOnly()) {
        mouse_buttons = 0;
    }
    int window_width = 0;
    int window_height = 0;
    SDL_GetWindowSize(g_window->GetSDLWindow(), &window_width, &window_height);
    const bool dragging = (mouse_buttons & SDL_BUTTON_LMASK) != 0;
    controller->SetTouchpadState(0, dragging,
                                 window_width > 0 ? std::clamp(x / window_width, 0.0f, 1.0f)
                                                  : 0.5f,
                                 window_height > 0 ? std::clamp(y / window_height, 0.0f, 1.0f)
                                                   : 0.5f);
    // A graffiti stroke needs both a touchpad contact and R2 held. In touchpad
    // mode the normal mouse-button binding is intentionally blocked, so emit
    // full analog trigger pressure alongside the virtual finger contact here.
    controller->Axis(Axis::TriggerRight, dragging ? 0x7f : 0, false);
    controller->Button(Libraries::Pad::OrbisPadButtonDataOffset::TouchPad,
                       (mouse_buttons & SDL_BUTTON_RMASK) != 0);
}

void ApplyMouseInputBlockers() {
    switch (mouse_mode) {
    case MouseMode::Touchpad:
        for (auto& k : pressed_keys) {
            if (k.first.input.sdl_id == SDL_BUTTON_LEFT ||
                k.first.input.sdl_id == SDL_BUTTON_RIGHT) {
                k.second = true;
            }
        }
        break;
    default:
        break;
    }
}

Uint32 MousePolling(void* param, Uint32 id, Uint32 interval) {
    auto* controller = (GameController*)param;
    Core::MouseAim::Tick();
    if (finger_held.load(std::memory_order_relaxed)) {
        // The finger takes the mouse (sdl_window.cpp): the stick it tilts is let go and the
        // movement drained, so the camera neither turns now nor jumps after.
        float discarded_x, discarded_y;
        RelativeMouseState(&discarded_x, &discarded_y);
        if (mouse_mode == MouseMode::Joystick && mouse_joystick_binding == 2) {
            controller->Axis(Axis::RightX, GetAxis(-0x80, 0x7f, 0), false);
            controller->Axis(Axis::RightY, GetAxis(-0x80, 0x7f, 0), false);
        }
        return interval;
    }
    static MouseMode was_turning = MouseMode::Off;
    const bool turning = mouse_mode == MouseMode::Gyro || mouse_mode == MouseMode::Touchpad;
    if (was_turning != MouseMode::Off && mouse_mode != was_turning) {
        // Otherwise the last mouse movement keeps turning the controller after gyro or graffiti
        // aiming is off
        constexpr float no_rotation[3] = {0.0f, 0.0f, 0.0f};
        controller->SetEmulatedRotationRate(no_rotation);
    }
    if (turning && mouse_mode != was_turning) {
        // Movement made before aiming started doesn't swing the nozzle all at once
        float discarded_x, discarded_y;
        RelativeMouseState(&discarded_x, &discarded_y);
    }
    was_turning = turning ? mouse_mode : MouseMode::Off;
    static bool was_joystick = false;
    const bool is_joystick = mouse_mode == MouseMode::Joystick;
    if (was_joystick && !is_joystick && mouse_joystick_binding != 0) {
        // Otherwise the stick stays tilted by the last mouse movement and the camera keeps turning
        const Axis axis_x = mouse_joystick_binding == 1 ? Axis::LeftX : Axis::RightX;
        const Axis axis_y = mouse_joystick_binding == 1 ? Axis::LeftY : Axis::RightY;
        controller->Axis(axis_x, GetAxis(-0x80, 0x7f, 0), false);
        controller->Axis(axis_y, GetAxis(-0x80, 0x7f, 0), false);
    }
    if (is_joystick && !was_joystick) {
        // Drop the movement made while the mouse wasn't looking (e.g. in a menu), so the camera
        // doesn't jump by all of it at once
        float discarded_x, discarded_y;
        RelativeMouseState(&discarded_x, &discarded_y);
    }
    was_joystick = is_joystick;
    switch (mouse_mode) {
    case MouseMode::Joystick:
        EmulateJoystick(controller, interval);
        break;
    case MouseMode::Gyro:
        EmulateGyro(controller, interval);
        break;
    case MouseMode::Touchpad:
        EmulateTouchpad(controller, interval);
        break;

    default:
        break;
    }
    return mouse_mode == MouseMode::Touchpad ? 8 : interval;
}

} // namespace Input
