// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "common/logging/log.h"
#include "core/libraries/pad/pad.h"
#include "input/controller.h"
#include "render/frame_trace.h"
#include "render/renderdoc.h"
#include "render/texture_cache/sampler.h"
#include "render/vulkan/vk_dlss.h"
#include "SDL3/SDL.h"

namespace Input {

/// With a test script running the physical mouse, keyboard and pads are ignored, so someone using
/// the PC meanwhile can't steer the run (the window takes the focus).
inline bool ScriptedInputOnly() {
    static const bool scripted = [] {
        const char* path = std::getenv("INFAMOUS_TEST_SCRIPT");
        return path && *path;
    }();
    return scripted;
}

/// Keyboard events a script sends (the "key" command) carry this keyboard id, and the script's own
/// SDL pad ("pad" commands) its joystick id, so they pass where the physical devices are ignored.
constexpr SDL_KeyboardID ScriptKeyboardId = 0x7e57;
inline std::atomic<SDL_JoystickID> script_pad_id{0};

inline bool FromScript(const SDL_Event& event) {
    switch (event.type) {
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP:
        return event.key.which == ScriptKeyboardId;
    case SDL_EVENT_GAMEPAD_AXIS_MOTION:
        return event.gaxis.which != 0 && event.gaxis.which == script_pad_id.load();
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
    case SDL_EVENT_GAMEPAD_BUTTON_UP:
        return event.gbutton.which != 0 && event.gbutton.which == script_pad_id.load();
    default:
        return false;
    }
}

/// An Xbox pad of SDL's own making, so a script goes through the same events, bindings and prompts
/// as a real one. Attached on the first "pad" command.
inline SDL_Joystick* ScriptPad() {
    static SDL_Joystick* pad = [] -> SDL_Joystick* {
        SDL_VirtualJoystickDesc desc;
        SDL_INIT_INTERFACE(&desc);
        desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
        desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
        desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
        desc.vendor_id = 0x045e;
        desc.product_id = 0x0b13; // Xbox Series X pad over Bluetooth
        desc.name = "Xbox Series X Controller";
        desc.button_mask = (1u << 15) - 1; // South .. D-pad right
        desc.axis_mask = (1u << SDL_GAMEPAD_AXIS_COUNT) - 1;
        const SDL_JoystickID id = SDL_AttachVirtualJoystick(&desc);
        script_pad_id.store(id);
        SDL_Joystick* joystick = id ? SDL_OpenJoystick(id) : nullptr;
        LOG_INFO(Input, "Test script: virtual Xbox pad {} ({})", id,
                 joystick ? "open" : SDL_GetError());
        return joystick;
    }();
    return pad;
}

/// Plays timed pad input from the file INFAMOUS_TEST_SCRIPT names, so a test run can get from
/// the title screen into the game and do the same things every time without anyone at the
/// keyboard. Nothing happens without the variable. Lines are "<seconds from start> <command>":
///   press <button> [ms]         taps a button (default 150 ms)
///   hold <button> <ms>          holds it
///   stick <l|r> <x> <y> <ms>    tilts a stick, x and y from -1 to 1
///   key <SDL key name> [ms]     a keyboard key (Escape, Tab, F, ...), through the window's events
///   pad <button> [ms]           a button of a virtual Xbox pad (SDL gamepad names: a b x y back
///                               start leftshoulder dpup ..., lefttrigger / righttrigger)
///   padstick <l|r> <x> <y> <ms> a stick of it
///   padconnect                  attaches it
///   mark <text>                 a line in the log
///   trace                       screenshot + frame trace of the next frames (as F12)
///   shot                        screenshot
///   quit                        ends the process
/// Buttons: cross circle square triangle l1 r1 l2 r2 l3 r3 up down left right options touchpad.
inline void StartTestScript(GameController* controller) {
    const char* path = std::getenv("INFAMOUS_TEST_SCRIPT");
    if (!path || !*path || !controller) {
        return;
    }
    struct Step {
        double at;
        std::string command;
        std::vector<std::string> args;
    };
    std::vector<Step> steps;
    std::ifstream file{path};
    std::string line;
    while (std::getline(file, line)) {
        if (const auto hash = line.find('#'); hash != std::string::npos) {
            line.resize(hash);
        }
        std::istringstream words{line};
        Step step{};
        if (!(words >> step.at >> step.command)) {
            continue;
        }
        std::string arg;
        while (words >> arg) {
            step.args.push_back(arg);
        }
        steps.push_back(std::move(step));
    }
    LOG_INFO(Input, "Test script: {} steps from {}", steps.size(), path);
    std::thread{[controller, steps = std::move(steps)] {
        using Libraries::Pad::OrbisPadButtonDataOffset;
        using namespace std::chrono;
        const auto start = steady_clock::now();
        const auto button = [](const std::string& name) {
            static const std::pair<const char*, OrbisPadButtonDataOffset> names[] = {
                {"cross", OrbisPadButtonDataOffset::Cross},
                {"circle", OrbisPadButtonDataOffset::Circle},
                {"square", OrbisPadButtonDataOffset::Square},
                {"triangle", OrbisPadButtonDataOffset::Triangle},
                {"l1", OrbisPadButtonDataOffset::L1},
                {"r1", OrbisPadButtonDataOffset::R1},
                {"l2", OrbisPadButtonDataOffset::L2},
                {"r2", OrbisPadButtonDataOffset::R2},
                {"l3", OrbisPadButtonDataOffset::L3},
                {"r3", OrbisPadButtonDataOffset::R3},
                {"up", OrbisPadButtonDataOffset::Up},
                {"down", OrbisPadButtonDataOffset::Down},
                {"left", OrbisPadButtonDataOffset::Left},
                {"right", OrbisPadButtonDataOffset::Right},
                {"options", OrbisPadButtonDataOffset::Options},
                {"touchpad", OrbisPadButtonDataOffset::TouchPad},
            };
            for (const auto& [text, value] : names) {
                if (name == text) {
                    return value;
                }
            }
            return OrbisPadButtonDataOffset::None;
        };
        const auto arg_ms = [](const Step& step, size_t index, int fallback) {
            return index < step.args.size() ? std::atoi(step.args[index].c_str()) : fallback;
        };
        const auto to_axis = [](double v) {
            return static_cast<int>(std::clamp(128.0 + v * 127.0, 0.0, 255.0));
        };
        for (const auto& step : steps) {
            std::this_thread::sleep_until(start + duration<double>(step.at));
            LOG_INFO(Input, "Test script at {:.1f} s: {}", step.at, step.command);
            if (step.command == "press" || step.command == "hold") {
                if (step.args.empty()) {
                    continue;
                }
                const auto pad_button = button(step.args[0]);
                const int ms = arg_ms(step, 1, 150);
                const bool trigger = pad_button == OrbisPadButtonDataOffset::L2 ||
                                     pad_button == OrbisPadButtonDataOffset::R2;
                const auto trigger_axis = pad_button == OrbisPadButtonDataOffset::L2
                                              ? Axis::TriggerLeft
                                              : Axis::TriggerRight;
                if (trigger) {
                    controller->Axis(trigger_axis, 255, false);
                } else {
                    controller->Button(pad_button, true);
                }
                std::this_thread::sleep_for(milliseconds(ms));
                if (trigger) {
                    controller->Axis(trigger_axis, 0, false);
                } else {
                    controller->Button(pad_button, false);
                }
            } else if (step.command == "trigger" && step.args.size() >= 2) {
                // trigger <l2|r2> <0-255>: stays there while the script goes on (hold waits).
                controller->Axis(step.args[0] == "l2" ? Axis::TriggerLeft : Axis::TriggerRight,
                                 std::clamp(std::atoi(step.args[1].c_str()), 0, 255), false);
            } else if (step.command == "key" && !step.args.empty()) {
                const SDL_Keycode key = SDL_GetKeyFromName(step.args[0].c_str());
                SDL_Event event{};
                event.type = SDL_EVENT_KEY_DOWN;
                event.key.which = ScriptKeyboardId;
                // Our own windows' keys need the window (a save dialog takes no others).
                if (SDL_Window** windows = SDL_GetWindows(nullptr)) {
                    event.key.windowID = windows[0] ? SDL_GetWindowID(windows[0]) : 0;
                    SDL_free(windows);
                }
                event.key.key = key;
                event.key.scancode = SDL_GetScancodeFromKey(key, nullptr);
                event.key.down = true;
                SDL_PushEvent(&event);
                std::this_thread::sleep_for(milliseconds(arg_ms(step, 1, 150)));
                event.type = SDL_EVENT_KEY_UP;
                event.key.down = false;
                SDL_PushEvent(&event);
            } else if (step.command == "padconnect") {
                ScriptPad();
            } else if (step.command == "pad" && !step.args.empty()) {
                SDL_Joystick* pad = ScriptPad();
                const int ms = arg_ms(step, 1, 150);
                if (const auto axis = SDL_GetGamepadAxisFromString(step.args[0].c_str());
                    axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER ||
                    axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) {
                    SDL_SetJoystickVirtualAxis(pad, axis, SDL_JOYSTICK_AXIS_MAX);
                    std::this_thread::sleep_for(milliseconds(ms));
                    SDL_SetJoystickVirtualAxis(pad, axis, SDL_JOYSTICK_AXIS_MIN);
                } else {
                    const auto pad_button = SDL_GetGamepadButtonFromString(step.args[0].c_str());
                    SDL_SetJoystickVirtualButton(pad, pad_button, true);
                    std::this_thread::sleep_for(milliseconds(ms));
                    SDL_SetJoystickVirtualButton(pad, pad_button, false);
                }
            } else if (step.command == "padstick" && step.args.size() >= 4) {
                SDL_Joystick* pad = ScriptPad();
                const bool left = step.args[0] == "l";
                const auto value = [](const std::string& text) {
                    return static_cast<Sint16>(
                        std::clamp(std::atof(text.c_str()), -1.0, 1.0) * 32767.0);
                };
                const int x = left ? SDL_GAMEPAD_AXIS_LEFTX : SDL_GAMEPAD_AXIS_RIGHTX;
                SDL_SetJoystickVirtualAxis(pad, x, value(step.args[1]));
                SDL_SetJoystickVirtualAxis(pad, x + 1, value(step.args[2]));
                std::this_thread::sleep_for(milliseconds(arg_ms(step, 3, 500)));
                SDL_SetJoystickVirtualAxis(pad, x, 0);
                SDL_SetJoystickVirtualAxis(pad, x + 1, 0);
            } else if (step.command == "mark") {
                LOG_INFO(Input, "Test script: {}", step.args.empty() ? "mark" : step.args[0]);
            } else if (step.command == "stick" && step.args.size() >= 4) {
                const bool left = step.args[0] == "l";
                const auto x_axis = left ? Axis::LeftX : Axis::RightX;
                const auto y_axis = left ? Axis::LeftY : Axis::RightY;
                controller->Axis(x_axis, to_axis(std::atof(step.args[1].c_str())), false);
                controller->Axis(y_axis, to_axis(std::atof(step.args[2].c_str())), false);
                std::this_thread::sleep_for(milliseconds(arg_ms(step, 3, 500)));
                controller->Axis(x_axis, 128, false);
                controller->Axis(y_axis, 128, false);
            } else if (step.command == "trace") {
                Render::RequestScreenshot(Render::ScreenshotRequest::GameOnly);
                Render::FrameTrace::Request();
            } else if (step.command == "shot") {
                Render::RequestScreenshot(Render::ScreenshotRequest::GameOnly);
            } else if (step.command == "fullshot") {
                // The presented picture (with DLSS upscaling the game's own buffer holds the HUD).
                Render::RequestScreenshot(Render::ScreenshotRequest::WithOverlays);
            } else if (step.command == "burst") {
                Render::RequestScreenshotBurst(static_cast<u32>(arg_ms(step, 0, 8)));
            } else if (step.command == "dlss" && step.args.size() >= 2) {
                // dlss jitter <0|1> / preset <name> / sharpness <name> / preaa <0|1> / dump <frames>.
                namespace Dlss = Render::Vk::Dlss;
                LOG_INFO(Input, "Test script: dlss {} {}", step.args[0], step.args[1]);
                if (step.args[0] == "jitter") {
                    Dlss::g_jitter_mode.store(static_cast<u8>(std::atoi(step.args[1].c_str())));
                } else if (step.args[0] == "dump") {
                    Dlss::g_dump_frames.store(std::atoi(step.args[1].c_str()));
                } else if (step.args[0] == "preaa") {
                    Dlss::g_pre_aa.store(step.args[1] == "1");
                } else if (step.args[0] == "preset") {
                    Dlss::g_preset.store(Dlss::PresetFromName(step.args[1]));
                } else if (step.args[0] == "sharpness") {
                    Dlss::g_sharpness.store(Dlss::SharpnessFromName(step.args[1]));
                }
            } else if (step.command == "texture" && !step.args.empty()) {
                // texture <low|medium|high|epic>: as PC settings do while playing.
                using Level = Render::TextureQualityLevel;
                const auto& name = step.args[0];
                Render::RequestTextureQuality(name == "low"      ? Level::Low
                                              : name == "medium" ? Level::Medium
                                              : name == "epic"   ? Level::Epic
                                                                 : Level::High);
            } else if (step.command == "quit") {
                LOG_INFO(Input, "Test script: quitting");
                std::quick_exit(0);
            }
        }
    }}.detach();
}

} // namespace Input
