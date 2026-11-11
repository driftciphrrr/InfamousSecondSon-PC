// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <ctime>
#include <fstream>
#include <mutex>
#include <thread>
#include <fmt/format.h>

#include "common/logging/log.h"
#include "common/path_util.h"
#include "core/checkpoints.h"
#include "core/file_format/psf.h"

namespace fs = std::filesystem;

namespace Core::Checkpoints {

namespace {

constexpr size_t MaxEntries = 80;
constexpr std::string_view Title = "CUSA00223";

std::mutex g_mutex; ///< Guards g_title_dir, snapshot and restore file work.
fs::path g_title_dir;
std::atomic<int> g_mounted{0};
std::atomic<u64> g_writes{0}; ///< Bumped by every writable unmount.
std::mutex g_wake_mutex;
std::condition_variable g_wake;
bool g_pending = false;
std::once_flag g_worker_once;

fs::path TitleDir() {
    if (g_title_dir.empty()) {
        g_title_dir = Common::FS::GetUserPath(Common::FS::PathType::UserDir) / "Saves" / Title;
    }
    return g_title_dir;
}

fs::path LibraryDir() {
    return Common::FS::GetUserPath(Common::FS::PathType::UserDir) / "Checkpoints" / Title;
}

bool IsSlot(const fs::directory_entry& e) {
    return e.is_directory() && fs::exists(e.path() / "sce_sys" / "param.sfo");
}

/// FNV-1a over every slot's files (names + bytes): equal hash = same checkpoint.
u64 HashSlots(const fs::path& dir) {
    u64 h = 1469598103934665603ull;
    const auto mix = [&h](const void* data, size_t size) {
        const auto* p = static_cast<const u8*>(data);
        for (size_t i = 0; i < size; ++i) {
            h = (h ^ p[i]) * 1099511628211ull;
        }
    };
    std::error_code ec;
    std::vector<fs::path> files;
    for (const auto& e : fs::recursive_directory_iterator(dir, ec)) {
        if (e.is_regular_file() && e.path().filename() != "label.txt" &&
            e.path().string().find("sce_backup") == std::string::npos) {
            files.push_back(e.path());
        }
    }
    std::ranges::sort(files);
    std::vector<char> buf;
    for (const auto& f : files) {
        const auto rel = fs::relative(f, dir, ec).generic_string();
        mix(rel.data(), rel.size());
        std::ifstream in(f, std::ios::binary);
        buf.assign(std::istreambuf_iterator<char>(in), {});
        mix(buf.data(), buf.size());
    }
    return h;
}

/// Subtitle of the most recently written slot.
std::string NewestLabel(const fs::path& dir) {
    std::error_code ec;
    fs::file_time_type best{};
    std::string label;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        if (!IsSlot(e)) {
            continue;
        }
        const auto sfo = e.path() / "sce_sys" / "param.sfo";
        const auto t = fs::last_write_time(sfo, ec);
        PSF psf;
        if (t >= best && psf.Open(sfo)) {
            best = t;
            label = std::string{psf.GetString("SUBTITLE").value_or("")};
        }
    }
    return label.empty() ? std::string{"Checkpoint"} : label;
}

bool CopySlots(const fs::path& from, const fs::path& to) {
    std::error_code ec;
    fs::create_directories(to, ec);
    for (const auto& e : fs::directory_iterator(from, ec)) {
        if (!IsSlot(e)) {
            continue;
        }
        // copy_file keeps last-write times on Windows, so the game's newest-save order holds.
        fs::copy(e.path(), to / e.path().filename(),
                 fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
        if (ec) {
            LOG_ERROR(Lib_SaveData, "Checkpoints: copy {} failed: {}", e.path().string(),
                      ec.message());
            return false;
        }
    }
    return true;
}

std::string NowId() {
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
    localtime_s(&tm, &t);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y%m%d-%H%M%S", &tm);
    return buf;
}

std::vector<fs::path> Entries() {
    std::vector<fs::path> list;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(LibraryDir(), ec)) {
        if (e.is_directory() && e.path().filename().string().front() != '_') {
            list.push_back(e.path());
        }
    }
    std::ranges::sort(list, std::greater{}); // ids sort by time
    return list;
}

/// Copies the title's slots into the library unless the newest entry already holds them.
/// Caller holds g_mutex.
void SnapshotLocked() {
    const fs::path title = TitleDir();
    std::error_code ec;
    if (!fs::exists(title, ec)) {
        return;
    }
    const u64 hash = HashSlots(title);
    const auto list = Entries();
    if (!list.empty() && HashSlots(list.front()) == hash) {
        return;
    }
    const fs::path tmp = LibraryDir() / "_incoming";
    fs::remove_all(tmp, ec);
    if (!CopySlots(title, tmp)) {
        fs::remove_all(tmp, ec);
        return;
    }
    const std::string label = NewestLabel(tmp);
    std::ofstream(tmp / "label.txt") << label;
    std::string id = NowId();
    while (fs::exists(LibraryDir() / id)) {
        id += "b";
    }
    fs::rename(tmp, LibraryDir() / id, ec);
    LOG_INFO(Lib_SaveData, "Checkpoints: saved {} '{}'", id, label);
    auto all = Entries();
    for (size_t i = MaxEntries; i < all.size(); ++i) {
        fs::remove_all(all[i], ec);
    }
}

void Worker() {
    for (;;) {
        {
            std::unique_lock lock{g_wake_mutex};
            g_wake.wait(lock, [] { return g_pending; });
            g_pending = false;
        }
        // Let the game finish its save (it may write several slots back to back), then copy
        // only once no mount is open and no write landed meanwhile.
        for (;;) {
            const u64 writes = g_writes.load();
            std::this_thread::sleep_for(std::chrono::seconds(2));
            if (g_mounted.load() == 0 && writes == g_writes.load()) {
                std::scoped_lock lock{g_mutex};
                SnapshotLocked();
                if (writes == g_writes.load()) {
                    break;
                }
            }
        }
    }
}

std::string WhenText(const std::string& id) {
    // YYYYMMDD-HHMMSS -> "Nov 12 18:05"
    static constexpr const char* Months[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                             "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    if (id.size() < 13) {
        return id;
    }
    const int month = std::clamp(std::atoi(id.substr(4, 2).c_str()), 1, 12);
    return fmt::format("{} {} {}:{}", Months[month - 1], std::atoi(id.substr(6, 2).c_str()),
                       id.substr(9, 2), id.substr(11, 2));
}

} // namespace

void OnMount() {
    g_mounted.fetch_add(1);
}

void OnUnmount(const fs::path& slot_dir, bool writable) {
    g_mounted.fetch_sub(1);
    if (!writable || slot_dir.parent_path().filename() != Title) {
        return;
    }
    {
        std::scoped_lock lock{g_mutex};
        g_title_dir = slot_dir.parent_path();
    }
    g_writes.fetch_add(1);
    std::call_once(g_worker_once, [] { std::thread(Worker).detach(); });
    {
        std::scoped_lock lock{g_wake_mutex};
        g_pending = true;
    }
    g_wake.notify_one();
}

std::vector<Entry> List() {
    std::scoped_lock lock{g_mutex};
    if (g_mounted.load() == 0) {
        SnapshotLocked(); // the saves already on disk count too
    }
    std::vector<Entry> out;
    for (const auto& dir : Entries()) {
        Entry e;
        e.id = dir.filename().string();
        std::ifstream in(dir / "label.txt");
        std::getline(in, e.label);
        e.when = WhenText(e.id);
        out.push_back(std::move(e));
    }
    return out;
}

std::string Restore(const std::string& id) {
    std::scoped_lock lock{g_mutex};
    const fs::path from = LibraryDir() / id;
    std::error_code ec;
    if (id.empty() || !fs::exists(from, ec)) {
        return "Checkpoint not found";
    }
    if (g_mounted.load() != 0) {
        return "The game is saving, try again";
    }
    SnapshotLocked(); // the current progress stays in the list
    const fs::path title = TitleDir();
    // Replace exactly the slots the checkpoint holds (both autosave slots), keep the rest.
    for (const auto& e : fs::directory_iterator(from, ec)) {
        if (IsSlot(e)) {
            fs::remove_all(title / e.path().filename(), ec);
        }
    }
    if (!CopySlots(from, title)) {
        return "Copy failed, see log";
    }
    LOG_INFO(Lib_SaveData, "Checkpoints: restored {}", id);
    return {};
}

} // namespace Core::Checkpoints
