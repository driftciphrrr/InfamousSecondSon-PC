// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <mutex>
#include <unordered_map>
#include <SDL3/SDL_events.h>
#include <SDL3/SDL_hints.h>
#include <SDL3/SDL_init.h>
#include <SDL3/SDL_properties.h>
#include <SDL3/SDL_timer.h>
#include <SDL3/SDL_video.h>
#include <cmrc/cmrc.hpp>
#include <stb_image.h>

#include "common/assert.h"
#include "common/elf_info.h"
#include "common/game_serial.h"
#include "common/io_file.h"
#include "common/logging/formatter.h"
#include "common/scope_exit.h"
#include "core/cutscene_skip.h"
#include "core/debug_state.h"
#include "core/devtools/layer.h"
#include "core/emulator_settings.h"
#include "core/game_ui.h"
#include "core/libraries/kernel/time.h"
#include "core/libraries/pad/pad.h"
#include "core/libraries/system/userservice.h"
#include "core/mouse_aim.h"
#include "core/device_text.h"
#include "core/pad_motion.h"
#include "core/user_settings.h"
#include "imgui/game_menu_mouse.h"
#include "imgui/kbm_help_layer.h"
#include "imgui/pc_settings_layer.h"
#include "render/game_menu.h"
#include "imgui/renderer/imgui_core.h"
#include "input/controller.h"
#include "input/input_handler.h"
#include "input/input_mouse.h"
#include "input/test_script.h"
#include "sdl_window.h"
#include "render/frame_trace.h"
#include "render/renderdoc.h"
#include "render/texture_cache/tex_replace.h"

#include <core/emulator_settings.h>

#include "core/libraries/mouse/sdl_mouse.h"


// Main thread only. A save / load dialog is up (WindowSDL::SetDialogCursor). Outside the Escape
// menu the mouse is captured for the camera (relative mode), where SDL reports no pointer
// position, so a dialog never saw where it was clicked.
static bool dialog_cursor = false;
static bool relative_before_dialog = false;

CMRC_DECLARE(res);

namespace Frontend {

using namespace Libraries::Pad;

static OrbisPadButtonDataOffset SDLGamepadToOrbisButton(u8 button) {
    using OPBDO = OrbisPadButtonDataOffset;

    switch (button) {
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN:
        return OPBDO::Down;
    case SDL_GAMEPAD_BUTTON_DPAD_UP:
        return OPBDO::Up;
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT:
        return OPBDO::Left;
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT:
        return OPBDO::Right;
    case SDL_GAMEPAD_BUTTON_SOUTH:
        return OPBDO::Cross;
    case SDL_GAMEPAD_BUTTON_NORTH:
        return OPBDO::Triangle;
    case SDL_GAMEPAD_BUTTON_WEST:
        return OPBDO::Square;
    case SDL_GAMEPAD_BUTTON_EAST:
        return OPBDO::Circle;
    case SDL_GAMEPAD_BUTTON_START:
        return OPBDO::Options;
    case SDL_GAMEPAD_BUTTON_TOUCHPAD:
        return OPBDO::TouchPad;
    case SDL_GAMEPAD_BUTTON_BACK:
        return OPBDO::TouchPad;
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER:
        return OPBDO::L1;
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER:
        return OPBDO::R1;
    case SDL_GAMEPAD_BUTTON_LEFT_STICK:
        return OPBDO::L3;
    case SDL_GAMEPAD_BUTTON_RIGHT_STICK:
        return OPBDO::R3;
    default:
        return OPBDO::None;
    }
}

/// DualShock 3 / 4 and DualSense pads: the game's own glyphs, and their real touchpad. Every other
/// pad (Xbox, generic XInput, Switch) gets Xbox prompts and the View-button touchpad below.
static bool IsPlayStationPad(SDL_JoystickID which) {
    switch (SDL_GetGamepadTypeForID(which)) {
    case SDL_GAMEPAD_TYPE_PS3:
    case SDL_GAMEPAD_TYPE_PS4:
    case SDL_GAMEPAD_TYPE_PS5:
        return true;
    default:
        return false;
    }
}

static Uint32 SDLCALL PollController(void* userdata, SDL_TimerID timer_id, Uint32 interval) {
    auto* controller = reinterpret_cast<Input::GameController*>(userdata);
    controller->PollState();
    if (interval == 8) { // player one's timer
        Core::PadMotion::Tick();
        // Graffiti reads the pad's motion: on a pad without sensors the can comes out by itself
        // (HandlePadCanMode, on the main thread).
        static bool was_graffiti = false;
        const bool graffiti =
            Core::PadMotion::GyroInUse() &&
            (was_graffiti ||
             Render::TexReplace::ActiveDevice() == Render::TexReplace::InputDevice::Xbox);
        if (graffiti != was_graffiti) {
            was_graffiti = graffiti;
            SDL_Event can{};
            can.type = graffiti ? SDL_EVENT_PAD_CAN_ON : SDL_EVENT_PAD_CAN_OFF;
            SDL_PushEvent(&can);
        }
        // Graffiti's tags say the spray trigger, on any device. It pauses reading the motion
        // between its steps.
        static u32 graffiti_left = 0;
        graffiti_left = Core::PadMotion::GyroInUse() ? 20000
                                                     : graffiti_left - std::min(graffiti_left, interval);
        Render::TexReplace::SetSpraying(graffiti_left > 0);
        Core::DeviceText::Tick();
    }
    return interval;
}

/// The arrow-key swipe: the finger goes down at the start, moves to the end 70 ms later and stays
/// there while the key is held (prompts that want the swipe held), lifting when it's let go.
struct TouchpadSwipeState {
    std::mutex mutex;
    Input::GameController* controller{};
    SDL_Keycode key{};
    float end_x{};
    float end_y{};
    bool moved{};
    bool key_held{};
    uintptr_t generation{};
};
static TouchpadSwipeState g_touchpad_swipe;

static Uint32 SDLCALL AdvanceTouchpadSwipe(void* userdata, SDL_TimerID, Uint32) {
    auto& swipe = g_touchpad_swipe;
    std::scoped_lock lock{swipe.mutex};
    if (reinterpret_cast<uintptr_t>(userdata) != swipe.generation) {
        return 0; // A newer swipe took over.
    }
    if (!swipe.moved) {
        swipe.controller->SetTouchpadState(0, true, swipe.end_x, swipe.end_y);
        swipe.moved = true;
        // Held: lifts on key up. Let go already: lift on the next tick.
        return swipe.key_held ? 0 : 70;
    }
    swipe.controller->SetTouchpadState(0, false, swipe.end_x, swipe.end_y);
    return 0;
}

/// Puts the finger down at the start; it moves to the end 70 ms later (AdvanceTouchpadSwipe).
static void StartTouchpadSwipe(Input::GameController* controller, SDL_Keycode key, float start_x,
                               float start_y, float end_x, float end_y) {
    auto& swipe = g_touchpad_swipe;
    std::scoped_lock lock{swipe.mutex};
    swipe.controller = controller;
    swipe.key = key;
    swipe.end_x = end_x;
    swipe.end_y = end_y;
    swipe.moved = false;
    swipe.key_held = true;
    ++swipe.generation;
    controller->SetTouchpadState(0, true, start_x, start_y);
    if (SDL_AddTimer(70, AdvanceTouchpadSwipe, reinterpret_cast<void*>(swipe.generation)) == 0) {
        controller->SetTouchpadState(0, false, start_x, start_y);
    }
}

/// The key (or stick direction) that started the swipe let go.
static void EndTouchpadSwipe(Input::GameController* controller, SDL_Keycode key) {
    auto& swipe = g_touchpad_swipe;
    std::scoped_lock lock{swipe.mutex};
    if (key == swipe.key && swipe.key_held) {
        swipe.key_held = false;
        if (swipe.moved) {
            // Held past the swipe: lift now (the timer already stopped).
            controller->SetTouchpadState(0, false, swipe.end_x, swipe.end_y);
        }
    }
}

static bool HandleInfamousTouchpadSwipe(Input::GameController* controller,
                                       const SDL_Event& event) {
    if (!Common::IsInfamousSecondSonTitle(Common::ElfInfo::Instance().GameSerial()) ||
        (event.type != SDL_EVENT_KEY_DOWN && event.type != SDL_EVENT_KEY_UP)) {
        return false;
    }

    float start_x = 0.5f;
    float start_y = 0.5f;
    float end_x = 0.5f;
    float end_y = 0.5f;
    switch (event.key.key) {
    case SDLK_UP:
        start_y = 0.88f;
        end_y = 0.12f;
        break;
    case SDLK_DOWN:
        start_y = 0.12f;
        end_y = 0.88f;
        break;
    case SDLK_LEFT:
        start_x = 0.88f;
        end_x = 0.12f;
        break;
    case SDLK_RIGHT:
        start_x = 0.12f;
        end_x = 0.88f;
        break;
    default:
        return false;
    }
    if (event.key.repeat) {
        return true;
    }

    if (event.type == SDL_EVENT_KEY_DOWN) {
        StartTouchpadSwipe(controller, event.key.key, start_x, start_y, end_x, end_y);
    } else {
        EndTouchpadSwipe(controller, event.key.key);
    }
    return true;
}

/// View (Back) on a pad without a touchpad (Xbox): the touchpad. Its binding (touchpad_center =
/// back) presses it with one finger; held on, a second finger joins after 150 ms as with Q / B
/// (moving a car). With View held, a push of the right stick lifts that touch and swipes the way
/// it points, as the arrow keys do (doors, conduits); the camera stays still meanwhile.
struct PadViewTouch {
    std::mutex mutex;
    Input::GameController* controller{};
    bool held{};
    bool swiping{};
    SDL_Keycode swipe_key{};
    SDL_TimerID both_thumbs{};
};
static PadViewTouch g_view_touch;

/// Not keycodes SDL sends: the right stick's four swipe directions.
constexpr SDL_Keycode PadSwipeUp = 0x7fff0001;
constexpr SDL_Keycode PadSwipeDown = 0x7fff0002;
constexpr SDL_Keycode PadSwipeLeft = 0x7fff0003;
constexpr SDL_Keycode PadSwipeRight = 0x7fff0004;

/// Lets go of View's touch (the second finger and the swipe; the binding lifts the first).
static void ReleasePadViewTouchLocked(PadViewTouch& t) {
    if (t.both_thumbs) {
        SDL_RemoveTimer(t.both_thumbs);
        t.both_thumbs = 0;
    }
    if (t.controller) {
        t.controller->SetTouchpadState(1, false, 0.75f, 0.5f);
        if (t.swiping) {
            EndTouchpadSwipe(t.controller, t.swipe_key);
        }
    }
    t.held = false;
    t.swiping = false;
}

/// Returns true when the event was used here and mustn't reach the bindings.
static bool HandlePadViewTouch(Input::GameController* controller, const SDL_Event* event) {
    auto& t = g_view_touch;
    if (event->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN || event->type == SDL_EVENT_GAMEPAD_BUTTON_UP) {
        const bool down = event->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN;
        const auto button = static_cast<SDL_GamepadButton>(event->gbutton.button);
        std::scoped_lock lock{t.mutex};
        if (button == SDL_GAMEPAD_BUTTON_BACK) {
            if (down && !t.held) {
                t.controller = controller;
                t.held = true;
                t.swiping = false;
                t.both_thumbs = SDL_AddTimer(
                    150,
                    [](void*, SDL_TimerID, Uint32) -> Uint32 {
                        auto& view = g_view_touch;
                        std::scoped_lock timer_lock{view.mutex};
                        view.both_thumbs = 0;
                        if (view.held && !view.swiping && view.controller) {
                            view.controller->SetTouchpadState(0, true, 0.25f, 0.5f);
                            view.controller->SetTouchpadState(1, true, 0.75f, 0.5f);
                        }
                        return 0;
                    },
                    nullptr);
            } else if (!down && t.held) {
                ReleasePadViewTouchLocked(t);
            }
            return false; // the binding presses / lets go of the touchpad
        }
        // View + D-pad raises the spray can (HandlePadCanMode): no touch meanwhile.
        if (down && t.held &&
            (button == SDL_GAMEPAD_BUTTON_DPAD_UP || button == SDL_GAMEPAD_BUTTON_DPAD_DOWN ||
             button == SDL_GAMEPAD_BUTTON_DPAD_LEFT || button == SDL_GAMEPAD_BUTTON_DPAD_RIGHT)) {
            ReleasePadViewTouchLocked(t);
        }
        return false;
    }
    if (event->type != SDL_EVENT_GAMEPAD_AXIS_MOTION ||
        (event->gaxis.axis != SDL_GAMEPAD_AXIS_RIGHTX &&
         event->gaxis.axis != SDL_GAMEPAD_AXIS_RIGHTY)) {
        return false;
    }
    std::scoped_lock lock{t.mutex};
    if (!t.held || Input::SprayAimActive()) {
        return false;
    }
    SDL_Gamepad* gp = SDL_GetGamepadFromID(event->gaxis.which);
    const float x = gp ? SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_RIGHTX) / 32767.0f : 0.0f;
    const float y = gp ? SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_RIGHTY) / 32767.0f : 0.0f;
    const float mag = std::max(std::abs(x), std::abs(y));
    if (!t.swiping && mag > 0.6f) {
        SDL_Keycode key;
        float sx = 0.5f, sy = 0.5f, ex = 0.5f, ey = 0.5f;
        if (std::abs(y) >= std::abs(x)) {
            key = y < 0 ? PadSwipeUp : PadSwipeDown;
            sy = y < 0 ? 0.88f : 0.12f;
            ey = y < 0 ? 0.12f : 0.88f;
        } else {
            key = x < 0 ? PadSwipeLeft : PadSwipeRight;
            sx = x < 0 ? 0.88f : 0.12f;
            ex = x < 0 ? 0.12f : 0.88f;
        }
        if (t.both_thumbs) {
            SDL_RemoveTimer(t.both_thumbs);
            t.both_thumbs = 0;
        }
        // View's press ends: a swipe is a finger moving, not the pad pressed in.
        controller->Button(Libraries::Pad::OrbisPadButtonDataOffset::TouchPad, false);
        controller->SetTouchpadState(1, false, 0.75f, 0.5f);
        controller->SetTouchpadState(0, false, 0.5f, 0.5f);
        // The camera stick goes back to the middle while it swipes.
        controller->Axis(Input::Axis::RightX, Input::GetAxis(-0x80, 0x7f, 0), false);
        controller->Axis(Input::Axis::RightY, Input::GetAxis(-0x80, 0x7f, 0), false);
        t.swiping = true;
        t.swipe_key = key;
        StartTouchpadSwipe(controller, key, sx, sy, ex, ey);
        LOG_INFO(Input, "Pad View + right stick: touchpad swipe {}",
                 key == PadSwipeUp     ? "up"
                 : key == PadSwipeDown ? "down"
                 : key == PadSwipeLeft ? "left"
                                       : "right");
    } else if (t.swiping && mag < 0.3f) {
        EndTouchpadSwipe(controller, t.swipe_key);
        t.swiping = false; // View still held: another push swipes again
        return true;
    }
    // Below a swipe's push the camera turns as usual; while swiping it stays still.
    return t.swiping;
}

static Uint32 SDLCALL PollControllerLightColour(void* userdata, SDL_TimerID timer_id,
                                                Uint32 interval) {
    auto* controller = reinterpret_cast<Input::GameController*>(userdata);
    controller->PollLightColour();
    return interval;
}

/// Moves the cursor, but never the one of someone using the PC while a test script runs.
static void WarpMouse(SDL_Window* window, float x, float y) {
    if (!Input::ScriptedInputOnly()) {
        SDL_WarpMouseInWindow(window, x, y);
    }
}

WindowSDL::WindowSDL(s32 width_, s32 height_, Input::GameControllers* controllers_,
                     std::string_view window_title)
    : width{width_}, height{height_}, controllers{*controllers_} {
    if (!SDL_SetHint(SDL_HINT_APP_NAME, "inFAMOUS Second Son")) {
        UNREACHABLE_MSG("Failed to set SDL window hint: {}", SDL_GetError());
    }
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        UNREACHABLE_MSG("Failed to initialize SDL video subsystem: {}", SDL_GetError());
    }
    // On macOS, the future Intel compatibility environment does not include camera frameworks.
    // Just skip initializing it entirely, no point in splitting old vs new OS versions here.
    if (!SDL_Init(SDL_INIT_CAMERA)) {
        LOG_ERROR(Input, "Failed to initialize SDL camera subsystem: {}", SDL_GetError());
    }
    SDL_InitSubSystem(SDL_INIT_AUDIO);

    SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetStringProperty(props, SDL_PROP_WINDOW_CREATE_TITLE_STRING,
                          std::string(window_title).c_str());
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_X_NUMBER, SDL_WINDOWPOS_CENTERED);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_Y_NUMBER, SDL_WINDOWPOS_CENTERED);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, width);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, height);
    SDL_SetNumberProperty(props, "flags", SDL_WINDOW_VULKAN);
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_RESIZABLE_BOOLEAN, true);
    // Creating the window directly in fullscreen avoids a visible windowed -> fullscreen
    // transition on startup. SDL sizes the window to the display and keeps the requested
    // width/height as the windowed size to restore when leaving fullscreen.
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_FULLSCREEN_BOOLEAN,
                           EmulatorSettings.IsFullScreen());
    // Test scripts run in the background: the window is never shown (minimized, nothing would be
    // presented and no screenshot made), so it takes neither the screen, the focus nor the cursor,
    // and the sound is off (openal_audio_out.cpp).
    const bool background = Input::ScriptedInputOnly();
    if (background) {
        SDL_SetHint(SDL_HINT_WINDOW_ACTIVATE_WHEN_SHOWN, "0");
        SDL_SetHint(SDL_HINT_WINDOW_ACTIVATE_WHEN_RAISED, "0");
        SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_FULLSCREEN_BOOLEAN, false);
        SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_FOCUSABLE_BOOLEAN, false);
        SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_HIDDEN_BOOLEAN, true);
    }
    window = SDL_CreateWindowWithProperties(props);
    SDL_DestroyProperties(props);
    if (window == nullptr) {
        UNREACHABLE_MSG("Failed to create window handle: {}", SDL_GetError());
    }

    SDL_SetWindowMinimumSize(window, 640, 360);

    bool error = false;
    const SDL_DisplayID displayIndex = SDL_GetDisplayForWindow(window);
    if (displayIndex == 0) {
        LOG_ERROR(Frontend, "Error getting display index: {}", SDL_GetError());
        error = true;
    }
    const SDL_DisplayMode* displayMode;
    if ((displayMode = SDL_GetCurrentDisplayMode(displayIndex)) == 0) {
        LOG_ERROR(Frontend, "Error getting display mode: {}", SDL_GetError());
        error = true;
    }
    if (!error) {
        // Frame pacing depends on how the display refresh rate lines up with the game's 60 Hz.
        LOG_INFO(Frontend, "Display mode: {}x{} @ {:.2f} Hz, fullscreen: {} ({})", displayMode->w,
                 displayMode->h, displayMode->refresh_rate, EmulatorSettings.IsFullScreen(),
                 EmulatorSettings.GetFullScreenMode());
        SDL_SetWindowFullscreenMode(
            window, EmulatorSettings.GetFullScreenMode() == "Fullscreen" ? displayMode : NULL);
    }
    if (!background) {
        SDL_SetWindowFullscreen(window, EmulatorSettings.IsFullScreen());
    }
    SDL_SyncWindow(window);
    // The window geometry is only final once the fullscreen transition has settled; refresh
    // the cached size so the first swapchain and the splashscreen use the real drawable size.
    SDL_GetWindowSizeInPixels(window, &width, &height);

    SDL_InitSubSystem(SDL_INIT_GAMEPAD);

#if defined(SDL_PLATFORM_WIN32)
    window_info.type = WindowSystemType::Windows;
    window_info.render_surface = SDL_GetPointerProperty(SDL_GetWindowProperties(window),
                                                        SDL_PROP_WINDOW_WIN32_HWND_POINTER, NULL);
#elif defined(SDL_PLATFORM_LINUX) || defined(__FreeBSD__)
    // SDL doesn't have a platform define for FreeBSD AAAAAAAAAA
    if (SDL_strcmp(SDL_GetCurrentVideoDriver(), "x11") == 0) {
        window_info.type = WindowSystemType::X11;
        window_info.display_connection = SDL_GetPointerProperty(
            SDL_GetWindowProperties(window), SDL_PROP_WINDOW_X11_DISPLAY_POINTER, NULL);
        window_info.render_surface = (void*)SDL_GetNumberProperty(
            SDL_GetWindowProperties(window), SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0);
    } else if (SDL_strcmp(SDL_GetCurrentVideoDriver(), "wayland") == 0) {
        window_info.type = WindowSystemType::Wayland;
        window_info.display_connection = SDL_GetPointerProperty(
            SDL_GetWindowProperties(window), SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, NULL);
        window_info.render_surface = SDL_GetPointerProperty(
            SDL_GetWindowProperties(window), SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER, NULL);
    }
#elif defined(SDL_PLATFORM_MACOS)
    window_info.type = WindowSystemType::Metal;
    window_info.render_surface = SDL_Metal_GetLayer(SDL_Metal_CreateView(window));
#endif
    // input handler init-s
    Input::ControllerOutput::LinkJoystickAxes();
    const std::string game_serial(Common::ElfInfo::Instance().GameSerial());
    Input::ParseInputConfig(game_serial);
    if (Common::IsInfamousSecondSonTitle(game_serial)) {
        // The mouse turns the camera from the start, with no cursor (it shows in the Escape
        // menu only). The toggle may find joystick mode on already and turn it off: then again.
        if (!Input::ToggleMouseModeTo(Input::MouseMode::Joystick)) {
            Input::ToggleMouseModeTo(Input::MouseMode::Joystick);
        }
        if (!background) {
            SDL_SetWindowRelativeMouseMode(this->GetSDLWindow(), true);
            SDL_HideCursor();
        }
    }

    if (EmulatorSettings.IsBackgroundControllerInput()) {
        SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    }
}

WindowSDL::~WindowSDL() = default;

void WindowSDL::SetIcon(std::span<const u8> png_data) {
    if (png_data.empty()) {
        LOG_WARNING(Core, "No window icon data available, using default icon.");
        SetDefaultWindowIcon(window);
        return;
    }
    SetWindowIcon(window, std::vector<u8>(png_data.begin(), png_data.end()));
}

void WindowSDL::WaitEvent() {
    // Called on main thread
    SDL_Event event;

    if (!SDL_WaitEvent(&event)) {
        return;
    }
    if (Input::ScriptedInputOnly() && !Input::FromScript(event)) {
        switch (event.type) {
        case SDL_EVENT_KEY_DOWN:
        case SDL_EVENT_KEY_UP:
        case SDL_EVENT_TEXT_INPUT:
        case SDL_EVENT_MOUSE_MOTION:
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
        case SDL_EVENT_MOUSE_BUTTON_UP:
        case SDL_EVENT_MOUSE_WHEEL:
        case SDL_EVENT_GAMEPAD_AXIS_MOTION:
        case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
        case SDL_EVENT_GAMEPAD_BUTTON_UP:
        case SDL_EVENT_GAMEPAD_TOUCHPAD_DOWN:
        case SDL_EVENT_GAMEPAD_TOUCHPAD_MOTION:
        case SDL_EVENT_GAMEPAD_TOUCHPAD_UP:
        case SDL_EVENT_GAMEPAD_SENSOR_UPDATE:
            return;
        default:
            break;
        }
    }

    if (event.type == SDL_EVENT_PAD_CAN_ON || event.type == SDL_EVENT_PAD_CAN_OFF) {
        HandlePadCanMode(&event);
        return;
    }

    // The button icons follow the device used last: keyboard and mouse icons, Xbox icons for an
    // Xbox (or any other non-PlayStation) pad, the game's own glyphs for a PlayStation pad
    // (TexReplace).
    if (Render::TexReplace::AutoSwitch()) [[unlikely]] {
        const auto note_pad = [](SDL_JoystickID which) {
            const bool ps = IsPlayStationPad(which);
            const auto device = ps ? Render::TexReplace::InputDevice::PlayStation
                                   : Render::TexReplace::InputDevice::Xbox;
            if (Render::TexReplace::ActiveDevice() == device) {
                return;
            }
            const char* name = SDL_GetGamepadNameForID(which);
            const char* type = SDL_GetGamepadStringForType(SDL_GetGamepadTypeForID(which));
            const auto what = fmt::format("pad \"{}\", SDL type {}", name ? name : "?",
                                          type ? type : "unknown");
            Render::TexReplace::NoteInputDevice(device, what.c_str());
        };
        switch (event.type) {
        case SDL_EVENT_KEY_DOWN:
            Render::TexReplace::NoteInputDevice(Render::TexReplace::InputDevice::KeyboardMouse,
                                                "key");
            break;
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
            Render::TexReplace::NoteInputDevice(Render::TexReplace::InputDevice::KeyboardMouse,
                                                "mouse button");
            break;
        case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
            note_pad(event.gbutton.which);
            break;
        case SDL_EVENT_GAMEPAD_TOUCHPAD_DOWN:
            note_pad(event.gtouchpad.which);
            break;
        case SDL_EVENT_GAMEPAD_AXIS_MOTION:
            // Firm pushes only: a drifting stick mustn't bring the glyphs back on every key.
            if (event.gaxis.value > 26000 || event.gaxis.value < -26000) {
                note_pad(event.gaxis.which);
            }
            break;
        default:
            break;
        }
    }

    // Capture consecutive frames so transient rendering glitches can be compared at a fixed camera.
    if (event.type == SDL_EVENT_KEY_DOWN && !event.key.repeat && event.key.key == SDLK_F12 &&
        (event.key.mod & SDL_KMOD_CTRL) && Input::DeveloperKeys()) {
        Render::FrameTrace::Request();
        Render::RequestScreenshotBurst(8);
        return;
    }
    // The spray-can motion key must work even while the F1 help panel owns
    // ImGui keyboard focus. Handle F directly for this game: held, it shakes the can, and it
    // always leaves the mouse aiming the can (Delete used to toggle that, and a mode lost to the
    // pause menu then needed a second press; F sits by WASD; tester, 11-13).
    const bool infamous = Common::IsInfamousSecondSonTitle(Common::ElfInfo::Instance().GameSerial());
    if (infamous && (event.type == SDL_EVENT_KEY_DOWN || event.type == SDL_EVENT_KEY_UP) &&
        event.key.key == SDLK_F) {
        const bool shaking = event.type == SDL_EVENT_KEY_DOWN;
        if (shaking && !event.key.repeat &&
            !Render::GameMenu::pause_mode.load(std::memory_order_relaxed)) {
            Input::SetSprayAim(controllers[0], true);
            // Captured relative input supplies consistent mouse deltas for nozzle aiming.
            SDL_SetWindowRelativeMouseMode(window, true);
        }
        controllers[0]->SetEmulatedShake(shaking);
        ImGui::KbmHelp::SetShakeActive(shaking);
        return;
    }
    // Walking or jumping ends graffiti: the mouse turns the camera again. The key still goes on.
    if (infamous && event.type == SDL_EVENT_KEY_DOWN && !event.key.repeat &&
        Input::SprayAimActive() &&
        (event.key.key == SDLK_W || event.key.key == SDLK_A || event.key.key == SDLK_S ||
         event.key.key == SDLK_D || event.key.key == SDLK_SPACE)) {
        Input::SetSprayAim(controllers[0], false);
    }

    // Escape, Enter or Space held skips the opening's story text.
    if (infamous && (event.type == SDL_EVENT_KEY_DOWN || event.type == SDL_EVENT_KEY_UP) &&
        (event.key.key == SDLK_ESCAPE || event.key.key == SDLK_RETURN ||
         event.key.key == SDLK_SPACE)) {
        Core::CutsceneSkip::SetStoryKeyHeld(event.type == SDL_EVENT_KEY_DOWN);
    }
    // Escape opens the game's menu: the cursor shows and the mouse stops turning the camera.
    // The game doesn't tell us when its menu closes, so menu mode ends on Escape again, on E
    // (back) pressed with no submenu open, and on any key or button only gameplay uses
    // (aim, abilities, ...). All these keys still go on to the game.
    static bool menu_cursor = false;
    static int menu_depth = 0;
    const auto set_menu_cursor = [this, &event](bool on) {
        LOG_INFO(Frontend, "Menu mode {} (key {}, mouse button {})", on ? "on" : "off",
                 event.type == SDL_EVENT_KEY_DOWN ? SDL_GetKeyName(event.key.key) : "-",
                 event.type == SDL_EVENT_MOUSE_BUTTON_DOWN ? event.button.button : 0);
        // Written out at once: the game crashed after Escape a few times and the log lost its end.
        Common::Log::Flush();
        menu_cursor = on;
        menu_depth = 0;
        Render::GameMenu::pause_mode.store(on, std::memory_order_relaxed);
        // Graffiti paused in the menu goes on aiming the can after it.
        static bool spray_resume = false;
        if (on) {
            spray_resume = Input::SprayAimActive();
        }
        // Toggling twice when the first toggle went the wrong way leaves the wanted mode.
        if (Input::ToggleMouseModeTo(Input::MouseMode::Joystick) == on) {
            Input::ToggleMouseModeTo(Input::MouseMode::Joystick);
        }
        if (!on && spray_resume) {
            spray_resume = false;
            Input::SetSprayAim(controllers[0], true);
        }
        SDL_SetWindowRelativeMouseMode(window, !on);
        if (on) {
            // Moving the cursor to the middle counts as mouse movement, so the idle cursor
            // hiding doesn't hide it right away.
            int w = 0, h = 0;
            SDL_GetWindowSize(window, &w, &h);
            WarpMouse(window, w / 2.0f, h / 2.0f);
            SDL_ShowCursor();
        } else {
            // Nothing the menu pressed stays held in the game (a left click's Cross is a jump),
            // and taps still queued for the menu don't land in gameplay.
            using Button = Libraries::Pad::OrbisPadButtonDataOffset;
            for (const Button button : {Button::Cross, Button::Circle, Button::Up, Button::Down,
                                        Button::Left, Button::Right}) {
                controllers[0]->Button(button, false);
            }
            ImGui::GameMenuMouse::Cancel();
        }
    };
    // The skill tree: the mouse drives the game's own cursor (game_menu_mouse.h), so the pointer
    // hides and the mouse is captured while it shows; back in the middle when it goes.
    static bool tree_capture = false;
    if (event.type == SDL_EVENT_TREE_CAPTURE) {
        const bool tree = menu_cursor && ImGui::GameMenuMouse::CapturesMouse();
        if (tree != tree_capture && menu_cursor) {
            SDL_SetWindowRelativeMouseMode(window, tree);
            if (tree) {
                SDL_HideCursor();
            } else {
                int w = 0, h = 0;
                SDL_GetWindowSize(window, &w, &h);
                WarpMouse(window, w / 2.0f, h / 2.0f);
                SDL_ShowCursor();
            }
        }
        tree_capture = tree;
        return;
    }
    if (!menu_cursor) {
        tree_capture = false; // menu mode's end set gameplay's capture
    }
    if (event.type == SDL_EVENT_MENU_MODE_OFF || event.type == SDL_EVENT_MENU_MODE_ON) {
        const bool on = event.type == SDL_EVENT_MENU_MODE_ON;
        if (menu_cursor != on && !ImGui::PcSettings::IsOpen() && !dialog_cursor) {
            set_menu_cursor(on);
        }
        return;
    }
    // Escape for the game's menu goes to the game even while one of our windows has ImGui's
    // keyboard focus: ImGui took it to clear its own focus, and the game never saw the press
    // while menu mode switched anyway (Escape needed twice).
    bool escape_to_game = false;
    // Once the game's clock is known to stop in its menu, it says when the menu closes; Escape,
    // E and right click only go to the game.
    const bool clock_decides = Render::GameMenu::pause_signal_proven.load();
    // Mouse buttons pressed in gameplay go to the game's bindings until released, even when the
    // menu opened meanwhile: the menu ate the release and L2 / R2 stayed held.
    static std::array<bool, 8> button_to_game{};
    bool release_to_game = false;
    if ((event.type == SDL_EVENT_MOUSE_BUTTON_DOWN || event.type == SDL_EVENT_MOUSE_BUTTON_UP) &&
        event.button.button < button_to_game.size()) {
        bool& to_game = button_to_game[event.button.button];
        if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
            to_game = !menu_cursor;
        } else {
            release_to_game = menu_cursor && to_game;
            to_game = false;
        }
    }
    // Menu keys, as on PC: arrows move, Enter confirms, Backspace goes back, and Escape goes back
    // a page on the pages under the pause screen (the game's Options button closes the whole
    // menu). A key's button is released with the key, even after the menu closed.
    static std::unordered_map<SDL_Keycode, Libraries::Pad::OrbisPadButtonDataOffset> menu_keys;
    if (infamous && (event.type == SDL_EVENT_KEY_DOWN || event.type == SDL_EVENT_KEY_UP)) {
        using Button = Libraries::Pad::OrbisPadButtonDataOffset;
        const auto held = menu_keys.find(event.key.key);
        if (event.type == SDL_EVENT_KEY_UP && held != menu_keys.end()) {
            ImGui::GameMenuMouse::Hold(static_cast<u32>(held->second), false);
            menu_keys.erase(held);
            return;
        }
        if (event.type == SDL_EVENT_KEY_DOWN && menu_cursor && !ImGui::PcSettings::IsOpen() &&
            !dialog_cursor && (event.key.mod & SDL_KMOD_ALT) == 0) {
            Button button = Button::None;
            switch (event.key.key) {
            case SDLK_UP:
                button = Button::Up;
                break;
            case SDLK_DOWN:
                button = Button::Down;
                break;
            case SDLK_LEFT:
                button = Button::Left;
                break;
            case SDLK_RIGHT:
                button = Button::Right;
                break;
            case SDLK_RETURN:
            case SDLK_KP_ENTER:
                button = Button::Cross;
                break;
            case SDLK_BACKSPACE:
                button = Button::Circle;
                break;
            case SDLK_ESCAPE:
                if (clock_decides && ::Core::GameUi::OnSubPage()) {
                    button = Button::Circle;
                }
                break;
            default:
                break;
            }
            if (button != Button::None) {
                // These never reach ImGui, whose key list logs the rest for the script trace.
                if (!event.key.repeat) {
                    ::Core::GameUi::OnMenuKey(SDL_GetKeyName(event.key.key),
                                              Common::Perf::FrameNumber());
                }
                ImGui::GameMenuMouse::CancelFollow();
                if (!event.key.repeat && (button == Button::Left || button == Button::Right)) {
                    ImGui::GameMenuMouse::NoteValueKey(button == Button::Right ? 1 : -1);
                }
                if (!event.key.repeat && held == menu_keys.end()) {
                    menu_keys.emplace(event.key.key, button);
                    ImGui::GameMenuMouse::Hold(static_cast<u32>(button), true);
                }
                return;
            }
        }
    }
    // While the PC settings page is open its keys (Escape, E, Space) aren't the game's menu's.
    if (infamous && !ImGui::PcSettings::IsOpen() && !dialog_cursor) {
        const bool key_down = event.type == SDL_EVENT_KEY_DOWN && !event.key.repeat;
        const bool button_down = event.type == SDL_EVENT_MOUSE_BUTTON_DOWN;
        if (menu_cursor && event.type == SDL_EVENT_KEY_DOWN) {
            // Keys move the selection themselves: the pointer stops pulling it.
            ImGui::GameMenuMouse::CancelFollow();
        }
        if (key_down && event.key.key == SDLK_ESCAPE) {
            escape_to_game = true;
            Render::GameMenu::last_escape_frame.store(Common::Perf::FrameNumber());
            // Once the clock is known to stop in the menu, Escape only turns menu mode on (the
            // game not paused): on a page where Escape doesn't close the menu, the cursor stays,
            // and SyncPause ends menu mode when the clock runs again.
            // With the clock already stopped (title screen, the opening's story text) there is no
            // menu to open: the game's own pause menu up turns menu mode on by itself.
            if (menu_cursor ? !clock_decides : !Render::GameMenu::game_paused.load()) {
                set_menu_cursor(!menu_cursor);
            }
        } else if (menu_cursor && button_down && event.button.button == SDL_BUTTON_RIGHT &&
                   ImGui::GameMenuMouse::OverList()) {
            // Right click on a list page: the value under the pointer back a step, or back a
            // page (Circle, as E).
            const bool back = !ImGui::GameMenuMouse::OverValue();
            ImGui::GameMenuMouse::OnRightDown();
            if (back && !clock_decides) {
                if (menu_depth == 0) {
                    set_menu_cursor(false);
                } else {
                    --menu_depth;
                }
            }
            return;
        } else if (menu_cursor && event.type == SDL_EVENT_MOUSE_BUTTON_UP &&
                   event.button.button == SDL_BUTTON_RIGHT && !release_to_game) {
            return;
        } else if (menu_cursor && button_down && event.button.button == SDL_BUTTON_LEFT &&
                   ImGui::GameMenuMouse::ClickGoesBack()) {
            // The "[E] Back" box: Circle, as E.
            ImGui::GameMenuMouse::OnLeftDown();
            if (!clock_decides) {
                if (menu_depth == 0) {
                    set_menu_cursor(false);
                } else {
                    --menu_depth;
                }
            }
            return;
        } else if (menu_cursor && key_down && event.key.key == SDLK_E && !clock_decides) {
            if (menu_depth == 0) {
                set_menu_cursor(false);
            } else {
                --menu_depth;
            }
        } else if (menu_cursor && ((key_down && (event.key.key == SDLK_SPACE ||
                                                 event.key.key == SDLK_G)) ||
                                   (button_down && event.button.button == SDL_BUTTON_LEFT &&
                                    ImGui::GameMenuMouse::ClickConfirms()))) {
            // Confirm may open a submenu, where E only goes back a level. Confirm also changes
            // settings without opening anything, so the count stops at the deepest the menus go.
            menu_depth = std::min(menu_depth + 1, 2);
        } else if (menu_cursor && !clock_decides && event.type == SDL_EVENT_KEY_DOWN && event.key.repeat &&
                   (event.key.key == SDLK_W || event.key.key == SDLK_A ||
                    event.key.key == SDLK_S || event.key.key == SDLK_D)) {
            // A held movement key (Windows starts repeating it after ~0.5 s) means walking:
            // the menu was closed some way we didn't see.
            set_menu_cursor(false);
        } else if (menu_cursor && !clock_decides &&
                   ((key_down &&
                     (event.key.key == SDLK_LSHIFT || event.key.key == SDLK_LCTRL ||
                      event.key.key == SDLK_Q || event.key.key == SDLK_R ||
                      event.key.key == SDLK_C || event.key.key == SDLK_V ||
                      event.key.key == SDLK_F)) ||
                    (button_down && (event.button.button == SDL_BUTTON_RIGHT ||
                                     event.button.button == SDL_BUTTON_MIDDLE)))) {
            set_menu_cursor(false);
        }
    }
    // The PC settings page and save / load dialogs are worked with the pointer: mouse and keys go
    // to them, not on to the menu's buttons below or to the game.
    const bool to_overlay = ImGui::PcSettings::IsOpen() || dialog_cursor ||
                            ((event.type == SDL_EVENT_MOUSE_BUTTON_DOWN ||
                              event.type == SDL_EVENT_MOUSE_BUTTON_UP) &&
                             !release_to_game && ImGui::PcSettings::PromptHovered());
    if (to_overlay) {
        switch (event.type) {
        case SDL_EVENT_MOUSE_MOTION:
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
        case SDL_EVENT_MOUSE_BUTTON_UP:
        case SDL_EVENT_MOUSE_WHEEL:
        case SDL_EVENT_KEY_DOWN:
        case SDL_EVENT_KEY_UP:
        case SDL_EVENT_TEXT_INPUT:
            ImGui::Core::ProcessEvent(&event);
            return;
        default:
            break;
        }
    }
    // In the menu the mouse works it the way the game allows, with buttons: the wheel moves the
    // selection up and down and left click confirms. The game has no pointer to click items with.
    if (menu_cursor && !release_to_game) {
        using Button = Libraries::Pad::OrbisPadButtonDataOffset;
        if ((event.type == SDL_EVENT_MOUSE_BUTTON_DOWN || event.type == SDL_EVENT_MOUSE_BUTTON_UP) &&
            event.button.button != SDL_BUTTON_LEFT) {
            // Right click off a list goes back (Circle); the other buttons are gameplay's
            // (right click was L2, flipping the pause screen's pages).
            if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN && event.button.button == SDL_BUTTON_RIGHT) {
                ImGui::GameMenuMouse::Tap(static_cast<u32>(Button::Circle));
            }
            return;
        }
        if (event.type == SDL_EVENT_MOUSE_MOTION) {
            // A left drag pans the map (game_menu_mouse.h), in 1080p pixels.
            int w = 0, h = 0;
            SDL_GetWindowSize(window, &w, &h);
            const float scale = h > 0 ? 1080.0f / static_cast<float>(h) : 1.0f;
            ImGui::GameMenuMouse::OnMotion(event.motion.xrel * scale, event.motion.yrel * scale);
        }
        if ((event.type == SDL_EVENT_MOUSE_BUTTON_DOWN || event.type == SDL_EVENT_MOUSE_BUTTON_UP) &&
            event.button.button == SDL_BUTTON_LEFT) {
            // On a list page a click on a value steps it and a click on a row the selection is
            // still moving to waits for it (game_menu_mouse.h); else a click is Cross, a long
            // press holds it and a drag pans the map.
            const bool down = event.type == SDL_EVENT_MOUSE_BUTTON_DOWN;
            if (down ? ImGui::GameMenuMouse::OnLeftDown() : ImGui::GameMenuMouse::OnLeftUp()) {
                return;
            }
            if (down) {
                ImGui::GameMenuMouse::PressDown();
            } else {
                ImGui::GameMenuMouse::PressUp();
            }
            return;
        }
        if (event.type == SDL_EVENT_MOUSE_WHEEL && event.wheel.y != 0) {
            ImGui::GameMenuMouse::CancelFollow();
            // Held briefly, so a game reading the pad now and then sees the press.
            static Button held_direction = Button::None;
            held_direction = event.wheel.y > 0 ? Button::Up : Button::Down;
            controllers[0]->Button(held_direction, true);
            SDL_AddTimer(
                60,
                [](void* controller, SDL_TimerID, Uint32) -> Uint32 {
                    static_cast<Input::GameController*>(controller)->Button(held_direction, false);
                    return 0;
                },
                controllers[0]);
            return;
        }
    }

    // T held: one finger on the touchpad, moved by the mouse, for prompts that want a spot touched
    // or a precise drag (the D.U.P. hand scanner). The arrow keys' swipes only reach set points.
    static bool finger_held = false;
    static float finger_x = 0.5f;
    static float finger_y = 0.5f;
    if (Common::IsInfamousSecondSonTitle(Common::ElfInfo::Instance().GameSerial())) {
        if ((event.type == SDL_EVENT_KEY_DOWN || event.type == SDL_EVENT_KEY_UP) &&
            event.key.key == SDLK_T) {
            const bool down = event.type == SDL_EVENT_KEY_DOWN;
            if (down && !event.key.repeat && !menu_cursor && !finger_held) {
                finger_held = true;
                finger_x = 0.5f;
                finger_y = 0.5f;
            } else if (!down && finger_held) {
                finger_held = false;
                controllers[0]->Button(Libraries::Pad::OrbisPadButtonDataOffset::TouchPad, false);
            } else {
                return;
            }
            Input::SetFingerHeld(finger_held);
            controllers[0]->SetTouchpadState(0, finger_held, finger_x, finger_y);
            ImGui::KbmHelp::SetTouchpadDebug(finger_held, finger_x, finger_y);
            return;
        }
        if (finger_held && event.type == SDL_EVENT_MOUSE_MOTION) {
            // About 640 px of mouse across the pad and 320 px down it (the pad is ~2:1), scaled
            // with the sensitivity setting around its default.
            const float speed =
                std::clamp(Input::GetInfamousMouseSensitivity() / 25.0f, 0.5f, 2.0f);
            finger_x = std::clamp(finger_x + event.motion.xrel * speed / 640.0f, 0.0f, 1.0f);
            finger_y = std::clamp(finger_y + event.motion.yrel * speed / 320.0f, 0.0f, 1.0f);
            controllers[0]->SetTouchpadState(0, true, finger_x, finger_y);
            ImGui::KbmHelp::SetTouchpadDebug(true, finger_x, finger_y);
            return;
        }
        // Left click with the finger down: the touchpad pressed in (a click), not R2.
        if (finger_held &&
            (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN ||
             event.type == SDL_EVENT_MOUSE_BUTTON_UP) &&
            event.button.button == SDL_BUTTON_LEFT) {
            controllers[0]->Button(Libraries::Pad::OrbisPadButtonDataOffset::TouchPad,
                                   event.type == SDL_EVENT_MOUSE_BUTTON_DOWN);
            return;
        }
    }

    // 1:1 mouse aim: motion goes straight into the camera's angles, past the stick's curve,
    // acceleration and aim assist (Core::MouseAim).
    if (event.type == SDL_EVENT_MOUSE_MOTION && !menu_cursor && Input::MouseAimActive()) {
        Core::MouseAim::OnMouseMotion(event.motion.xrel, event.motion.yrel);
    }

    // Keyboard arrows emulate one complete directional touchpad swipe for
    // actions such as opening doors and releasing conduits.
    if (HandleInfamousTouchpadSwipe(controllers[0], event)) {
        return;
    }

    // Q and B press the touchpad. A press is one finger, as the upgrade prompt ("Press the touchpad
    // to go to the Power Upgrade screen") takes it: two fingers did nothing there. Held on, a second
    // finger joins, for the prompts that want both thumbs (moving a car).
    if (Common::IsInfamousSecondSonTitle(Common::ElfInfo::Instance().GameSerial()) &&
        (event.type == SDL_EVENT_KEY_DOWN || event.type == SDL_EVENT_KEY_UP) &&
        (event.key.key == SDLK_B || event.key.key == SDLK_Q)) {
        static std::mutex touch_mutex;
        static bool touch_held = false;
        static SDL_TimerID both_thumbs = 0;
        static std::array<bool, 2> keys_down{};
        if (event.key.repeat) {
            return;
        }
        const bool pressed = event.type == SDL_EVENT_KEY_DOWN;
        auto* controller = controllers[0];
        std::scoped_lock lock{touch_mutex};
        const bool was_held = keys_down[0] || keys_down[1];
        keys_down[event.key.key == SDLK_B ? 0 : 1] = pressed;
        const bool held = keys_down[0] || keys_down[1];
        if (held && !was_held) {
            touch_held = true;
            controller->SetTouchpadState(0, true, 0.5f, 0.5f);
            controller->Button(Libraries::Pad::OrbisPadButtonDataOffset::TouchPad, true);
            both_thumbs = SDL_AddTimer(
                150,
                [](void* userdata, SDL_TimerID, Uint32) -> Uint32 {
                    std::scoped_lock timer_lock{touch_mutex};
                    if (touch_held) {
                        auto* pad = static_cast<Input::GameController*>(userdata);
                        pad->SetTouchpadState(0, true, 0.25f, 0.5f);
                        pad->SetTouchpadState(1, true, 0.75f, 0.5f);
                    }
                    return 0;
                },
                controller);
        } else if (!held && was_held) {
            touch_held = false;
            SDL_RemoveTimer(both_thumbs);
            controller->SetTouchpadState(0, false, 0.5f, 0.5f);
            controller->SetTouchpadState(1, false, 0.75f, 0.5f);
            controller->Button(Libraries::Pad::OrbisPadButtonDataOffset::TouchPad, false);
        }
        return;
    }

    // Deliver touchpad drags directly from SDL mouse events. This avoids
    // relying on the slower periodic mouse poll while the graffiti touch is
    // held, which can otherwise miss or bunch up motion reports.
    if (Common::IsInfamousSecondSonTitle(Common::ElfInfo::Instance().GameSerial()) &&
        Input::HandleTouchpadMouseEvent(controllers[0], event)) {
        return;
    }

    // The karma choices (scenes that hold the player's control) show left click for R2, but left
    // click alone is Square in gameplay and R2 only with right click held, which is L2 as well:
    // that side could not be picked. In such a scene left click is R2 too. Released with the
    // button, even after the scene ended.
    if (Common::IsInfamousSecondSonTitle(Common::ElfInfo::Instance().GameSerial())) {
        static bool left_is_r2 = false;
        const bool button_event = event.type == SDL_EVENT_MOUSE_BUTTON_DOWN ||
                                  event.type == SDL_EVENT_MOUSE_BUTTON_UP;
        const bool down = event.type == SDL_EVENT_MOUSE_BUTTON_DOWN;
        if ((button_event && down && !menu_cursor) ||
            (event.type == SDL_EVENT_KEY_DOWN && event.key.key == SDLK_R && !event.key.repeat)) {
            Core::CutsceneSkip::NoteChoiceInput();
        }
        if (button_event && event.button.button == SDL_BUTTON_LEFT &&
            (left_is_r2 || (down && !menu_cursor && Core::CutsceneSkip::InChoiceScene()))) {
            left_is_r2 = down;
            controllers[0]->Axis(Input::Axis::TriggerRight, down ? 255 : 0, false);
            controllers[0]->Button(Libraries::Pad::OrbisPadButtonDataOffset::R2, down);
        }
    }

    if (Libraries::Mouse::PushSDLEvent(event)) {

        return;
    }

    if (escape_to_game) {
        ImGui::Core::ProcessEvent(&event);
    } else if (ImGui::Core::ProcessEvent(&event)) {
        return;
    }

    switch (event.type) {
    case SDL_EVENT_WINDOW_RESIZED:
    case SDL_EVENT_WINDOW_MAXIMIZED:
    case SDL_EVENT_WINDOW_RESTORED:
    case SDL_EVENT_WINDOW_ENTER_FULLSCREEN:
    case SDL_EVENT_WINDOW_LEAVE_FULLSCREEN:
        OnResize();
        break;
    case SDL_EVENT_WINDOW_MINIMIZED:
    case SDL_EVENT_WINDOW_EXPOSED:
        is_shown = event.type == SDL_EVENT_WINDOW_EXPOSED;
        OnResize();
        break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP:
    case SDL_EVENT_MOUSE_WHEEL:
    case SDL_EVENT_MOUSE_WHEEL_OFF:
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP:
        OnKeyboardMouseInput(&event);
        break;
    case SDL_EVENT_GAMEPAD_ADDED:
    case SDL_EVENT_GAMEPAD_REMOVED:
        controllers.TryOpenSDLControllers();
        break;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
    case SDL_EVENT_GAMEPAD_BUTTON_UP:
    case SDL_EVENT_GAMEPAD_AXIS_MOTION:
    case SDL_EVENT_GAMEPAD_TOUCHPAD_DOWN:
    case SDL_EVENT_GAMEPAD_TOUCHPAD_UP:
    case SDL_EVENT_GAMEPAD_TOUCHPAD_MOTION:
    case SDL_EVENT_GAMEPAD_SENSOR_UPDATE:
        OnGamepadEvent(&event);
        break;
    case SDL_EVENT_QUIT:
        is_open = false;
        break;
    case SDL_EVENT_QUIT_DIALOG:
        Overlay::ToggleQuitWindow();
        break;
    case SDL_EVENT_TOGGLE_FULLSCREEN: {
        if (SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) {
            SDL_SetWindowFullscreen(window, 0);
        } else {
            SDL_SetWindowFullscreen(window, SDL_WINDOW_FULLSCREEN);
        }
        break;
    }
    case SDL_EVENT_TOGGLE_PAUSE:
        if (DebugState.IsGuestThreadsPaused()) {
            LOG_INFO(Frontend, "Game Resumed");
            DebugState.ResumeGuestThreads();
        } else {
            LOG_INFO(Frontend, "Game Paused");
            DebugState.PauseGuestThreads();
        }
        break;
    case SDL_EVENT_CHANGE_CONTROLLER:
        UNREACHABLE_MSG("todo");
        break;
    case SDL_EVENT_TOGGLE_SIMPLE_FPS:
        Overlay::ToggleSimpleFps();
        break;
    case SDL_EVENT_TOGGLE_KBM_HELP:
        ImGui::KbmHelp::Toggle();
        break;
    case SDL_EVENT_RELOAD_INPUTS:
        Input::ParseInputConfig(std::string(Common::ElfInfo::Instance().GameSerial()));
        break;
    case SDL_EVENT_MOUSE_TO_JOYSTICK:
        SDL_SetWindowRelativeMouseMode(this->GetSDLWindow(),
                                       Input::ToggleMouseModeTo(Input::MouseMode::Joystick));
        break;
    case SDL_EVENT_MOUSE_TO_GYRO:
        SDL_SetWindowRelativeMouseMode(this->GetSDLWindow(),
                                       Input::ToggleMouseModeTo(Input::MouseMode::Gyro));
        break;
    case SDL_EVENT_MOUSE_TO_TOUCHPAD:
        SDL_SetWindowRelativeMouseMode(this->GetSDLWindow(),
                                       Input::ToggleMouseModeTo(Input::MouseMode::Touchpad));
        SDL_SetWindowRelativeMouseMode(this->GetSDLWindow(), false);
        break;
    case SDL_EVENT_ADD_VIRTUAL_USER:
        for (int i = 0; i < 4; i++) {
            if (controllers[i]->user_id == -1) {
                auto u = UserManagement.GetUserByPlayerIndex(i + 1);
                if (!u) {
                    break;
                }
                controllers[i]->user_id = u->user_id;
                controllers[i]->ConnectController(controllers[i]->m_sdl_gamepad);
                UserManagement.LoginUser(u, i + 1);
                break;
            }
        }
        break;
    case SDL_EVENT_REMOVE_VIRTUAL_USER:
        LOG_INFO(Input, "Remove user");
        for (int i = 3; i >= 0; i--) {
            if (controllers[i]->user_id != -1) {
                UserManagement.LogoutUser(UserManagement.GetUserByID(controllers[i]->user_id));
                controllers[i]->DisconnectController();
                controllers[i]->user_id = -1;
                break;
            }
        }
        break;
    case SDL_EVENT_RDOC_CAPTURE:
        if (Render::IsRenderDocLoaded()) {
            Render::TriggerCapture();
        } else {
            // Eight frames in a row, so a flickering effect shows in some and not in others.
            Render::RequestScreenshotBurst(8);
            Render::FrameTrace::Request();
        }
        break;
    case SDL_EVENT_SCREENSHOT_WITH_OVERLAYS:
        Render::RequestScreenshot(Render::ScreenshotRequest::WithOverlays);
        break;
    case SDL_EVENT_SCREENSHOT:
        // One frame as the game shows it, its HUD included, without this app's own overlays.
        Render::RequestScreenshot(Render::ScreenshotRequest::GameOnly);
        break;
    default:
        break;
    }
}

void WindowSDL::InitTimers() {
    // The game reads the latest pad state once a frame (scePadReadState), and input events push
    // state as they come: 4 pads every 4 ms kept the SDL timer thread at ~10% of a core on a
    // 4-core laptop (11-03 log). Player one every 8 ms, the unused others every 100 ms.
    for (int i = 0; i < 4; ++i) {
        SDL_AddTimer(i == 0 ? 8 : 100, &PollController, controllers[i]);
    }
    SDL_AddTimer(33, Input::MousePolling, (void*)controllers[0]);
    Input::StartTestScript(controllers[0]);
}

void WindowSDL::RequestKeyboard() {
    if (keyboard_grab == 0) {
        SDL_RunOnMainThread(
            [](void* userdata) { SDL_StartTextInput(static_cast<SDL_Window*>(userdata)); }, window,
            true);
    }
    keyboard_grab++;
}

void WindowSDL::ReleaseKeyboard() {
    ASSERT(keyboard_grab > 0);
    keyboard_grab--;
    if (keyboard_grab == 0) {
        SDL_RunOnMainThread(
            [](void* userdata) { SDL_StopTextInput(static_cast<SDL_Window*>(userdata)); }, window,
            true);
    }
}

namespace {
void FreeCursorForDialog(void* userdata) {
    auto* window = static_cast<SDL_Window*>(userdata);
    if (dialog_cursor) {
        return;
    }
    dialog_cursor = true;
    Render::GameMenu::dialog_open.store(true, std::memory_order_relaxed);
    relative_before_dialog = SDL_GetWindowRelativeMouseMode(window);
    if (relative_before_dialog) {
        SDL_SetWindowRelativeMouseMode(window, false);
        int w = 0, h = 0;
        SDL_GetWindowSize(window, &w, &h);
        WarpMouse(window, w / 2.0f, h / 2.0f);
    }
    SDL_ShowCursor();
}

void RestoreCursorAfterDialog(void* userdata) {
    if (!dialog_cursor) {
        return;
    }
    dialog_cursor = false;
    Render::GameMenu::dialog_open.store(false, std::memory_order_relaxed);
    if (relative_before_dialog) {
        SDL_SetWindowRelativeMouseMode(static_cast<SDL_Window*>(userdata), true);
    }
}
} // Anonymous namespace

void WindowSDL::SetDialogCursor(bool dialog_open) {
    // From the dialog's draw thread; SDL's window calls belong on the main thread. Not waited
    // for, as the dialog holds its draw lock meanwhile.
    SDL_RunOnMainThread(dialog_open ? FreeCursorForDialog : RestoreCursorAfterDialog, window,
                        false);
}

bool WindowSDL::IsMinimized() const {
    return (SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED) != 0;
}

void WindowSDL::OnResize() {
    SDL_GetWindowSizeInPixels(window, &width, &height);
    ImGui::Core::OnResize();
}

Uint32 wheelOffCallback(void* og_event, Uint32 timer_id, Uint32 interval) {
    SDL_Event off_event = *(SDL_Event*)og_event;
    off_event.type = SDL_EVENT_MOUSE_WHEEL_OFF;
    SDL_PushEvent(&off_event);
    delete (SDL_Event*)og_event;
    return 0;
}

void WindowSDL::OnKeyboardMouseInput(const SDL_Event* event) {
    using Libraries::Pad::OrbisPadButtonDataOffset;

    // get the event's id, if it's keyup or keydown
    const bool input_down = event->type == SDL_EVENT_KEY_DOWN ||
                            event->type == SDL_EVENT_MOUSE_BUTTON_DOWN ||
                            event->type == SDL_EVENT_MOUSE_WHEEL;
    Input::InputEvent input_event = Input::InputBinding::GetInputEventFromSDLEvent(*event);

    // if it's a wheel event, make a timer that turns it off after a set time
    if (event->type == SDL_EVENT_MOUSE_WHEEL) {
        const SDL_Event* copy = new SDL_Event(*event);
        SDL_AddTimer(33, wheelOffCallback, (void*)copy);
    }

    // add/remove it from the list
    bool inputs_changed = Input::UpdatePressedKeys(input_event);

    // update bindings
    if (inputs_changed) {
        Input::ActivateOutputsFromInputs();
    }
}

/// inFAMOUS graffiti on a pad without motion sensors (Xbox and most PC pads): Back (the
/// touchpad) with any D-pad direction raises the can. Then the D-pad is the motion keys (left Z,
/// right X: tilt; up F: shake), the right stick aims the nozzle as the mouse does, R2 sprays,
/// and D-pad down, B or a push of the left stick puts the can away. Works with any pad.
/// Returns true when the event was used here and mustn't reach the game's bindings.
bool WindowSDL::HandlePadCanMode(const SDL_Event* event) {
    static bool can_mode = false;
    static bool auto_mode = false; // the game's graffiti began it
    // Between its steps (shaking the can) graffiti doesn't read the motion, and neither does play
    // after it: the can stays on its side and Y still shakes it, but aiming stops and nothing is
    // kept from the game. Walking ends it, though only a minute on: a nudge of the stick while the
    // game waits for the shake mustn't (it has the player in control then too).
    static bool auto_idle = false;
    static u64 idle_since = 0;
    static bool back_held = false;
    auto* pad = controllers[0];
    const auto leave = [&] {
        can_mode = false;
        auto_mode = false;
        auto_idle = false;
        pad->SetEmulatedTilt(Input::TiltDirection::Left, false);
        pad->SetEmulatedTilt(Input::TiltDirection::Right, false);
        pad->SetEmulatedShake(false);
        ImGui::KbmHelp::SetShakeActive(false);
        Input::SetPadCanAim(0.0f, 0.0f);
        Input::SetSprayAim(pad, false);
        LOG_INFO(Frontend, "Pad graffiti: can put away");
    };
    if (event->type == SDL_EVENT_PAD_CAN_ON) {
        if (!can_mode) {
            can_mode = true;
            pad->Axis(Input::Axis::RightX, Input::GetAxis(-0x80, 0x7f, 0), false);
            pad->Axis(Input::Axis::RightY, Input::GetAxis(-0x80, 0x7f, 0), false);
        }
        Input::SetSprayAim(pad, true);
        auto_mode = true;
        auto_idle = false;
        // The game takes the can's heading as the middle now: shaken on, it would end up aside.
        pad->SetEmulatedShake(false);
        ImGui::KbmHelp::SetShakeActive(false);
        // Held on its side all along, as the prompt asks.
        pad->SetEmulatedTilt(Input::TiltDirection::Left, true);
        LOG_INFO(Frontend, "Pad graffiti: the game asks for the pad's motion, can raised");
        return true;
    }
    if (event->type == SDL_EVENT_PAD_CAN_OFF) {
        auto_idle = auto_mode;
        idle_since = SDL_GetTicks();
        if (auto_idle) {
            Input::SetPadCanAim(0.0f, 0.0f);
            Input::SetSprayAim(pad, false);
        }
        return true;
    }
    // Spray aim ended elsewhere (walking with the keyboard, a menu): the pad follows.
    if (can_mode && !auto_idle && !Input::SprayAimActive() &&
        !Render::GameMenu::pause_mode.load(std::memory_order_relaxed)) {
        can_mode = false;
        auto_mode = false;
        auto_idle = false;
        pad->SetEmulatedTilt(Input::TiltDirection::Left, false);
        pad->SetEmulatedTilt(Input::TiltDirection::Right, false);
        pad->SetEmulatedShake(false);
        Input::SetPadCanAim(0.0f, 0.0f);
    }
    if (event->type == SDL_EVENT_GAMEPAD_AXIS_MOTION) {
        if (!can_mode || Render::GameMenu::pause_mode.load(std::memory_order_relaxed)) {
            return false;
        }
        const float v = std::clamp(event->gaxis.value / 32767.0f, -1.0f, 1.0f);
        switch (event->gaxis.axis) {
        case SDL_GAMEPAD_AXIS_RIGHTX:
        case SDL_GAMEPAD_AXIS_RIGHTY: {
            SDL_Gamepad* gp = SDL_GetGamepadFromID(event->gaxis.which);
            const float x = gp ? SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_RIGHTX) / 32767.0f : 0.0f;
            const float y = gp ? SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_RIGHTY) / 32767.0f : 0.0f;
            if (auto_idle) {
                return false;
            }
            Input::SetPadCanAim(x, y);
            return true; // the camera stays still while the can is up
        }
        case SDL_GAMEPAD_AXIS_LEFTX:
        case SDL_GAMEPAD_AXIS_LEFTY:
            if (std::abs(v) > 0.7f &&
                (!auto_mode || (auto_idle && SDL_GetTicks() - idle_since > 60000))) {
                leave(); // walking off ends graffiti, as W A S D do
            }
            return false;
        default:
            return false;
        }
    }
    if (event->type != SDL_EVENT_GAMEPAD_BUTTON_DOWN && event->type != SDL_EVENT_GAMEPAD_BUTTON_UP) {
        return false;
    }
    const bool down = event->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN;
    const auto button = static_cast<SDL_GamepadButton>(event->gbutton.button);
    // Options opens the game's menu, where the D-pad must move the cursor again.
    if (button == SDL_GAMEPAD_BUTTON_START) {
        if (down && can_mode && !auto_mode) {
            leave();
        }
        return false;
    }
    if (can_mode && Render::GameMenu::pause_mode.load(std::memory_order_relaxed)) {
        return false;
    }
    if (button == SDL_GAMEPAD_BUTTON_BACK) {
        back_held = down;
        return false;
    }
    const bool dpad = button == SDL_GAMEPAD_BUTTON_DPAD_LEFT ||
                      button == SDL_GAMEPAD_BUTTON_DPAD_RIGHT ||
                      button == SDL_GAMEPAD_BUTTON_DPAD_UP || button == SDL_GAMEPAD_BUTTON_DPAD_DOWN;
    if (!can_mode) {
        if (!(down && dpad && back_held) ||
            Render::GameMenu::pause_mode.load(std::memory_order_relaxed)) {
            return false;
        }
        can_mode = true;
        // Let go of Back's touchpad press: it was the first half of the chord.
        SDL_Event back_up = *event;
        back_up.type = SDL_EVENT_GAMEPAD_BUTTON_UP;
        back_up.gbutton.button = SDL_GAMEPAD_BUTTON_BACK;
        back_up.gbutton.down = false;
        if (Input::UpdatePressedKeys(Input::InputBinding::GetInputEventFromSDLEvent(back_up))) {
            Input::ActivateOutputsFromInputs();
        }
        pad->Axis(Input::Axis::RightX, Input::GetAxis(-0x80, 0x7f, 0), false);
        pad->Axis(Input::Axis::RightY, Input::GetAxis(-0x80, 0x7f, 0), false);
        Input::SetSprayAim(pad, true);
        LOG_INFO(Frontend, "Pad graffiti: can raised (D-pad tilt/shake, right stick aims)");
        if (button == SDL_GAMEPAD_BUTTON_DPAD_DOWN) {
            return true;
        }
    }
    if (auto_idle && dpad) {
        return false;
    }
    switch (button) {
    case SDL_GAMEPAD_BUTTON_NORTH:
        // Y shakes the can (the prompts say so); it doesn't reach the game meanwhile.
        pad->SetEmulatedShake(down, false);
        ImGui::KbmHelp::SetShakeActive(down);
        return !auto_idle;
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT:
        pad->SetEmulatedTilt(Input::TiltDirection::Left, down);
        return true;
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT:
        pad->SetEmulatedTilt(Input::TiltDirection::Right, down);
        return true;
    case SDL_GAMEPAD_BUTTON_DPAD_UP:
        pad->SetEmulatedShake(down, false);
        ImGui::KbmHelp::SetShakeActive(down);
        return true;
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN:
        if (down) {
            leave();
        }
        return true;
    case SDL_GAMEPAD_BUTTON_EAST:
        if (down && !auto_mode) {
            leave(); // and B still goes to the game, which cancels its graffiti too
        }
        return false;
    default:
        return false;
    }
}

void WindowSDL::OnGamepadEvent(const SDL_Event* event) {
    bool input_down = event->type == SDL_EVENT_GAMEPAD_AXIS_MOTION ||
                      event->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN;
    Input::InputEvent input_event = Input::InputBinding::GetInputEventFromSDLEvent(*event);

    // the touchpad button shouldn't be rebound to anything else,
    // as it would break the entire touchpad handling
    // You can still bind other things to it though
    if (event->gbutton.button == SDL_GAMEPAD_BUTTON_TOUCHPAD) {
        controllers[controllers.GetGamepadIndexFromJoystickId(event->gbutton.which)]->Button(
            OrbisPadButtonDataOffset::TouchPad, input_down);
        return;
    }

    if ((event->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN ||
         event->type == SDL_EVENT_GAMEPAD_BUTTON_UP) &&
        event->gbutton.button == SDL_GAMEPAD_BUTTON_EAST) {
        Core::CutsceneSkip::SetPadHeld(input_down);
    }

    // Not cached: pad events can come before the game is known.
    const bool pad_input = event->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN ||
                           event->type == SDL_EVENT_GAMEPAD_BUTTON_UP ||
                           event->type == SDL_EVENT_GAMEPAD_AXIS_MOTION;
    if (pad_input && Common::IsInfamousSecondSonTitle(Common::ElfInfo::Instance().GameSerial())) {
        const SDL_JoystickID which = event->type == SDL_EVENT_GAMEPAD_AXIS_MOTION
                                         ? event->gaxis.which
                                         : event->gbutton.which;
        if (!IsPlayStationPad(which) && HandlePadViewTouch(controllers[0], event)) {
            return;
        }
        if (HandlePadCanMode(event)) {
            return;
        }
    }

    u8 gamepad;

    switch (event->type) {
    case SDL_EVENT_GAMEPAD_SENSOR_UPDATE:
        switch ((SDL_SensorType)event->gsensor.sensor) {
        case SDL_SENSOR_GYRO:
            gamepad = controllers.GetGamepadIndexFromJoystickId(event->gsensor.which);
            if (gamepad < 5) {
                controllers[gamepad]->UpdateGyro(event->gsensor.data);
            }
            break;
        case SDL_SENSOR_ACCEL:
            gamepad = controllers.GetGamepadIndexFromJoystickId(event->gsensor.which);
            if (gamepad < 5) {
                controllers[gamepad]->UpdateAcceleration(event->gsensor.data);
            }
            break;
        default:
            break;
        }
        return;
    case SDL_EVENT_GAMEPAD_TOUCHPAD_DOWN:
    case SDL_EVENT_GAMEPAD_TOUCHPAD_UP:
    case SDL_EVENT_GAMEPAD_TOUCHPAD_MOTION:
        controllers[controllers.GetGamepadIndexFromJoystickId(event->gtouchpad.which)]
            ->SetTouchpadState(event->gtouchpad.finger,
                               event->type != SDL_EVENT_GAMEPAD_TOUCHPAD_UP, event->gtouchpad.x,
                               event->gtouchpad.y);
        return;
    default:
        break;
    }

    // add/remove it from the list
    bool inputs_changed = Input::UpdatePressedKeys(input_event);

    if (inputs_changed) {
        // update bindings
        Input::ActivateOutputsFromInputs();
    }
}

void SetWindowIcon(SDL_Window* window, const std::vector<u8>& png) {
    int imageWidth = 0;
    int imageHeight = 0;
    constexpr int numChannels = 4;
    unsigned char* imageData = stbi_load_from_memory(png.data(), png.size(), &imageWidth,
                                                     &imageHeight, nullptr, numChannels);
    if (imageData == nullptr) {
        LOG_ERROR(Core, "Failed to load window icon image: {}", stbi_failure_reason());
        return;
    }
    SCOPE_EXIT {
        stbi_image_free(imageData);
    };

    SDL_Surface* surface = SDL_CreateSurfaceFrom(imageWidth, imageHeight, SDL_PIXELFORMAT_RGBA32,
                                                 imageData, imageWidth * numChannels);
    if (surface == nullptr) {
        LOG_ERROR(Core, "Failed to create SDL surface for window icon: {}", SDL_GetError());
    }
    if (!SDL_SetWindowIcon(window, surface)) {
        LOG_ERROR(Core, "Failed to set SDL window icon: {}", SDL_GetError());
    }
    SDL_DestroySurface(surface);
}

void SetDefaultWindowIcon(SDL_Window* window) {
    const auto resource = cmrc::res::get_filesystem();
    const auto file = resource.open("src/resources/infamous.png");
    const std::vector<u8> texData = std::vector<u8>(file.begin(), file.end());
    SetWindowIcon(window, texData);
}

} // namespace Frontend
