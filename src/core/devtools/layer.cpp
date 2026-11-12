// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "layer.h"

#include <SDL3/SDL_events.h>
#include <imgui.h>

#include "SDL3/SDL_log.h"
#include "common/singleton.h"
#include "common/types.h"
#include "core/cutscene_skip.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "core/emulator_state.h"
#include "input/input_handler.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <numeric>
#include <fmt/format.h>

#include "imgui/game_style.h"
#include "imgui/imgui_std.h"
#include "imgui/renderer/imgui_core.h"
#include "imgui_internal.h"
#include "options.h"
#include "render/vulkan/vk_dlss.h"
#include "render/vulkan/vk_presenter.h"
#include "widget/frame_dump.h"
#include "widget/frame_graph.h"
#include "widget/gpu_memory.h"
#include "widget/memory_map.h"
#include "widget/module_list.h"
#include "widget/shader_list.h"

extern std::unique_ptr<Render::Vk::Presenter> presenter;

using namespace ImGui;
using namespace ::Core::Devtools;
using L = ::Core::Devtools::Layer;

static bool show_simple_fps = false;
static bool visibility_toggled = false;
static float fps_anchor_width = FLT_MAX;
static bool show_quit_window = false;

static bool show_volume = false;
static float volume_start_time;

static float fps_scale = 1.0f;
static int dump_frame_count = 1;

static Widget::FrameGraph frame_graph;
static std::vector<Widget::FrameDumpViewer> frame_viewers;

static float debug_popup_timing = 3.0f;

static bool just_opened_options = false;

static Widget::MemoryMapViewer memory_map;
static Widget::ShaderList shader_list;
static Widget::ModuleList module_list;
static Widget::GpuMemoryViewer gpu_memory;

// clang-format off
static std::string help_text =
#include "help.txt"
    ;
// clang-format on

void L::DrawMenuBar() {
    const auto& ctx = *GImGui;
    const auto& io = ctx.IO;

    auto isSystemPaused = DebugState.IsGuestThreadsPaused();

    bool open_popup_options = false;
    bool open_popup_help = false;

    if (BeginMainMenuBar()) {
        if (BeginMenu("Options")) {
            if (MenuItemEx("Game Paused", nullptr, nullptr, isSystemPaused)) {
                if (isSystemPaused) {
                    DebugState.ResumeGuestThreads();
                } else {
                    DebugState.PauseGuestThreads();
                }
            }
            ImGui::EndMenu();
        }
        if (BeginMenu("GPU Tools")) {
            MenuItem("Show frame info", nullptr, &frame_graph.is_open);
            MenuItem("Show loaded shaders", nullptr, &shader_list.open);
            MenuItem("Show GPU memory usage", nullptr, &gpu_memory.open);
            if (BeginMenu("Dump frames")) {
                SliderInt("Count", &dump_frame_count, 1, 5);
                if (MenuItem("Dump", "Ctrl+Alt+F9", nullptr, !DebugState.DumpingCurrentFrame())) {
                    DebugState.RequestFrameDump(dump_frame_count);
                }
                ImGui::EndMenu();
            }
            open_popup_options = MenuItem("Options");
            open_popup_help = MenuItem("Help & Tips");
            ImGui::EndMenu();
        }
        if (BeginMenu("Display")) {
            auto& pp_settings = presenter->GetPPSettingsRef();
            if (BeginMenu("Brightness")) {
                SliderFloat("Gamma", &pp_settings.gamma, 0.1f, 2.0f);
                ImGui::EndMenu();
            }
            if (BeginMenu("FSR")) {
                auto& fsr = presenter->GetFsrSettingsRef();
                Checkbox("FSR Enabled", &fsr.enable);
                BeginDisabled(!fsr.enable);
                {
                    Checkbox("RCAS", &fsr.use_rcas);
                    BeginDisabled(!fsr.use_rcas);
                    {
                        SliderFloat("RCAS Attenuation", &fsr.rcas_attenuation, 0.0, 3.0);
                    }
                    EndDisabled();
                }
                EndDisabled();

                if (Button("Save")) {
                    EmulatorSettings.SetFsrEnabled(fsr.enable);
                    EmulatorSettings.SetRcasEnabled(fsr.use_rcas);
                    EmulatorSettings.SetRcasAttenuation(
                        static_cast<int>(fsr.rcas_attenuation * 1000));
                    EmulatorSettings.Save();
                    CloseCurrentPopup();
                }

                ImGui::EndMenu();
            }
            ImGui::EndMenu();
        }
        if (BeginMenu("Debug")) {
            MenuItem("Memory map", nullptr, &memory_map.open);
            MenuItem("Module list", nullptr, &module_list.open);
            ImGui::EndMenu();
        }

        SameLine(ImGui::GetWindowWidth() - 30.0f);
        if (Button("X", ImVec2(25, 25))) {
            DebugState.IsShowingDebugMenuBar() = false;
        }

        EndMainMenuBar();
    }
    if (open_popup_options) {
        OpenPopup("GPU Tools Options");
        just_opened_options = true;
    }
    if (open_popup_help) {
        OpenPopup("HelpTips");
    }
}

void L::DrawAdvanced() {
    DrawMenuBar();

    const auto& ctx = *GImGui;
    const auto& io = ctx.IO;

    frame_graph.Draw();

    if (DebugState.should_show_frame_dump && DebugState.waiting_reg_dumps.empty()) {
        DebugState.should_show_frame_dump = false;
        std::unique_lock lock{DebugState.frame_dump_list_mutex};
        while (!DebugState.frame_dump_list.empty()) {
            const auto& frame_dump = DebugState.frame_dump_list.back();
            frame_viewers.emplace_back(frame_dump);
            DebugState.frame_dump_list.pop_back();
        }
        static bool first_time = true;
        if (first_time) {
            first_time = false;
            DebugState.ShowDebugMessage("Tip: You can shift+click any\n"
                                        "popup to open a new window");
        }
    }

    for (auto it = frame_viewers.begin(); it != frame_viewers.end();) {
        if (it->is_open) {
            it->Draw();
            ++it;
        } else {
            it = frame_viewers.erase(it);
        }
    }

    if (!DebugState.debug_message_popup.empty()) {
        if (debug_popup_timing > 0.0f) {
            debug_popup_timing -= io.DeltaTime;
            if (Begin("##devtools_msg", nullptr,
                      ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings |
                          ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoMove)) {
                BringWindowToDisplayFront(GetCurrentWindow());
                const auto display_size = io.DisplaySize;
                const auto& msg = DebugState.debug_message_popup.front();
                const auto padding = GetStyle().WindowPadding;
                const auto txt_size = CalcTextSize(&msg.front(), &msg.back() + 1, false, 250.0f);
                SetWindowPos({display_size.x - padding.x * 2.0f - txt_size.x, 50.0f});
                SetWindowSize({txt_size.x + padding.x * 2.0f, txt_size.y + padding.y * 2.0f});
                PushTextWrapPos(250.0f);
                TextEx(&msg.front(), &msg.back() + 1);
                PopTextWrapPos();
            }
            End();
        } else {
            DebugState.debug_message_popup.pop();
            debug_popup_timing = 3.0f;
        }
    }

    bool close_popup_options = true;
    if (BeginPopupModal("GPU Tools Options", &close_popup_options,
                        ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings)) {
        static char disassembler_cli_isa[512];
        static char disassembler_cli_spv[512];
        static bool frame_dump_render_on_collapse;

        if (just_opened_options) {
            just_opened_options = false;
            auto s = Options.disassembler_cli_isa.copy(disassembler_cli_isa,
                                                       sizeof(disassembler_cli_isa) - 1);
            disassembler_cli_isa[s] = '\0';
            s = Options.disassembler_cli_spv.copy(disassembler_cli_spv,
                                                  sizeof(disassembler_cli_spv) - 1);
            disassembler_cli_spv[s] = '\0';
            frame_dump_render_on_collapse = Options.frame_dump_render_on_collapse;
        }

        InputText("Shader isa disassembler: ", disassembler_cli_isa, sizeof(disassembler_cli_isa));
        if (IsItemHovered()) {
            SetTooltip(R"(Command to disassemble shaders. Example: dis.exe --raw "{src}")");
        }
        InputText("Shader SPIRV disassembler: ", disassembler_cli_spv,
                  sizeof(disassembler_cli_spv));
        if (IsItemHovered()) {
            SetTooltip(R"(Command to disassemble shaders. Example: spirv-cross -V "{src}")");
        }
        Checkbox("Show frame dump popups even when collapsed", &frame_dump_render_on_collapse);
        if (IsItemHovered()) {
            SetTooltip("When a frame dump is collapsed, it will keep\n"
                       "showing all opened popups related to it");
        }

        if (Button("Save")) {
            Options.disassembler_cli_isa = disassembler_cli_isa;
            Options.disassembler_cli_spv = disassembler_cli_spv;
            Options.frame_dump_render_on_collapse = frame_dump_render_on_collapse;
            SaveIniSettingsToDisk(io.IniFilename);
            CloseCurrentPopup();
        }
        EndPopup();
    }

    if (BeginPopup("HelpTips", ImGuiWindowFlags_AlwaysAutoResize |
                                   ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove)) {
        CentralizeWindow();

        PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2{10.0f});
        PushTextWrapPos(600.0f);

        const char* begin = help_text.data();
        TextUnformatted(begin, begin + help_text.size());

        PopTextWrapPos();
        PopStyleVar();

        EndPopup();
    }

    if (memory_map.open) {
        memory_map.Draw();
    }
    if (shader_list.open) {
        shader_list.Draw();
    }
    if (module_list.open) {
        module_list.Draw();
    }
    if (gpu_memory.open) {
        gpu_memory.Draw();
    }
}

void L::DrawSimple() {
    const float frameRate = DebugState.Framerate;
    if (frameRate < 10) {
        PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.0f, 0.0f, 1.0f)); // Red
    } else if (frameRate >= 10 && frameRate < 20) {
        PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.5f, 0.0f, 1.0f)); // Orange
    } else {
        PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f)); // White
    }
    Text("%d FPS (%.1f ms)", static_cast<int>(std::round(frameRate)), 1000.0f / frameRate);
    PopStyleColor();
}

static void LoadSettings(const char* line) {
    int i;
    float f;
    if (sscanf(line, "fps_scale=%f", &f) == 1) {
        fps_scale = f;
        return;
    }
    if (sscanf(line, "show_advanced_debug=%d", &i) == 1) {
        DebugState.IsShowingDebugMenuBar() = i != 0;
        return;
    }
    if (sscanf(line, "show_frame_graph=%d", &i) == 1) {
        frame_graph.is_open = i != 0;
        return;
    }
    if (sscanf(line, "show_shader_list=%d", &i) == 1) {
        shader_list.open = i != 0;
        return;
    }
    if (sscanf(line, "show_memory_map=%d", &i) == 1) {
        memory_map.open = i != 0;
        return;
    }
    if (sscanf(line, "show_module_list=%d", &i) == 1) {
        module_list.open = i != 0;
        return;
    }
    if (sscanf(line, "show_gpu_memory=%d", &i) == 1) {
        gpu_memory.open = i != 0;
        return;
    }
    if (sscanf(line, "dump_frame_count=%d", &i) == 1) {
        dump_frame_count = i;
        return;
    }
}

void L::SetupSettings() {
    frame_graph.is_open = true;
    show_simple_fps = EmulatorSettings.IsShowFpsCounter();

    using SettingLoader = void (*)(const char*);

    ImGuiSettingsHandler handler{};
    handler.TypeName = "DevtoolsLayer";
    handler.TypeHash = ImHashStr(handler.TypeName);
    handler.ReadOpenFn = [](ImGuiContext*, ImGuiSettingsHandler*, const char* name) {
        if (std::string_view("Data") == name) {
            static_assert(std::is_same_v<decltype(&LoadSettings), SettingLoader>);
            return (void*)&LoadSettings;
        }
        if (std::string_view("CmdList") == name) {
            static_assert(
                std::is_same_v<decltype(&Widget::CmdListViewer::LoadConfig), SettingLoader>);
            return (void*)&Widget::CmdListViewer::LoadConfig;
        }
        if (std::string_view("Options") == name) {
            static_assert(std::is_same_v<decltype(&LoadOptionsConfig), SettingLoader>);
            return (void*)&LoadOptionsConfig;
        }
        return (void*)nullptr;
    };
    handler.ReadLineFn = [](ImGuiContext*, ImGuiSettingsHandler*, void* handle, const char* line) {
        if (handle != nullptr) {
            reinterpret_cast<SettingLoader>(handle)(line);
        }
    };
    handler.WriteAllFn = [](ImGuiContext*, ImGuiSettingsHandler* handler, ImGuiTextBuffer* buf) {
        buf->appendf("[%s][Data]\n", handler->TypeName);
        buf->appendf("fps_scale=%f\n", fps_scale);
        buf->appendf("show_advanced_debug=%d\n", DebugState.IsShowingDebugMenuBar());
        buf->appendf("show_frame_graph=%d\n", frame_graph.is_open);
        buf->appendf("show_shader_list=%d\n", shader_list.open);
        buf->appendf("show_memory_map=%d\n", memory_map.open);
        buf->appendf("show_module_list=%d\n", module_list.open);
        buf->appendf("show_gpu_memory=%d\n", gpu_memory.open);
        buf->appendf("dump_frame_count=%d\n", dump_frame_count);
        buf->append("\n");
        buf->appendf("[%s][CmdList]\n", handler->TypeName);
        Widget::CmdListViewer::SerializeConfig(buf);
        buf->append("\n");
        buf->appendf("[%s][Options]\n", handler->TypeName);
        SerializeOptionsConfig(buf);
        buf->append("\n");
    };
    AddSettingsHandler(&handler);

    const ImGuiID dock_id = ImHashStr("FrameDumpDock");
    DockBuilderAddNode(dock_id, 0);
    DockBuilderSetNodePos(dock_id, ImVec2{450.0, 150.0});
    DockBuilderSetNodeSize(dock_id, ImVec2{400.0, 500.0});
    DockBuilderFinish(dock_id);
}

bool L::ShouldKeepDrawing() {
    return DebugState.IsShowingDebugMenuBar();
}

void L::Draw() {
    const auto io = GetIO();
    PushID("DevtoolsLayer");

    if (!DebugState.IsGuestThreadsPaused()) {
        const auto fn = DebugState.flip_frame_count.load();
        frame_graph.AddFrame(fn, DebugState.FrameDeltaTime);
    }

    // The debugger's windows (Ctrl+F10) and frame dumps (Ctrl+Alt+F9): developer keys only.
    if (::Input::DeveloperKeys() && IsKeyPressed(ImGuiKey_F10, false) && io.KeyCtrl) {
        DebugState.IsShowingDebugMenuBar() ^= true;
        visibility_toggled = true;
    }

    if (::Input::DeveloperKeys() && IsKeyPressed(ImGuiKey_F9, false) && io.KeyCtrl &&
        io.KeyAlt && !DebugState.ShouldPauseInSubmit()) {
        DebugState.RequestFrameDump(dump_frame_count);
    }

    if (DebugState.IsGuestThreadsPaused()) {
        GameStyle::GlowText(GetForegroundDrawList(), ImGui::Core::GetGameMenuFont(),
                            30.0f * GetMainViewport()->Size.y / 1080.0f,
                            {GetMainViewport()->Pos.x + 24.0f, GetMainViewport()->Pos.y + 18.0f},
                            GameStyle::Gold, "PAUSED");
    }

    ::Core::CutsceneSkip::Draw();

    if (show_simple_fps) {
        // In the game's HUD style: the rate in its gold, condensed, on a soft dark fade in the
        // top-right corner, with the frame time under it. No window, so nothing to grab.
        ImFont* font = ImGui::Core::GetGameMenuFont();
        const ImGuiViewport* viewport = GetMainViewport();
        const float scale = viewport->Size.y / 1080.0f * fps_scale;
        const float rate = DebugState.Framerate;
        // With frame generation the big number is the frames shown, and the game's own rate
        // (what the colour and the graph follow) stands where the frame time does.
        const u32 shown_per_frame =
            Render::Vk::Dlss::g_frames_shown_per_frame.load(std::memory_order_relaxed);
        const std::string number = fmt::format(
            "{}", static_cast<int>(std::round(rate * static_cast<float>(shown_per_frame))));
        const std::string time =
            shown_per_frame > 1
                ? fmt::format("{} game", static_cast<int>(std::round(rate)))
                : fmt::format("{:.1f} ms", rate > 0.0f ? 1000.0f / rate : 0.0f);
        const float big = 40.0f * scale, small = 18.0f * scale;
        const ImVec2 number_size = font->CalcTextSizeA(big, FLT_MAX, 0.0f, number.c_str());
        const ImVec2 label_size = font->CalcTextSizeA(small, FLT_MAX, 0.0f, "FPS");
        const ImVec2 time_size = font->CalcTextSizeA(small, FLT_MAX, 0.0f, time.c_str());
        const float right = viewport->Pos.x + viewport->Size.x - 24.0f * scale;
        const float top = viewport->Pos.y + 14.0f * scale;
        // A small glass card: the rate glowing in gold, the frame time, and a graph of the last
        // frames' times under them, red where one spiked.
        static std::array<float, 96> history{};
        static size_t history_at = 0;
        history[history_at++ % history.size()] = rate > 0.0f ? 1000.0f / rate : 0.0f;
        const float graph_w = 150.0f * scale, graph_h = 26.0f * scale, pad = 12.0f * scale;
        const float width = std::max(
            {number_size.x + 8.0f * scale + label_size.x + 14.0f * scale + time_size.x, graph_w});
        ImDrawList* list = GetForegroundDrawList();
        const ImVec2 card_min{right - width - pad, top - 4.0f * scale};
        const ImVec2 card_max{right + pad, top + number_size.y + graph_h + 10.0f * scale};
        list->AddRectFilledMultiColor(card_min, card_max, IM_COL32(28, 28, 32, 200),
                                      IM_COL32(28, 28, 32, 200), IM_COL32(8, 8, 10, 215),
                                      IM_COL32(8, 8, 10, 215));
        list->AddRect(card_min, card_max, IM_COL32(255, 255, 255, 30));
        const ImU32 rate_colour = rate < 20.0f   ? IM_COL32(235, 70, 50, 255)
                                  : rate < 30.0f ? IM_COL32(245, 140, 40, 255)
                                                 : GameStyle::Gold;
        list->AddRectFilled(card_min, {card_min.x + 3.0f * scale, card_max.y}, rate_colour);
        const float x0 = card_min.x + pad + 2.0f * scale;
        GameStyle::GlowText(list, font, big, {x0, top}, rate_colour, number.c_str());
        const float base = top + number_size.y - label_size.y - 6.0f * scale;
        list->AddText(font, small, {x0 + number_size.x + 8.0f * scale, base}, GameStyle::White,
                      "FPS");
        list->AddText(font, small, {right - time_size.x, base}, GameStyle::Grey, time.c_str());
        // The graph, scaled to the slowest recent frame (at least 33 ms).
        const float gy = top + number_size.y + 4.0f * scale;
        const float peak = std::max(33.3f, *std::max_element(history.begin(), history.end()));
        const float average = std::accumulate(history.begin(), history.end(), 0.0f) /
                              static_cast<float>(history.size());
        const float step = (right - x0) / static_cast<float>(history.size() - 1);
        for (size_t i = 0; i + 1 < history.size(); ++i) {
            const float a = history[(history_at + i) % history.size()];
            const float b = history[(history_at + i + 1) % history.size()];
            const ImVec2 p0{x0 + step * i, gy + graph_h - graph_h * a / peak};
            const ImVec2 p1{x0 + step * (i + 1), gy + graph_h - graph_h * b / peak};
            const bool spike = b > average * 1.6f && b > 20.0f;
            list->AddLine(p0, p1, spike ? IM_COL32(235, 70, 50, 255)
                                        : GameStyle::WithAlpha(GameStyle::Gold, 0.85f),
                          std::max(1.0f, 1.5f * scale));
        }
    }

    if (DebugState.IsShowingDebugMenuBar()) {
        PushFont(io.Fonts->Fonts[IMGUI_FONT_MONO]);
        PushID("DevtoolsLayer");
        DrawAdvanced();
        PopID();
        PopFont();
    }

    if (show_quit_window) {
        // In the game's style: a dimmed screen, a gold-edged panel, the keys as chips.
        const ImGuiViewport* viewport = GetMainViewport();
        const float s = viewport->Size.y / 1080.0f;
        ImFont* font = ImGui::Core::GetGameMenuFont();
        ImDrawList* list = GetForegroundDrawList();
        GameStyle::Backdrop(list, viewport->Pos,
                            {viewport->Pos.x + viewport->Size.x, viewport->Pos.y + viewport->Size.y},
                            0.8f);
        const ImVec2 c = viewport->GetCenter();
        const ImVec2 min{c.x - 330.0f * s, c.y - 105.0f * s}, max{c.x + 330.0f * s, c.y + 105.0f * s};
        GameStyle::Panel(list, min, max, s);
        const char* title = "QUIT TO DESKTOP?";
        const char* note = "Progress since your last checkpoint will be lost.";
        const ImVec2 title_size = font->CalcTextSizeA(40.0f * s, FLT_MAX, 0.0f, title);
        const ImVec2 note_size = font->CalcTextSizeA(22.0f * s, FLT_MAX, 0.0f, note);
        GameStyle::GlowText(list, font, 40.0f * s, {c.x - title_size.x * 0.5f, min.y + 28.0f * s},
                            GameStyle::Gold, title);
        list->AddText(font, 22.0f * s, {c.x - note_size.x * 0.5f, min.y + 86.0f * s},
                      GameStyle::White, note);
        float x = c.x - 150.0f * s;
        x = GameStyle::KeyChip(list, font, 22.0f * s, {x, max.y - 56.0f * s}, "ENTER", "QUIT", s);
        GameStyle::KeyChip(list, font, 22.0f * s, {x, max.y - 56.0f * s}, "ESC", "CANCEL", s);

        if (IsKeyPressed(ImGuiKey_Escape, false) ||
            IsKeyPressed(ImGuiKey_GamepadFaceRight, false)) {
            show_quit_window = false;
        }
        if (IsKeyPressed(ImGuiKey_Enter, false) || IsKeyPressed(ImGuiKey_GamepadFaceDown, false)) {
            SDL_Event event;
            SDL_memset(&event, 0, sizeof(event));
            event.type = SDL_EVENT_QUIT;
            SDL_PushEvent(&event);
        }
    }

    if (show_volume) {
        float current_time = ImGui::GetTime();

        // Show volume for 3 seconds
        if (current_time - volume_start_time >= 3.0) {
            show_volume = false;
        } else {
            SetNextWindowPos(ImVec2(ImGui::GetMainViewport()->WorkPos.x +
                                        ImGui::GetMainViewport()->WorkSize.x - 10,
                                    ImGui::GetMainViewport()->WorkPos.y + 10),
                             ImGuiCond_Always, ImVec2(1.0f, 0.0f));

            if (ImGui::Begin("Volume Window", &show_volume,
                             ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoDecoration |
                                 ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoDocking)) {
                Text("Volume: %d", EmulatorSettings.GetVolumeSlider());
            }
            End();
        }
    }

    PopID();
}

namespace Overlay {

void TextCentered(const std::string& text) {
    float window_width = GetContentRegionAvail().x;
    float text_width = CalcTextSize(text.c_str()).x;
    float text_indentation = (window_width - text_width) * 0.5f;

    SetCursorPosX(text_indentation);
    Text("%s", text.c_str());
}

void ToggleSimpleFps() {
    show_simple_fps = !show_simple_fps;
    visibility_toggled = true;
}

void SetSimpleFps(bool enabled) {
    show_simple_fps = enabled;
    visibility_toggled = true;
}

void ToggleQuitWindow() {
    show_quit_window = !show_quit_window;
}

void ShowVolume() {
    volume_start_time = ImGui::GetTime();
    show_volume = true;
}

} // namespace Overlay
