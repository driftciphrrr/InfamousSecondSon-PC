// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <iterator>
#include <utility>
#include <imgui.h>

#include "common/arch.h"
#include "common/logging/log.h"
#include "common/types.h"
#include "core/cutscene_skip.h"
#include "core/game_ui.h"
#include "core/libraries/audio/audioout_backend.h"
#include "core/pad_motion.h"
#include "imgui/game_style.h"
#include "imgui/renderer/imgui_core.h"
#include "render/game_menu.h"
#include "render/texture_cache/tex_replace.h"

#define MOVIE_HOOK_SUPPORTED 1
#include <windows.h>
#include <xbyak/xbyak.h>
#include "core/cpu_patches.h"

namespace Core::CutsceneSkip {

namespace {

using Clock = std::chrono::steady_clock;

constexpr float PromptSeconds = 4.0f; ///< The prompt shows this long after a movie starts.
constexpr float HoldSeconds = 1.2f;   ///< Tab held this long skips.
constexpr float FadeOutSeconds = 0.25f;
constexpr float FadeInSeconds = 0.45f;
/// Black a while past the cutscene's end (a scene can go on with its next movie)...
constexpr float BlackAfterEnd = 0.8f;
constexpr float BlackAtMost = 4.0f;        ///< ...and never longer than this for a movie...
constexpr float EngineBlackAtMost = 9.0f;  ///< ...or a scene in the engine (fast-forwarded).
/// Game clock and sound speed while an in-engine scene runs on behind the black. 32x made each
/// game step ~0.5 s at 60 fps: skipping scenes in the longhouse and the intro dropped Delsin
/// through the floor and the game put him back on the beach (tester, 11-13). 16x keeps steps
/// at ~0.27 s; the longer black above still covers the same game time (144 s).
constexpr float FastForward = 16.0f;

std::atomic<int> g_movies_open{0};
std::atomic<bool> g_reads_ended{false};
std::atomic<bool> g_key_held{false};
std::atomic<bool> g_pad_held{false};
std::atomic<bool> g_story_key_held{false};
std::atomic<bool> g_story_shown{false};
std::atomic<bool> g_choice_input{false};
std::atomic<Clock::rep> g_opened_at{0};
std::atomic<Clock::rep> g_closed_at{0};
/// Bumped on each open, so the ImGui thread starts each movie's ring from empty.
std::atomic<u32> g_open_count{0};

// The game's movie manager (eboot .bss 0x1d1faa0, the same in CUSA00004 and CUSA00223), from
// the decompiled eboot (Ghidra, 2026-10-25):
//  - FUN_0028d720(manager): its update, every frame on a game thread.
//  - manager + 0x88 + state * 0x10: the list head of the movies in each state (linked through
//    movie + 0x28); state 4 = playing, so the playing list is at + 0xc8.
//  - FUN_0028a5c0(movie): the movie's own stop (abort code 0x80820012 at + 0x26d8, then state 5
//    or 8 through the manager, which tells the cutscene's script the movie finished).
// The hook runs at the update's start: when asked, it stops every playing movie the way the game
// would, on the game's own thread, and it publishes the first playing movie each frame.
#ifdef MOVIE_HOOK_SUPPORTED
constexpr u64 UpdateOffset = 0x28d720;
constexpr u64 StopOffset = 0x28a5c0;
constexpr u32 PlayingListOffset = 0xc8;
constexpr u32 NextOffset = 0x28;
/// push rbp; mov rbp, rsp; push r15; push r14; push r13; push r12; push rbx: both functions.
constexpr u8 Prologue[13] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41,
                             0x56, 0x41, 0x55, 0x41, 0x54, 0x53};
constexpr size_t RelocatedBytes = 6; ///< push rbp; mov rbp, rsp; push r15
/// lea r12, [rip + manager] at update + 0x2a: proves it's this game's movie manager update (the
/// prologue alone is any function's).
constexpr u64 ManagerLeaOffset = 0x28d74a;
constexpr u8 ManagerLea[7] = {0x4c, 0x8d, 0x25, 0x4f, 0x23, 0xa9, 0x01};
#endif

// Cutscenes the game plays in the engine (most story scenes) have no object to stop: they are
// scripts driving the characters, camera and dialogue. They are fast-forwarded behind the black
// instead (2026-10-25 live tests): the game clock (.bss 0xe16290, FUN_0012a160 every frame; 28
// time scale slots at 0xe162d4, timelines C, B, A and D at 0xe162c0, 0xe162b0, 0xe162a0, 0xe162d0
// = running min(1, slots) x product max(1, slots) up to slots 0, 7, 26 and 27) speeds the
// movement, but each dialogue line waits for its sound to play, so the sound output runs fast too
// (AudioOut::g_fast_forward). A scene shows as the input system (.bss 0x1d1c3f0) holding the
// player's control (+ 0x790, CHandsOff holders) with the UI hidden (+ 0x7a0, CHideUi holders);
// the hidden UI can come back for a moment mid-scene, so its end is both counts at 0.
constexpr u64 HandsOffCountOffset = 0x1d1cb80;
constexpr u64 HideUiCountOffset = 0x1d1cb90;
constexpr u64 TimeSlotsOffset = 0xe162d4;
constexpr int TimeSlotCount = 28;
constexpr std::pair<int, u64> TimelineOutputs[] = {
    {0, 0xe162c0}, {7, 0xe162b0}, {0x1a, 0xe162a0}, {0x1b, 0xe162d0}};
std::atomic<VAddr> g_eboot_base{0}; ///< Set once the game's code was checked.

struct Holds {
    s32 hands_off = 0;
    s32 hide_ui = 0;
};
Holds ReadHolds() {
    const VAddr base = g_eboot_base.load(std::memory_order_acquire);
    if (base == 0) {
        return {};
    }
    return {*reinterpret_cast<const volatile s32*>(base + HandsOffCountOffset),
            *reinterpret_cast<const volatile s32*>(base + HideUiCountOffset)};
}

/// Sets time scale slot 0 and the timelines from it, as the game computes them.
void SetGameSpeed(float speed) {
    const VAddr base = g_eboot_base.load(std::memory_order_acquire);
    if (base == 0) {
        return;
    }
    auto* slots = reinterpret_cast<volatile float*>(base + TimeSlotsOffset);
    slots[0] = speed;
    float low = 1.0f;
    float product = 1.0f;
    size_t next = 0;
    for (int k = 0; k < TimeSlotCount && next < std::size(TimelineOutputs); ++k) {
        const float s = slots[k];
        low = std::min(low, s);
        product *= std::max(1.0f, s);
        if (TimelineOutputs[next].first == k) {
            *reinterpret_cast<volatile float*>(base + TimelineOutputs[next].second) = product * low;
            ++next;
        }
    }
}

/// Shared with the cave (trampoline area).
struct Mailbox {
    u8 stop_request; ///< +0: set by us, taken by the cave
    u8 pad[3];
    u32 stops;       ///< +4: movies the cave stopped
    u64 playing;     ///< +8: the first playing movie, every manager update (0: none)
    u32 updates;     ///< +16: manager updates seen
};
std::atomic<Mailbox*> g_mailbox{nullptr};

#ifdef MOVIE_HOOK_SUPPORTED
class MovieCave : public Xbyak::CodeGenerator {
public:
    MovieCave(u8* code, size_t size, Mailbox* mailbox, u64 stop_fn, const u8* return_to)
        : Xbyak::CodeGenerator(size, code) {
        Xbyak::Label original, loop, done;
        // At the function's entry: rdi = the manager; rax, rcx, rdx, rsi, r8-r11 are free.
        mov(rax, reinterpret_cast<u64>(mailbox));
        inc(dword[rax + offsetof(Mailbox, updates)]);
        mov(rcx, qword[rdi + PlayingListOffset]);
        mov(qword[rax + offsetof(Mailbox, playing)], rcx);
        cmp(byte[rax + offsetof(Mailbox, stop_request)], 0);
        je(original, T_NEAR);
        mov(byte[rax + offsetof(Mailbox, stop_request)], 0);
        // Three pushes on top of the return address: rsp is 16-aligned for the calls.
        push(rdi);
        push(rbx);
        push(r12);
        mov(rbx, qword[rdi + PlayingListOffset]);
        L(loop);
        test(rbx, rbx);
        jz(done, T_NEAR);
        mov(r12, qword[rbx + NextOffset]); // stop moves the movie to another list
        mov(rdi, rbx);
        mov(rax, stop_fn);
        call(rax);
        mov(rax, reinterpret_cast<u64>(mailbox));
        inc(dword[rax + offsetof(Mailbox, stops)]);
        mov(rbx, r12);
        jmp(loop, T_NEAR);
        L(done);
        pop(r12);
        pop(rbx);
        pop(rdi);
        L(original);
        // The update's own first instructions, then back into it.
        push(rbp);
        mov(rbp, rsp);
        push(r15);
        jmp(return_to, T_NEAR);
    }
};
#endif

enum class Fade { None, Out, Black, In };

/// ImGui thread only.
struct State {
    float hold = 0.0f;   ///< 0..1, the ring.
    float prompt = 0.0f; ///< 0..1, the prompt's opacity.
    bool armed = true;   ///< Tab was let go since the last skip.
    u32 seen_opens = 0;
    Fade fade_phase = Fade::None;
    float fade = 0.0f; ///< 0..1: black over the picture, silence.
    float black_for = 0.0f;
    float ended_for = 0.0f;     ///< How long the cutscene looks over while it's black.
    bool in_cutscene = false;   ///< Last frame's.
    float cutscene_for = 0.0f;  ///< Since this cutscene began (the prompt's first seconds).
    u32 stops_at_skip = 0;
    bool engine_scene = false; ///< This skip is of a scene in the engine (fast-forwarded).
    bool fast_forward = false;
    float saved_speed = 1.0f;  ///< Time scale slot 0 before the fast-forward.
    /// A skip ran out of time with the scene still holding control: it waits for the player (a
    /// karma choice) or is just long, which can't be told apart. No prompt by itself until
    /// something was pressed or the scene ended; Tab held again still skips on.
    bool waits_for_player = false;
} g_state;

float SecondsSince(Clock::rep then) {
    return std::chrono::duration<float>(Clock::now().time_since_epoch() - Clock::duration{then})
        .count();
}

void DrawPrompt(ImDrawList* list, const ImGuiViewport* viewport, float alpha, float hold) {
    ImFont* font = ImGui::Core::GetGameMenuFont();
    const float s = viewport->Size.y / 1080.0f;
    const float radius = 30.0f * s;
    const float text_size = 26.0f * s;
    const char* label = StoryTextShown() ? "Skip" : "Skip Cutscene";
    const ImVec2 label_size = font->CalcTextSizeA(text_size, FLT_MAX, 0.0f, label);
    const float right = viewport->Pos.x + viewport->Size.x - 56.0f * s;
    const float centre_y = viewport->Pos.y + viewport->Size.y - 84.0f * s;
    const float text_x = right - label_size.x;
    const ImVec2 centre{text_x - 18.0f * s - radius, centre_y};
    using namespace ImGui::GameStyle;

    // A soft dark backing so it reads over bright frames.
    const ImVec2 back_min{centre.x - radius - 22.0f * s, centre_y - radius - 16.0f * s};
    const ImVec2 back_max{right + 22.0f * s, centre_y + radius + 16.0f * s};
    list->AddRectFilledMultiColor(back_min, back_max, IM_COL32(0, 0, 0, 0),
                                  IM_COL32(0, 0, 0, static_cast<int>(150 * alpha)),
                                  IM_COL32(0, 0, 0, static_cast<int>(150 * alpha)),
                                  IM_COL32(0, 0, 0, 0));

    // The key: a dark disc with TAB on it, a faint full ring, and the gold ring filling clockwise
    // from the top as Tab is held.
    const float thickness = std::max(2.0f, 4.0f * s);
    list->AddCircleFilled(centre, radius - thickness, IM_COL32(12, 12, 14, static_cast<int>(200 * alpha)),
                          48);
    list->AddCircle(centre, radius, WithAlpha(White, 0.28f * alpha), 64, thickness);
    if (hold > 0.0f) {
        constexpr float Pi = 3.14159265f;
        const float start = -Pi * 0.5f;
        list->PathArcTo(centre, radius, start, start + 2.0f * Pi * std::min(hold, 1.0f), 64);
        list->PathStroke(WithAlpha(Gold, alpha), 0, thickness);
    }
    const float key_size = 17.0f * s;
    const auto device = Render::TexReplace::ActiveDevice();
    const char* key = device == Render::TexReplace::InputDevice::KeyboardMouse ? "TAB"
                      : device == Render::TexReplace::InputDevice::Xbox        ? "B"
                                                                               : "O";
    const ImVec2 key_text = font->CalcTextSizeA(key_size, FLT_MAX, 0.0f, key);
    list->AddText(font, key_size, {centre.x - key_text.x * 0.5f, centre.y - key_text.y * 0.5f},
                  WithAlpha(hold > 0.0f ? Gold : White, alpha), key);

    GlowText(list, font, text_size, {text_x, centre_y - label_size.y * 0.5f},
             WithAlpha(White, alpha), label, 0.25f * alpha);
}

/// Ends the playing movie: through the game's own stop when the hook is in, else by making the
/// movie's file read as ended (the player then stalls; the picture at least goes).
void StopMovie() {
    if (Mailbox* mb = g_mailbox.load(std::memory_order_acquire)) {
        reinterpret_cast<volatile u8&>(mb->stop_request) = 1;
    } else {
        g_reads_ended.store(true, std::memory_order_relaxed);
    }
}

} // Anonymous namespace

void InstallMovieHook(VAddr eboot_base, u64 eboot_size) {
#ifdef MOVIE_HOOK_SUPPORTED
    if (g_mailbox.load(std::memory_order_acquire) != nullptr || eboot_size <= UpdateOffset) {
        return;
    }
    u8* const site = reinterpret_cast<u8*>(eboot_base + UpdateOffset);
    if (std::memcmp(site, Prologue, sizeof(Prologue)) != 0 ||
        std::memcmp(reinterpret_cast<const void*>(eboot_base + StopOffset), Prologue,
                    sizeof(Prologue)) != 0 ||
        std::memcmp(reinterpret_cast<const void*>(eboot_base + ManagerLeaOffset), ManagerLea,
                    sizeof(ManagerLea)) != 0) {
        LOG_INFO(Core, "Cutscene skip: no inFAMOUS movie manager here - the skip only hides the "
                       "picture");
        return;
    }
    constexpr size_t CaveSize = 192;
    u8* const block = AllocateTrampolineSpace(site, 64 + CaveSize);
    if (block == nullptr) {
        LOG_WARNING(Core, "Cutscene skip: no trampoline space - the skip only hides the picture");
        return;
    }
    auto* mailbox = reinterpret_cast<Mailbox*>(block);
    std::memset(mailbox, 0, sizeof(Mailbox));
    u8* const cave_code = block + 64;
    try {
        MovieCave cave(cave_code, CaveSize, mailbox, eboot_base + StopOffset,
                       site + RelocatedBytes);
    } catch (const Xbyak::Error& e) {
        LOG_WARNING(Core, "Cutscene skip: cave generation failed ({})", static_cast<int>(e));
        return;
    }
    const s64 rel = reinterpret_cast<s64>(cave_code) - reinterpret_cast<s64>(site + 5);
    if (rel < INT32_MIN || rel > INT32_MAX) {
        LOG_WARNING(Core, "Cutscene skip: cave out of jump range");
        return;
    }
    // jmp rel32 + a 1-byte nop over the 6 relocated bytes (the game has not started).
    u8 patch[RelocatedBytes] = {0xe9, 0, 0, 0, 0, 0x90};
    const s32 rel32 = static_cast<s32>(rel);
    std::memcpy(patch + 1, &rel32, sizeof(rel32));
    DWORD old_protect = 0;
    if (!VirtualProtect(site, sizeof(patch), PAGE_EXECUTE_READWRITE, &old_protect)) {
        LOG_WARNING(Core, "Cutscene skip: VirtualProtect failed");
        return;
    }
    std::memcpy(site, patch, sizeof(patch));
    VirtualProtect(site, sizeof(patch), old_protect, &old_protect);
    FlushInstructionCache(GetCurrentProcess(), site, sizeof(patch));
    g_mailbox.store(mailbox, std::memory_order_release);
    g_eboot_base.store(eboot_base, std::memory_order_release);
    LOG_INFO(Core, "Cutscene skip: movie manager hook at {:#x} -> cave {}", eboot_base + UpdateOffset,
             fmt::ptr(cave_code));
#else
    (void)eboot_base;
    (void)eboot_size;
#endif
}

void MovieOpened() {
    // A new movie plays in full until skipped.
    g_reads_ended.store(false, std::memory_order_relaxed);
    g_opened_at.store(Clock::now().time_since_epoch().count(), std::memory_order_relaxed);
    g_open_count.fetch_add(1, std::memory_order_relaxed);
    g_movies_open.fetch_add(1, std::memory_order_release);
}

void MovieClosed() {
    g_closed_at.store(Clock::now().time_since_epoch().count(), std::memory_order_relaxed);
    if (g_movies_open.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        g_reads_ended.store(false, std::memory_order_relaxed);
    }
}

bool MovieOpen() {
    return g_movies_open.load(std::memory_order_acquire) > 0;
}

bool ReadsEnded() {
    return g_reads_ended.load(std::memory_order_relaxed);
}

void SetKeyHeld(bool held) {
    g_key_held.store(held, std::memory_order_relaxed);
}

void SetPadHeld(bool held) {
    g_pad_held.store(held, std::memory_order_relaxed);
}

void SetStoryKeyHeld(bool held) {
    g_story_key_held.store(held, std::memory_order_relaxed);
}

bool StoryTextShown() {
    return g_story_shown.load(std::memory_order_relaxed);
}

bool InEngineScene() {
    return ReadHolds().hands_off > 0;
}

bool InChoiceScene() {
    const Holds holds = ReadHolds();
    // Logged when it changes at a click: the first karma choice (the tribe or Delsin) showed
    // left click for R2 and didn't take it, with hands-off not set (tester, 11-21).
    static s32 last_hands_off = -1, last_hide_ui = -1;
    if (holds.hands_off != last_hands_off || holds.hide_ui != last_hide_ui) {
        last_hands_off = holds.hands_off;
        last_hide_ui = holds.hide_ui;
        LOG_INFO(Kernel_Fs, "Left click in gameplay: hands-off {}, hide-UI {}", holds.hands_off,
                 holds.hide_ui);
    }
    // hide-UI alone isn't taken yet: if it is also set in play, every melee click would fire
    // R2 as well. The log line above tells whether the choice sets it. R is R2 meanwhile.
    return holds.hands_off > 0;
}

void NoteChoiceInput() {
    g_choice_input.store(true, std::memory_order_relaxed);
}

void Draw() {
    auto& st = g_state;
    const float dt = std::min(ImGui::GetIO().DeltaTime, 0.1f);
    const bool movie_open = g_movies_open.load(std::memory_order_acquire) > 0;
    const bool paused = Render::GameMenu::pause_mode.load(std::memory_order_relaxed);
    Mailbox* const mb = g_mailbox.load(std::memory_order_acquire);
    const u64 playing = mb ? reinterpret_cast<volatile u64&>(mb->playing) : 0;
    // A cutscene: a cutscene movie that plays (the opening keeps its movie open but not playing
    // through its story text; without the hook: the movie's file open), or a scene in the engine.
    const bool movie_playing = movie_open && (mb == nullptr || playing != 0);
    const Holds holds = ReadHolds();
    // Control held with the UI showing (after a karma choice, say) offers no prompt by itself, as
    // gameplay does this for moments too, but Tab held skips it.
    const bool control_held = holds.hands_off > 0 && !movie_playing;
    if (g_choice_input.exchange(false, std::memory_order_relaxed) || !control_held) {
        st.waits_for_player = false;
    }
    // The opening's story text: its movie is open but not playing, control is held and the clock
    // stands still, with the title's menu done (2026-11-23: hands-off 2, hide-UI 0). On the title
    // itself all but the menu is the same, and there is nothing to skip.
    float scales[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    const bool clock_stopped =
        ReadTimelineScales(scales) && scales[1] < 0.01f && scales[2] < 0.01f;
    const bool title = GameUi::TitleMenuUp();
    const bool story_text = movie_open && !movie_playing && control_held && clock_stopped && !title;
    g_story_shown.store(story_text, std::memory_order_relaxed);
    // Graffiti holds control and hides the UI as a scene does, but the player plays it.
    // Paused, it reads no motion: what it was before counts.
    static bool graffiti = false;
    if (!clock_stopped) {
        graffiti = PadMotion::GyroInUse();
    }
    const bool scene = holds.hide_ui > 0 && !st.waits_for_player && !graffiti;
    const bool offered = movie_playing || story_text || (control_held && scene);
    const bool held = g_key_held.load(std::memory_order_relaxed) ||
                      (offered && g_pad_held.load(std::memory_order_relaxed)) ||
                      (story_text && g_story_key_held.load(std::memory_order_relaxed));
    const bool engine_scene =
        control_held && !title &&
        (scene || story_text || held);
    if (static bool was_held = false; held != was_held) {
        was_held = held;
        if (held) {
            LOG_INFO(Kernel_Fs,
                     "Skip key down: movie open {}, playing {:#x}, hands-off {}, hide-UI {}, "
                     "paused {}, title {}, story {}, waits for player {}, fade {}",
                     movie_open, playing, holds.hands_off, holds.hide_ui, paused, title, story_text,
                     st.waits_for_player, static_cast<int>(st.fade_phase));
        }
    }
    const bool in_cutscene = (movie_playing || engine_scene) && !paused;

    // Each cutscene (and each movie in one) starts with an empty ring and shows the prompt.
    if (const u32 opens = g_open_count.load(std::memory_order_relaxed); opens != st.seen_opens) {
        st.seen_opens = opens;
        st.hold = 0.0f;
        st.cutscene_for = 0.0f;
    }
    if (in_cutscene && !st.in_cutscene) {
        st.hold = 0.0f;
        st.cutscene_for = 0.0f;
    }
    st.in_cutscene = in_cutscene;
    st.cutscene_for = in_cutscene ? st.cutscene_for + dt : 0.0f;
    if (!held) {
        st.armed = true;
    }
    const bool skip_running = st.fade_phase != Fade::None;

    // The ring fills while Tab is held in a cutscene and runs back when it's let go. A skip
    // needs Tab let go and held again.
    if (in_cutscene && !skip_running && held && st.armed) {
        st.hold += dt / HoldSeconds;
        if (st.hold >= 1.0f) {
            st.hold = 0.0f;
            st.armed = false;
            st.fade_phase = Fade::Out;
            st.black_for = 0.0f;
            st.ended_for = 0.0f;
            st.stops_at_skip = mb ? reinterpret_cast<volatile u32&>(mb->stops) : 0;
            st.engine_scene = engine_scene;
            LOG_INFO(Kernel_Fs,
                     "Cutscene skipped ({}, playing movie {:#x}, hands-off {}, hide-UI {})",
                     engine_scene ? "in-engine scene" : "movie", playing, holds.hands_off,
                     holds.hide_ui);
        }
    } else {
        st.hold = std::max(0.0f, st.hold - dt / 0.4f);
    }

    // The prompt: the first seconds of a cutscene, and whenever Tab is held or the ring is
    // filling.
    const bool want_prompt = in_cutscene && !skip_running &&
                             (st.cutscene_for < PromptSeconds || (held && st.armed) ||
                              st.hold > 0.0f);
    st.prompt = std::clamp(st.prompt + (want_prompt ? dt : -dt) / 0.25f, 0.0f, 1.0f);

    // The fade: once the picture and sound are out, the movie stops (an in-engine scene runs on
    // fast); black until the cutscene is over for a while (the scene's next movie is stopped
    // too), then they come back in.
    const auto set_fast = [&st](bool fast) {
        if (fast == st.fast_forward) {
            return;
        }
        if (fast) {
            if (const VAddr base = g_eboot_base.load(std::memory_order_acquire)) {
                st.saved_speed = *reinterpret_cast<const volatile float*>(base + TimeSlotsOffset);
            }
        }
        SetGameSpeed(fast ? FastForward : st.saved_speed);
        Libraries::AudioOut::g_fast_forward.store(fast ? FastForward : 1.0f,
                                                  std::memory_order_relaxed);
        st.fast_forward = fast;
    };
    switch (st.fade_phase) {
    case Fade::Out:
        st.fade = std::min(1.0f, st.fade + dt / FadeOutSeconds);
        if (st.fade >= 1.0f) {
            st.fade_phase = Fade::Black;
            StopMovie();
            set_fast(st.engine_scene);
        }
        break;
    case Fade::Black: {
        st.black_for += dt;
        // A movie that starts playing while it's black is stopped too: the stop request stands
        // while a cutscene movie is open. Stopped movies leave the playing list, so none is
        // stopped twice.
        if (movie_open) {
            StopMovie();
        }
        // An in-engine scene is over once the player has control and the UI back (both).
        const bool ended =
            !movie_open && (!st.engine_scene || (holds.hands_off <= 0 && holds.hide_ui <= 0));
        st.ended_for = ended ? st.ended_for + dt : 0.0f;
        // Fast only while the scene still runs: the wait past its end plays at normal speed.
        set_fast(st.engine_scene && !ended);
        if (st.ended_for > BlackAfterEnd ||
            st.black_for > (st.engine_scene ? EngineBlackAtMost : BlackAtMost)) {
            set_fast(false);
            st.fade_phase = Fade::In;
            st.waits_for_player =
                st.engine_scene && st.ended_for <= BlackAfterEnd && holds.hands_off > 0;
            LOG_INFO(Kernel_Fs,
                     "Cutscene skip: black for {:.1f} s, {} movie(s) stopped, {} (hands-off {}, "
                     "hide-UI {})",
                     st.black_for,
                     mb ? reinterpret_cast<volatile u32&>(mb->stops) - st.stops_at_skip : 0,
                     st.ended_for > BlackAfterEnd ? "the cutscene ended"
                                                  : "gave up waiting for its end",
                     holds.hands_off, holds.hide_ui);
        }
        break;
    }
    case Fade::In:
        st.fade = std::max(0.0f, st.fade - dt / FadeInSeconds);
        if (st.fade <= 0.0f) {
            st.fade_phase = Fade::None;
        }
        break;
    case Fade::None:
        break;
    }
    Libraries::AudioOut::g_fade_gain.store(1.0f - st.fade, std::memory_order_relaxed);

    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImDrawList* list = ImGui::GetForegroundDrawList();
    if (st.fade > 0.0f) {
        const float eased = st.fade * st.fade * (3.0f - 2.0f * st.fade);
        list->AddRectFilled(viewport->Pos,
                            {viewport->Pos.x + viewport->Size.x, viewport->Pos.y + viewport->Size.y},
                            IM_COL32(0, 0, 0, static_cast<int>(255 * eased)));
    }
    if (st.prompt > 0.0f) {
        DrawPrompt(list, viewport, st.prompt, st.hold);
    }
}

bool ReadTimelineScales(float out[4]) {
    const VAddr base = g_eboot_base.load(std::memory_order_acquire);
    if (base == 0) {
        return false;
    }
    constexpr std::array<u64, 4> Offsets{0xe162c0, 0xe162b0, 0xe162a0, 0xe162d0};
    for (size_t i = 0; i < Offsets.size(); ++i) {
        out[i] = *reinterpret_cast<const volatile float*>(base + Offsets[i]);
    }
    return true;
}

} // namespace Core::CutsceneSkip
