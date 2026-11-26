// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#include "imgui/game_menu_mouse.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <vector>
#include <SDL3/SDL_events.h>
#include <SDL3/SDL_timer.h>
#include <fmt/format.h>
#include <imgui.h>

#include "common/elf_info.h"
#include "common/game_serial.h"
#include "common/logging/log.h"
#include "common/singleton.h"
#include "core/cutscene_skip.h"
#include "core/game_ui.h"
#include "core/libraries/pad/pad.h"
#include "input/input_handler.h"
#include "imgui/game_style.h"
#include "imgui/imgui_layer.h"
#include "imgui/pc_settings_layer.h"
#include "imgui/renderer/imgui_core.h"
#include "input/controller.h"
#include "render/game_menu.h"
#include "render/menu_probe.h"
#include "render/texture_cache/tex_replace.h"

namespace ImGui::GameMenuMouse {

namespace {

using Clock = std::chrono::steady_clock;
using Button = Libraries::Pad::OrbisPadButtonDataOffset;
namespace Probe = Render::MenuProbe;

/// How long a single tap (a click's Cross, a value step) holds its button. The game reads only the
/// pad's latest state (scePadReadState) once a frame, ~40 fps in the pause menu, so a tap must
/// span one of its frames. Runs of D-pad steps go in time with the frames instead (FrameTaps).
constexpr u32 HoldMs = 40;
/// The most taps of one run: the whole way to the pointer in most lists.
constexpr int MaxRunSteps = 30;
/// After the last tap, how long until the picture shows its result (the game's frame, the copy
/// back every other frame).
constexpr auto Settle = std::chrono::milliseconds{90};

std::atomic<bool> g_over_item{false};
std::atomic<bool> g_over_value{false};
/// The pointer is on the left half of the value (its "<" side): a click steps it back.
std::atomic<bool> g_over_value_left{false};
/// The prompt box under the pointer (MenuProbe::Zone), -1 for none.
std::atomic<int> g_zone{-1};
/// The pad button each prompt box stands for.
constexpr Button ZoneButtons[] = {Button::L2, Button::R2, Button::Cross, Button::Triangle,
                                  Button::Circle};
/// The pointer is on the game's selected row: clicks act on it (else they only select).
std::atomic<bool> g_over_selected{false};
/// The pointer moved onto a row: the selection is being moved there.
std::atomic<bool> g_follow{false};
/// D-pad taps sent while following (logged when it ends).
std::atomic<u32> g_taps{0};
/// A click on a value of a row the selection is still moving to: Left or Right once it gets
/// there (Button::None for none). Only value steps wait like this, never a confirm.
std::atomic<Button> g_pending_step{Button::None};
/// The pointer is on the pause screen's own "[P] PC Settings" prompt (Core::GameUi).
std::atomic<bool> g_over_pc_prompt{false};
/// The pointer works the menu through the game's own menu object (no D-pad taps to move).
std::atomic<bool> g_native{false};
/// The left press was handled here, so its release is too.
std::atomic<bool> g_left_handled{false};
/// The pointer is on the list's scroll bar; a left press on it drags the thumb until released.
std::atomic<bool> g_over_bar{false};
std::atomic<bool> g_bar_press{false};
/// The 1080p y the pointer was at over a row, for clicks (the list may scroll under it).
std::atomic<float> g_pointer_y{0.0f};
/// When the selection may be judged again: the last tap's end plus Settle.
std::atomic<Clock::rep> g_settled_at{0};
/// Menu mode ended: the run of taps and the pointer's pending work stop (Cancel).
std::atomic<bool> g_cancel{false};

/// A left press off the list and the prompt boxes: a click (Cross on release), a long press
/// (Cross held from HoldAfter on, for prompts that want it held) or a drag (the left stick
/// pans the map: the picture follows the pointer, as dragging a map on PC).
enum class Press : u8 { None, Pending, Held, Drag };
std::atomic<Press> g_press{Press::None};
std::atomic<Clock::rep> g_press_at{0};
std::atomic<float> g_press_travel{0.0f};
/// Pointer movement not yet turned into stick tilt (main thread adds, overlay thread takes).
std::atomic<float> g_drag_x{0.0f};
std::atomic<float> g_drag_y{0.0f};
constexpr float DragStartPx = 6.0f;
constexpr auto HoldAfter = std::chrono::milliseconds{220};
/// Pointer speed (1080p px per second) that tilts the stick all the way.
constexpr float FullTiltSpeed = 1400.0f;

Input::GameController* Pad() {
    return (*Common::Singleton<Input::GameControllers>::Instance())[0];
}

/// Presses or releases `button`; L2 / R2 move their trigger too (the game reads the analog value).
void SetButton(Button button, bool down) {
    if (button == Button::L2 || button == Button::R2) {
        Pad()->Axis(button == Button::L2 ? Input::Axis::TriggerLeft : Input::Axis::TriggerRight,
                    Input::GetAxis(0x0, 0x7f, down ? 0x7f : 0), false);
    }
    Pad()->Button(button, down);
}

u32 Release(void* button, SDL_TimerID, u32) {
    SetButton(static_cast<Button>(reinterpret_cast<std::uintptr_t>(button)), false);
    return 0;
}

u32 PressThenRelease(void* button, SDL_TimerID, u32) {
    SetButton(static_cast<Button>(reinterpret_cast<std::uintptr_t>(button)), true);
    SDL_AddTimer(HoldMs, Release, button);
    return 0;
}

/// Taps `button` after `delay_ms` (0 = now).
void TapAfter(Button button, u32 delay_ms) {
    void* const data = reinterpret_cast<void*>(static_cast<std::uintptr_t>(button));
    if (delay_ms == 0) {
        PressThenRelease(data, 0, 0);
    } else {
        SDL_AddTimer(delay_ms, PressThenRelease, data);
    }
    const auto done = Clock::now() + std::chrono::milliseconds{delay_ms + HoldMs} + Settle;
    g_settled_at.store(std::max(g_settled_at.load(), done.time_since_epoch().count()));
}

void CenterLeftStick() {
    Pad()->Axis(Input::Axis::LeftX, Input::GetAxis(-0x80, 0x7f, 0), false);
    Pad()->Axis(Input::Axis::LeftY, Input::GetAxis(-0x80, 0x7f, 0), false);
}

std::atomic<bool> g_tree{false};
/// On an opened card the mouse is captured, so the pointer is ours to keep and draw (1080p).
std::atomic<float> g_card_pointer_x{960.0f};
std::atomic<float> g_card_pointer_y{540.0f};
/// The selected row when the picture's rows are the PC Settings page's, -1 otherwise.
std::atomic<int> g_selected_row{-1};
/// Pointer movement on the tree not yet turned into stick tilt (main thread adds, overlay
/// thread takes), in 1080p pixels.
std::atomic<float> g_tree_dx{0.0f};
std::atomic<float> g_tree_dy{0.0f};
/// Mouse speed (1080p px per second) that tilts the stick all the way: the tree scrolls ~30 px
/// a probe (31 ms) at full tilt (2026-11-02 log), so the cursor keeps up with the mouse.
constexpr float TreeFullSpeed = 950.0f;
/// The least tilt the game moves the cursor for (its dead zone, a guess).
constexpr float TreeMinTilt = 0.22f;

/// Overlay thread, every presented frame: a long press starts holding Cross; a drag tilts the
/// left stick by the pointer's speed (smoothed, mouse events come in bunches).
void TickPress() {
    static Clock::time_point last = Clock::now();
    static float speed_x = 0.0f;
    static float speed_y = 0.0f;
    static bool tilted = false;
    const auto now = Clock::now();
    const float dt = std::max(std::chrono::duration<float>(now - last).count(), 0.001f);
    last = now;
    Press press = g_press.load();
    if (press == Press::Pending &&
        now.time_since_epoch().count() - g_press_at.load() >=
            std::chrono::duration_cast<Clock::duration>(HoldAfter).count() &&
        g_press.compare_exchange_strong(press, Press::Held)) {
        Pad()->Button(Button::Cross, true);
    }
    const float dx = g_drag_x.exchange(0.0f);
    const float dy = g_drag_y.exchange(0.0f);
    const float tdx = g_tree_dx.exchange(0.0f);
    const float tdy = g_tree_dy.exchange(0.0f);
    if (g_tree.load()) {
        // The skill tree: the mouse moves the game's cursor (the stick, the same way), by speed.
        speed_x = speed_x * 0.5f + tdx / dt * 0.5f;
        speed_y = speed_y * 0.5f + tdy / dt * 0.5f;
        const float speed = std::hypot(speed_x, speed_y);
        const float amount = std::min(speed / TreeFullSpeed, 1.0f);
        if (amount < 0.02f) {
            speed_x = speed_y = 0.0f;
            if (tilted) {
                CenterLeftStick();
                tilted = false;
            }
            return;
        }
        const float tilt = TreeMinTilt + (1.0f - TreeMinTilt) * amount;
        const auto axis = [&](float s) {
            return std::clamp(static_cast<int>(s / speed * tilt * 127.0f), -128, 127);
        };
        Pad()->Axis(Input::Axis::LeftX, Input::GetAxis(-0x80, 0x7f, axis(speed_x)), false);
        Pad()->Axis(Input::Axis::LeftY, Input::GetAxis(-0x80, 0x7f, axis(speed_y)), false);
        tilted = true;
        return;
    }
    if (g_press.load() != Press::Drag) {
        speed_x = speed_y = 0.0f;
        if (tilted) {
            CenterLeftStick();
            tilted = false;
        }
        return;
    }
    speed_x = speed_x * 0.5f + dx / dt * 0.5f;
    speed_y = speed_y * 0.5f + dy / dt * 0.5f;
    // The picture follows the pointer: the view moves the other way.
    const auto tilt = [](float speed) {
        return std::clamp(static_cast<int>(-speed / FullTiltSpeed * 127.0f), -128, 127);
    };
    Pad()->Axis(Input::Axis::LeftX, Input::GetAxis(-0x80, 0x7f, tilt(speed_x)), false);
    Pad()->Axis(Input::Axis::LeftY, Input::GetAxis(-0x80, 0x7f, tilt(speed_y)), false);
    tilted = true;
}

/// D-pad steps sent in time with the game's frames: pressed for one game frame, released for the
/// next (the game reads the pad's state once a frame), so a run moves a row every two frames.
struct FrameTaps {
    Button button = Button::None;
    int left = 0;            ///< presses still to send
    bool down = false;
    u64 changed_frame = 0;   ///< game frame of the last press or release
} g_frame_taps;              ///< overlay thread only

/// A value step asked for from any thread, sent by the overlay thread when no run is in flight.
std::atomic<Button> g_queued_step{Button::None};

void QueueSteps(Button button, int steps) {
    if (g_frame_taps.button != button) {
        g_frame_taps.left = 0;
    }
    g_frame_taps.button = button;
    g_frame_taps.left = steps;
}

/// Overlay thread, every presented frame.
void TickFrameTaps() {
    auto& t = g_frame_taps;
    if (g_cancel.exchange(false)) {
        t.left = 0;
        if (t.down) {
            Pad()->Button(t.button, false);
            t.down = false;
        }
    }
    TickPress();
    if (t.left == 0 && !t.down) {
        if (const Button step = g_queued_step.exchange(Button::None); step != Button::None) {
            QueueSteps(step, 1);
        }
    }
    const u64 frame = Common::Perf::FrameNumber();
    if (frame == t.changed_frame) {
        return;
    }
    if (t.down) {
        Pad()->Button(t.button, false);
        t.down = false;
        t.changed_frame = frame;
        if (t.left == 0) {
            // The run is over: the picture shows its end after the copy back.
            // Not the later of the two: the press set "not until further notice" (the maximum), and
            // kept, the selection was never judged again after the first press of the session.
            const auto done = Clock::now() + Settle;
            g_settled_at.store(done.time_since_epoch().count());
        }
    } else if (t.left > 0) {
        Pad()->Button(t.button, true);
        t.down = true;
        --t.left;
        t.changed_frame = frame;
        g_settled_at.store(std::numeric_limits<Clock::rep>::max());
    }
}

bool Settled(const Probe::Layout& layout) {
    return layout.taken.time_since_epoch().count() >= g_settled_at.load();
}

/// Where the game's 1920x1080 frame sits in the window.
struct Frame {
    float scale;
    ImVec2 origin;
    ImVec2 operator()(float x, float y) const {
        return {origin.x + x * scale, origin.y + y * scale};
    }
};

Frame GameFrame(const ImGuiViewport* viewport) {
    const float scale = std::min(viewport->Size.x / 1920.0f, viewport->Size.y / 1080.0f);
    return {scale, ImVec2{viewport->Pos.x + (viewport->Size.x - 1920.0f * scale) * 0.5f,
                          viewport->Pos.y + (viewport->Size.y - 1080.0f * scale) * 0.5f}};
}

/// The item a 1080p y is on (with the space between rows shared out), -1 for none.
int ItemAt(const Probe::Layout& layout, float y) {
    for (int i = 0; i < static_cast<int>(layout.items.size()); ++i) {
        const auto& item = layout.items[i];
        if (y >= item.top - 9.0f && y <= item.bottom + 9.0f) {
            return i;
        }
    }
    return -1;
}

/// The pause screen's cards (map, surveillance target, genome analysis): the focused one in front
/// on the left, the other two stacked on the right. A click on a stacked card brings it to the
/// front with L2 or R2; one on the front card opens it (Cross, as any other click).
/// Which of L2 / R2 brings which slot is a guess (the nearer card is the next) checked after each
/// switch: the clicked card's colours must have left the stack. If the other card came instead,
/// one more press the same way brings the clicked one (three cards in a ring), and the guess
/// flips for later clicks.
constexpr Probe::CardRect CardHits[3] = {
    {110, 95, 1170, 995},   // front card and its details box
    {1215, 240, 1555, 455}, // upper stacked card (its uncovered part)
    {1260, 455, 1665, 858}, // lower stacked card
};
std::atomic<int> g_card{-1};       ///< card slot under the pointer, -1 for none
std::atomic<int> g_card_click{-1}; ///< stacked slot clicked, for the overlay thread
std::array<Button, 2> g_card_buttons{Button::L2, Button::R2}; ///< overlay thread only

float ColourDistance(const Probe::CardColours& a, const Probe::CardColours& b) {
    float d = 0.0f;
    for (int i = 0; i < Probe::CardCells; ++i) {
        for (int k = 0; k < 3; ++k) {
            d += std::abs(a[i][k] - b[i][k]);
        }
    }
    return d / (Probe::CardCells * 3);
}

/// Which kind of page shows, from the game's own menu object, not the picture: map art and gold
/// text read as prompt boxes, rows and brackets from one frame to the next.
enum class Page : u8 {
    Other, ///< Not the pause menu's (title menu, dialogs): rows and prompt boxes as the picture says.
    Hub,   ///< The pause screen's three cards.
    Card,  ///< A card opened: map, surveillance target or skill tree. No rows, no card outlines.
    List,  ///< Options or PC Settings.
};

/// Overlay thread. A moment without the game's menu update (a slow frame) doesn't change the page.
Page CurrentPage() {
    static Page last = Page::Other;
    static Clock::time_point last_seen{};
    const auto now = Clock::now();
    if (!::Core::GameUi::Latest()) {
        return now - last_seen < std::chrono::milliseconds{500} ? last : Page::Other;
    }
    last_seen = now;
    last = ::Core::GameUi::OnSubPage()       ? Page::List
           : ::Core::GameUi::OnPauseHub()    ? Page::Hub
           : ::Core::GameUi::OnPauseScreen() ? Page::Card
                                             : Page::Other;
    return last;
}

/// Overlay thread, each frame the pause menu shows.
void Cards(const Probe::Layout& layout, const Frame& f, ImVec2 mouse, bool over_prompt, Page page) {
    struct Switch {
        int slot = -1;
        Probe::CardColours target{}, other{}, last[2]{};
        Clock::time_point started{}, last_taken{};
        int stable = 0;
        bool retried = false;
    };
    static Switch s;
    const bool hub = page == Page::Hub && !g_tree.load();
    int card = -1;
    if (hub && !over_prompt) {
        for (int c = 2; c >= 0 && card < 0; --c) {
            const auto& r = CardHits[c];
            if (mouse.x >= r.x0 && mouse.x < r.x1 && mouse.y >= r.y0 && mouse.y < r.y1) {
                card = c;
            }
        }
    }
    g_card.store(card);
    if (card >= 0 && s.slot < 0) {
        const auto& r = CardHits[card];
        ImDrawList* list = ImGui::GetForegroundDrawList(ImGui::GetMainViewport());
        const float breathe = 0.6f + 0.4f * std::sin(static_cast<float>(ImGui::GetTime()) * 5.0f);
        list->AddRect(f(r.x0, r.y0), f(r.x1, r.y1), GameStyle::WithAlpha(GameStyle::Gold, breathe),
                      0.0f, 0, std::max(1.5f, 2.0f * f.scale));
    }
    if (const int clicked = g_card_click.exchange(-1); clicked > 0 && s.slot < 0 && hub) {
        s = Switch{};
        s.slot = clicked;
        s.target = layout.cards[clicked - 1];
        s.other = layout.cards[2 - clicked];
        s.started = Clock::now();
        TapAfter(g_card_buttons[clicked - 1], 0);
        return;
    }
    if (s.slot < 0 || layout.taken == s.last_taken) {
        return;
    }
    s.last_taken = layout.taken;
    const auto since = Clock::now() - s.started;
    if (since > std::chrono::milliseconds{3000}) {
        LOG_INFO(Frontend, "Menu mouse: card switch not confirmed (the stack never settled)");
        s.slot = -1;
        return;
    }
    // Settled: the stack's colours unchanged over three probes, after the cards' move began.
    const bool still = ColourDistance(layout.cards[0], s.last[0]) < 3.0f &&
                       ColourDistance(layout.cards[1], s.last[1]) < 3.0f;
    s.last[0] = layout.cards[0];
    s.last[1] = layout.cards[1];
    s.stable = still ? s.stable + 1 : 0;
    if (since < std::chrono::milliseconds{250} || s.stable < 3) {
        return;
    }
    const float to_target = std::min(ColourDistance(s.target, layout.cards[0]),
                                      ColourDistance(s.target, layout.cards[1]));
    const float to_other = std::min(ColourDistance(s.other, layout.cards[0]),
                                     ColourDistance(s.other, layout.cards[1]));
    LOG_INFO(Frontend, "Menu mouse: card {} via {} - stack now like the clicked card {:.1f}, like "
             "the other {:.1f}", s.slot == 1 ? "upper" : "lower",
             g_card_buttons[s.slot - 1] == Button::L2 ? "L2" : "R2", to_target, to_other);
    if (to_target + 8.0f < to_other && !s.retried) {
        // The other card came: once more the same way, and the other way round from now on.
        TapAfter(g_card_buttons[s.slot - 1], 0);
        std::swap(g_card_buttons[0], g_card_buttons[1]);
        s.retried = true;
        s.started = Clock::now();
        s.stable = 0;
        return;
    }
    s.slot = -1;
}

/// The POWERS page (skill tree). It has an unseen cursor the left stick moves while the tree
/// scrolls under it, the selection being the node it is on (gold brackets); the D-pad does
/// nothing there (2026-11-02 logs). Steering that cursor to a clicked point by the picture lags
/// and overshoots, so on this page the mouse drives it: the pointer hides, mouse movement tilts
/// the stick by its speed (TickPress), the brackets are the cursor; a left click is Space (held
/// while held, to buy), a right click goes back.

/// Not on an opened card any more: the window gets its pointer back.
void EndTree() {
    if (g_tree.exchange(false)) {
        LOG_INFO(Frontend, "Menu mouse: skill tree off (menu left)");
        SDL_Event event{};
        event.type = SDL_EVENT_TREE_CAPTURE;
        SDL_PushEvent(&event);
    }
}

/// Overlay thread, each frame the pause menu shows: every opened card works this way, from the
/// game's menu object, so nothing flips while it stays open. The map's own cursor and the skill
/// tree's both go by the stick; both were this way when the map marked well (11-06), the map only
/// when its art read as the tree's brackets.
void CardMouse(Page page) {
    const bool tree = page == Page::Card;
    const bool was = g_tree.load();
    if (tree != was) {
        LOG_INFO(Frontend, "Menu mouse: opened card {} (mouse drives its cursor)",
                 tree ? "on" : "off");
        if (tree) {
            g_card_pointer_x.store(960.0f);
            g_card_pointer_y.store(540.0f);
        }
        g_tree.store(tree);
        SDL_Event event{};
        event.type = SDL_EVENT_TREE_CAPTURE;
        SDL_PushEvent(&event);
    }
}

/// An arrow where the mouse would be: the window's own pointer is off while the mouse is captured.
void DrawCardPointer(const Frame& f) {
    ImDrawList* list = ImGui::GetForegroundDrawList(ImGui::GetMainViewport());
    const ImVec2 at = f(g_card_pointer_x.load(), g_card_pointer_y.load());
    const float s = std::max(f.scale, 0.75f);
    const ImVec2 points[] = {at,
                             {at.x, at.y + 19.0f * s},
                             {at.x + 4.5f * s, at.y + 14.5f * s},
                             {at.x + 7.5f * s, at.y + 21.0f * s},
                             {at.x + 10.5f * s, at.y + 19.5f * s},
                             {at.x + 7.5f * s, at.y + 13.5f * s},
                             {at.x + 13.5f * s, at.y + 13.5f * s}};
    list->AddConcavePolyFilled(points, static_cast<int>(std::size(points)),
                               IM_COL32(255, 255, 255, 255));
    list->AddPolyline(points, static_cast<int>(std::size(points)), IM_COL32(0, 0, 0, 255),
                      ImDrawFlags_Closed, std::max(1.0f, s));
}

void ResetHover() {
    g_over_bar.store(false);
    g_card.store(-1);
    g_over_item.store(false);
    g_over_value.store(false);
    g_over_value_left.store(false);
    g_over_selected.store(false);
    g_follow.store(false);
    g_zone.store(-1);
    g_selected_row.store(-1);
}

void Reset() {
    EndTree();
    ResetHover();
}

/// A left or right step of the value of the selected row.
void StepValue(Button button) {
    if (button == Button::Cross) {
        TapAfter(button, 0);
        return;
    }
    g_queued_step.store(button); // in time with the game's frames, as the moves are
    if (::Core::GameUi::PcPageShown()) {
        ::Core::GameUi::PcStepAsked(g_selected_row.load(), button == Button::Right ? 1 : -1);
    }
}

class GameMenuMouseLayer final : public ImGui::Layer {
public:
    void Draw() override {
        TickFrameTaps();
        // The script trace (diagnostic): armed while the pause menu shows; the menu keys pressed
        // meanwhile go to the log with their frame numbers.
        const u64 frame = Common::Perf::FrameNumber();
        ::Core::GameUi::OnFrame(Render::GameMenu::Visible(), frame);
        constexpr std::pair<ImGuiKey, const char*> TracedKeys[] = {
            {ImGuiKey_UpArrow, "Up"},     {ImGuiKey_DownArrow, "Down"}, {ImGuiKey_LeftArrow, "Left"},
            {ImGuiKey_RightArrow, "Right"}, {ImGuiKey_W, "W"},          {ImGuiKey_S, "S"},
            {ImGuiKey_A, "A"},            {ImGuiKey_D, "D"},            {ImGuiKey_Space, "Space"},
            {ImGuiKey_Enter, "Enter"},    {ImGuiKey_E, "E"},            {ImGuiKey_Escape, "Escape"}};
        for (const auto& [key, name] : TracedKeys) {
            if (ImGui::IsKeyPressed(key, false)) {
                ::Core::GameUi::OnMenuKey(name, frame);
            }
        }
        const bool wanted = Common::IsInfamousSecondSonTitle(
                                Common::ElfInfo::Instance().GameSerial()) &&
                            Render::GameMenu::Visible() && !ImGui::PcSettings::IsOpen();
        Probe::g_wanted.store(wanted, std::memory_order_relaxed);
        if (!wanted) {
            EndDirectMove();
            Reset();
            highlight_alpha = 0.0f;
            return;
        }
        ImGuiViewport* viewport = ImGui::GetMainViewport();
        const Frame f = GameFrame(viewport);
        const Page page = CurrentPage();
        if (page != Page::List) {
            EndDirectMove();
            direct_offset_known = false;
        }
        CardMouse(page);
        auto layout = Probe::Latest();
        // The skill tree has its brackets for a cursor, so no arrow there. The first 12 probes of
        // a card decide, and brackets may blink or show now and then on the map's art.
        if (!g_tree.load()) {
            card_probes = card_brackets = 0;
        } else {
            if (layout && layout->taken != card_probe_at && card_probes < 12) {
                card_probe_at = layout->taken;
                ++card_probes;
                card_brackets += layout->tree_selected ? 1 : 0;
            }
            if (card_probes >= 12 && card_brackets < 9) {
                DrawCardPointer(f);
            }
        }
        if (!layout) {
            ResetHover();
            return;
        }
        const bool list_page = page == Page::List || page == Page::Other;
        TrackStill(*layout);
        items_held = false;
        // A probe that misses the rows for a moment (the page fading, a row changing) doesn't
        // take the hover away.
        if (list_page) {
            items_held = layout->items.empty();
            if (!layout->items.empty()) {
                held_items = layout->items;
                held_selected = layout->selected;
                held_at = layout->taken;
            } else if (layout->taken - held_at < std::chrono::milliseconds{300}) {
                layout->items = held_items;
                layout->selected = held_selected;
            }
        } else {
            layout->items.clear();
            layout->selected = -1;
            g_follow.store(false);
            g_pending_step.store(Button::None);
        }
        const auto& io = ImGui::GetIO();
        const ImVec2 mouse = g_tree.load()
                                 ? ImVec2{g_card_pointer_x.load(), g_card_pointer_y.load()}
                                 : ImVec2{(io.MousePos.x - f.origin.x) / f.scale,
                                          (io.MousePos.y - f.origin.y) / f.scale};
        if (!g_native.load()) {
            g_selected_row.store(static_cast<int>(layout->items.size()) ==
                                         ::Core::GameUi::PcRowCount()
                                     ? layout->selected
                                     : -1);
        }
        // The scroll bar right of the list: grabbed and dragged like a PC one (BarDrag).
        const bool has_thumb = page == Page::List && layout->thumb_top >= 0.0f;
        const bool over_bar = has_thumb && mouse.x >= Probe::BarGrabLeft &&
                              mouse.x <= Probe::BarGrabRight &&
                              mouse.y >= static_cast<float>(Probe::TrackTop) - 6.0f &&
                              mouse.y <= static_cast<float>(Probe::TrackBottom) + 6.0f;
        g_over_bar.store(over_bar);
        const bool pressed_bar = g_bar_press.load() && page == Page::List;
        if (pressed_bar && !bar_drag) {
            bar_drag = true;
            const float h = has_thumb ? layout->thumb_bottom - layout->thumb_top : 40.0f;
            // Held where it was taken; a press on the track brings the thumb's middle there.
            bar_grab = has_thumb && mouse.y >= layout->thumb_top && mouse.y <= layout->thumb_bottom
                           ? mouse.y - layout->thumb_top
                           : h * 0.5f;
            bar_step_pending = false;
        } else if (!pressed_bar && bar_drag) {
            bar_drag = false;
            bar_step_pending = false;
        }
        const bool in_list = !bar_drag && mouse.x >= 380.0f && mouse.x <= 1005.0f;
        const int hovered = in_list ? ItemAt(*layout, mouse.y) : -1;
        // The PC Settings page: every row is a setting, so a click anywhere on it steps its value
        // (the probe doesn't always see its value text).
        const bool over_value =
            hovered >= 0 && (::Core::GameUi::PcPageShown() ||
                             (layout->items[hovered].has_value &&
                              mouse.x >= static_cast<float>(Probe::ValueColumn) - 30.0f));
        // Left of the value's middle steps it back, right of it forward, like the arrows either
        // side of it (the value as last drawn by DrawPcValues; else the value column's middle).
        // On the PC page the row's name, left of the value, still steps it forward.
        bool over_left = false;
        if (over_value) {
            const auto span = std::ranges::find_if(value_spans, [&](const ValueSpan& v) {
                return mouse.y >= v.top && mouse.y <= v.bottom;
            });
            const auto& item = layout->items[hovered];
            if (span != value_spans.end()) {
                const float middle = (span->left + span->right) * 0.5f;
                over_left = mouse.x < middle && mouse.x >= span->left - ValueArrowReach;
            } else if (item.value_right > item.value_left) {
                // The game's own value (the Options page): where the probe saw it drawn, its
                // arrows included.
                const float middle = (item.value_left + item.value_right) * 0.5f;
                over_left = mouse.x < middle &&
                            mouse.x >= static_cast<float>(Probe::ValueColumn) - 30.0f;
            } else {
                const float left = static_cast<float>(Probe::ValueColumn) - 30.0f;
                over_left = mouse.x >= left && mouse.x < (left + 1005.0f) * 0.5f;
            }
        }
        g_over_item.store(hovered >= 0);
        g_over_value.store(over_value);
        g_over_value_left.store(over_left);
        g_over_selected.store(hovered >= 0 && hovered == layout->selected);
        int zone = -1;
        // Text in a box's place only makes it a button on a page that has that button. On an
        // opened card the picture under the boxes moves (the map), so one must stay for 5 probes.
        const auto zone_allowed = [&](Probe::Zone z) {
            switch (page) {
            case Page::Hub:
                // What shows in the Back zone here is the upgrades notice.
                return z != Probe::Zone::Back;
            case Page::Card:
                return z != Probe::Zone::OptionsAndSaves;
            case Page::List:
                return z == Probe::Zone::Back || z == Probe::Zone::Details;
            default:
                return true;
            }
        };
        const bool new_probe = layout->taken != zones_probe;
        zones_probe = layout->taken;
        for (int z = 0; z < static_cast<int>(Probe::Zone::Count); ++z) {
            const auto& r = Probe::ZoneRects[z];
            if (new_probe) {
                zone_runs[z] = layout->zones[z] ? zone_runs[z] + 1 : 0;
            }
            if (!zone_allowed(static_cast<Probe::Zone>(z)) ||
                (page == Page::Card && zone_runs[z] < 5)) {
                continue;
            }
            if (layout->zones[z] && mouse.x >= r.x0 && mouse.x < r.x1 && mouse.y >= r.y0 &&
                mouse.y < r.y1) {
                zone = z;
            }
        }
        // The pause screen's right prompt bar: "[G] Options and Saves" then "[P] PC Settings" (then
        // "LMB Abandon Mission" in a mission). Art makes other runs before them, so the Options
        // prompt is told by its width (205 px in every 11-06 log) from the right, and ours is the
        // next run. Second from the right if none is that wide.
        bool over_pc = false;
        if (page == Page::Hub && ::Core::GameUi::PcPromptInGame() && layout->bar_runs.size() >= 2) {
            const auto& runs = layout->bar_runs;
            size_t at = runs.size() - 2;
            for (size_t i = runs.size() - 1; i-- > 0;) {
                const u32 width = runs[i].second - runs[i].first;
                if (width >= 185 && width <= 225) {
                    at = i;
                    break;
                }
            }
            const auto [g0, g1] = runs[at];
            const auto [p0, p1] = runs[at + 1];
            const float y0 = 990.0f, y1 = 1047.0f;
            const auto in_run = [&](float x0, float x1) {
                return mouse.x >= x0 && mouse.x <= x1 && mouse.y >= y0 && mouse.y <= y1;
            };
            const float options_x0 = g0 - 12.0f;
            const float options_x1 = g1 + 12.0f;
            const bool over_options = in_run(options_x0, options_x1);
            // "[P] PC Settings" runs off the right edge (its run was 3-34 px wide in the 11-09
            // logs): the whole space right of the Options prompt is ours there.
            const float pc_x0 = p1 >= 1910 ? std::min(p0 - 12.0f, g1 + 14.0f) : p0 - 12.0f;
            over_pc = in_run(pc_x0, p1 + 12.0f);
            if (zone == static_cast<int>(Probe::Zone::OptionsAndSaves)) {
                zone = -1;
            }
            if (over_pc || over_options) {
                zone = over_pc ? -1 : static_cast<int>(Probe::Zone::OptionsAndSaves);
                const float x0 = over_pc ? pc_x0 : options_x0;
                const float x1 = over_pc ? p1 + 12.0f : options_x1;
                ImDrawList* list = ImGui::GetForegroundDrawList(viewport);
                const float breathe =
                    0.6f + 0.4f * std::sin(static_cast<float>(ImGui::GetTime()) * 5.0f);
                list->AddRect(f(x0, y0), f(x1, y1), GameStyle::WithAlpha(GameStyle::Gold, breathe),
                              0.0f, 0, std::max(1.5f, 2.0f * f.scale));
            }
            if (runs.size() != logged_runs) {
                logged_runs = runs.size();
                std::string all;
                for (const auto& [x0, x1] : runs) {
                    all += fmt::format(" {}-{}", x0, x1);
                }
                LOG_INFO(Frontend, "Menu mouse: pause screen prompts: options {}-{}, PC {}-{}, all{}",
                         g0, g1, p0, p1, all);
            }
        }
        g_over_pc_prompt.store(over_pc);
        int drawn_zone = zone == static_cast<int>(Probe::Zone::OptionsAndSaves) ? -1 : zone;
        if (zone == static_cast<int>(Probe::Zone::Details) && layout->bar_runs.empty()) {
            // A card page: its bottom-left box is "[E] Back", not "Spc Details".
            zone = static_cast<int>(Probe::Zone::Back);
        }
        g_zone.store(zone);
        Cards(*layout, f, mouse, zone >= 0 || over_pc, page);
        if (drawn_zone >= 0) {
            // A prompt box: a gold frame that breathes, as the PC settings prompt.
            ImDrawList* list = ImGui::GetForegroundDrawList(viewport);
            const auto& r = Probe::ZoneRects[drawn_zone];
            const float breathe = 0.6f + 0.4f * std::sin(static_cast<float>(ImGui::GetTime()) * 5.0f);
            list->AddRectFilled(f(r.x0, r.y0), f(r.x1, r.y1),
                                GameStyle::WithAlpha(GameStyle::Gold, 0.12f * breathe));
            list->AddRect(f(r.x0, r.y0), f(r.x1, r.y1),
                          GameStyle::WithAlpha(GameStyle::Gold, breathe), 0.0f, 0,
                          std::max(1.5f, 2.0f * f.scale));
        }
        // While the selection goes to a clicked row, its row stays the target wherever the
        // pointer goes.
        if (hovered >= 0 && g_pending_step.load() == Button::None) {
            g_pointer_y.store(mouse.y);
        }
        const bool moved = mouse.x != last_mouse.x || mouse.y != last_mouse.y;
        last_mouse = mouse;
        bool native = !bar_drag && list_page && SteerNative(*layout, mouse, moved);
        if (!native && page == Page::List) {
            native = SteerDirect(*layout, hovered, moved);
            if (bar_drag) {
                BarDrag(*layout, mouse);
            }
        }
        if (has_thumb && (over_bar || bar_drag)) {
            // The thumb lit gold under the pointer and while it is held.
            ImDrawList* list = ImGui::GetForegroundDrawList(viewport);
            list->AddRectFilled(f(static_cast<float>(Probe::ThumbLeft) - 1.0f, layout->thumb_top),
                                f(static_cast<float>(Probe::ThumbRight) + 1.0f,
                                  layout->thumb_bottom),
                                GameStyle::WithAlpha(GameStyle::Gold, bar_drag ? 0.95f : 0.6f));
        }
        g_native.store(native);
        // The glow is on the row under the pointer at once. The game has no pointer: its selection
        // walks row by row with D-pad presses, so it goes there once the pointer rests.
        const auto now = Clock::now();
        if (hovered < 0) {
            rest_pending = false;
        } else if (moved) {
            rest_pending = true;
            rest_from = now;
        }
        if (!native && rest_pending && now - rest_from >= std::chrono::milliseconds{60}) {
            rest_pending = false;
            if (!g_follow.load()) {
                stalls = 0;
                last_selected = -1;
                g_taps.store(0);
            }
            g_follow.store(true);
        }
        if (!native && !bar_drag) {
            Steer(*layout);
        }
        DrawHover(*layout, f, hovered, over_value);
        if (::Core::GameUi::PcPageShown()) {
            DrawPcValues(*layout, f);
        }
        if (list_page && Render::TexReplace::PicturesActive()) {
            DrawHints(f); // mouse hints: only while the keyboard / mouse was used last
        }
        // The Options page's PS4 controller diagram, while the keyboard and mouse are in use
        // (the key icons show): our keys over it. Only with the page's list rows showing: the
        // map page's art read as a diagram too (2026-11-01).
        const bool card = !Render::GameMenu::dialog_open.load(std::memory_order_relaxed) &&
                          page == Page::List && layout->diagram && layout->items.size() >= 4 &&
                          Render::TexReplace::PicturesActive();
        card_alpha = std::clamp(card_alpha + (card ? 1.0f : -1.0f) * io.DeltaTime / 0.2f, 0.0f,
                                1.0f);
        if (card_alpha > 0.0f) {
            DrawControlsCard(f, card_alpha);
        }
    }

    bool ShouldKeepDrawing() override {
        return Render::GameMenu::Visible();
    }

private:
    /// The game's own menu object (Core::GameUi) under the pointer: hovering an item focuses it
    /// with the game's own setter, at once, no D-pad taps. The item is found by its rect once this
    /// menu's rects proved to be in the 1080p frame (the focused item's rect lies on the gold row
    /// the picture shows), else by counting rows from the gold one.
    /// Returns whether the pointer works the menu this way (else the taps do).
    bool SteerNative(const Probe::Layout& layout, ImVec2 mouse, bool moved) {
        const auto ui = ::Core::GameUi::Latest();
        if (!ui || !ui->accepts_input) {
            return false;
        }
        if (ui->menu != native_menu || ui->generation != native_generation) {
            native_menu = ui->menu;
            native_generation = ui->generation;
            native_calibrated = false;
        }
        const auto focused = std::find_if(ui->items.begin(), ui->items.end(),
                                          [](const auto& i) { return i.focused; });
        if (!native_calibrated && focused != ui->items.end() && layout.selected >= 0 &&
            Settled(layout)) {
            const auto& gold = layout.items[layout.selected];
            native_calibrated = focused->top <= gold.bottom + 12.0f &&
                                focused->bottom >= gold.top - 12.0f;
            if (native_logged < 60) {
                ++native_logged;
                LOG_INFO(Frontend, "Menu mouse: menu {:016x} focused rect y {:.1f}-{:.1f}, gold row "
                                   "y {:.0f}-{:.0f}: {}",
                         ui->name, focused->top, focused->bottom, gold.top, gold.bottom,
                         native_calibrated ? "pointer drives the game's focus" : "taps instead");
            }
        }
        int hit = -1;
        if (native_calibrated) {
            float hit_area = 0.0f;
            for (int i = 0; i < static_cast<int>(ui->items.size()); ++i) {
                const auto& it = ui->items[i];
                if (!it.reachable || mouse.x < it.left - 4.0f || mouse.x > it.right + 4.0f ||
                    mouse.y < it.top - 4.0f || mouse.y > it.bottom + 4.0f) {
                    continue;
                }
                const float area = (it.right - it.left) * (it.bottom - it.top);
                if (hit < 0 || area < hit_area) {
                    hit = i;
                    hit_area = area;
                }
            }
        } else {
            // The rects aren't in the picture's frame: the picture's rows are the menu's reachable
            // items in top-to-bottom order, so the row under the pointer is as many items from the
            // focused one as it is rows from the gold row (scrolled lists too).
            if (layout.selected < 0 || focused == ui->items.end() || !focused->reachable ||
                mouse.x < 380.0f || mouse.x > 1005.0f) {
                return false;
            }
            if (!Settled(layout)) {
                // The picture doesn't show the last focus change yet: counting from its gold
                // row would aim off by that change.
                g_follow.store(false);
                return true;
            }
            const int row = ItemAt(layout, mouse.y);
            if (row < 0) {
                g_follow.store(false);
                g_over_item.store(false);
                g_over_selected.store(false);
                return true;
            }
            std::vector<int> order;
            for (int i = 0; i < static_cast<int>(ui->items.size()); ++i) {
                if (ui->items[i].reachable) {
                    order.push_back(i);
                }
            }
            std::stable_sort(order.begin(), order.end(), [&](int a, int b) {
                return ui->items[a].top < ui->items[b].top;
            });
            const int at = static_cast<int>(
                std::find(order.begin(), order.end(),
                          static_cast<int>(focused - ui->items.begin())) -
                order.begin());
            const int want = at + (row - layout.selected);
            if (want < 0 || want >= static_cast<int>(order.size())) {
                return false;
            }
            hit = order[want];
        }
        g_follow.store(false);
        if (hit < 0) {
            g_over_item.store(false);
            g_over_selected.store(false);
            return true;
        }
        const auto& item = ui->items[hit];
        g_over_item.store(true);
        g_over_selected.store(item.focused);
        // Asked for when the pointer moves onto it, and again until the focus is there (the keys
        // can still move the focus away from a pointer that stands still).
        if (moved) {
            native_want = item.key;
        }
        if (item.focused) {
            native_want = -1;
        } else if (native_want == item.key) {
            ::Core::GameUi::RequestFocus(ui->menu, ui->generation, item.key);
            // Until the picture shows it: a game frame or two, then the copy back.
            const auto done = Clock::now() + std::chrono::milliseconds{60} + Settle;
            g_settled_at.store(std::max(g_settled_at.load(), done.time_since_epoch().count()));
        }
        // A click on a value of a row that wasn't focused yet: its step once the focus is there.
        if (item.focused) {
            if (const Button pending = g_pending_step.exchange(Button::None);
                pending != Button::None) {
                StepValue(pending);
            }
        }
        return true;
    }

    /// The Down handler's step back to the game's own.
    void EndDirectMove() {
        if (direct_down) {
            Pad()->Button(Button::Down, false);
            direct_down = false;
        }
        if (direct_busy) {
            ::Core::GameUi::SetDownStep(1);
            direct_busy = false;
            const auto done = Clock::now() + Settle;
            g_settled_at.store(done.time_since_epoch().count());
        }
    }

    /// Options and PC Settings: the selection goes straight to the row under the pointer, in one
    /// Down press whose step is the distance (GameUi::SetDownStep). Whether it works this way.
    bool SteerDirect(const Probe::Layout& layout, int hovered, bool moved) {
        const auto selection = ::Core::GameUi::OptionsSelection();
        if (!selection) {
            EndDirectMove();
            // The page's first frames, while it builds: the D-pad walk mustn't start for those.
            if (++direct_unread < 60) {
                return true;
            }
            if (direct_logged < 80) {
                ++direct_logged;
                LOG_INFO(Frontend, "Menu mouse: selection can't be read, D-pad steps");
            }
            return false;
        }
        direct_unread = 0;
        const auto clock_now = Clock::now();
        if (*selection != direct_seen) {
            direct_seen = *selection;
            direct_seen_at = clock_now;
        }
        if (::Core::GameUi::PcPageShown()) {
            g_selected_row.store(::Core::GameUi::PcRowOfLine(*selection));
        }
        const auto& taps = g_frame_taps;
        const auto act_on_row = [&] {
            if (const Button pending = g_pending_step.exchange(Button::None);
                pending != Button::None) {
                StepValue(pending);
            }
        };
        if (direct_busy) {
            const auto now = Clock::now();
            const bool arrived = *selection == direct_target;
            const bool elsewhere = !arrived && *selection != direct_from;
            if (arrived || elsewhere || direct_tries > 4) {
                if (direct_logged < 80 && !arrived) {
                    ++direct_logged;
                    LOG_INFO(Frontend, "Menu mouse: direct move gave up: line now {}, wanted {}",
                             *selection, direct_target);
                }
                EndDirectMove();
                if (arrived) {
                    act_on_row();
                } else {
                    g_pending_step.store(Button::None);
                    direct_offset_known = false;
                }
            } else if (direct_down && now - direct_at > std::chrono::milliseconds{70}) {
                // The game didn't take that press (it misses some, keys too: trace 11-06).
                Pad()->Button(Button::Down, false);
                direct_down = false;
                direct_at = now;
            } else if (!direct_down && now - direct_at > std::chrono::milliseconds{25}) {
                Pad()->Button(Button::Down, true);
                direct_down = true;
                direct_at = now;
                ++direct_tries;
            }
            return true;
        }
        // The script's line number for a line of the picture, while the picture is up to date.
        // Only from a picture of rows standing still, taken after the selection last changed: one
        // from a scroll in flight made the PC values land on other rows until it stopped (11-08).
        if (layout.selected >= 0 && Settled(layout) && !items_held && ListStill() &&
            clock_now - direct_seen_at > std::chrono::milliseconds{80} &&
            layout.taken - direct_seen_at > std::chrono::milliseconds{50}) {
            direct_offset = *selection - layout.items[layout.selected].ordinal;
            direct_offset_known = true;
            direct_offset_at = layout.taken;
        }
        if (!OffsetFresh()) {
            // The rows move (a scroll): the row that comes under a still pointer isn't asked for;
            // one the pointer moved to is, once the rows stand still.
            if (!moved) {
                direct_hovered = hovered;
            }
            return true;
        }
        // On coming to a row: keys and the wheel can still move the selection under a pointer that
        // stands still.
        const bool new_row = hovered != direct_hovered;
        if (!direct_offset_known || hovered < 0 || taps.down || taps.left != 0 ||
            (!new_row && g_pending_step.load() == Button::None)) {
            if (hovered < 0) {
                direct_hovered = -1;
            }
            return true;
        }
        direct_hovered = hovered;
        const int target = layout.items[hovered].ordinal + direct_offset;
        if (target == *selection) {
            act_on_row();
            return true;
        }
        return StartDirectMove(target, *selection);
    }

    /// One Down press whose step is the distance to `target` (GameUi::SetDownStep), held until
    /// the line changes. False if the step can't be set (the D-pad walks instead).
    bool StartDirectMove(int target, int selection) {
        if (!::Core::GameUi::SetDownStep(target - selection)) {
            return false;
        }
        direct_busy = true;
        direct_at = Clock::now();
        direct_target = target;
        direct_from = selection;
        direct_tries = 0;
        direct_down = true;
        g_settled_at.store(std::numeric_limits<Clock::rep>::max());
        // Held until the line changes: a press of one frame can pass the game by.
        Pad()->Button(Button::Down, true);
        return true;
    }

    /// The probe's rows against the last probe's: standing still for the last two probes, or
    /// moving (a scroll animating, the page changing).
    void TrackStill(const Probe::Layout& layout) {
        if (layout.taken == still_probe) {
            return;
        }
        still_probe = layout.taken;
        // The selection moving over still rows (hover) leaves the line offset as it is: only the
        // rows moving count.
        bool same = !layout.items.empty() && layout.items.size() == still_tops.size();
        for (size_t i = 0; same && i < layout.items.size(); ++i) {
            same = std::abs(layout.items[i].top - still_tops[i]) <= 1.5f;
        }
        still_runs = same ? still_runs + 1 : 0;
        if (!same) {
            moved_at = layout.taken;
        }
        still_tops.resize(layout.items.size());
        for (size_t i = 0; i < layout.items.size(); ++i) {
            still_tops[i] = layout.items[i].top;
        }
        still_selected = layout.selected;
    }

    bool ListStill() const {
        return still_runs >= 1;
    }

    /// The line offset was taken from rows that stood still after their last move, and they
    /// still do.
    bool OffsetFresh() const {
        return direct_offset_known && ListStill() && !items_held && direct_offset_at > moved_at;
    }

    /// The scroll bar's thumb held: it follows the pointer. The game's list has no scroll of its
    /// own (the selection scrolls it), so the selection jumps by as many lines as the thumb is
    /// from the pointer, learning the thumb's travel a line from each jump, and again once the
    /// picture shows where the last jump put it.
    void BarDrag(const Probe::Layout& layout, ImVec2 mouse) {
        const auto selection = ::Core::GameUi::OptionsSelection();
        if (selection && !direct_busy && ::Core::GameUi::PcPageShown()) {
            // PC Settings: every row is known, so the pointer's place on the track names the row
            // at once and the selection goes straight there, frame by frame, with no waiting for
            // the picture (the stepwise way below was jerky, 11-09). The thumb's top runs from
            // y 224 (first rows) to 921 (last), 52 px tall (11-09 log).
            constexpr float ThumbTopFirst = 224.0f, ThumbTopLast = 921.0f;
            const float thumb_h = layout.thumb_top >= 0.0f
                                      ? std::max(6.0f, layout.thumb_bottom - layout.thumb_top)
                                      : 52.0f;
            const float last_top = std::max(ThumbTopFirst + 1.0f,
                                            static_cast<float>(Probe::TrackBottom) - thumb_h -
                                                (static_cast<float>(Probe::TrackBottom) - 974.0f));
            const float top_span = std::min(ThumbTopLast, last_top) - ThumbTopFirst;
            const float fraction =
                std::clamp((mouse.y - bar_grab - ThumbTopFirst) / top_span, 0.0f, 1.0f);
            const auto texts = ::Core::GameUi::PcValueTexts();
            std::vector<int> row_lines;
            for (int line = 0; line < static_cast<int>(texts.size()); ++line) {
                if (::Core::GameUi::PcRowOfLine(line) >= 0) {
                    row_lines.push_back(line);
                }
            }
            if (row_lines.empty()) {
                return;
            }
            const int row = static_cast<int>(
                std::lround(fraction * static_cast<float>(row_lines.size() - 1)));
            const int target = row_lines[row];
            if (target != *selection) {
                StartDirectMove(target, *selection);
            }
            return;
        }
        if (!selection || direct_busy || layout.thumb_top < 0.0f || !Settled(layout) ||
            layout.taken - bar_step_at < std::chrono::milliseconds{40}) {
            return;
        }
        const float thumb_h = std::max(6.0f, layout.thumb_bottom - layout.thumb_top);
        if (bar_step_pending) {
            bar_step_pending = false;
            const int lines = *selection - bar_from_line;
            const float moved = layout.thumb_top - bar_from_top;
            if (lines != 0 && std::abs(moved) >= 2.0f) {
                const float sample = std::abs(moved / static_cast<float>(lines));
                bar_px_per_line = bar_px_per_line > 0.0f ? 0.5f * (bar_px_per_line + sample)
                                                         : sample;
            } else if (lines != 0) {
                // The thumb didn't move for that jump: it goes by more lines than thought.
                bar_px_per_line = std::max(2.0f, (bar_px_per_line > 0.0f ? bar_px_per_line
                                                                         : thumb_h) * 0.5f);
            }
        }
        const float lowest = static_cast<float>(Probe::TrackBottom) - thumb_h;
        const float want = std::clamp(mouse.y - bar_grab, static_cast<float>(Probe::TrackTop),
                                      lowest);
        const float delta = want - layout.thumb_top;
        const float per_line = bar_px_per_line > 0.0f ? bar_px_per_line : thumb_h;
        if (std::abs(delta) < std::max(3.0f, per_line * 0.5f)) {
            return;
        }
        const int sign = delta > 0.0f ? 1 : -1;
        int lines = static_cast<int>(std::lround(delta / per_line));
        if (lines == 0) {
            lines = sign;
        }
        lines = std::clamp(lines, -48, 48);
        int target = std::max(0, *selection + lines);
        // Lines that are headings can't be selected: past them in the jump's direction.
        const bool pc = ::Core::GameUi::PcPageShown();
        const int pc_lines = pc ? static_cast<int>(::Core::GameUi::PcValueTexts().size()) : 0;
        const auto heading = [&](int line) {
            if (pc) {
                return ::Core::GameUi::PcRowOfLine(line) < 0;
            }
            if (!OffsetFresh() || layout.items.empty()) {
                return false;
            }
            const int first = layout.items.front().ordinal + direct_offset;
            const int last = layout.items.back().ordinal + direct_offset;
            if (line < first || line > last) {
                return false;
            }
            return std::ranges::none_of(layout.items, [&](const Probe::Item& item) {
                return item.ordinal + direct_offset == line;
            });
        };
        if (pc) {
            target = std::min(target, pc_lines - 1);
        }
        for (int i = 0; i < 4 && target >= 0 && heading(target); ++i) {
            target += sign;
        }
        if (pc && (target < 0 || target >= pc_lines || heading(target))) {
            // A heading at the list's end: back the other way.
            target = std::clamp(target, 0, pc_lines - 1);
            for (int i = 0; i < 4 && heading(target); ++i) {
                target -= sign;
            }
        }
        if (target < 0 || target == *selection) {
            return;
        }
        if (StartDirectMove(target, *selection)) {
            bar_step_pending = true;
            bar_from_line = *selection;
            bar_from_top = layout.thumb_top;
            bar_step_at = Clock::now();
        }
    }

    /// Moves the game's selection to the clicked row.
    void Steer(const Probe::Layout& layout) {
        if (layout.selected < 0 || !g_follow.load()) {
            return;
        }
        const int target = ItemAt(layout, g_pointer_y.load());
        auto& taps = g_frame_taps;
        if (run_sign != 0 && (taps.left > 0 || taps.down)) {
            // A run in flight follows the pointer: its end moves with it, so the selection keeps
            // gliding instead of stopping to look at each run's result.
            if (target >= 0) {
                const int sent = run_total - taps.left;
                const int predicted = run_from + run_sign * sent;
                const int more = std::clamp((target - predicted) * run_sign, 0, MaxRunSteps);
                taps.left = more;
                run_total = sent + more;
            }
            return;
        }
        run_sign = 0;
        if (!Settled(layout)) {
            return;
        }
        const auto stop = [&](const char* why) {
            g_follow.store(false);
            last_selected = -1;
            const Button pending = g_pending_step.exchange(Button::None);
            if (pending != Button::None && target >= 0 && target == layout.selected) {
                StepValue(pending);
            }
            if (const u32 taps = g_taps.exchange(0); taps != 0 && logged < 200) {
                ++logged;
                LOG_INFO(Frontend, "Menu mouse: {} after {} D-pad taps (row {} of {})", why, taps,
                         layout.selected, layout.items.size());
            }
        };
        if (target < 0) {
            stop("pointer left the list");
            return;
        }
        if (target == layout.selected) {
            stop("selection reached the pointer");
            return;
        }
        // No change from the last run: not a list the D-pad moves; stop pulling.
        const float selected_top = layout.items[layout.selected].top;
        if (last_selected == layout.selected && last_selected_top == selected_top) {
            if (++stalls >= 2) {
                stop("selection didn't move, stopped");
                return;
            }
        } else {
            stalls = 0;
        }
        last_selected = layout.selected;
        last_selected_top = selected_top;
        const int steps = std::min(std::abs(target - layout.selected), MaxRunSteps);
        const Button direction = target > layout.selected ? Button::Down : Button::Up;
        QueueSteps(direction, steps);
        g_taps.fetch_add(static_cast<u32>(steps));
        run_from = layout.selected;
        run_sign = direction == Button::Down ? 1 : -1;
        run_total = steps;
    }

    /// A gold glow sliding to the row under the pointer, arrows by a value it can change.
    void DrawHover(const Probe::Layout& layout, const Frame& f, int hovered, bool over_value) {
        ImDrawList* list = ImGui::GetForegroundDrawList(ImGui::GetMainViewport());
        const float s = f.scale;
        const float dt = ImGui::GetIO().DeltaTime;
        if (hovered >= 0) {
            const auto& item = layout.items[hovered];
            const float top = item.top - 7.0f;
            const float bottom = item.bottom + 7.0f;
            if (highlight_alpha <= 0.01f) {
                highlight_top = top;
                highlight_bottom = bottom;
            }
            const float k = 1.0f - std::exp(-dt * 16.0f); // the same glide at any frame rate
            highlight_top += (top - highlight_top) * k;
            highlight_bottom += (bottom - highlight_bottom) * k;
        }
        highlight_alpha = std::clamp(highlight_alpha + (hovered >= 0 ? dt : -dt) / 0.15f, 0.0f,
                                     1.0f);
        if (highlight_alpha <= 0.0f) {
            return;
        }
        pulse += dt;
        const float a = highlight_alpha * highlight_alpha * (3.0f - 2.0f * highlight_alpha);
        const float glow = 0.85f + 0.15f * std::sin(pulse * 4.0f);
        const ImVec2 min = f(392.0f, highlight_top);
        const ImVec2 max = f(1000.0f, highlight_bottom);
        const ImU32 gold = GameStyle::Gold;
        list->AddRectFilledMultiColor(min, max, GameStyle::WithAlpha(gold, 0.16f * a),
                                      GameStyle::WithAlpha(gold, 0.0f),
                                      GameStyle::WithAlpha(gold, 0.0f),
                                      GameStyle::WithAlpha(gold, 0.16f * a));
        list->AddLine({min.x, max.y}, {max.x, max.y}, GameStyle::WithAlpha(gold, 0.25f * a),
                      std::max(1.0f, s));
        list->AddRectFilled(min, {min.x + 4.0f * s, max.y}, GameStyle::WithAlpha(gold, a * glow));
        if (over_value && hovered >= 0) {
            ImFont* font = ImGui::Core::GetGameMenuFont();
            const float size = 30.0f * s;
            const float mid = (highlight_top + highlight_bottom) * 0.5f;
            const ImVec2 arrow = font->CalcTextSizeA(size, FLT_MAX, 0.0f, "<");
            const float y = f(0.0f, mid).y - arrow.y * 0.5f;
            list->AddText(font, size, {f(Probe::ValueColumn - 34.0f, 0.0f).x, y},
                          GameStyle::WithAlpha(gold, a), "<");
            list->AddText(font, size, {f(1003.0f, 0.0f).x, y}, GameStyle::WithAlpha(gold, a),
                          ">");
        }
    }

    /// How the mouse works this page, in a bar at the bottom left.
    void DrawHints(const Frame& f) {
        ImDrawList* list = ImGui::GetForegroundDrawList(ImGui::GetMainViewport());
        ImFont* font = ImGui::Core::GetGameMenuFont();
        const float s = f.scale;
        const float size = 20.0f * s;
        const ImVec2 min = f(40.0f, 1030.0f);
        const ImVec2 max = f(1000.0f, 1066.0f);
        list->AddRectFilledMultiColor(min, max, IM_COL32(8, 8, 10, 200), IM_COL32(8, 8, 10, 0),
                                      IM_COL32(8, 8, 10, 0), IM_COL32(8, 8, 10, 200));
        list->AddRectFilled(min, {min.x + 3.0f * s, max.y}, GameStyle::Gold);
        float x = min.x + 16.0f * s;
        const float y = min.y + 6.0f * s;
        x = GameStyle::KeyChip(list, font, size, {x, y}, "MOUSE", "Point to select", s);
        x = GameStyle::KeyChip(list, font, size, {x, y}, "LMB", "Confirm / next value", s);
        x = GameStyle::KeyChip(list, font, size, {x, y}, "RMB", "Back / previous value", s);
        GameStyle::KeyChip(list, font, size, {x, y}, "WHEEL", "Scroll", s);
    }

    /// What each row is set to, where the game right-aligns its values. Its own rows are blank
    /// (the value texts are): this is the only value text on the page.
    void DrawPcValues(const Probe::Layout& layout, const Frame& f) {
        const auto now = Clock::now();
        if (pc_values.empty() || now - pc_values_at > std::chrono::milliseconds{100}) {
            pc_values = ::Core::GameUi::PcValueTexts();
            pc_values_at = now;
        }
        // The page scrolls: a row of the picture goes by the page's line number. Rows standing
        // still give it (anchors: each row's y and line); while they scroll, the rows are found
        // again by how far the whole list moved, so the values ride along with them instead of
        // going away (11-09: values blinked out on every scroll).
        if (OffsetFresh() && !layout.items.empty()) {
            anchors.clear();
            for (const auto& item : layout.items) {
                anchors.emplace_back(item.top, item.ordinal + direct_offset);
            }
            values_offset = direct_offset;
            values_shift = 0.0f;
            values_speed = 0.0f;
            values_probe = layout.taken;
            values_known = true;
        } else if (values_known && layout.taken != values_probe && !layout.items.empty() &&
                   !items_held) {
            // The shift that lines the most rows up with the anchors (rows are 35 px apart).
            int best = 0;
            float best_shift = 0.0f;
            int best_offset = 0;
            for (const auto& item : layout.items) {
                for (const auto& [top, line] : anchors) {
                    const float shift = item.top - top;
                    if (std::abs(shift) > 450.0f) {
                        continue;
                    }
                    int matched = 0;
                    for (const auto& other : layout.items) {
                        matched += std::ranges::any_of(anchors, [&](const auto& a) {
                                       return std::abs(other.top - shift - a.first) <= 3.0f;
                                   })
                                       ? 1
                                       : 0;
                    }
                    if (matched > best ||
                        (matched == best && std::abs(shift - values_shift) <
                                                std::abs(best_shift - values_shift))) {
                        best = matched;
                        best_shift = shift;
                        best_offset = line - item.ordinal;
                    }
                }
            }
            const float dt_probe = std::chrono::duration<float>(layout.taken - values_probe).count();
            if (best >= std::max<int>(2, static_cast<int>(layout.items.size()) / 2)) {
                values_speed = dt_probe > 0.0f ? (best_shift - values_shift) / dt_probe : 0.0f;
                values_shift = best_shift;
                values_offset = best_offset;
            } else {
                values_known = false;
            }
            values_probe = layout.taken;
        }
        const float dt = ImGui::GetIO().DeltaTime;
        values_alpha = values_known ? std::min(1.0f, values_alpha + dt / 0.12f)
                                    : std::max(0.0f, values_alpha - dt / 0.06f);
        value_spans.clear();
        if (values_alpha <= 0.0f || layout.items.empty()) {
            return;
        }
        // The picture is a frame or two old: moving rows are drawn where they are by now.
        const float age = std::min(0.04f, std::chrono::duration<float>(now - layout.taken).count());
        const float lead = OffsetFresh() ? 0.0f : values_speed * age;
        ImDrawList* list = ImGui::GetForegroundDrawList(ImGui::GetMainViewport());
        ImFont* font = ImGui::Core::GetGameMenuFont();
        const float size = 28.0f * f.scale;
        for (int i = 0; i < static_cast<int>(layout.items.size()); ++i) {
            const auto& item = layout.items[i];
            const int line = item.ordinal + values_offset;
            const float mid = (item.top + item.bottom) * 0.5f + lead;
            if (line < 0 || line >= static_cast<int>(pc_values.size()) ||
                pc_values[line].text.empty() || mid < static_cast<float>(Probe::ListTop) ||
                mid > static_cast<float>(Probe::TrackBottom)) {
                continue;
            }
            const char* text = pc_values[line].text.c_str();
            const ImVec2 k = font->CalcTextSizeA(size, FLT_MAX, 0.0f, text);
            // Right-aligned between two arrows, each a click target (left steps back).
            const float right_x = 960.0f;
            const ImVec2 at = f(right_x, mid);
            const bool locked = pc_values[line].locked;
            const ImU32 colour = locked                 ? IM_COL32(150, 150, 150, 210)
                                 : i == layout.selected ? GameStyle::Gold
                                                        : IM_COL32(236, 236, 236, 255);
            list->AddText(font, size, {at.x - k.x, at.y - k.y * 0.5f},
                          GameStyle::WithAlpha(colour, values_alpha), text);
            const float text_w = k.x / f.scale;
            const float left_x = right_x - text_w;
            value_spans.push_back({item.top + lead, item.bottom + lead, left_x, right_x});
            if (!locked) {
                const ImVec2 mouse_px = ImGui::GetIO().MousePos;
                const float mx = (mouse_px.x - f.origin.x) / f.scale;
                const float my = (mouse_px.y - f.origin.y) / f.scale;
                const bool on_row = my >= item.top + lead && my <= item.bottom + lead;
                const float middle = (left_x + right_x) * 0.5f;
                const auto arrow = [&](float cx, bool left, bool hot) {
                    const ImVec2 c = f(cx, mid);
                    const float d = (hot ? 7.0f : 6.0f) * f.scale;
                    const ImU32 col = GameStyle::WithAlpha(
                        hot ? GameStyle::Gold
                            : (i == layout.selected ? IM_COL32(236, 236, 236, 220)
                                                    : IM_COL32(236, 236, 236, 110)),
                        values_alpha);
                    if (left) {
                        list->AddTriangleFilled({c.x - d * 0.6f, c.y}, {c.x + d * 0.6f, c.y - d},
                                                {c.x + d * 0.6f, c.y + d}, col);
                    } else {
                        list->AddTriangleFilled({c.x + d * 0.6f, c.y}, {c.x - d * 0.6f, c.y - d},
                                                {c.x - d * 0.6f, c.y + d}, col);
                    }
                };
                arrow(left_x - 22.0f, true,
                      on_row && mx < middle && mx >= left_x - ValueArrowReach);
                arrow(right_x + 22.0f, false, on_row && mx >= middle && mx <= 1005.0f);
            }
        }
    }

    /// The keyboard and mouse controls, in the place of the game's controller diagram (x 1100 to
    /// 1800, y 395 to 660 in its 1080p frame), in the game's label style.
    void DrawControlsCard(const Frame& f, float alpha) {
        ImDrawList* list = ImGui::GetForegroundDrawList(ImGui::GetMainViewport());
        ImFont* font = ImGui::Core::GetGameMenuFont();
        const float s = f.scale;
        const auto a = [alpha](ImU32 c, float extra = 1.0f) {
            return GameStyle::WithAlpha(c, alpha * extra);
        };
        const ImVec2 min = f(1088.0f, 372.0f), max = f(1816.0f, 712.0f);
        const float r = 10.0f * s;
        list->AddRectFilled(min, max, a(IM_COL32(12, 12, 16, 244)), r);
        list->AddRectFilledMultiColor(min, {max.x, min.y + 90.0f * s},
                                      a(GameStyle::Gold, 0.12f), a(GameStyle::Gold, 0.02f),
                                      a(GameStyle::Gold, 0.0f), a(GameStyle::Gold, 0.0f));
        list->AddRect(min, max, a(IM_COL32(255, 255, 255, 36)), r, 0, std::max(1.0f, s));
        list->AddRectFilled(min, {max.x, min.y + 3.0f * s}, a(GameStyle::Gold));
        GameStyle::GlowText(list, font, 30.0f * s, f(1112.0f, 386.0f), a(GameStyle::Gold),
                            "KEYBOARD & MOUSE", 0.3f);
        struct Entry {
            const char* action;
            const char* keys;
        };
        // The diagram's actions with this app's keys (input_handler.cpp's preset), plus drain.
        constexpr std::array<Entry, 6> Left{{{"MOVE", "W A S D"},
                                             {"TURN", "MOUSE"},
                                             {"ZOOM", "RMB"},
                                             {"SPECIAL POWER", "MMB"},
                                             {"MELEE", "LMB"},
                                             {"DRAIN", "Q"}}};
        constexpr std::array<Entry, 6> Right{{{"MAIN ATTACK", "RMB + LMB"},
                                              {"HEAVY ATTACK", "SHIFT"},
                                              {"KARMIC ACTIONS", "G"},
                                              {"DASH", "E"},
                                              {"JUMP", "SPACE"},
                                              {"CLIMB DOWN", "CTRL"}}};
        const float size = 24.0f * s;
        const float key_size = 20.0f * s;
        const auto entry = [&](float x, float right, float y, const Entry& e) {
            list->AddText(font, size, f(x, y), a(GameStyle::White), e.action);
            const ImVec2 k = font->CalcTextSizeA(key_size, FLT_MAX, 0.0f, e.keys);
            const float pad = 9.0f * s;
            const ImVec2 box_max = f(right, y + 30.0f);
            const ImVec2 box_min{box_max.x - k.x - 2 * pad, f(0.0f, y - 2.0f).y};
            list->AddRectFilled(box_min, box_max, a(IM_COL32(255, 255, 255, 18)), 5.0f * s);
            list->AddRect(box_min, box_max, a(GameStyle::Gold, 0.85f), 5.0f * s, 0,
                          std::max(1.0f, 1.5f * s));
            list->AddText(font, key_size,
                          {box_min.x + pad, box_min.y + (box_max.y - box_min.y - k.y) * 0.5f},
                          a(GameStyle::Gold), e.keys);
        };
        float y = 440.0f;
        for (size_t i = 0; i < Left.size(); ++i) {
            entry(1112.0f, 1436.0f, y, Left[i]);
            entry(1470.0f, 1792.0f, y, Right[i]);
            list->AddLine(f(1112.0f, y + 36.0f), f(1792.0f, y + 36.0f),
                          a(IM_COL32(255, 255, 255, 16)), std::max(1.0f, s));
            y += 44.0f;
        }
    }

    size_t logged_runs = 0;
    ImVec2 last_mouse{};
    int direct_hovered = -1;
    u32 direct_logged = 0;
    u32 direct_unread = 0;
    bool direct_busy = false;
    bool direct_down = false;
    int direct_from = 0;
    int direct_tries = 0;
    bool direct_offset_known = false;
    int direct_offset = 0;
    Clock::time_point direct_offset_at{};
    /// TrackStill: the last probe's rows, how many probes in a row they stood still, when they
    /// last moved; whether this frame's rows are held over from an earlier probe.
    std::vector<float> still_tops;
    int still_selected = -2;
    int still_runs = 0;
    Clock::time_point still_probe{};
    Clock::time_point moved_at{};
    bool items_held = false;
    float values_alpha = 0.0f;
    /// The PC values as last drawn (1080p frame): which side of one a click is on.
    struct ValueSpan {
        float top, bottom, left, right;
    };
    std::vector<ValueSpan> value_spans;
    /// How far left of a value its "<" side reaches (the arrow and some room).
    static constexpr float ValueArrowReach = 60.0f;
    /// DrawPcValues: rows of a still list with their lines, and how the list moved since.
    std::vector<std::pair<float, int>> anchors;
    bool values_known = false;
    int values_offset = 0;
    float values_shift = 0.0f;
    float values_speed = 0.0f;
    Clock::time_point values_probe{};
    /// BarDrag: the thumb held, where it was taken (pointer y less its top), the last jump.
    bool bar_drag = false;
    float bar_grab = 0.0f;
    bool bar_step_pending = false;
    int bar_from_line = 0;
    float bar_from_top = 0.0f;
    float bar_px_per_line = 0.0f;
    Clock::time_point bar_step_at{};
    int direct_target = 0;
    int direct_seen = -1;
    Clock::time_point direct_seen_at{};
    Clock::time_point direct_at{};
    bool rest_pending = false;
    Clock::time_point rest_from{};
    std::vector<::Core::GameUi::PcValue> pc_values;
    Clock::time_point pc_values_at{};
    int card_probes = 0;
    int card_brackets = 0;
    Clock::time_point card_probe_at{};
    std::vector<Probe::Item> held_items;
    int held_selected = -1;
    Clock::time_point held_at{};
    Clock::time_point zones_probe{};
    std::array<int, static_cast<int>(Probe::Zone::Count)> zone_runs{};
    u64 native_menu = 0;
    u32 native_generation = 0;
    bool native_calibrated = false;
    s64 native_want = -1;
    u32 native_logged = 0;
    float card_alpha = 0.0f;
    u32 logged = 0;
    int stalls = 0;
    int last_selected = -1;
    float last_selected_top = 0.0f;
    /// The D-pad run in flight (Steer): the row it started from, its direction (0 = none) and
    /// its presses in all.
    int run_from = 0;
    int run_sign = 0;
    int run_total = 0;
    float highlight_top = 0.0f;
    float highlight_bottom = 0.0f;
    float highlight_alpha = 0.0f;
    float pulse = 0.0f;
};

GameMenuMouseLayer g_layer;

} // Anonymous namespace

void Register() {
    ImGui::Layer::AddLayer(&g_layer);
}

void Unregister() {
    ImGui::Layer::RemoveLayer(&g_layer);
}

bool OverList() {
    return g_over_item.load();
}

bool OverValue() {
    return g_over_value.load();
}

bool ClickConfirms() {
    if (const int zone = g_zone.load(); zone >= 0) {
        return zone == static_cast<int>(Probe::Zone::Details) ||
               zone == static_cast<int>(Probe::Zone::OptionsAndSaves);
    }
    return !g_over_item.load() || (g_over_selected.load() && !g_over_value.load());
}

bool CapturesMouse() {
    return g_tree.load();
}

bool ClickGoesBack() {
    return g_zone.load() == static_cast<int>(Probe::Zone::Back);
}

bool OnLeftDown() {
    g_left_handled.store(false);
    if (g_over_bar.load()) {
        g_bar_press.store(true);
        g_left_handled.store(true);
        return true;
    }
    if (g_over_pc_prompt.load()) {
        ::Core::GameUi::RequestPcPage();
        TapAfter(Button::Triangle, 0);
        g_left_handled.store(true);
        return true;
    }
    if (const int zone = g_zone.load(); zone >= 0) {
        TapAfter(ZoneButtons[zone], 0);
        g_left_handled.store(true);
        return true;
    }
    if (const int card = g_card.load(); card > 0) {
        // A stacked card of the pause screen: brought to the front (Cards).
        g_card_click.store(card);
        g_left_handled.store(true);
        return true;
    }
    if (!g_over_item.load()) {
        return false;
    }
    if (!g_over_selected.load()) {
        // Not the selected row yet: the click selects it, then acts on it, a value stepping and
        // anything else confirmed, as one click does on PC.
        g_pending_step.store(!g_over_value.load()     ? Button::Cross
                             : g_over_value_left.load() ? Button::Left
                                                        : Button::Right);
        g_follow.store(!g_native.load());
        g_left_handled.store(true);
        return true;
    }
    if (g_over_value.load()) {
        StepValue(g_over_value_left.load() ? Button::Left : Button::Right);
        g_left_handled.store(true);
        return true;
    }
    return false;
}

bool OnLeftUp() {
    g_bar_press.store(false);
    return g_left_handled.exchange(false);
}

void OnRightDown() {
    if (!g_over_value.load()) {
        TapAfter(Button::Circle, 0);
    } else if (g_over_selected.load()) {
        StepValue(Button::Left);
    } else {
        g_pending_step.store(Button::Left);
        g_follow.store(!g_native.load());
    }
}

void SyncPause() {
    using Render::GameMenu::game_paused;
    using Render::GameMenu::pause_mode;
    using Render::GameMenu::pause_signal_proven;
    float scales[4];
    if (!::Core::CutsceneSkip::ReadTimelineScales(scales)) {
        return;
    }
    // Timelines B and A take the time scale slots the pause menu zeroes; C is slot 0 only.
    const bool paused = scales[1] < 0.01f && scales[2] < 0.01f;
    game_paused.store(paused, std::memory_order_relaxed);
    if (!paused) {
        ImGui::PcSettings::ApplyPendingUpscaler();
    }
    static bool last_paused = false;
    static bool last_mode = false;
    static bool off_sent = false;
    static bool on_sent = false;
    static Clock::time_point since = Clock::now();
    static u32 lines = 0;
    const bool mode = pause_mode.load(std::memory_order_relaxed);
    if (paused != last_paused || mode != last_mode) {
        if (lines++ < 100) {
            LOG_INFO(Frontend, "Game clock {} (timelines {:.2f} {:.2f} {:.2f} {:.2f}), menu mode {}",
                     paused ? "stopped" : "running", scales[0], scales[1], scales[2], scales[3],
                     mode ? "on" : "off");
        }
        // From a menu mode change too: Escape turns it on a few frames before the game's clock
        // stops, and timed from the clock's last change (long ago) menu mode went off again at
        // once, leaving the menu open without a cursor (Escape needed twice).
        since = Clock::now();
        if (paused && !last_paused) {
            Render::GameMenu::clock_stopped_frame.store(Common::Perf::FrameNumber());
        }
        last_paused = paused;
        last_mode = mode;
        off_sent = false;
        on_sent = false;
    }
    // Only a clock that stopped on the Escape (a couple of frames early counts) is the menu's:
    // an Escape on the title or the story text, where it stood still before, used to prove it too,
    // and menu mode then waited for the clock to run, with no way out of it.
    const u64 escape_frame = Render::GameMenu::last_escape_frame.load();
    const bool stopped_on_escape =
        escape_frame != 0 &&
        Render::GameMenu::clock_stopped_frame.load() + 8 >= escape_frame;
    if (paused && mode && stopped_on_escape && !pause_signal_proven.exchange(true)) {
        LOG_INFO(Frontend, "Game clock stops in the pause menu: menu mode follows it from now on");
    }
    if (!pause_signal_proven.load() || ImGui::PcSettings::IsOpen()) {
        return;
    }
    // A new game started in the pause menu leaves it with the clock still stopped: it stands from
    // there through the loading, the title and the opening's story text, and menu mode stayed on
    // all the way (prompts of the menu on the story text, which could not be skipped; 2026-11-24).
    static Clock::time_point menu_seen = Clock::now();
    if (!paused || !(::Core::GameUi::OnTitle() || (::Core::CutsceneSkip::MovieOpen() &&
                                                   ::Core::GameUi::OnlyTitleOrNone()))) {
        menu_seen = Clock::now();
    }
    const bool left_menu = Clock::now() - menu_seen > std::chrono::milliseconds{300};
    if (mode && (!paused || left_menu) && !off_sent &&
        Clock::now() - since > std::chrono::milliseconds{250}) {
        off_sent = true;
        SDL_Event event{};
        event.type = SDL_EVENT_MENU_MODE_OFF;
        SDL_PushEvent(&event);
    }
    // The game opened its menu on an Escape while menu mode was off (it was pressed as the menu
    // closed, before menu mode followed): the cursor comes back.
    // Also whenever the game's pause menu object is up with the clock stopped, however it opened
    // (the touchpad's map, Escape held through the close): the log shows no such menu in
    // gameplay, loading or the intro.
    const bool after_escape =
        stopped_on_escape && Common::Perf::FrameNumber() - escape_frame < 120;
    if (!mode && paused && !on_sent && !left_menu && (after_escape || ::Core::GameUi::PauseMenuUp()) &&
        Clock::now() - since > std::chrono::milliseconds{100}) {
        on_sent = true;
        SDL_Event event{};
        event.type = SDL_EVENT_MENU_MODE_ON;
        SDL_PushEvent(&event);
    }
}

void NoteValueKey(int step) {
    if (::Core::GameUi::PcPageShown()) {
        ::Core::GameUi::PcStepAsked(g_selected_row.load(), step);
    }
}

void CancelFollow() {
    g_follow.store(false);
}

void Cancel() {
    EndTree();
    g_bar_press.store(false);
    g_follow.store(false);
    g_pending_step.store(Button::None);
    g_press.store(Press::None);
    g_cancel.store(true);
}

void PressDown() {
    g_press_travel.store(0.0f);
    g_drag_x.store(0.0f);
    g_drag_y.store(0.0f);
    g_press_at.store(Clock::now().time_since_epoch().count());
    g_press.store(Press::Pending);
}

void PressUp() {
    switch (g_press.exchange(Press::None)) {
    case Press::Pending:
        TapAfter(Button::Cross, 0);
        break;
    case Press::Held:
        Pad()->Button(Button::Cross, false);
        break;
    default:
        break;
    }
}

void OnMotion(float dx, float dy) {
    Press press = g_press.load();
    if (g_tree.load()) {
        // The movement drives the card's cursor (TickPress) and our pointer.
        g_tree_dx.fetch_add(dx);
        g_tree_dy.fetch_add(dy);
        g_card_pointer_x.store(std::clamp(g_card_pointer_x.load() + dx, 0.0f, 1919.0f));
        g_card_pointer_y.store(std::clamp(g_card_pointer_y.load() + dy, 0.0f, 1079.0f));
        return;
    }
    if (press == Press::Pending) {
        const float travel = g_press_travel.load() + std::hypot(dx, dy);
        g_press_travel.store(travel);
        if (travel < DragStartPx || !g_press.compare_exchange_strong(press, Press::Drag)) {
            return;
        }
        press = Press::Drag;
    }
    if (press == Press::Drag) {
        g_drag_x.fetch_add(dx);
        g_drag_y.fetch_add(dy);
    }
}

void Tap(u32 button) {
    TapAfter(static_cast<Button>(button), 0);
}

void Hold(u32 button, bool down) {
    if (down) {
        SetButton(static_cast<Button>(button), true);
    } else {
        SDL_AddTimer(HoldMs, Release, reinterpret_cast<void*>(static_cast<std::uintptr_t>(button)));
    }
}

} // namespace ImGui::GameMenuMouse
