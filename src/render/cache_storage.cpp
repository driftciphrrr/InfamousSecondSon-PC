// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/elf_info.h"
#include "common/io_file.h"
#include "common/polyfill_thread.h"
#include "common/thread.h"
#include "core/emulator_settings.h"

#include "render/cache_storage.h"
#include "shader_translator/shader_fixes.h"
#include "render/vulkan/vk_instance.h"
#include "render/vulkan/vk_pipeline_cache.h"

#include <miniz.h>
#include <SDL3/SDL_events.h>
#ifdef _WIN32
#include <windows.h>
#endif

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <fstream>
#include <functional>
#include <future>
#include <mutex>
#include <queue>
#include <span>

namespace {

std::mutex submit_mutex{};
u32 num_requests{};
std::condition_variable_any request_cv{};
std::queue<std::packaged_task<void()>> req_queue{};
std::mutex m_request{};

mz_zip_archive zip_ar{};
bool ar_is_read_only{true};

} // namespace

namespace Storage {

namespace {

/// A cache this large takes longer to preload than rebuilding it in game costs, so it starts over.
constexpr u64 MaxCacheSize = 2_GB;

/// The pack: "IFPK", version, file count, then for each file its name's length, the name, its
/// size, its last write time and its contents.
constexpr std::array<char, 4> PackMagic{'I', 'F', 'P', 'K'};
constexpr u32 PackVersion = 1;

void SubmitRequest(std::function<void()>&& func) {
    {
        std::scoped_lock lock{m_request};
        req_queue.emplace(std::move(func));
    }
    std::scoped_lock lk{submit_mutex};
    ++num_requests;
    request_cv.notify_one();
}

u64 DirectorySize(const std::filesystem::path& path) {
    std::error_code ec;
    u64 size{};
    for (const auto& entry : std::filesystem::directory_iterator{path, ec}) {
        if (entry.is_regular_file(ec)) {
            size += entry.file_size(ec);
        }
    }
    return size;
}

} // namespace

void ProcessIO(const std::stop_token& stoken) {
    Common::SetCurrentThreadName("InfamousSecondSon:PipelineCacheIO");

    while (!stoken.stop_requested()) {
        {
            std::unique_lock lk{submit_mutex};
            Common::CondvarWait(request_cv, lk, stoken, [&] { return num_requests; });
        }

        if (stoken.stop_requested()) {
            break;
        }

        while (num_requests) {
            std::packaged_task<void()> request{};
            {
                std::scoped_lock lock{m_request};
                if (req_queue.empty()) {
                    continue;
                }
                request = std::move(req_queue.front());
                req_queue.pop();
            }

            if (request.valid()) {
                request();
                request.get_future().wait();
            }

            --num_requests;
        }
    }
}

constexpr std::string GetBlobFileExtension(BlobType type) {
    switch (type) {
    case BlobType::ShaderMeta: {
        return "meta";
    }
    case BlobType::ShaderBinary: {
        return "spv";
    }
    case BlobType::PipelineKey: {
        return "key";
    }
    case BlobType::ShaderProfile: {
        return "bin";
    }
    default:
        UNREACHABLE();
    }
}

void DataBase::SeedPack(std::string_view serial) {
    // A first start (no pack of its own yet) begins from shader_cache\<serial>.pack next to the
    // exe, translated shaders that came with the game, instead of translating them all while
    // playing. WarmUp drops it when it was made by another build or for a GPU with other
    // features, so a mismatched one only costs the copy.
    std::error_code ec;
    if (Shader::Fixes::Enabled() != Shader::Fixes::All || std::filesystem::exists(pack_path, ec) ||
        !std::filesystem::is_empty(cache_path, ec)) {
        return;
    }
#ifdef _WIN32
    wchar_t exe[MAX_PATH];
    const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) {
        return;
    }
    const auto bundled = std::filesystem::path{exe}.parent_path() / "shader_cache" /
                         (std::string{serial} + ".pack");
    std::vector<u8> data;
    {
        const Common::FS::IOFile file{bundled, Common::FS::FileAccessMode::Read};
        if (!file.IsOpen()) {
            return;
        }
        data.resize(file.GetSize());
        if (file.ReadSpan(std::span{data}) != data.size()) {
            return;
        }
    }
    // The files are what the cache holds (ReadPack), so each is written out with the time the
    // pack has for it; the pack itself then matches them and is read in one go.
    size_t pos = 0;
    const auto take = [&](void* dst, size_t size) {
        if (pos + size > data.size()) {
            return false;
        }
        std::memcpy(dst, data.data() + pos, size);
        pos += size;
        return true;
    };
    std::array<char, 4> magic{};
    u32 version{};
    u32 count{};
    if (!take(magic.data(), magic.size()) || magic != PackMagic || !take(&version, sizeof(version)) ||
        version != PackVersion || !take(&count, sizeof(count))) {
        LOG_WARNING(Render, "Pipeline cache: {} isn't a pack of this build", bundled.string());
        return;
    }
    // Runs on the window's thread before WarmUp (thousands of files on a first start), so the
    // window keeps answering as WarmUp does.
    auto last_pump = std::chrono::steady_clock::now();
    u32 written{};
    for (u32 i = 0; i < count; ++i) {
        if (const auto now = std::chrono::steady_clock::now();
            now - last_pump >= std::chrono::milliseconds{50}) {
            last_pump = now;
            SDL_PumpEvents();
        }
        u32 name_size{};
        u64 size{};
        s64 write_time{};
        if (!take(&name_size, sizeof(name_size)) || pos + name_size > data.size()) {
            break;
        }
        const std::string name{reinterpret_cast<const char*>(data.data() + pos), name_size};
        pos += name_size;
        if (!take(&size, sizeof(size)) || !take(&write_time, sizeof(write_time)) ||
            pos + size > data.size()) {
            break;
        }
        const auto path = cache_path / name;
        {
            Common::FS::IOFile file{path, Common::FS::FileAccessMode::Write};
            if (!file.IsOpen() || file.WriteRaw<u8>(data.data() + pos, size) != size) {
                pos += size;
                continue;
            }
        }
        std::filesystem::last_write_time(
            path,
            std::filesystem::file_time_type{std::filesystem::file_time_type::duration{write_time}},
            ec);
        pos += size;
        ++written;
    }
    std::ofstream{pack_path, std::ios::binary}.write(reinterpret_cast<const char*>(data.data()),
                                                      static_cast<std::streamsize>(data.size()));
    LOG_INFO(Render, "Pipeline cache: first start, {} files from {}", written, bundled.string());
#endif
}

void DataBase::Open() {
    if (opened) {
        return;
    }

    const auto& game_info = Common::ElfInfo::Instance();

    using namespace Common::FS;
    if (EmulatorSettings.IsPipelineCacheArchived()) {
        mz_zip_zero_struct(&zip_ar);

        cache_path = GetUserPath(PathType::CacheDir) /
                     std::filesystem::path{game_info.GameSerial()}.replace_extension(".zip");

        if (!mz_zip_reader_init_file(&zip_ar, cache_path.string().c_str(),
                                     MZ_ZIP_FLAG_READ_ALLOW_WRITING) ||
            !mz_zip_validate_archive(&zip_ar, 0)) {
            LOG_INFO(Render, "Cache archive {} is not found or archive is corrupted",
                     cache_path.string().c_str());
            mz_zip_reader_end(&zip_ar);
            mz_zip_writer_init_file(&zip_ar, cache_path.string().c_str(), 0);
        }
    } else {
        cache_path = GetUserPath(PathType::CacheDir) / game_info.GameSerial();
        // Shaders translated with some float rules off are kept apart, so trying that out
        // leaves the usual cache as it is.
        if (Shader::Fixes::Enabled() != Shader::Fixes::All) {
            cache_path += fmt::format("-fixes{}", Shader::Fixes::Enabled());
            LOG_INFO(Render, "Shader fixes {} of {}: using cache {}", Shader::Fixes::Enabled(),
                     u32{Shader::Fixes::All}, cache_path.string());
        }
        if (!std::filesystem::exists(cache_path)) {
            std::filesystem::create_directories(cache_path);
        }
        pack_path = cache_path;
        pack_path += ".pack";
        SeedPack(game_info.GameSerial());
    }

    io_worker = std::jthread{ProcessIO};
    opened = true;

    std::error_code ec;
    const u64 size = EmulatorSettings.IsPipelineCacheArchived()
                         ? std::filesystem::file_size(cache_path, ec)
                         : DirectorySize(cache_path);
    if (!ec && size > MaxCacheSize) {
        LOG_INFO(Render, "Pipeline cache grew to {} MB, starting it over", size >> 20);
        Clear();
    }

    if (!EmulatorSettings.IsPipelineCacheArchived()) {
        ReadPack();
    }
}

void DataBase::ReadPack() {
    const auto start = std::chrono::steady_clock::now();
    struct PackEntry {
        u64 size;
        s64 write_time;
        const u8* data;
    };
    std::unordered_map<std::string, PackEntry> in_pack;
    {
        const Common::FS::IOFile file{pack_path, Common::FS::FileAccessMode::Read};
        if (file.IsOpen()) {
            pack_data.resize(file.GetSize());
            if (file.ReadSpan(std::span{pack_data}) != pack_data.size()) {
                pack_data.clear();
            }
        }
    }
    size_t pos = 0;
    const auto take = [&](void* dst, size_t size) {
        if (pos + size > pack_data.size()) {
            return false;
        }
        std::memcpy(dst, pack_data.data() + pos, size);
        pos += size;
        return true;
    };
    std::array<char, 4> magic{};
    u32 version{};
    u32 count{};
    bool valid = take(magic.data(), magic.size()) && magic == PackMagic &&
                 take(&version, sizeof(version)) && version == PackVersion &&
                 take(&count, sizeof(count));
    for (u32 i = 0; valid && i < count; ++i) {
        u32 name_size{};
        u64 size{};
        s64 write_time{};
        valid = take(&name_size, sizeof(name_size)) && pos + name_size <= pack_data.size();
        if (!valid) {
            break;
        }
        std::string name{reinterpret_cast<const char*>(pack_data.data() + pos), name_size};
        pos += name_size;
        valid = take(&size, sizeof(size)) && take(&write_time, sizeof(write_time)) &&
                pos + size <= pack_data.size();
        if (valid) {
            in_pack.emplace(std::move(name), PackEntry{size, write_time, pack_data.data() + pos});
            pos += size;
        }
    }
    if (!valid) {
        if (!pack_data.empty()) {
            LOG_WARNING(Render, "Pipeline cache pack {} is damaged, reading the files instead",
                        pack_path.string());
        }
        in_pack.clear();
        pack_data = {};
    }

    // The files are what the cache holds; the pack only has copies of them. A file that isn't in
    // it, or was written again since, is read itself.
    u32 num_read{};
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator{cache_path, ec}) {
        std::error_code entry_ec;
        if (!entry.is_regular_file(entry_ec)) {
            continue;
        }
        auto name = entry.path().filename().string();
        const u64 size = entry.file_size(entry_ec);
        const s64 write_time = entry.last_write_time(entry_ec).time_since_epoch().count();
        if (entry_ec) {
            continue;
        }
        const u8* data{};
        if (const auto it = in_pack.find(name);
            it != in_pack.end() && it->second.size == size && it->second.write_time == write_time) {
            data = it->second.data;
            in_pack.erase(it);
        } else {
            const Common::FS::IOFile file{entry.path(), Common::FS::FileAccessMode::Read};
            if (!file.IsOpen() || file.GetSize() != size) {
                continue;
            }
            auto buffer = std::make_unique<u8[]>(std::max<u64>(size, 1));
            if (file.ReadRaw<u8>(buffer.get(), size) != size) {
                continue;
            }
            data = buffer.get();
            loose_data.push_back(std::move(buffer));
            ++num_read;
        }
        preloaded_index.emplace(name, preloaded.size());
        preloaded.push_back({std::move(name), size, write_time, data});
    }
    pack_stale = num_read != 0 || !in_pack.empty();
    LOG_INFO(Render, "Pipeline cache: {} files read in {:.1f} s, {} of them from the pack",
             preloaded.size(),
             std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(),
             preloaded.size() - num_read);
}

void DataBase::WritePack() {
    if (pack_stale && !preloaded.empty()) {
        // What was read stays alive with the request, and the pack is written aside and then put
        // in place, so a crash or a quit halfway leaves the old one or none.
        struct Snapshot {
            std::vector<u8> pack_data;
            std::vector<std::unique_ptr<u8[]>> loose_data;
            std::vector<PreloadedFile> files;
            std::filesystem::path path;
        };
        auto snapshot = std::make_shared<Snapshot>(std::move(pack_data), std::move(loose_data),
                                                   std::move(preloaded), pack_path);
        SubmitRequest([snapshot] {
            auto temp_path = snapshot->path;
            temp_path += ".tmp";
            {
                std::ofstream file{temp_path, std::ios::binary | std::ios::trunc};
                const auto put = [&](const void* data, size_t size) {
                    file.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
                };
                const u32 count = static_cast<u32>(snapshot->files.size());
                put(PackMagic.data(), PackMagic.size());
                put(&PackVersion, sizeof(PackVersion));
                put(&count, sizeof(count));
                for (const auto& f : snapshot->files) {
                    const u32 name_size = static_cast<u32>(f.name.size());
                    put(&name_size, sizeof(name_size));
                    put(f.name.data(), f.name.size());
                    put(&f.size, sizeof(f.size));
                    put(&f.write_time, sizeof(f.write_time));
                    put(f.data, f.size);
                }
                if (!file) {
                    LOG_WARNING(Render, "Couldn't write the pipeline cache pack");
                    return;
                }
            }
            std::error_code ec;
            std::filesystem::rename(temp_path, snapshot->path, ec);
            if (ec) {
                LOG_WARNING(Render, "Couldn't save the pipeline cache pack: {}", ec.message());
                return;
            }
            LOG_INFO(Render, "Pipeline cache pack saved with {} files", snapshot->files.size());
        });
    }
    pack_data = {};
    loose_data.clear();
    preloaded.clear();
    preloaded_index.clear();
    pack_stale = false;
}

const DataBase::PreloadedFile* DataBase::FindPreloaded(const std::string& file_name) const {
    const auto it = preloaded_index.find(file_name);
    return it != preloaded_index.end() ? &preloaded[it->second] : nullptr;
}

void DataBase::Clear() {
    if (!IsOpened()) {
        return;
    }

    std::error_code ec;
    if (EmulatorSettings.IsPipelineCacheArchived()) {
        mz_zip_reader_end(&zip_ar);
        std::filesystem::remove(cache_path, ec);
        mz_zip_zero_struct(&zip_ar);
        mz_zip_writer_init_file(&zip_ar, cache_path.string().c_str(), 0);
    } else {
        for (const auto& entry : std::filesystem::directory_iterator{cache_path, ec}) {
            std::filesystem::remove(entry.path(), ec);
        }
        std::error_code pack_ec;
        std::filesystem::remove(pack_path, pack_ec);
        pack_data = {};
        loose_data.clear();
        preloaded.clear();
        preloaded_index.clear();
        pack_stale = false;
    }
    if (ec) {
        LOG_WARNING(Render, "Failed to clear the cache at {}: {}", cache_path.string(),
                    ec.message());
    }
}

void DataBase::Close() {
    if (!IsOpened()) {
        return;
    }

    io_worker.request_stop();
    io_worker.join();

    if (EmulatorSettings.IsPipelineCacheArchived()) {
        mz_zip_writer_finalize_archive(&zip_ar);
        mz_zip_writer_end(&zip_ar);
    }

    opened = false;
    LOG_INFO(Render, "Cache dumped");
}

template <typename T>
bool WriteVector(const BlobType type, std::filesystem::path&& path_, std::vector<T>&& v) {
    {
        auto request = std::packaged_task<void()>{[=]() {
            auto path{path_};
            path.replace_extension(GetBlobFileExtension(type));
            if (EmulatorSettings.IsPipelineCacheArchived()) {
                ASSERT_MSG(!ar_is_read_only,
                           "The archive is read-only. Did you forget to call `FinishPreload`?");
                if (!mz_zip_writer_add_mem(&zip_ar, path.string().c_str(), v.data(),
                                           v.size() * sizeof(T), MZ_BEST_COMPRESSION)) {
                    LOG_ERROR(Render, "Failed to add {} to the archive", path.string().c_str());
                }
            } else {
                using namespace Common::FS;
                const auto file = IOFile{path, FileAccessMode::Create};
                file.Write(v);
            }
        }};
        std::scoped_lock lock{m_request};
        req_queue.emplace(std::move(request));
    }

    std::scoped_lock lk{submit_mutex};
    ++num_requests;
    request_cv.notify_one();
    return true;
}

template <typename T>
void LoadVector(BlobType type, std::filesystem::path& path, std::vector<T>& v) {
    using namespace Common::FS;
    path.replace_extension(GetBlobFileExtension(type));
    if (EmulatorSettings.IsPipelineCacheArchived()) {
        int index{-1};
        index = mz_zip_reader_locate_file(&zip_ar, path.string().c_str(), nullptr, 0);
        if (index < 0) {
            LOG_WARNING(Render, "File {} is not found in the archive", path.string().c_str());
            return;
        }
        mz_zip_archive_file_stat stat{};
        mz_zip_reader_file_stat(&zip_ar, index, &stat);
        v.resize(stat.m_uncomp_size / sizeof(T));
        mz_zip_reader_extract_to_mem(&zip_ar, index, v.data(), stat.m_uncomp_size, 0);
    } else {
        const auto file = IOFile{path, FileAccessMode::Read};
        v.resize(file.GetSize() / sizeof(T));
        file.Read(v);
    }
}

bool DataBase::Save(BlobType type, const std::string& name, std::vector<u8>&& data) {
    if (!opened) {
        return false;
    }

    auto path = EmulatorSettings.IsPipelineCacheArchived() ? std::filesystem::path{name}
                                                           : cache_path / name;
    return WriteVector(type, std::move(path), std::move(data));
}

bool DataBase::Save(BlobType type, const std::string& name, std::vector<u32>&& data) {
    if (!opened) {
        return false;
    }

    auto path = EmulatorSettings.IsPipelineCacheArchived() ? std::filesystem::path{name}
                                                           : cache_path / name;
    return WriteVector(type, std::move(path), std::move(data));
}

void DataBase::Load(BlobType type, const std::string& name, std::vector<u8>& data) {
    if (!opened) {
        return;
    }
    if (const auto* file = FindPreloaded(name + "." + GetBlobFileExtension(type))) {
        data.assign(file->data, file->data + file->size);
        return;
    }

    auto path = EmulatorSettings.IsPipelineCacheArchived() ? std::filesystem::path{name}
                                                           : cache_path / name;
    return LoadVector(type, path, data);
}

void DataBase::Load(BlobType type, const std::string& name, std::vector<u32>& data) {
    if (!opened) {
        return;
    }
    if (const auto* file = FindPreloaded(name + "." + GetBlobFileExtension(type))) {
        data.resize(file->size / sizeof(u32));
        std::memcpy(data.data(), file->data, data.size() * sizeof(u32));
        return;
    }

    auto path = EmulatorSettings.IsPipelineCacheArchived() ? std::filesystem::path{name}
                                                           : cache_path / name;
    return LoadVector(type, path, data);
}

void DataBase::ForEachBlob(BlobType type, const std::function<void(std::vector<u8>&& data)>& func) {
    const auto& ext = GetBlobFileExtension(type);
    if (EmulatorSettings.IsPipelineCacheArchived()) {
        const auto num_files = mz_zip_reader_get_num_files(&zip_ar);
        for (int index = 0; index < num_files; ++index) {
            std::array<char, MZ_ZIP_MAX_ARCHIVE_FILENAME_SIZE> file_name{};
            file_name.fill(0);
            mz_zip_reader_get_filename(&zip_ar, index, file_name.data(), file_name.size());
            if (std::string{file_name.data()}.ends_with(ext)) {
                mz_zip_archive_file_stat stat{};
                mz_zip_reader_file_stat(&zip_ar, index, &stat);
                std::vector<u8> data(stat.m_uncomp_size);
                mz_zip_reader_extract_to_mem(&zip_ar, index, data.data(), data.size(), 0);
                func(std::move(data));
            }
        }
    } else if (!preloaded.empty()) {
        const auto suffix = "." + ext;
        for (const auto& file : preloaded) {
            if (file.name.ends_with(suffix)) {
                func(std::vector<u8>(file.data, file.data + file.size));
            }
        }
    } else {
        for (const auto& file_name : std::filesystem::directory_iterator{cache_path}) {
            if (file_name.path().extension().string().ends_with(ext)) {
                using namespace Common::FS;
                const auto& file = IOFile{file_name, FileAccessMode::Read};
                if (file.IsOpen()) {
                    std::vector<u8> data(file.GetSize());
                    file.Read(data);
                    func(std::move(data));
                }
            }
        }
    }
}

void DataBase::FinishPreload() {
    if (EmulatorSettings.IsPipelineCacheArchived()) {
        mz_zip_writer_init_from_reader(&zip_ar, cache_path.string().c_str());
        ar_is_read_only = false;
    } else {
        WritePack();
    }
}

} // namespace Storage
