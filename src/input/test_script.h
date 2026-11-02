// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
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

/// Plays timed pad input from the file INFAMOUS_TEST_SCRIPT names, so a test run can get from
/// the title screen into the game and do the same things every time without anyone at the
/// keyboard. Nothing happens without the variable. Lines are "<seconds from start> <command>":
///   press <button> [ms]         taps a button (default 150 ms)
///   hold <button> <ms>          holds it
///   stick <l|r> <x> <y> <ms>    tilts a stick, x and y from -1 to 1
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
            } else if (step.command == "quit") {
                LOG_INFO(Input, "Test script: quitting");
                std::quick_exit(0);
            }
        }
    }}.detach();
}

} // namespace Input
