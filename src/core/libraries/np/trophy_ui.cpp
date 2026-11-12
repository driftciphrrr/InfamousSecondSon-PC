// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <filesystem>
#include <fstream>
#include <mutex>
#include <SDL3/SDL_init.h>
#include <cmrc/cmrc.hpp>
#include <fmt/format.h>
#include <imgui.h>
#include <imgui/imgui_std.h>
#include <queue>

#define MINIMP3_IMPLEMENTATION
#include <minimp3.h>

#include "common/logging/formatter.h"
#include "common/path_util.h"
#include "core/emulator_settings.h"
#include "core/libraries/np/trophy_ui.h"
#include "imgui/game_style.h"
#include "imgui/renderer/imgui_core.h"

CMRC_DECLARE(res);
namespace fs = std::filesystem;
using namespace ImGui;
namespace Libraries::Np::NpTrophy {

std::optional<TrophyUI> current_trophy_ui;
std::queue<TrophyInfo> trophy_queue;
std::mutex queueMtx;
std::string side = "right";
double trophy_timer;

TrophyUI::TrophyUI(const std::filesystem::path& trophyIconPath, const std::string& trophyName,
                   const std::string_view& rarity)
    : trophy_name(trophyName), trophy_type(rarity) {

    side = EmulatorSettings.GetTrophyNotificationSide();
    trophy_timer = EmulatorSettings.GetTrophyNotificationDuration();

    if (std::filesystem::exists(trophyIconPath)) {
        trophy_icon = RefCountedTexture::DecodePngFile(trophyIconPath);
    } else {
        LOG_ERROR(Lib_NpTrophy, "Couldnt load trophy icon at {}",
                  fmt::UTF(trophyIconPath.u8string()));
    }

    std::string pathString = "src/resources/";

    if (trophy_type == "P") {
        pathString += "platinum.png";
    } else if (trophy_type == "G") {
        pathString += "gold.png";
    } else if (trophy_type == "S") {
        pathString += "silver.png";
    } else if (trophy_type == "B") {
        pathString += "bronze.png";
    }

    const auto CustomTrophy_Dir = Common::FS::GetUserPath(Common::FS::PathType::CustomTrophy);
    std::string customPath;

    if (trophy_type == "P" && fs::exists(CustomTrophy_Dir / "platinum.png")) {
        customPath = (CustomTrophy_Dir / "platinum.png").string();
    } else if (trophy_type == "G" && fs::exists(CustomTrophy_Dir / "gold.png")) {
        customPath = (CustomTrophy_Dir / "gold.png").string();
    } else if (trophy_type == "S" && fs::exists(CustomTrophy_Dir / "silver.png")) {
        customPath = (CustomTrophy_Dir / "silver.png").string();
    } else if (trophy_type == "B" && fs::exists(CustomTrophy_Dir / "bronze.png")) {
        customPath = (CustomTrophy_Dir / "bronze.png").string();
    }

    std::vector<u8> imgdata;
    auto resource = cmrc::res::get_filesystem();
    if (!customPath.empty()) {
        std::ifstream file(customPath, std::ios::binary);
        if (file) {
            imgdata = std::vector<u8>(std::istreambuf_iterator<char>(file),
                                      std::istreambuf_iterator<char>());
        } else {
            LOG_ERROR(Lib_NpTrophy, "Could not open custom file for trophy in {}", customPath);
        }
    } else {
        auto file = resource.open(pathString);
        imgdata = std::vector<u8>(file.begin(), file.end());
    }

    trophy_type_icon = RefCountedTexture::DecodePngTexture(imgdata);

    AddLayer(this);

    if (SDL_WasInit(SDL_INIT_AUDIO) != 0) {
        if (!SDL_Init(SDL_INIT_AUDIO)) {
            LOG_ERROR(Lib_NpTrophy, "Unable to init SDL Audio for trophy sound: {}",
                      SDL_GetError());
            return;
        }
    }

    audioDevice = SDL_OpenAudioDevice(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, nullptr);

    // user selected Sdl Backend, use same device as Sdl main Device
    if (EmulatorSettings.GetAudioBackend() == 0) {
        if (EmulatorSettings.GetSDLMainOutputDevice() != "Default Device") {
            int count;
            SDL_AudioDeviceID* devices = SDL_GetAudioPlaybackDevices(&count);

            for (int i = 0; i < count; i++) {
                std::string name = SDL_GetAudioDeviceName(devices[i]);
                if (name == EmulatorSettings.GetSDLMainOutputDevice()) {
                    audioDevice = SDL_OpenAudioDevice(devices[i], NULL);
                }
            }
        }

        // user selected OpenAl Backend, use same device as OpenAl main Device
    } else if (EmulatorSettings.GetAudioBackend() == 1) {
        if (EmulatorSettings.GetOpenALMainOutputDevice() != "Default Device") {
            int count;
            SDL_AudioDeviceID* devices = SDL_GetAudioPlaybackDevices(&count);

            for (int i = 0; i < count; i++) {
                std::string name = SDL_GetAudioDeviceName(devices[i]);
                // Device names are the same for openAl/Sdl, just with an added prefix
                name.erase(0, 15);
                if (name == EmulatorSettings.GetOpenALMainOutputDevice()) {
                    audioDevice = SDL_OpenAudioDevice(devices[i], NULL);
                }
            }
        }
    }

    if (audioDevice == 0) {
        LOG_ERROR(Lib_NpTrophy, "Unable to open audio device for trophy sound playback: {}",
                  SDL_GetError());
        return;
    }

    const auto musicPathMp3 = CustomTrophy_Dir / "trophy.mp3";
    const auto musicPathWav = CustomTrophy_Dir / "trophy.wav";
    std::vector<unsigned char> sound_data;

    if (std::filesystem::exists(musicPathMp3)) {
        std::ifstream file(musicPathMp3, std::ios::binary);
        sound_data = std::vector<unsigned char>((std::istreambuf_iterator<char>(file)),
                                                std::istreambuf_iterator<char>());
        file.close();
        PlayMp3(sound_data);
    } else if (std::filesystem::exists(musicPathWav)) {
        std::ifstream file(musicPathWav, std::ios::binary);
        sound_data = std::vector<unsigned char>((std::istreambuf_iterator<char>(file)),
                                                std::istreambuf_iterator<char>());
        file.close();
        PlayWav(sound_data);
    } else {
        auto soundFile = resource.open("src/resources/trophy.wav");
        sound_data = std::vector<unsigned char>(soundFile.begin(), soundFile.end());
        PlayWav(sound_data);
    }
}

TrophyUI::~TrophyUI() {
    if (stream) {
        SDL_DestroyAudioStream(stream);
    }

    // if emulator is not using sdl audio backend
    if (EmulatorSettings.GetAudioBackend() != 0) {
        SDL_CloseAudioDevice(audioDevice);
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
    }

    Finish();
}

void TrophyUI::Finish() {
    RemoveLayer(this);
}

void TrophyUI::Draw() {
    const float dt = GetIO().DeltaTime;
    trophy_timer -= dt;
    shown_for += dt;

    // The game's style (ImGui::GameStyle::Toast): the trophy's picture with its grade on the
    // corner, "TROPHY UNLOCKED" in gold and its name under it.
    using ImGui::GameStyle::ToastPlace;
    const ToastPlace place = side == "left"     ? ToastPlace::TopLeft
                             : side == "top"    ? ToastPlace::TopCenter
                             : side == "bottom" ? ToastPlace::BottomCenter
                                                : ToastPlace::TopRight;
    const auto picture = trophy_icon ? trophy_icon.GetTexture() : trophy_type_icon.GetTexture();
    const ImTextureID badge = trophy_icon && trophy_type_icon
                                  ? trophy_type_icon.GetTexture().im_id
                                  : ImTextureID{};
    const char* grade = trophy_type == "P"   ? "PLATINUM TROPHY"
                        : trophy_type == "G" ? "GOLD TROPHY"
                        : trophy_type == "S" ? "SILVER TROPHY"
                                             : "TROPHY UNLOCKED";
    ImGui::GameStyle::Toast(ImGui::Core::GetGameMenuFont(), place, shown_for,
                            static_cast<float>(trophy_timer), picture.im_id, 1.0f, badge, grade,
                            trophy_name);

    if (trophy_timer <= 0) {
        std::lock_guard<std::mutex> lock(queueMtx);
        if (!trophy_queue.empty()) {
            TrophyInfo next_trophy = trophy_queue.front();
            trophy_queue.pop();
            current_trophy_ui.emplace(next_trophy.trophy_icon_path, next_trophy.trophy_name,
                                      next_trophy.trophy_type);
        } else {
            current_trophy_ui.reset();
        }
    }
}

void TrophyUI::PlayMp3(std::vector<unsigned char> mp3Data) {
    mp3dec_t mp3d;
    mp3dec_frame_info_t info;
    std::vector<short> pcm(MINIMP3_MAX_SAMPLES_PER_FRAME);
    mp3dec_init(&mp3d);

    // always s16 when decoded by minimp3, channels/frequency changed later on as necessary
    SDL_AudioSpec spec = {SDL_AUDIO_S16, 2, 44100};
    bool specInfoSet = false;

    stream = SDL_CreateAudioStream(&spec, &spec);
    SDL_BindAudioStream(audioDevice, stream);

    // make this louder than game stream
    SDL_SetAudioStreamGain(stream,
                           static_cast<float>(EmulatorSettings.GetVolumeSlider() * 0.01f * 1.2f));
    unsigned char* buffer_ptr = mp3Data.data();
    size_t remaining_size = mp3Data.size();

    while (remaining_size > 0) {
        int samples = mp3dec_decode_frame(&mp3d, buffer_ptr, remaining_size, pcm.data(), &info);
        if (samples > 0) {
            if (!specInfoSet && info.hz > 0 && info.channels > 0) {
                spec = {SDL_AUDIO_S16, info.channels, info.hz};
                SDL_SetAudioStreamFormat(stream, &spec, &spec);
                specInfoSet = true;
            }

            SDL_PutAudioStreamData(stream, pcm.data(), samples * 2 * sizeof(short));
            buffer_ptr += info.frame_bytes;
            remaining_size -= info.frame_bytes;
        } else {
            break;
        }
    }
}

void TrophyUI::PlayWav(std::vector<unsigned char> wavData) {
    SDL_AudioSpec spec;
    Uint8* audioBuf = nullptr;
    Uint32 audioLen = 0;

    SDL_IOStream* io = SDL_IOFromConstMem(wavData.data(), wavData.size());
    if (!SDL_LoadWAV_IO(io, true, &spec, &audioBuf, &audioLen)) {
        LOG_ERROR(Lib_NpTrophy, "Unable to load trophy wave file data: {}", SDL_GetError());
        return;
    }

    SDL_AudioStream* stream = SDL_CreateAudioStream(&spec, &spec);
    SDL_BindAudioStream(audioDevice, stream);

    // make this louder than game stream
    SDL_SetAudioStreamGain(stream,
                           static_cast<float>(EmulatorSettings.GetVolumeSlider() * 0.01f * 1.2f));
    SDL_PutAudioStreamData(stream, audioBuf, audioLen);
    SDL_free(audioBuf);
}

void AddTrophyToQueue(const std::filesystem::path& trophyIconPath, const std::string& trophyName,
                      const std::string_view& rarity) {
    std::lock_guard<std::mutex> lock(queueMtx);

    if (EmulatorSettings.IsTrophyPopupDisabled()) {
        return;
    } else if (current_trophy_ui.has_value()) {
        current_trophy_ui.reset();
    }

    TrophyInfo new_trophy;
    new_trophy.trophy_icon_path = trophyIconPath;
    new_trophy.trophy_name = trophyName;
    new_trophy.trophy_type = rarity;
    trophy_queue.push(new_trophy);

    if (!current_trophy_ui.has_value()) {
        TrophyInfo next_trophy = trophy_queue.front();
        trophy_queue.pop();
        current_trophy_ui.emplace(next_trophy.trophy_icon_path, next_trophy.trophy_name,
                                  next_trophy.trophy_type);
    }
}

} // namespace Libraries::Np::NpTrophy
