// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <mutex>
#include <optional>
#include <filesystem>
#include <string>
#include <unordered_set>
#include <fmt/format.h>

#include "common/io_file.h"
#include "common/logging/log.h"
#include "common/path_util.h"

/// A text trace of every draw and dispatch of a few frames, asked for with the capture hotkey
/// when RenderDoc is not loaded: shaders, render targets, blending, textures and buffers bound,
/// and draws or dispatches skipped with why. Written to log\frame_trace_<time>.txt.
namespace VideoCore::FrameTrace {

inline constexpr int TracedFrames = 3;

inline std::atomic<bool> requested{false};
inline std::atomic<bool> active{false};
inline std::mutex mutex;
inline std::string text;
inline int frames_left{};
inline int frame_index{};
inline u32 item_index{};
/// Render targets read by draws are saved as pictures once each, in the second traced frame.
inline constexpr u32 MaxImages = 80;
inline std::filesystem::path image_folder;
inline std::unordered_set<u64> dumped_images;
inline u32 images_dumped{};

inline bool Active() {
    return active.load(std::memory_order_relaxed);
}

inline void Request() {
    requested.store(true, std::memory_order_relaxed);
    LOG_INFO(Render, "Frame trace asked for, starting at the next flip");
}

template <typename... Args>
inline void Line(fmt::format_string<Args...> format, Args&&... args) {
    if (!Active()) {
        return;
    }
    std::scoped_lock lock{mutex};
    fmt::format_to(std::back_inserter(text), format, std::forward<Args>(args)...);
    text.push_back('\n');
}

/// Number for the next draw or dispatch of the trace.
inline u32 NextItem() {
    std::scoped_lock lock{mutex};
    return item_index++;
}

/// Whether a render target at this address read by the draw being traced is to be saved, and
/// the name to save it under: the draw's number, then the address.
inline std::optional<u64> ImageToDump(u64 address) {
    if (!Active()) {
        return std::nullopt;
    }
    std::scoped_lock lock{mutex};
    if (frame_index != 1 || images_dumped >= MaxImages || !dumped_images.insert(address).second) {
        return std::nullopt;
    }
    ++images_dumped;
    return (u64{item_index} << 40) | (address & 0xff'ffff'ffffull);
}

/// Called on every flip of the guest.
inline void OnFlip() {
    if (requested.exchange(false, std::memory_order_relaxed)) {
        std::scoped_lock lock{mutex};
        text.clear();
        text.reserve(8 << 20);
        frames_left = TracedFrames;
        frame_index = 0;
        item_index = 0;
        dumped_images.clear();
        images_dumped = 0;
        image_folder = Common::FS::GetUserPath(Common::FS::PathType::LogDir) /
                       fmt::format("frame_trace_images_{}",
                                   std::chrono::duration_cast<std::chrono::seconds>(
                                       std::chrono::system_clock::now().time_since_epoch())
                                       .count());
        text += "=== frame 0\n";
        active.store(true, std::memory_order_relaxed);
        return;
    }
    if (!Active()) {
        return;
    }
    std::scoped_lock lock{mutex};
    if (--frames_left > 0) {
        fmt::format_to(std::back_inserter(text), "=== frame {}\n", ++frame_index);
        return;
    }
    active.store(false, std::memory_order_relaxed);
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    const auto path = Common::FS::GetUserPath(Common::FS::PathType::LogDir) /
                      fmt::format("frame_trace_{}.txt",
                                  std::chrono::duration_cast<std::chrono::seconds>(now).count());
    Common::FS::IOFile file{path, Common::FS::FileAccessMode::Create,
                            Common::FS::FileType::TextFile};
    file.WriteString(text);
    LOG_INFO(Render, "Frame trace of {} frames, {} items written to {}, {} render targets saved",
             TracedFrames, item_index, path.string(), images_dumped);
    text.clear();
    text.shrink_to_fit();
}

} // namespace VideoCore::FrameTrace
