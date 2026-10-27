// SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/path_util.h"
#include "common/singleton.h"
#include "common/types.h"

#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace Storage {

enum class BlobType : u32 {
    ShaderMeta,
    ShaderBinary,
    PipelineKey,
    ShaderProfile,
};

class DataBase {
public:
    static DataBase& Instance() {
        return *Common::Singleton<DataBase>::Instance();
    }

    void Open();
    void Close();
    // Drops everything cached so far, so the cache starts over empty. Call before FinishPreload.
    void Clear();
    [[nodiscard]] bool IsOpened() const {
        return opened;
    }
    void FinishPreload();

    bool Save(BlobType type, const std::string& name, std::vector<u8>&& data);
    bool Save(BlobType type, const std::string& name, std::vector<u32>&& data);

    void Load(BlobType type, const std::string& name, std::vector<u8>& data);
    void Load(BlobType type, const std::string& name, std::vector<u32>& data);

    void ForEachBlob(BlobType type, const std::function<void(std::vector<u8>&& data)>& func);

private:
    /// Reads every file of the cache for the preload: those in the pack in one go, and the ones
    /// added or changed since one by one. Opening the many thousands of small files one by one
    /// took about a minute each launch, as they were rarely still in memory by then.
    void ReadPack();

    /// On a first start, copies the pack that came with the game (shader_cache\ next to the exe).
    void SeedPack(std::string_view serial);

    /// Writes the files read for the preload to the pack, on the IO thread, if it was out of date.
    void WritePack();

    struct PreloadedFile {
        std::string name;
        u64 size;
        s64 write_time;
        /// Into pack_data, or into its own buffer for files read one by one.
        const u8* data;
    };

    /// Returns a file of the cache read for the preload, or null.
    const PreloadedFile* FindPreloaded(const std::string& file_name) const;

    std::jthread io_worker{};
    std::filesystem::path cache_path{};
    std::filesystem::path pack_path{};
    std::vector<u8> pack_data{};
    std::vector<std::unique_ptr<u8[]>> loose_data{};
    std::vector<PreloadedFile> preloaded{};
    std::unordered_map<std::string, size_t> preloaded_index{};
    bool pack_stale{};
    bool opened{};
};

} // namespace Storage
