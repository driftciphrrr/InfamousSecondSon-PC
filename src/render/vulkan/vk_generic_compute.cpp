// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// The game's compute shaders, translated and built before it starts (see GenericCompute).
//
// A compute shader met in game used to stop the game while the driver built its pipeline,
// 50-250 ms each on NVIDIA and a dozen at once with a new effect, and every update of the
// recompiler made all of them new again. Waiting can't be avoided by skipping the dispatches:
// GPU particles are emitted and kept by them, and skipped ones are lost for good.
//
// The game files hold every compute shader with the registers it runs with: the code sits in
// the .xpps archives after a CsShader header (PGM_RSRC1/2 and the thread group size), whose
// program offset points at it. What the recompiler otherwise takes from the dispatch, the V#s of
// the buffers, only changes buffer strides in these shaders, and those are read from the V# when
// the shader runs (Info::generic_buffers). So one translation serves every dispatch and all of
// them can be made up front: on the first launch from the game files (a minute or two), on later
// ones from the store written then, with the driver's pipeline cache making the builds quick.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <fstream>
#include <functional>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <SDL3/SDL_events.h>
#include <SDL3/SDL_video.h>

#include "common/assert.h"
#include "common/elf_info.h"
#include "common/path_util.h"
#include "common/serdes.h"
#include "common/thread.h"
#include "shader_translator/backend/spirv/emit_spirv.h"
#include "shader_translator/info.h"
#include "shader_translator/recompiler.h"
#include "render/amdgpu/regs_shader.h"
#include "render/vulkan/vk_instance.h"
#include "render/vulkan/vk_pipeline_cache.h"
#include "render/vulkan/vk_pipeline_serialization.h"
#include "render/vulkan/vk_shader_util.h"

namespace Render::Vk {

namespace {

constexpr u32 IndexMagic = 0x49534347; // "GCSI"
constexpr u32 IndexVersion = 1;
constexpr u32 StoreMagic = 0x53534347; // "GCSS"
constexpr u32 StoreVersion = 9; // 9: v_cvt_pkrtz clamps finite only
constexpr std::string_view IndexFileName = "generic_compute_index.bin";
constexpr std::string_view StoreFileName = "generic_compute.bin";
constexpr std::string_view UsedFileName = "generic_compute_used.txt";
/// Keeps the pipeline keys of generic shaders apart from those of their permutations.
constexpr u64 GenericKeySalt = 0x47454e4552494300ULL;
/// BinaryInfo::type of compute shaders.
constexpr u32 ComputeShaderType = 4;
constexpr u32 SEndPgm = 0xBF810000;
/// Video memory from which all of them are built (about 200 MB).
constexpr u64 MinAheadMemory = 6ull << 30;

/// An archive of the game files, to tell when they changed.
struct ArchiveFile {
    std::string path; // relative to the game folder
    u64 size{};
    s64 write_time{};
};

/// A compute shader found in the archives.
struct IndexedShader {
    u64 hash;
    u64 code_offset;
    u32 file;
    u32 code_dwords;
    u32 rsrc1;
    u32 rsrc2;
    u16 num_threads[3];
    u16 pad;
};
static_assert(std::is_trivially_copyable_v<IndexedShader>);

std::vector<ArchiveFile> ListArchives(const std::filesystem::path& game_folder) {
    std::vector<ArchiveFile> files;
    std::error_code ec;
    for (auto it = std::filesystem::recursive_directory_iterator{game_folder, ec};
         !ec && it != std::filesystem::recursive_directory_iterator{}; it.increment(ec)) {
        if (!it->is_regular_file(ec)) {
            continue;
        }
        auto ext = it->path().extension().string();
        std::ranges::transform(ext, ext.begin(), [](char c) { return char(std::tolower(c)); });
        if (ext != ".xpps") {
            continue;
        }
        ArchiveFile file;
        file.path = Common::FS::PathToUTF8String(std::filesystem::relative(it->path(), game_folder));
        file.size = it->file_size(ec);
        file.write_time = it->last_write_time(ec).time_since_epoch().count();
        files.push_back(std::move(file));
    }
    std::ranges::sort(files, {}, &ArchiveFile::path);
    return files;
}

u64 Fingerprint(const std::vector<ArchiveFile>& files) {
    std::string all;
    for (const auto& file : files) {
        all += fmt::format("{}|{}|{};", file.path, file.size, file.write_time);
    }
    return std::hash<std::string>{}(all);
}

/// Finds the compute shaders of one archive and the registers in their CsShader headers.
void ScanArchive(std::span<const u8> data, u32 file_index, std::vector<IndexedShader>& out,
                 std::unordered_map<u64, size_t>& found) {
    const auto load32 = [&](u64 offset) {
        u32 value;
        std::memcpy(&value, data.data() + offset, sizeof(value));
        return value;
    };

    // Code starts of the compute shaders, from their BinaryInfo: the code ends with s_endpgm
    // a little before it and is `length` bytes long.
    struct CodeStart {
        u64 hash;
        u32 length;
    };
    std::unordered_map<u64, CodeStart> starts;
    std::vector<u64> start_list;
    static constexpr std::array<u8, 7> signature = {'O', 'r', 'b', 'S', 'h', 'd', 'r'};
    const std::boyer_moore_horspool_searcher searcher(signature.begin(), signature.end());
    for (auto it = data.begin();;) {
        const auto match = std::search(it, data.end(), searcher);
        if (match == data.end()) {
            break;
        }
        it = match + signature.size();
        const u64 pos = std::distance(data.begin(), match);
        if (pos + 28 > data.size()) {
            continue;
        }
        const u32 bits = load32(pos + 8);
        const u32 type = (bits >> 2) & 0xF;
        const u32 length = bits >> 8;
        if (type != ComputeShaderType || length == 0 || (length & 3) || length > pos) {
            continue;
        }
        u64 hash;
        std::memcpy(&hash, data.data() + pos + 16, sizeof(hash));
        // The last s_endpgm before the BinaryInfo ends the code, which is dword aligned with it.
        const u64 search_begin = pos > 0x1000 ? pos - 0x1000 : 0;
        u64 end_pgm = 0;
        bool has_end = false;
        for (u64 at = pos - 4; at >= search_begin; at -= 4) {
            if (load32(at) == SEndPgm) {
                end_pgm = at;
                has_end = true;
                break;
            }
            if (at < 4) {
                break;
            }
        }
        if (!has_end || end_pgm + 4 < length) {
            continue;
        }
        const u64 start = end_pgm + 4 - length;
        if (starts.try_emplace(start, CodeStart{hash, length}).second) {
            start_list.push_back(start);
        }
    }
    if (starts.empty()) {
        return;
    }
    std::ranges::sort(start_list);

    // CsShader headers: [pgm_lo, pgm_hi = 0, rsrc1, rsrc2, threads x, y, z]. pgm_lo is the code's
    // offset from a base of the archive's own, the same for all of its headers.
    struct Header {
        u32 pgm_lo, rsrc1, rsrc2, nx, ny, nz;
    };
    std::vector<Header> headers;
    for (u64 off = 0; off + 28 <= data.size(); off += 4) {
        const u32 nz = load32(off + 24);
        if (nz - 1 >= 64) {
            continue;
        }
        const u32 ny = load32(off + 20);
        const u32 nx = load32(off + 16);
        if (ny - 1 >= 1024 || nx - 1 >= 1024 || nx * ny * nz > 1024) {
            continue;
        }
        if (load32(off + 4) != 0) {
            continue;
        }
        const u32 rsrc1 = load32(off + 8);
        const u32 pgm_lo = load32(off);
        if (rsrc1 == 0 || (rsrc1 >> 24) != 0 || pgm_lo == 0 || (pgm_lo & 0xF) != 0) {
            continue;
        }
        headers.push_back({pgm_lo, rsrc1, load32(off + 12), nx, ny, nz});
    }
    if (headers.empty()) {
        return;
    }
    std::unordered_map<s64, u32> bases;
    for (size_t i = 0; i < std::min<size_t>(headers.size(), 400); ++i) {
        const u64 lo = headers[i].pgm_lo;
        const auto k = std::ranges::lower_bound(start_list, lo) - start_list.begin();
        const auto first = std::max<s64>(0, k - 64);
        const auto last = std::min<s64>(start_list.size(), k + 4096);
        for (auto j = first; j < last; ++j) {
            ++bases[s64(start_list[j]) - s64(lo)];
        }
    }
    const auto best = std::ranges::max_element(
        bases, [](const auto& a, const auto& b) { return a.second < b.second; });
    const s64 base = best->first;
    for (const auto& header : headers) {
        const auto it = starts.find(u64(s64(header.pgm_lo) + base));
        if (it == starts.end() || found.contains(it->second.hash)) {
            continue;
        }
        found.emplace(it->second.hash, out.size());
        out.push_back({
            .hash = it->second.hash,
            .code_offset = it->first,
            .file = file_index,
            .code_dwords = it->second.length / 4,
            .rsrc1 = header.rsrc1,
            .rsrc2 = header.rsrc2,
            .num_threads = {u16(header.nx), u16(header.ny), u16(header.nz)},
        });
    }
}

template <typename T>
void WritePod(std::ofstream& out, const T& value) {
    out.write(reinterpret_cast<const char*>(&value), sizeof(value));
}

template <typename T>
bool ReadPod(std::ifstream& in, T& value) {
    return bool(in.read(reinterpret_cast<char*>(&value), sizeof(value)));
}

void WriteString(std::ofstream& out, std::string_view s) {
    WritePod(out, u32(s.size()));
    out.write(s.data(), s.size());
}

bool ReadString(std::ifstream& in, std::string& s) {
    u32 size{};
    if (!ReadPod(in, size) || size > (1u << 20)) {
        return false;
    }
    s.resize(size);
    return bool(in.read(s.data(), size));
}

bool LoadIndex(const std::filesystem::path& path, u64 fingerprint,
               std::vector<IndexedShader>& shaders) {
    std::ifstream in{path, std::ios::binary};
    u32 magic{}, version{};
    u64 stored_fingerprint{};
    u64 count{};
    if (!ReadPod(in, magic) || magic != IndexMagic || !ReadPod(in, version) ||
        version != IndexVersion || !ReadPod(in, stored_fingerprint) ||
        stored_fingerprint != fingerprint || !ReadPod(in, count) || count > (1u << 20)) {
        return false;
    }
    shaders.resize(count);
    return bool(in.read(reinterpret_cast<char*>(shaders.data()), count * sizeof(IndexedShader)));
}

void SaveIndex(const std::filesystem::path& path, u64 fingerprint,
               const std::vector<IndexedShader>& shaders) {
    std::ofstream out{path, std::ios::binary | std::ios::trunc};
    WritePod(out, IndexMagic);
    WritePod(out, IndexVersion);
    WritePod(out, fingerprint);
    WritePod(out, u64(shaders.size()));
    out.write(reinterpret_cast<const char*>(shaders.data()), shaders.size() * sizeof(IndexedShader));
}

/// Shows progress in the window's title while the game hasn't started yet.
class TitleProgress {
public:
    TitleProgress() {
        int count = 0;
        if (SDL_Window** windows = SDL_GetWindows(&count)) {
            if (count > 0) {
                window = windows[0];
                if (const char* title = SDL_GetWindowTitle(window)) {
                    original = title;
                }
            }
            SDL_free(windows);
        }
    }
    ~TitleProgress() {
        if (window) {
            SDL_SetWindowTitle(window, original.c_str());
        }
    }
    void Show(const std::string& text) {
        if (window) {
            SDL_SetWindowTitle(window, text.c_str());
        }
    }

private:
    SDL_Window* window{};
    std::string original;
};

/// Runs `work(i)` for i in [0, count) on worker threads, keeping the window answering and
/// showing progress meanwhile.
void RunParallel(size_t count, std::string_view what,
                 const std::function<void(size_t)>& work) {
    TitleProgress title;
    std::atomic<size_t> next{0};
    std::atomic<size_t> done{0};
    const u32 num_threads = std::max(2u, std::thread::hardware_concurrency()) - 1;
    std::vector<std::jthread> threads;
    for (u32 t = 0; t < num_threads; ++t) {
        threads.emplace_back([&] {
            Common::SetCurrentThreadName("InfamousSecondSon:ShaderPrep");
            for (size_t i; (i = next.fetch_add(1)) < count;) {
                try {
                    work(i);
                } catch (...) {
                    // Whatever failed is left to the usual way in game.
                    Common::SetAssertThrows(false);
                }
                done.fetch_add(1);
            }
        });
    }
    auto last_title = std::chrono::steady_clock::time_point{};
    while (done.load() < count) {
        SDL_PumpEvents();
        const auto now = std::chrono::steady_clock::now();
        if (now - last_title >= std::chrono::milliseconds{250}) {
            last_title = now;
            title.Show(fmt::format("inFAMOUS Second Son - {} {} / {}", what, done.load(), count));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{30});
    }
}

} // Anonymous namespace

void PipelineCache::PrepareGenericCompute() {
    if (const char* env = std::getenv("INFAMOUS_GENERIC_COMPUTE"); env && env[0] == '0') {
        LOG_INFO(Render_Vulkan, "Generic compute shaders are off (INFAMOUS_GENERIC_COMPUTE=0)");
        return;
    }
    if (!async_translate || skip_must_run) {
        return;
    }
    const auto& game_folder = Common::ElfInfo::Instance().GetGameFolder();
    std::error_code ec;
    if (game_folder.empty() || !std::filesystem::is_directory(game_folder, ec)) {
        return;
    }
    const auto start_time = std::chrono::steady_clock::now();
    const auto shader_dir = Common::FS::GetUserPath(Common::FS::PathType::ShaderDir);
    const auto archives = ListArchives(game_folder);
    if (archives.empty()) {
        return;
    }
    const u64 fingerprint = Fingerprint(archives);
    const std::string revision{PipelineCacheRevision()};
    std::vector<u8> profile_bytes(sizeof(profile));
    std::memcpy(profile_bytes.data(), &profile, sizeof(profile));
    const auto device = instance.GetDevice();

    struct Built {
        std::unique_ptr<GenericCompute> generic;
        std::unique_ptr<ComputePipeline> pipeline;
        std::vector<u8> info_blob;
        std::vector<u32> spv;
        u64 hash{};
        char reject_reason{};
    };
    std::vector<Built> built;

    // Builds the pipeline of a generic shader; the module goes once the pipeline has it.
    const auto build_pipeline = [&](Built& b) {
        b.generic->key = ComputePipelineKey{b.generic->hash ^ GenericKeySalt};
        // Ours in its place where we have one; the store keeps the translation.
        const auto native = GetGameShader(b.generic->hash, Shader::HwStage::Compute, b.spv);
        b.generic->module =
            CompileSPV(native ? std::span<const u32>{*native} : std::span<const u32>{b.spv}, device);
        ComputePipeline::SerializationSupport sdata{};
        b.pipeline = std::make_unique<ComputePipeline>(instance, scheduler, desc_heap, profile,
                                                       *pipeline_cache, b.generic->key,
                                                       b.generic->info, b.generic->module, sdata,
                                                       true, nullptr);
        device.destroyShaderModule(b.generic->module);
        b.generic->module = vk::ShaderModule{};
    };

    // From the store of an earlier launch, if the game files, recompiler and GPU are the same.
    const auto store_path = shader_dir / StoreFileName;
    generic_store_path = store_path;
    generic_used_path = shader_dir / UsedFileName;
    // The shaders of earlier sessions; without the list (the first launch) all of them are built,
    // which puts them in the driver's cache, from where the others take about a millisecond each
    // when first used.
    std::unordered_set<u64> used;
    {
        std::ifstream in{generic_used_path};
        for (std::string line; std::getline(in, line);) {
            used.insert(std::strtoull(line.c_str(), nullptr, 16));
        }
    }
    const char* all_env = std::getenv("INFAMOUS_GENERIC_COMPUTE_ALL");
    // Without the driver's cache each would take much longer: all are built, which fills it.
    const bool only_used =
        !used.empty() && driver_cache_saved_size != 0 && !(all_env && all_env[0] == '1');
    bool loaded = false;
    {
        std::ifstream in{store_path, std::ios::binary};
        u32 magic{}, version{};
        u64 stored_fingerprint{}, count{};
        std::string stored_revision, stored_profile;
        if (ReadPod(in, magic) && magic == StoreMagic && ReadPod(in, version) &&
            version == StoreVersion && ReadString(in, stored_revision) &&
            stored_revision == revision && ReadString(in, stored_profile) &&
            stored_profile.size() == profile_bytes.size() &&
            std::memcmp(stored_profile.data(), profile_bytes.data(), profile_bytes.size()) == 0 &&
            ReadPod(in, stored_fingerprint) && stored_fingerprint == fingerprint &&
            ReadPod(in, count) && count < (1u << 20)) {
            built.resize(count);
            bool ok = true;
            for (auto& b : built) {
                b.generic = std::make_unique<GenericCompute>();
                u32 info_size{}, spv_words{};
                if (!ReadPod(in, b.generic->hash) || !ReadPod(in, b.generic->runtime_info) ||
                    !ReadPod(in, b.generic->format_loads) ||
                    !ReadPod(in, b.generic->format_stores) || !ReadPod(in, info_size) ||
                    info_size > (64u << 20)) {
                    ok = false;
                    break;
                }
                b.info_blob.resize(info_size);
                if (!in.read(reinterpret_cast<char*>(b.info_blob.data()), info_size) ||
                    !ReadPod(in, spv_words) || spv_words > (64u << 20)) {
                    ok = false;
                    break;
                }
                b.generic->noted = used.contains(b.generic->hash);
                if (only_used && !b.generic->noted) {
                    b.generic->spv_offset = static_cast<u64>(in.tellg());
                    b.generic->spv_words = spv_words;
                    in.seekg(spv_words * sizeof(u32), std::ios::cur);
                    continue;
                }
                b.spv.resize(spv_words);
                if (!in.read(reinterpret_cast<char*>(b.spv.data()), spv_words * sizeof(u32))) {
                    ok = false;
                    break;
                }
            }
            if (ok) {
                RunParallel(built.size(), "loading shaders", [&](size_t i) {
                    auto& b = built[i];
                    Common::SetAssertThrows(true);
                    try {
                        Serialization::Archive ar{std::vector<u8>(b.info_blob)};
                        b.generic->info.Deserialize(ar);
                        if (b.generic->spv_words == 0) {
                            build_pipeline(b);
                        } else {
                            b.generic->key = ComputePipelineKey{b.generic->hash ^ GenericKeySalt};
                        }
                    } catch (const Common::AssertFailure&) {
                        b.pipeline.reset();
                        b.generic->spv_words = 0;
                    }
                    Common::SetAssertThrows(false);
                });
                loaded = true;
            } else {
                built.clear();
            }
        }
    }

    u32 rejected = 0;
    u32 failed = 0;
    if (!loaded) {
        // The game's compute shaders: from the index of an earlier launch, or found in the files.
        std::vector<IndexedShader> shaders;
        const auto index_path = shader_dir / IndexFileName;
        if (!LoadIndex(index_path, fingerprint, shaders)) {
            shaders.clear();
            std::unordered_map<u64, size_t> found;
            TitleProgress title;
            std::vector<u8> data;
            for (u32 i = 0; i < archives.size(); ++i) {
                SDL_PumpEvents();
                title.Show(fmt::format("inFAMOUS Second Son - finding shaders in the game files "
                                       "{} / {}",
                                       i + 1, archives.size()));
                std::ifstream file{game_folder / archives[i].path, std::ios::binary};
                data.resize(archives[i].size);
                if (!file.read(reinterpret_cast<char*>(data.data()), data.size())) {
                    continue;
                }
                ScanArchive(data, i, shaders, found);
            }
            SaveIndex(index_path, fingerprint, shaders);
            LOG_INFO(Render_Vulkan, "Found {} compute shaders in {} game archives", shaders.size(),
                     archives.size());
        }

        built.resize(shaders.size());
        std::atomic<u32> num_rejected{0};
        std::atomic<u32> num_failed{0};
        std::atomic<u32> num_images{0};
        std::atomic<u32> num_dma{0};
        static constexpr std::array<u32, Shader::ShaderParams::NumShaderUserData> NoUserData{};
        RunParallel(shaders.size(), "preparing shaders (first launch only)", [&](size_t i) {
            const auto& shader = shaders[i];
            auto& b = built[i];
            b.hash = shader.hash;
            std::vector<u32> code(shader.code_dwords);
            {
                std::ifstream file{game_folder / archives[shader.file].path, std::ios::binary};
                file.seekg(static_cast<std::streamoff>(shader.code_offset));
                if (!file.read(reinterpret_cast<char*>(code.data()), code.size() * sizeof(u32))) {
                    num_failed.fetch_add(1);
                    return;
                }
            }
            AmdGpu::ComputeProgram cs{};
            const u64 settings = (u64{shader.rsrc2} << 32) | shader.rsrc1;
            static_assert(sizeof(cs.settings) == sizeof(settings));
            std::memcpy(&cs.settings, &settings, sizeof(settings));
            cs.num_thread_x.full = shader.num_threads[0];
            cs.num_thread_y.full = shader.num_threads[1];
            cs.num_thread_z.full = shader.num_threads[2];

            b.generic = std::make_unique<GenericCompute>();
            auto& generic = *b.generic;
            generic.hash = shader.hash;
            generic.runtime_info.Initialize(Shader::HwStage::Compute, Shader::SwStage::Compute);
            FillComputeRuntimeInfo(generic.runtime_info, cs);
            const Shader::ShaderParams params = {
                .user_data = NoUserData,
                .code = code,
                .hash = shader.hash,
            };
            generic.info = Shader::Info(Shader::HwStage::Compute, Shader::SwStage::Compute, params);
            generic.info.generic_buffers = true;

            thread_local Shader::Pools thread_pools;
            Common::SetAssertThrows(true);
            try {
                auto runtime_info = generic.runtime_info;
                const auto program = Shader::TranslateProgram(code, thread_pools, generic.info,
                                                              runtime_info, profile);
                Shader::Backend::Bindings binding{};
                b.spv = Shader::Backend::SPIRV::EmitSPIRV(profile, runtime_info, program, binding);
                auto& info = generic.info;
                // Images are not generic: their formats and types change the code with what the
                // game binds, so those shaders are left to the usual way. Formatted buffers are
                // taken as 32_32_32_32 floats (BufferResource::GetSharp).
                const bool has_images =
                    !info.images.empty() || !info.samplers.empty() || !info.fmasks.empty();
                const bool suits = !has_images && !info.uses_dma;
                info.generic_buffers = false;
                generic.format_loads = info.generic_format_loads;
                generic.format_stores = info.generic_format_stores;
                if (!suits) {
                    num_rejected.fetch_add(1);
                    (has_images ? num_images : num_dma).fetch_add(1);
                    b.reject_reason = has_images ? 'i' : 'd';
                    b.generic.reset();
                } else {
                    Serialization::Archive ar;
                    info.Serialize(ar);
                    b.info_blob = ar.TakeOff();
                    build_pipeline(b);
                }
            } catch (const Common::AssertFailure& failure) {
                num_failed.fetch_add(1);
                LOG_INFO(Render_Vulkan, "Compute shader {:#x} could not be translated ahead ({}:{})",
                         shader.hash, failure.file, failure.line);
                b.generic.reset();
                b.pipeline.reset();
            }
            Common::SetAssertThrows(false);
        });
        rejected = num_rejected.load();
        failed = num_failed.load();
        LOG_INFO(Render_Vulkan,
                 "Compute shaders left to the usual way: {} use images, {} memory reads outside "
                 "their user data",
                 num_images.load(), num_dma.load());
        if (std::ofstream list{shader_dir / "generic_compute_rejected.txt", std::ios::trunc}) {
            for (const auto& b : built) {
                if (b.reject_reason) {
                    list << fmt::format("{:#x} {}\n", b.hash, b.reject_reason);
                }
            }
        }

        // The store for the next launches.
        auto temp_path = store_path;
        temp_path += ".tmp";
        {
            std::ofstream out{temp_path, std::ios::binary | std::ios::trunc};
            WritePod(out, StoreMagic);
            WritePod(out, StoreVersion);
            WriteString(out, revision);
            WriteString(out, std::string_view{reinterpret_cast<const char*>(profile_bytes.data()),
                                              profile_bytes.size()});
            WritePod(out, fingerprint);
            const u64 count = std::ranges::count_if(built, [](const Built& b) {
                return b.generic && b.pipeline;
            });
            WritePod(out, count);
            for (const auto& b : built) {
                if (!b.generic || !b.pipeline) {
                    continue;
                }
                WritePod(out, b.generic->hash);
                WritePod(out, b.generic->runtime_info);
                WritePod(out, b.generic->format_loads);
                WritePod(out, b.generic->format_stores);
                WritePod(out, u32(b.info_blob.size()));
                out.write(reinterpret_cast<const char*>(b.info_blob.data()), b.info_blob.size());
                WritePod(out, u32(b.spv.size()));
                out.write(reinterpret_cast<const char*>(b.spv.data()), b.spv.size() * sizeof(u32));
            }
        }
        std::filesystem::rename(temp_path, store_path, ec);
        if (ec) {
            LOG_WARNING(Render_Vulkan, "Couldn't save the generic compute shaders: {}",
                        ec.message());
        }
        SaveDriverCache();
    }

    u32 ready = 0;
    u32 with_format_loads = 0;
    u32 with_format_stores = 0;
    u32 left = 0;
    for (auto& b : built) {
        if (!b.generic || (!b.pipeline && b.generic->spv_words == 0)) {
            continue;
        }
        with_format_loads += b.generic->format_loads != 0;
        with_format_stores += b.generic->format_stores != 0;
        if (b.pipeline) {
            compute_pipelines.emplace(b.generic->key, std::move(b.pipeline));
        } else {
            ++left;
        }
        const u64 hash = b.generic->hash;
        generic_compute.emplace(hash, std::move(b.generic));
        ++ready;
    }
    LOG_INFO(Render_Vulkan,
             "Generic compute shaders: {} ready in {:.1f} s ({}), {} of them built when used "
             "first, {} left to the usual way as "
             "they use images, {} failed to translate; {} read and {} write formatted buffers "
             "of a format known only when they run",
             ready,
             std::chrono::duration<double>(std::chrono::steady_clock::now() - start_time).count(),
             loaded ? "from the store" : "made from the game files", left, rejected, failed,
             with_format_loads, with_format_stores);
    // Up to 75 a second were first used in a new area, 1.5 ms each on the GPU command thread
    // (frames of 50 ms, 2026-11-25). With video memory to spare the rest are built meanwhile, the
    // driver's cache having them; otherwise each once its dispatch is seen ahead (PrefetchCompute).
    if (left != 0 && instance.GetTotalMemoryBudget() >= MinAheadMemory) {
        for (auto& [hash, generic] : generic_compute) {
            if (generic->spv_words != 0) {
                StartGenericBuild(*generic, false);
            }
        }
    }
}

void PipelineCache::BuildGeneric(GenericCompute& generic) {
    std::vector<u32> spv(generic.spv_words);
    std::ifstream in{generic_store_path, std::ios::binary};
    in.seekg(static_cast<std::streamoff>(generic.spv_offset));
    if (!in.read(reinterpret_cast<char*>(spv.data()), spv.size() * sizeof(u32))) {
        return;
    }
    const auto device = instance.GetDevice();
    const auto native = GetGameShader(generic.hash, Shader::HwStage::Compute, spv);
    const auto module = CompileSPV(
        native ? std::span<const u32>{*native} : std::span<const u32>{spv}, device);
    ComputePipeline::SerializationSupport sdata{};
    generic.built = std::make_unique<ComputePipeline>(instance, scheduler, desc_heap, profile,
                                                      *pipeline_cache, generic.key, generic.info,
                                                      module, sdata, true, nullptr);
    device.destroyShaderModule(module);
}

void PipelineCache::StartGenericBuild(GenericCompute& generic, bool urgent) {
    if (!generic.build) {
        generic.build = compiler->Submit([this, &generic] { BuildGeneric(generic); }, urgent);
    }
}

std::optional<PipelineCache::Result> PipelineCache::GetGenericCompute(
    const Shader::ShaderParams& params, const Shader::RuntimeInfo& runtime_info,
    Shader::Backend::Bindings& binding) {
    static auto log_time = std::chrono::steady_clock::now();
    if (const auto now = std::chrono::steady_clock::now();
        now - log_time >= std::chrono::seconds{10}) {
        log_time = now;
        if (generic_stats.used || generic_stats.other_registers || generic_stats.other_buffers) {
            LOG_INFO(Render_Vulkan,
                     "Generic compute shaders over 10 s: {} dispatches used them, {} could not "
                     "as their registers differ from the game files', {} for their buffers, {} "
                     "pipelines built in game",
                     generic_stats.used, generic_stats.other_registers,
                     generic_stats.other_buffers, generic_stats.not_built);
        }
        generic_stats = {};
    }

    const auto it = generic_compute.find(params.hash);
    if (it == generic_compute.end()) {
        return std::nullopt;
    }
    GenericCompute& generic = *it->second;
    const auto log_once = [&](std::string_view why) {
        if (generic_logged.insert(params.hash).second) {
            LOG_INFO(Render_Vulkan, "Compute shader {:#x} can't use its generic translation: {}",
                     params.hash, why);
        }
    };
    if (generic.runtime_info != runtime_info ||
        generic.runtime_info.hw.cs.shared_memory_size != runtime_info.hw.cs.shared_memory_size) {
        ++generic_stats.other_registers;
        log_once("its registers differ from the game files'");
        return std::nullopt;
    }
    auto& info = generic.info;
    info.PgmBase() = params.Base();
    info.UserData() = params.user_data;
    info.RefreshFlatBuf();
    // The translation took buffers as unswizzled and without thread id addressing, and formatted
    // ones as having 32-bit components: any such format for loads, 32_32_32_32 floats in order
    // for stores.
    for (u32 index = 0; index < info.buffers.size(); ++index) {
        const auto& buffer = info.buffers[index];
        if (buffer.IsSpecial()) {
            continue;
        }
        const auto sharp = buffer.GetSharp(info);
        if (sharp.swizzle_enable || sharp.add_tid_enable) {
            ++generic_stats.other_buffers;
            log_once("a buffer is swizzled or addressed by thread id");
            return std::nullopt;
        }
        const u64 bit = u64{1} << index;
        const bool format_suits =
            !sharp ||
            (!(generic.format_stores & bit) ||
             Shader::BufferResource::IsGenericStoreFormat(sharp)) &&
                (!(generic.format_loads & bit) ||
                 Shader::BufferResource::IsGenericLoadFormat(sharp));
        if (!format_suits) {
            ++generic_stats.other_buffers;
            if (generic_logged.insert(params.hash).second) {
                LOG_INFO(Render_Vulkan,
                         "Compute shader {:#x} can't use its generic translation: a formatted "
                         "buffer is {} {} with dst_sel {}{}{}{}",
                         params.hash, u32(sharp.data_format), u32(sharp.num_format),
                         u32(sharp.dst_sel_x), u32(sharp.dst_sel_y), u32(sharp.dst_sel_z),
                         u32(sharp.dst_sel_w));
            }
            return std::nullopt;
        }
    }
    if (!generic.noted) [[unlikely]] {
        generic.noted = true;
        std::ofstream{generic_used_path, std::ios::app} << fmt::format("{:x}\n", generic.hash);
    }
    if (generic.spv_words != 0) [[unlikely]] {
        // Not used before: built by a compiler thread ahead of it, or waited for here.
        StartGenericBuild(generic, true);
        if (!generic.build->IsDone()) {
            ++generic_stats.not_built;
            generic.build->Wait();
        }
        generic.build.reset();
        generic.spv_words = 0;
        if (!generic.built) {
            LOG_ERROR(Render_Vulkan, "Couldn't read compute shader {:#x} from the store", generic.hash);
            generic_compute.erase(it);
            return std::nullopt;
        }
        compute_pipelines.insert_or_assign(generic.key, std::move(generic.built));
    }
    ++generic_stats.used;
    info.AddBindings(binding);
    return Result{&info, generic.module, generic.key.value};
}

} // namespace Render::Vk
