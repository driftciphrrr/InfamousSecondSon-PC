// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/logging/log.h"
#include "common/singleton.h"
#include "core/device_text.h"
#include "core/file_sys/fs.h"
#include "render/texture_cache/tex_replace.h"

namespace Core::DeviceText {

namespace {

using Render::TexReplace::InputDevice;

struct Entry {
    std::string id;
    std::string pad;  ///< The game's own text.
    std::string kbm;  ///< The patch's.
    std::string xbox; ///< The game's own, worded for an Xbox pad where it names the DualShock.
    char* text = nullptr; ///< In the loaded language pack, once found.
};
std::vector<Entry> g_entries;
std::atomic<bool> g_ready{false};
std::atomic<bool> g_found{false};

u64 NameHash(std::string_view name) {
    u64 h = 0;
    for (const char c : name) {
        h = h * 101 + static_cast<u8>(std::tolower(static_cast<unsigned char>(c)));
    }
    return h;
}

/// Wording for an Xbox pad (src/sdl_window.cpp: View is the touchpad; the right stick aims the can
/// and Y shakes it). Cut or padded with spaces to the game's length.
const std::unordered_map<std::string_view, std::string_view> XboxTexts{
    {"u_brief_tilt_controller", "Aim the can with \xef\x82\x8c"},
    {"u_hint_three_powers", "Press "
     "\xef\x82\x89 to drain Smoke or Neon Sources"},
    {"u_hint_two_powers", "Press \xef\x82\x89 to drain Smoke Sources"},
    {"u_hint_vor_door", "Hold \xef\x82\x89 + \xef\x82\x8c to open the door"},
    {"u_interact_press_for_details", "Press \xef\x82\x89 for Details"},
    {"u_protip_ftp_12", "Press and hold \xef\x82\x89 when near a chimney to drain smoke."},
    {"u_spray_train_shake", "\xef\x82\x82"},
    {"u_stencil_shake", "\xef\x82\x82 Shake the Can"},
    {"u_stencil_shake_can", "\xef\x82\x82 Shake"},
    {"u_stencil_shake_controller", "\xef\x82\x82 Shake"},
    {"u_stencil_sideways", "Get Ready"},
    {"u_stencil_sideways_can", "Get the Can Ready"},
    {"u_stencil_sideways_controller", "Get the Can Ready"},
    {"u_trainer_smi_push_car", "Press and Hold \xef\x82\x89"},
    {"u_trainer_smi_push_car_alt", "Press and Hold \xef\x82\x89 to move the car"},
};

/// The rest that name it: "the Touch Pad Button [with both thumbs]" -> its glyph.
std::string XboxText(const std::string& id, const std::string& pad) {
    std::string text = pad;
    if (const auto it = XboxTexts.find(id); it != XboxTexts.end()) {
        text = it->second;
    } else {
        for (const std::string_view from :
             {std::string_view{"the Touch Pad Button with both thumbs"},
              std::string_view{"the Touch Pad Button"}, std::string_view{"Touch Pad Button"}}) {
            for (size_t at; (at = text.find(from)) != std::string::npos;) {
                text.replace(at, from.size(), "\xef\x82\x89"); // the touchpad's glyph: View
            }
        }
    }
    text.resize(pad.size(), ' ');
    return text;
}

std::vector<char> ReadFile(const std::filesystem::path& path) {
    std::ifstream in{path, std::ios::binary | std::ios::ate};
    if (!in) {
        return {};
    }
    std::vector<char> data(static_cast<size_t>(in.tellg()));
    in.seekg(0);
    in.read(data.data(), static_cast<std::streamsize>(data.size()));
    return in ? data : std::vector<char>{};
}

/// The strings of one language pack: those the patch changed, and those with Xbox wording. The
/// pack keeps "id\0text\0" pairs.
void Collect(const std::vector<char>& base, const std::vector<char>& patch) {
    const bool patched = patch.size() == base.size();
    for (size_t at = 0; at + 4 < base.size();) {
        // Ids all start with "u_" and follow a string's end.
        const auto* found = static_cast<const char*>(
            std::memchr(base.data() + at, 'u', base.size() - at - 2));
        if (!found) {
            break;
        }
        const size_t id_at = static_cast<size_t>(found - base.data());
        at = id_at + 1;
        if (found[1] != '_' || id_at == 0 || base[id_at - 1] != 0) {
            continue;
        }
        const size_t id_size = strnlen(found, base.size() - id_at);
        const size_t text_at = id_at + id_size + 1;
        if (id_size > 120 || text_at >= base.size()) {
            continue;
        }
        const std::string id(found, id_size);
        if (!std::ranges::all_of(id, [](unsigned char c) { return std::isalnum(c) || c == '_'; })) {
            continue;
        }
        const size_t text_size = strnlen(base.data() + text_at, base.size() - text_at);
        Entry entry{.id = id, .pad = std::string(base.data() + text_at, text_size)};
        at = text_at + text_size;
        entry.kbm = patched ? std::string(patch.data() + text_at, text_size) : entry.pad;
        entry.xbox = XboxText(id, entry.pad);
        if (entry.kbm != entry.pad || entry.xbox != entry.pad) {
            g_entries.push_back(std::move(entry));
        }
    }
}

} // Anonymous namespace

void Install() {
    static bool started = false;
    if (std::exchange(started, true)) {
        return;
    }
    std::thread{[] {
        auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
        using Type = Core::FileSys::MntPoints::HostPathType;
        for (const char* name : {"lang_english_text.xpps", "lang_english_text_p.xpps"}) {
            const std::string guest = std::string{"/app0/art/cache/"} + name;
            const auto base_path = mnt->GetHostPath(guest, nullptr, Type::Base);
            const auto used_path = mnt->GetHostPath(guest);
            const auto base = ReadFile(base_path);
            Collect(base, used_path == base_path ? std::vector<char>{} : ReadFile(used_path));
        }
        LOG_INFO(Core, "Device text: {} strings differ by device", g_entries.size());
        g_ready.store(true, std::memory_order_release);
    }}.detach();
}

void Find(const std::function<u64(u64)>& find) {
    if (g_found.load(std::memory_order_relaxed) || !g_ready.load(std::memory_order_acquire)) {
        return;
    }
    u32 count = 0;
    for (auto& entry : g_entries) {
        const u64 record = find(NameHash(entry.id));
        if (record == 0) {
            continue;
        }
        char* const id = *reinterpret_cast<char* const*>(record + 8);
        // Only the text this was made from: another language (or another mod) stays.
        if (!id || entry.id != id) {
            continue;
        }
        char* const text = id + entry.id.size() + 1;
        if (strnlen(text, entry.kbm.size() + 1) != entry.kbm.size() ||
            std::memcmp(text, entry.kbm.data(), entry.kbm.size()) != 0) {
            continue;
        }
        entry.text = text;
        ++count;
    }
    LOG_INFO(Core, "Device text: {} of {} strings found in the loaded text", count,
             g_entries.size());
    g_found.store(true, std::memory_order_release);
}

void Tick() {
    if (!g_found.load(std::memory_order_acquire)) {
        return;
    }
    static auto shown = InputDevice::KeyboardMouse;
    const auto device = Render::TexReplace::ActiveDevice();
    if (device == shown) {
        return;
    }
    shown = device;
    u32 count = 0;
    for (const auto& entry : g_entries) {
        if (!entry.text) {
            continue;
        }
        const std::string& text = device == InputDevice::KeyboardMouse ? entry.kbm
                                  : device == InputDevice::Xbox        ? entry.xbox
                                                                       : entry.pad;
        std::memcpy(entry.text, text.data(), text.size());
        ++count;
    }
    LOG_INFO(Core, "Device text: {} strings now for device {}", count, static_cast<int>(device));
}

} // namespace Core::DeviceText
