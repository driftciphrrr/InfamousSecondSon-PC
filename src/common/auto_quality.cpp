// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#include <charconv>
#include <fstream>
#include <mutex>
#include <string_view>

#include "common/auto_quality.h"
#include "common/path_util.h"

namespace Common::AutoQuality {

namespace {

/// Gameplay frames between saves (~30 s at 45 fps), so a crash loses little.
constexpr u64 SaveEvery = 1350;

std::mutex mutex;
std::optional<Record> session;
u64 unsaved = 0;

std::filesystem::path FilePath() {
    return Common::FS::GetUserPath(Common::FS::PathType::SystemDir) / "auto_quality.ini";
}

void Save(const Record& record) {
    std::ofstream file{FilePath()};
    if (!file) {
        return;
    }
    file << "; Written by the game for quality = auto; delete to start over.\n"
         << "gpu = " << record.gpu << '\n'
         << "level = " << record.level << '\n'
         << "ceiling = " << record.ceiling << '\n'
         << "moved = " << record.moved << '\n'
         << "frames = " << record.frames << '\n'
         << "bound_frames = " << record.bound_frames << '\n'
         << "load_sum = " << record.load_sum << '\n';
}

template <typename T>
void Parse(std::string_view text, T& out) {
    T value{};
    if (std::from_chars(text.data(), text.data() + text.size(), value).ec == std::errc{}) {
        out = value;
    }
}

} // Anonymous namespace

std::optional<Record> Load() {
    std::ifstream file{FilePath()};
    if (!file) {
        return std::nullopt;
    }
    Record record;
    std::string line;
    while (std::getline(file, line)) {
        const auto equals = line.find(" = ");
        if (line.empty() || line.front() == ';' || equals == std::string::npos) {
            continue;
        }
        const std::string_view key{line.data(), equals};
        const std::string_view value{line.data() + equals + 3, line.size() - equals - 3};
        if (key == "gpu") {
            record.gpu = std::string{value};
        } else if (key == "level") {
            Parse(value, record.level);
        } else if (key == "ceiling") {
            Parse(value, record.ceiling);
        } else if (key == "moved") {
            Parse(value, record.moved);
        } else if (key == "frames") {
            Parse(value, record.frames);
        } else if (key == "bound_frames") {
            Parse(value, record.bound_frames);
        } else if (key == "load_sum") {
            Parse(value, record.load_sum);
        }
    }
    if (record.gpu.empty() || record.level < Lowest || record.level > High) {
        return std::nullopt;
    }
    return record;
}

void StartSession(const Record& record) {
    std::scoped_lock lock{mutex};
    session = record;
    session->frames = 0;
    session->bound_frames = 0;
    session->load_sum = 0;
    unsaved = 0;
    Save(*session);
}

void AddFrame(bool gpu_bound, double gpu_load) {
    std::scoped_lock lock{mutex};
    if (!session) {
        return;
    }
    ++session->frames;
    session->bound_frames += gpu_bound ? 1 : 0;
    session->load_sum += gpu_load;
    if (++unsaved >= SaveEvery) {
        unsaved = 0;
        Save(*session);
    }
}

} // namespace Common::AutoQuality
