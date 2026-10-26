// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <fmt/chrono.h>
#include <imgui.h>
#include <magic_enum/magic_enum.hpp>

#include "common/elf_info.h"
#include "common/game_serial.h"
#include "common/singleton.h"
#include "common/string_util.h"
#include "core/file_format/psf.h"
#include "core/file_sys/fs.h"
#include "core/libraries/save_data/save_instance.h"
#include "imgui/game_style.h"
#include "imgui/imgui_std.h"
#include "imgui/renderer/imgui_core.h"
#include "savedatadialog_ui.h"
#include "sdl_window.h"

#include <atomic>

using namespace ImGui;
using namespace Libraries::CommonDialog;
using Common::ElfInfo;

constexpr u32 OrbisSaveDataBlockSize = 32768; // 32 KiB

constexpr auto SAVE_ICON_SIZE = ImVec2{152.0f, 85.0f};
constexpr auto SAVE_ICON_PADDING = ImVec2{8.0f, 2.0f};

static constexpr ImVec2 BUTTON_SIZE{160.0f, 44.0f};
/// Text size in the game's menu font (loaded at 64 px, drawn at half): ~27 px, as its menus.
static constexpr float game_font_scale = 0.85f;
constexpr auto FOOTER_HEIGHT = BUTTON_SIZE.y + 15.0f;
static constexpr float PROGRESS_BAR_WIDTH{0.8f};

extern Frontend::WindowSDL* g_window;
/// The dialog has the mouse cursor freed from the camera (one dialog shows at a time).
static std::atomic<bool> cursor_taken{false};

static ::Core::FileSys::MntPoints* g_mnt =
    Common::Singleton<::Core::FileSys::MntPoints>::Instance();

static std::string SpaceSizeToString(size_t size) {
    std::string size_str;
    if (size > 1024 * 1024 * 1024) { // > 1GB
        size_str = fmt::format("{:.2f} GB", double(size / 1024 / 1024) / 1024.0f);
    } else if (size > 1024 * 1024) { // > 1MB
        size_str = fmt::format("{:.2f} MB", double(size / 1024) / 1024.0f);
    } else if (size > 1024) { // > 1KB
        size_str = fmt::format("{:.2f} KB", double(size) / 1024.0f);
    } else {
        size_str = fmt::format("{} B", size);
    }
    return size_str;
}

namespace Libraries::SaveData::Dialog {

/// "No" in a Yes / No dialog answers NO. For games below firmware 4.50 shadPS4 answers USER_CANCELED,
/// and inFAMOUS Second Son then gives up its "save first?" step of Load instead of opening the load
/// list (found by axylpup, github.com/axylpup/shadPS4).
static bool NoButtonAnswersNo() {
    return Common::IsInfamousSecondSonTitle(ElfInfo::Instance().GameSerial());
}

void SaveDialogResult::CopyTo(OrbisSaveDataDialogResult& result) const {
    result.mode = this->mode;
    result.result = this->result;
    result.buttonId = this->button_id;
    if (result.dirName != nullptr) {
        result.dirName->data.FromString(this->dir_name);
    }
    if (result.param != nullptr && this->param.GetString(SaveParams::MAINTITLE).has_value()) {
        result.param->FromSFO(this->param);
    }
    result.userData = this->user_data;
}

SaveDialogState::SaveDialogState(const OrbisSaveDataDialogParam& param) {
    this->mode = param.mode;
    this->type = param.dispType;
    this->user_data = param.userData;
    if (param.optionParam != nullptr) {
        this->enable_back = {param.optionParam->back == OptionBack::ENABLE};
    }

    const auto& game_serial = Common::Singleton<PSF>::Instance()
                                  ->GetString("INSTALL_DIR_SAVEDATA")
                                  .value_or(ElfInfo::Instance().GameSerial());

    const auto item = param.items;
    this->user_id = item->userId;

    if (item->titleId == nullptr) {
        this->title_id = game_serial;
    } else {
        this->title_id = item->titleId->data.to_string();
    }

    if (item->dirName != nullptr) {
        for (u32 i = 0; i < item->dirNameNum; i++) {
            const auto dir_name = item->dirName[i].data.to_view();

            if (dir_name.empty()) {
                continue;
            }

            auto dir_path = SaveInstance::MakeDirSavePath(user_id, title_id, dir_name);

            auto param_sfo_path = dir_path / "sce_sys" / "param.sfo";
            if (!std::filesystem::exists(param_sfo_path)) {
                continue;
            }

            PSF param_sfo;
            param_sfo.Open(param_sfo_path);

            auto last_write = std::chrono::system_clock::to_time_t(param_sfo.GetLastWrite());
            std::string date_str = fmt::format("{:%d %b, %Y %R}", *std::localtime(&last_write));

            size_t size = Common::FS::GetDirectorySize(dir_path);
            std::string size_str = SpaceSizeToString(size);

            auto icon_path = dir_path / "sce_sys" / "icon0.png";
            RefCountedTexture icon;
            if (std::filesystem::exists(icon_path)) {
                icon = RefCountedTexture::DecodePngFile(icon_path);
            }

            bool is_corrupted = std::filesystem::exists(dir_path / "sce_sys" / "corrupted");

            this->save_list.emplace_back(Item{
                .dir_name = std::string{dir_name},
                .icon = icon,

                .title =
                    std::string{param_sfo.GetString(SaveParams::MAINTITLE).value_or("Unknown")},
                .subtitle = std::string{param_sfo.GetString(SaveParams::SUBTITLE).value_or("")},
                .details = std::string{param_sfo.GetString(SaveParams::DETAIL).value_or("")},
                .date = date_str,
                .size = size_str,
                .last_write = param_sfo.GetLastWrite(),
                .pfo = param_sfo,
                .is_corrupted = is_corrupted,
            });
        }
    }

    if (type == DialogType::SAVE && item->newItem != nullptr) {
        RefCountedTexture icon;
        std::string title{"New Save"};

        const auto new_item = item->newItem;
        if (new_item->iconBuf && new_item->iconSize) {
            auto buf = (u8*)new_item->iconBuf;
            icon = RefCountedTexture::DecodePngTexture({buf, buf + new_item->iconSize});
        } else {
            if (auto bytes = g_mnt->ReadFile("/app0/sce_sys/save_data.png")) {
                icon = RefCountedTexture::DecodePngTexture(std::move(*bytes));
            }
        }
        if (new_item->title != nullptr) {
            title = std::string{new_item->title};
        }

        this->new_item = Item{
            .dir_name = "",
            .icon = icon,
            .title = title,
        };
    }

    if (item->focusPos != FocusPos::DIRNAME) {
        this->focus_pos = item->focusPos;
    } else if (item->focusPosDirName != nullptr) {
        this->focus_pos = item->focusPosDirName->data.to_string();
    }
    this->style = item->itemStyle;

    switch (mode) {
    case SaveDataDialogMode::USER_MSG: {
        this->state = UserState{param};
    } break;
    case SaveDataDialogMode::SYSTEM_MSG:
        this->state = SystemState{*this, param};
        break;
    case SaveDataDialogMode::ERROR_CODE: {
        this->state = ErrorCodeState{param};
    } break;
    case SaveDataDialogMode::PROGRESS_BAR: {
        this->state = ProgressBarState{*this, param};
    } break;
    default:
        break;
    }
}

SaveDialogState::UserState::UserState(const OrbisSaveDataDialogParam& param) {
    auto& user = *param.userMsgParam;
    this->type = user.buttonType;
    this->msg_type = user.msgType;
    this->msg = user.msg != nullptr ? std::string{user.msg} : std::string{};
}

SaveDialogState::SystemState::SystemState(const SaveDialogState& state,
                                          const OrbisSaveDataDialogParam& param) {
#define M(save, load, del)                                                                         \
    if (type == DialogType::SAVE)                                                                  \
        this->msg = save;                                                                          \
    else if (type == DialogType::LOAD)                                                             \
        this->msg = load;                                                                          \
    else if (type == DialogType::DELETE)                                                           \
        this->msg = del;                                                                           \
    else                                                                                           \
        UNREACHABLE()

    auto type = param.dispType;
    auto& sys = *param.sysMsgParam;
    switch (sys.msgType) {
    case SystemMessageType::NODATA: {
        return_cancel = true;
        this->msg = "There is no saved data";
    } break;
    case SystemMessageType::CONFIRM:
        show_no = true;
        M("Do you want to save?", "Do you want to load this saved data?",
          "Do you want to delete this saved data?");
        break;
    case SystemMessageType::OVERWRITE:
        show_no = true;
        M("Do you want to overwrite the existing saved data?", "##UNKNOWN##", "##UNKNOWN##");
        break;
    case SystemMessageType::NOSPACE:
        return_cancel = true;
        M(fmt::format(
              "There is not enough space to save the data. To continue {} free space is required.",
              SpaceSizeToString(sys.value * OrbisSaveDataBlockSize)),
          "##UNKNOWN##", "##UNKNOWN##");
        break;
    case SystemMessageType::PROGRESS:
        hide_ok = true;
        show_cancel = state.enable_back.value_or(false);
        M("Saving...", "Loading...", "Deleting...");
        break;
    case SystemMessageType::FILE_CORRUPTED:
        return_cancel = true;
        this->msg = "The saved data is corrupted.";
        break;
    case SystemMessageType::FINISHED:
        return_cancel = true;
        M("Saved successfully.", "Loading complete.", "Deletion complete.");
        break;
    case SystemMessageType::NOSPACE_CONTINUABLE:
        return_cancel = true;
        M(fmt::format("There is not enough space to save the data. {} free space is required.",
                      SpaceSizeToString(sys.value * OrbisSaveDataBlockSize)),
          "##UNKNOWN##", "##UNKNOWN##");
        break;
    case SystemMessageType::CORRUPTED_AND_DELETED: {
        show_cancel = state.enable_back.value_or(true);
        const char* msg1 = "The saved data is corrupted and will be deleted.";
        M(msg1, msg1, "##UNKNOWN##");
    } break;
    case SystemMessageType::CORRUPTED_AND_CREATED: {
        show_cancel = state.enable_back.value_or(true);
        const char* msg2 = "The saved data is corrupted. This saved data will be deleted and a new "
                           "one will be created.";
        M(msg2, msg2, "##UNKNOWN##");
    } break;
    case SystemMessageType::CORRUPTED_AND_RESTORE: {
        show_cancel = state.enable_back.value_or(true);
        const char* msg3 =
            "The saved data is corrupted. The data that was backed up by the system will be "
            "restored.";
        M(msg3, msg3, "##UNKNOWN##");
    } break;
    case SystemMessageType::TOTAL_SIZE_EXCEEDED:
        M("Cannot create more saved data", "##UNKNOWN##", "##UNKNOWN##");
        break;
    default:
        msg = fmt::format("Unknown message type: {}", magic_enum::enum_name(sys.msgType));
        break;
    }

#undef M
}

SaveDialogState::ErrorCodeState::ErrorCodeState(const OrbisSaveDataDialogParam& param) {
    auto& err = *param.errorCodeParam;
    constexpr auto NOT_FOUND = 0x809F0008;
    constexpr auto BROKEN = 0x809F000F;
    switch (err.errorCode) {
    case NOT_FOUND:
        this->error_msg = "There is not saved data.";
        break;
    case BROKEN:
        this->error_msg = "The data is corrupted.";
        break;
    default:
        this->error_msg = fmt::format("An error has occurred. ({:X})", err.errorCode);
        break;
    }
}
SaveDialogState::ProgressBarState::ProgressBarState(const SaveDialogState& state,
                                                    const OrbisSaveDataDialogParam& param) {
    static auto fw_ver = ElfInfo::Instance().FirmwareVer();

    this->progress = 0;

    auto& bar = *param.progressBarParam;

    if (bar.msg != nullptr) {
        this->msg = std::string{bar.msg};
    } else {
        switch (bar.sysMsgType) {
        case ProgressSystemMessageType::INVALID:
            this->msg = "";
            break;
        case ProgressSystemMessageType::PROGRESS:
            switch (state.type) {
            case DialogType::SAVE:
                this->msg = "Saving...";
                break;
            case DialogType::LOAD:
                this->msg = "Loading...";
                break;
            case DialogType::DELETE:
                this->msg = "Deleting...";
                break;
            }
            break;
        case ProgressSystemMessageType::RESTORE:
            this->msg = "Restoring saved data...";
            break;
        }
    }
}

SaveDialogUi::SaveDialogUi(SaveDialogState* state, Status* status, SaveDialogResult* result)
    : state(state), status(status), result(result) {
    if (status && *status == Status::RUNNING) {
        first_render = true;
        AddLayer(this);
    }
}

SaveDialogUi::~SaveDialogUi() {
    Finish(ButtonId::INVALID);
}

SaveDialogUi::SaveDialogUi(SaveDialogUi&& other) noexcept
    : Layer(other), state(other.state), status(other.status), result(other.result) {
    std::scoped_lock lock(draw_mutex, other.draw_mutex);
    other.state = nullptr;
    other.status = nullptr;
    other.result = nullptr;
    if (status && *status == Status::RUNNING) {
        first_render = true;
        AddLayer(this);
    }
}

SaveDialogUi& SaveDialogUi::operator=(SaveDialogUi&& other) noexcept {
    std::scoped_lock lock(draw_mutex, other.draw_mutex);
    using std::swap;
    state = other.state;
    other.state = nullptr;
    status = other.status;
    other.status = nullptr;
    result = other.result;
    other.result = nullptr;
    if (status && *status == Status::RUNNING) {
        first_render = true;
        AddLayer(this);
    }
    return *this;
}

void SaveDialogUi::Finish(ButtonId buttonId, Result r) {
    std::unique_lock lock(draw_mutex);
    if (cursor_taken.exchange(false) && g_window) {
        g_window->SetDialogCursor(false);
    }
    if (result) {
        result->mode = this->state->mode;
        result->result = r;
        result->button_id = buttonId;
        result->user_data = this->state->user_data;
        if (state && state->mode != SaveDataDialogMode::LIST && !state->save_list.empty()) {
            result->dir_name = state->save_list.front().dir_name;
        }
    }
    if (status) {
        *status = Status::FINISHED;
    }
    RemoveLayer(this);
}

void SaveDialogUi::Draw() {
    std::unique_lock lock{draw_mutex};

    if (status == nullptr || *status != Status::RUNNING || state == nullptr) {
        return;
    }

    const auto& ctx = *GetCurrentContext();
    const auto& io = ctx.IO;

    // The pointer is the player's way through the dialog, as in the game's own menus.
    if (!cursor_taken.exchange(true) && g_window) {
        g_window->SetDialogCursor(true);
    }

    ImVec2 window_size;

    if (state->GetMode() == SaveDataDialogMode::LIST) {
        window_size = ImVec2{
            std::min(io.DisplaySize.x - 200.0f, 1300.0f),
            std::min(io.DisplaySize.y - 100.0f, 820.0f),
        };
    } else {
        window_size = ImVec2{
            std::min(io.DisplaySize.x, 780.0f),
            std::min(io.DisplaySize.y, 400.0f),
        };
    }

    // In the game's own menu style (its pause pages): the menu darkened behind, a near-black
    // panel with a thin light border and corner squares, a gold title, and gold for what the
    // pointer is on, in the condensed menu font.
    constexpr ImU32 Gold = IM_COL32(244, 182, 24, 255);
    const float ui_scale = io.DisplaySize.y / 1080.0f;
    GameStyle::Backdrop(GetBackgroundDrawList(), {0, 0}, io.DisplaySize);
    PushFont(ImGui::Core::GetGameMenuFont());
    PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    PushStyleVar(ImGuiStyleVar_FrameRounding, 0.0f);
    PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2{36.0f, 30.0f});
    // The panel is drawn by GameStyle::Panel, under the window's contents.
    PushStyleColor(ImGuiCol_WindowBg, IM_COL32(0, 0, 0, 0));
    PushStyleColor(ImGuiCol_ChildBg, IM_COL32(0, 0, 0, 0));
    PushStyleColor(ImGuiCol_Border, IM_COL32(225, 225, 225, 200));
    PushStyleColor(ImGuiCol_Separator, IM_COL32(110, 110, 110, 160));
    PushStyleColor(ImGuiCol_Text, IM_COL32(236, 236, 236, 255));
    PushStyleColor(ImGuiCol_Button, IM_COL32(12, 12, 12, 230));
    PushStyleColor(ImGuiCol_ButtonHovered, IM_COL32(244, 182, 24, 60));
    PushStyleColor(ImGuiCol_ButtonActive, IM_COL32(244, 182, 24, 110));
    PushStyleColor(ImGuiCol_NavHighlight, Gold);
    PushStyleColor(ImGuiCol_ScrollbarBg, IM_COL32(0, 0, 0, 0));
    PushStyleColor(ImGuiCol_ScrollbarGrab, IM_COL32(120, 120, 120, 200));
    PushStyleColor(ImGuiCol_ScrollbarGrabHovered, Gold);
    PushStyleColor(ImGuiCol_ScrollbarGrabActive, Gold);

    CentralizeNextWindow();
    SetNextWindowSize(window_size);
    SetNextWindowCollapsed(false);
    if (first_render || !io.NavActive) {
        SetNextWindowFocus();
    }
    if (Begin("Save Data Dialog##SaveDataDialog", nullptr,
              ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings)) {
        GameStyle::Panel(GetWindowDrawList(), GetWindowPos(), GetWindowPos() + GetWindowSize(),
                         ui_scale);

        // A small grey line over the gold title, like "CURRENT LOCATION / SEATTLE, WA".
        SetWindowFontScale(game_font_scale * 0.7f);
        PushStyleColor(ImGuiCol_Text, GameStyle::Grey);
        TextUnformatted("INFAMOUS SECOND SON");
        PopStyleColor();
        SetWindowFontScale(game_font_scale * 1.9f);
        const char* title = state->type == DialogType::SAVE   ? "SAVE GAME"
                            : state->type == DialogType::LOAD ? "LOAD GAME"
                                                              : "DELETE SAVE";
        GameStyle::GlowText(GetWindowDrawList(), GetFont(), GetFontSize(), GetCursorScreenPos(),
                            Gold, title);
        Dummy(CalcTextSize(title));
        SetWindowFontScale(game_font_scale);
        Spacing();

        BeginGroup();
        switch (state->GetMode()) {
        case SaveDataDialogMode::LIST:
            DrawList();
            break;
        case SaveDataDialogMode::USER_MSG:
            DrawUser();
            break;
        case SaveDataDialogMode::SYSTEM_MSG:
            DrawSystemMessage();
            break;
        case SaveDataDialogMode::ERROR_CODE:
            DrawErrorCode();
            break;
        case SaveDataDialogMode::PROGRESS_BAR:
            DrawProgressBar();
            break;
        default:
            TextColored(ImVec4(1.0f, 0.0f, 0.0f, 1.0f), "!!!Unknown dialog mode!!!");
        }
        EndGroup();
    }
    End();
    PopStyleColor(13);
    PopStyleVar(4);
    PopFont();

    first_render = false;
    if (*status == Status::FINISHED) {
        if (state) {
            *state = SaveDialogState{};
        }
        state = nullptr;
        status = nullptr;
        result = nullptr;
    }
}

void SaveDialogUi::DrawItem(int _id, const SaveDialogState::Item& item, bool clickable) {
    constexpr auto text_spacing = 0.95f;

    auto& ctx = *GetCurrentContext();
    auto& window = *ctx.CurrentWindow;

    auto content_region_avail = GetContentRegionAvail();
    const auto outer_pos = window.DC.CursorPos;
    const auto pos = outer_pos + SAVE_ICON_PADDING;

    const ImVec2 size = {content_region_avail.x - SAVE_ICON_PADDING.x,
                         SAVE_ICON_SIZE.y + SAVE_ICON_PADDING.y};
    const ImRect bb{outer_pos, outer_pos + size + SAVE_ICON_PADDING};

    const ImGuiID id = GetID(_id);

    ItemSize(size + ImVec2{0.0f, SAVE_ICON_PADDING.y * 2.0f});
    if (!ItemAdd(bb, id)) {
        return;
    }

    window.DrawList->AddRectFilled(bb.Min + SAVE_ICON_PADDING, bb.Max - SAVE_ICON_PADDING,
                                   IM_COL32(30, 30, 32, 235));

    bool hovered = false;
    if (clickable) {
        bool held;
        bool pressed = ButtonBehavior(bb, id, &hovered, &held);
        if (pressed) {
            result->dir_name = item.dir_name;
            result->param = item.pfo;
            Finish(ButtonId::INVALID);
        }
        RenderNavHighlight(bb, id);
    }

    if (item.icon) {
        auto texture = item.icon.GetTexture();
        window.DrawList->AddImage(texture.im_id, pos, pos + SAVE_ICON_SIZE);
    } else {
        // placeholder
        window.DrawList->AddRectFilled(pos, pos + SAVE_ICON_SIZE, GetColorU32(ImVec4{0.7f}));
    }

    auto pos_x = SAVE_ICON_SIZE.x + 5.0f;
    auto pos_y = 2.0f;

    if (!item.title.empty()) {
        const char* begin = &item.title.front();
        const char* end = &item.title.back() + 1;
        SetWindowFontScale(game_font_scale * 1.15f);
        RenderText(pos + ImVec2{pos_x, pos_y}, begin, end, false);
        pos_y += ctx.FontSize * text_spacing;
    }
    SetWindowFontScale(game_font_scale * 0.8f);

    if (item.is_corrupted) {
        pos_y -= ctx.FontSize * text_spacing * 0.3f;
        const auto bright = (int)std::abs(std::sin(ctx.Time) * 0.15f * 255.0f);
        PushStyleColor(ImGuiCol_Text, IM_COL32(bright + 216, bright, bright, 0xFF));
        RenderText(pos + ImVec2{pos_x, pos_y}, "Corrupted", nullptr, false);
        PopStyleColor();
        pos_y += ctx.FontSize * text_spacing * 0.8f;
    }

    if (state->style == ItemStyle::TITLE_SUBTITLE_DATESIZE) {
        if (!item.subtitle.empty()) {
            const char* begin = &item.subtitle.front();
            const char* end = &item.subtitle.back() + 1;
            RenderText(pos + ImVec2{pos_x, pos_y}, begin, end, false);
        }
        pos_y += ctx.FontSize * text_spacing;
    }

    {
        float width = 0.0f;
        if (!item.date.empty()) {
            const char* d_begin = &item.date.front();
            const char* d_end = &item.date.back() + 1;
            width = CalcTextSize(d_begin, d_end).x + 15.0f;
            RenderText(pos + ImVec2{pos_x, pos_y}, d_begin, d_end, false);
        }
        if (!item.size.empty()) {
            const char* s_begin = &item.size.front();
            const char* s_end = &item.size.back() + 1;
            RenderText(pos + ImVec2{pos_x + width, pos_y}, s_begin, s_end, false);
        }
        pos_y += ctx.FontSize * text_spacing;
    }

    if (state->style == ItemStyle::TITLE_DATASIZE_SUBTITLE && !item.subtitle.empty()) {
        const char* begin = &item.subtitle.front();
        const char* end = &item.subtitle.back() + 1;
        RenderText(pos + ImVec2{pos_x, pos_y}, begin, end, false);
    }

    SetWindowFontScale(game_font_scale);

    // What the pointer or the keys are on: a gold wash and bar that ease in, and a thin outline.
    const bool on = hovered || GetFocusID() == id;
    const float t = GameStyle::Ease(id, on);
    GameStyle::RowHighlight(window.DrawList, bb.Min + SAVE_ICON_PADDING,
                            bb.Max - SAVE_ICON_PADDING, t, 1.0f);
    if (t > 0.0f) {
        window.DrawList->AddRect(bb.Min + SAVE_ICON_PADDING, bb.Max - SAVE_ICON_PADDING,
                                 GameStyle::WithAlpha(GameStyle::Gold, 0.8f * t), 0.0f, 0, 1.5f);
    }
}

void SaveDialogUi::DrawList() {
    auto availableSize = GetContentRegionAvail();

    constexpr auto footerHeight = 52.0f;
    availableSize.y -= footerHeight + 1.0f;

    BeginChild("##ScrollingRegion", availableSize, ImGuiChildFlags_NavFlattened);
    int i = 0;
    if (state->new_item.has_value()) {
        DrawItem(i++, state->new_item.value());
    }
    for (const auto& item : state->save_list) {
        DrawItem(i++, item);
    }
    if (first_render) { // Make the initial focus
        if (std::holds_alternative<FocusPos>(state->focus_pos)) {
            auto pos = std::get<FocusPos>(state->focus_pos);
            if (pos == FocusPos::LISTHEAD || pos == FocusPos::DATAHEAD) {
                SetItemCurrentNavFocus(GetID(0));
            } else if (pos == FocusPos::LISTTAIL || pos == FocusPos::DATATAIL) {
                SetItemCurrentNavFocus(GetID(std::max(i - 1, 0)));
            } else { // Date
                int idx = 0;
                int max_idx = 0;
                bool is_min = pos == FocusPos::DATAOLDEST;
                std::chrono::system_clock::time_point max_write{};
                if (state->new_item.has_value()) {
                    idx++;
                }
                for (const auto& item : state->save_list) {
                    if (item.last_write > max_write ^ is_min) {
                        max_write = item.last_write;
                        max_idx = idx;
                    }
                    idx++;
                }
                SetItemCurrentNavFocus(GetID(max_idx));
            }
        } else if (std::holds_alternative<std::string>(state->focus_pos)) {
            auto dir_name = std::get<std::string>(state->focus_pos);
            if (dir_name.empty()) {
                SetItemCurrentNavFocus(GetID(0));
            } else {
                int idx = 0;
                if (state->new_item.has_value()) {
                    if (dir_name == state->new_item->dir_name) {
                        SetItemCurrentNavFocus(GetID(idx));
                    }
                    idx++;
                }
                for (const auto& item : state->save_list) {
                    if (item.dir_name == dir_name) {
                        SetItemCurrentNavFocus(GetID(idx));
                        break;
                    }
                    idx++;
                }
            }
        }
    }
    EndChild();

    Separator();
    // Hints in the footer, as key chips.
    {
        const float s = GetIO().DisplaySize.y / 1080.0f;
        ImVec2 at = GetCursorScreenPos() + ImVec2{0.0f, 8.0f};
        at.x = GameStyle::KeyChip(GetWindowDrawList(), GetFont(), GetFontSize() * 0.8f, at,
                                  "LMB", "Select", s);
        if (state->enable_back.value_or(true)) {
            GameStyle::KeyChip(GetWindowDrawList(), GetFont(), GetFontSize() * 0.8f, at, "ESC",
                               "Back", s);
        }
    }
    if (state->enable_back.value_or(true)) {
        if (IsKeyPressed(ImGuiKey_Escape, false) || IsKeyPressed(ImGuiKey_E, false)) {
            result->dir_name.clear();
            Finish(ButtonId::INVALID, Result::USER_CANCELED);
            return;
        }
        constexpr auto back = "BACK";
        constexpr float pad = 7.0f;
        const auto txt_size = CalcTextSize(back);
        const auto button_size = ImVec2{
            std::max(txt_size.x, 100.0f) + pad * 2.0f,
            footerHeight - pad,
        };
        SetCursorPosX(GetContentRegionAvail().x - button_size.x);
        if (Button(back, button_size)) {
            result->dir_name.clear();
            Finish(ButtonId::INVALID, Result::USER_CANCELED);
        }
        if (IsKeyPressed(ImGuiKey_GamepadFaceRight)) {
            SetItemCurrentNavFocus();
        }
    }
}

void SaveDialogUi::DrawUser() {
    const auto& user_state = state->GetState<SaveDialogState::UserState>();
    const auto btn_type = user_state.type;

    const auto ws = GetWindowSize();

    if (!state->save_list.empty()) {
        DrawItem(0, state->save_list.front(), false);
    } else if (state->new_item) {
        DrawItem(0, *state->new_item, false);
    }

    auto has_btn = btn_type != ButtonType::NONE;
    ImVec2 btn_space;
    if (has_btn) {
        btn_space = ImVec2{0.0f, FOOTER_HEIGHT};
    }

    const auto& msg = user_state.msg;
    if (!msg.empty()) {
        const char* begin = &msg.front();
        const char* end = &msg.back() + 1;
        if (user_state.msg_type == UserMessageType::ERROR) {
            PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.0f, 0.0f, 1.0f));
            // Maybe make the text bold?
        }
        DrawCenteredText(begin, end, GetContentRegionAvail() - btn_space);
        if (user_state.msg_type == UserMessageType::ERROR) {
            PopStyleColor();
        }
    }

    if (has_btn) {
        int count = 1;
        if (btn_type == ButtonType::YESNO || btn_type == ButtonType::OKCANCEL) {
            ++count;
        }

        SetCursorPos({
            ws.x / 2.0f - BUTTON_SIZE.x / 2.0f * static_cast<float>(count),
            ws.y - FOOTER_HEIGHT + 5.0f,
        });

        BeginGroup();
        if (btn_type == ButtonType::YESNO) {
            if (Button("Yes", BUTTON_SIZE)) {
                Finish(ButtonId::YES);
            }
            SameLine();
            if (Button("No", BUTTON_SIZE)) {
                if (ElfInfo::Instance().FirmwareVer() < ElfInfo::FW_450 && !NoButtonAnswersNo()) {
                    Finish(ButtonId::INVALID, Result::USER_CANCELED);
                } else {
                    Finish(ButtonId::NO);
                }
            }
            if (first_render || IsKeyPressed(ImGuiKey_GamepadFaceRight)) {
                SetItemCurrentNavFocus();
            }
        } else {
            if (Button("OK", BUTTON_SIZE)) {
                if (btn_type == ButtonType::OK &&
                    ElfInfo::Instance().FirmwareVer() < ElfInfo::FW_450) {
                    Finish(ButtonId::INVALID, Result::USER_CANCELED);
                } else {
                    Finish(ButtonId::OK);
                }
            }
            if (first_render) {
                SetItemCurrentNavFocus();
            }
            if (btn_type == ButtonType::OKCANCEL) {
                SameLine();
                if (Button("Cancel", BUTTON_SIZE)) {
                    Finish(ButtonId::INVALID, Result::USER_CANCELED);
                }
                if (IsKeyPressed(ImGuiKey_GamepadFaceRight)) {
                    SetItemCurrentNavFocus();
                }
            }
        }
        EndGroup();
    }
}

void SaveDialogUi::DrawSystemMessage() {
    const auto& sys_state = state->GetState<SaveDialogState::SystemState>();

    if (!state->save_list.empty()) {
        DrawItem(0, state->save_list.front(), false);
    } else if (state->new_item) {
        DrawItem(0, *state->new_item, false);
    }

    const auto ws = GetWindowSize();
    const auto& msg = sys_state.msg;
    if (!msg.empty()) {
        const char* begin = &msg.front();
        const char* end = &msg.back() + 1;
        DrawCenteredText(begin, end, GetContentRegionAvail() - ImVec2{0.0f, FOOTER_HEIGHT});
    }
    int count = 1;
    if (sys_state.hide_ok) {
        --count;
    }
    if (sys_state.show_no || sys_state.show_cancel) {
        ++count;
    }

    SetCursorPos({
        ws.x / 2.0f - BUTTON_SIZE.x / 2.0f * static_cast<float>(count),
        ws.y - FOOTER_HEIGHT + 5.0f,
    });
    BeginGroup();
    if (Button(sys_state.show_no ? "Yes" : "OK", BUTTON_SIZE)) {
        if (sys_state.return_cancel && ElfInfo::Instance().FirmwareVer() < ElfInfo::FW_450) {
            Finish(ButtonId::INVALID, Result::USER_CANCELED);
        } else {
            Finish(ButtonId::YES);
        }
    }
    SameLine();
    if (sys_state.show_no) {
        if (Button("No", BUTTON_SIZE)) {
            if (ElfInfo::Instance().FirmwareVer() < ElfInfo::FW_450 && !NoButtonAnswersNo()) {
                Finish(ButtonId::INVALID, Result::USER_CANCELED);
            } else {
                Finish(ButtonId::NO);
            }
        }
    } else if (sys_state.show_cancel) {
        if (Button("Cancel", BUTTON_SIZE)) {
            Finish(ButtonId::INVALID, Result::USER_CANCELED);
        }
    }
    if (first_render || IsKeyPressed(ImGuiKey_GamepadFaceRight)) {
        SetItemCurrentNavFocus();
    }
    EndGroup();
}

void SaveDialogUi::DrawErrorCode() {
    const auto& err_state = state->GetState<SaveDialogState::ErrorCodeState>();

    if (!state->save_list.empty()) {
        DrawItem(0, state->save_list.front(), false);
    } else if (state->new_item) {
        DrawItem(0, *state->new_item, false);
    }

    const auto ws = GetWindowSize();
    const auto& msg = err_state.error_msg;
    if (!msg.empty()) {
        const char* begin = &msg.front();
        const char* end = &msg.back() + 1;
        DrawCenteredText(begin, end, GetContentRegionAvail() - ImVec2{0.0f, FOOTER_HEIGHT});
    }

    SetCursorPos({
        ws.x / 2.0f - BUTTON_SIZE.x / 2.0f,
        ws.y - FOOTER_HEIGHT + 5.0f,
    });
    if (Button("OK", BUTTON_SIZE)) {
        if (ElfInfo::Instance().FirmwareVer() < ElfInfo::FW_450) {
            Finish(ButtonId::INVALID, Result::USER_CANCELED);
        } else {
            Finish(ButtonId::OK);
        }
    }
    if (first_render) {
        SetItemCurrentNavFocus();
    }
}

void SaveDialogUi::DrawProgressBar() {
    const auto& bar_state = state->GetState<SaveDialogState::ProgressBarState>();

    const auto ws = GetWindowSize();

    if (!state->save_list.empty()) {
        DrawItem(0, state->save_list.front(), false);
    } else if (state->new_item) {
        DrawItem(0, *state->new_item, false);
    }

    const auto& msg = bar_state.msg;
    if (!msg.empty()) {
        const char* begin = &msg.front();
        const char* end = &msg.back() + 1;
        DrawCenteredText(begin, end, GetContentRegionAvail() - ImVec2{0.0f, FOOTER_HEIGHT});
    }

    SetCursorPos({
        ws.x * ((1 - PROGRESS_BAR_WIDTH) / 2.0f),
        ws.y - FOOTER_HEIGHT + 5.0f,
    });

    ProgressBar(static_cast<float>(bar_state.progress) / 100.0f,
                {PROGRESS_BAR_WIDTH * ws.x, BUTTON_SIZE.y});
}
}; // namespace Libraries::SaveData::Dialog
