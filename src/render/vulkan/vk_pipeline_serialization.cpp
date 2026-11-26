// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <chrono>
#include <string_view>
#include <SDL3/SDL_events.h>

#include "core/emulator_settings.h"
#include "common/sampling_profiler.h"
#include "common/io_file.h"
#include "common/path_util.h"
#include "common/scope_exit.h"
#include "common/serdes.h"
#include "shader_translator/frontend/fetch_shader.h"
#include "shader_translator/info.h"
#include "shader_translator/resource.h"
#include "shader_translator/shader_fixes.h"
#include "render/cache_storage.h"
#include "render/vulkan/vk_instance.h"
#include "render/vulkan/vk_pipeline_cache.h"
#include "render/vulkan/vk_shader_util.h"

namespace Serialization {
/* You should increment versions below once corresponding serialization scheme is changed. */
static constexpr u32 ShaderBinaryVersion = 10u; // 10: stale async permutations not kept
static constexpr u32 ShaderMetaVersion = 6u;
static constexpr u32 PipelineKeyVersion = 4u;
} // namespace Serialization

namespace Render::Vk {

namespace {
/// Shaders the recompiler shades once a pixel (Shader::PerPixel) are kept apart from the
/// game's per-sample ones, so switching smoke_shading needs no new translation of the rest.
std::string ShaderBinaryKey(u64 pgm_hash, size_t perm_idx) {
    return fmt::format("{:#018x}_{}{}{}", pgm_hash, perm_idx,
                       Shader::PerPixel::Applies(pgm_hash) ? "_pp" : "",
                       Shader::PositionGuard::Applies(pgm_hash) ? "_pg" : "");
}

// Cached shaders hold what the recompiler made of them, so a cache is only kept by builds whose
// recompiler makes the same: this names the first build after the last change to its output,
// and is changed to the next such build whenever it changes again. Keying the cache to every
// build dropped it with each update, and some games compile hundreds of compute shaders while
// they are played, at up to a few hundred milliseconds each.
// dlss_lod_bias = off translates as the build before the bias: same key, same cache.
constexpr std::string_view ShaderCacheRevisionNoBias =
    "ee42372657621d64d517c066659054812a90e572-legacymad-rsq-drawfields-nojitter-minlod2";
constexpr std::string_view ShaderCacheRevisionBias =
    "ee42372657621d64d517c066659054812a90e572-legacymad-rsq-drawfields-nojitter-scenelodbias3-minlod2";
} // Anonymous namespace

std::string_view PipelineCacheRevision() {
    return Shader::SceneLodBiasInShaders() ? ShaderCacheRevisionBias : ShaderCacheRevisionNoBias;
}

void RegisterPipelineData(const ComputePipelineKey& key,
                          ComputePipeline::SerializationSupport& sdata) {
    if (!Storage::DataBase::Instance().IsOpened()) {
        return;
    }

    Serialization::Archive ar{};
    Serialization::Writer pldata{ar};

    pldata.Write(Serialization::PipelineKeyVersion);
    pldata.Write(u32{1}); // compute

    key.Serialize(ar);
    sdata.Serialize(ar);

    Storage::DataBase::Instance().Save(Storage::BlobType::PipelineKey,
                                       fmt::format("c_{:#018x}", key.value), ar.TakeOff());
}

void RegisterPipelineData(const GraphicsPipelineKey& key, u64 hash,
                          GraphicsPipeline::SerializationSupport& sdata) {
    if (!Storage::DataBase::Instance().IsOpened()) {
        return;
    }

    Serialization::Archive ar{};
    Serialization::Writer pldata{ar};

    pldata.Write(Serialization::PipelineKeyVersion);
    pldata.Write(u32{0}); // graphics

    key.Serialize(ar);
    sdata.Serialize(ar);

    Storage::DataBase::Instance().Save(Storage::BlobType::PipelineKey,
                                       fmt::format("g_{:#018x}", hash), ar.TakeOff());
}

void RegisterShaderMeta(const Shader::Info& info,
                        const std::optional<Shader::Gcn::FetchShaderData>& fetch_shader_data,
                        const Shader::StageSpecialization& spec, size_t perm_hash,
                        size_t perm_idx) {
    if (!Storage::DataBase::Instance().IsOpened()) {
        return;
    }

    Serialization::Archive ar;
    Serialization::Writer meta{ar};

    meta.Write(Serialization::ShaderMetaVersion);
    meta.Write(Serialization::ShaderBinaryVersion);

    meta.Write(perm_hash);
    meta.Write(perm_idx);

    spec.Serialize(ar);
    info.Serialize(ar);

    Storage::DataBase::Instance().Save(Storage::BlobType::ShaderMeta,
                                       fmt::format("{:#018x}", perm_hash), ar.TakeOff());
}

void RegisterShaderBinary(std::vector<u32>&& spv, u64 pgm_hash, size_t perm_idx) {
    if (!Storage::DataBase::Instance().IsOpened()) {
        return;
    }

    Storage::DataBase::Instance().Save(Storage::BlobType::ShaderBinary,
                                       ShaderBinaryKey(pgm_hash, perm_idx),
                                       std::move(spv));
}

bool LoadShaderMeta(Serialization::Archive& ar, Shader::Info& info,
                    Shader::StageSpecialization& spec, size_t& perm_idx) {
    Serialization::Reader meta{ar};

    u32 meta_version{};
    meta.Read(meta_version);
    if (meta_version != Serialization::ShaderMetaVersion) {
        return false;
    }

    u32 binary_version{};
    meta.Read(binary_version);
    if (binary_version != Serialization::ShaderBinaryVersion) {
        return false;
    }

    u64 perm_hash_ar{};
    meta.Read(perm_hash_ar);
    meta.Read(perm_idx);

    spec.Deserialize(ar);
    return info.Deserialize(ar);
}

void ComputePipelineKey::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer key{ar};
    key.Write(value);
}

bool ComputePipelineKey::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader key{ar};
    key.Read(value);
    return true;
}

void ComputePipeline::SerializationSupport::Serialize(Serialization::Archive& ar) const {
    // Nothing here yet
    return;
}

bool ComputePipeline::SerializationSupport::Deserialize(Serialization::Archive& ar) {
    // Nothing here yet
    return true;
}

bool PipelineCache::LoadComputePipeline(Serialization::Archive& ar) {
    compute_key.Deserialize(ar);

    ComputePipeline::SerializationSupport sdata{};
    sdata.Deserialize(ar);

    std::vector<u8> meta_blob;
    Storage::DataBase::Instance().Load(Storage::BlobType::ShaderMeta,
                                       fmt::format("{:#018x}", compute_key.value), meta_blob);
    if (meta_blob.empty()) {
        return false;
    }

    Serialization::Archive meta_ar{std::move(meta_blob)};

    if (!LoadPipelineStage(meta_ar, 0)) {
        return false;
    }

    const auto [it, is_new] = compute_pipelines.try_emplace(compute_key);
    ASSERT(is_new);

    it.value() = std::make_unique<ComputePipeline>(instance, scheduler, desc_heap, profile,
                                                   *pipeline_cache, compute_key, *infos[0],
                                                   modules[0], sdata, true, compiler.get());

    infos.fill(nullptr);
    modules.fill(nullptr);

    return true;
}

void GraphicsPipelineKey::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer key{ar};

    key.Write(this, sizeof(*this));
}

bool GraphicsPipelineKey::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader key{ar};

    key.Read(this, sizeof(*this));
    return true;
}

void GraphicsPipeline::SerializationSupport::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer sdata{ar};

    sdata.Write(&vertex_attributes, sizeof(vertex_attributes));
    sdata.Write(&vertex_bindings, sizeof(vertex_bindings));
    sdata.Write(&divisors, sizeof(divisors));
    sdata.Write(multisampling);
    sdata.Write(tcs);
    sdata.Write(tes);
    sdata.Write(fragment);
}

bool GraphicsPipeline::SerializationSupport::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader sdata{ar};

    sdata.Read(&vertex_attributes, sizeof(vertex_attributes));
    sdata.Read(&vertex_bindings, sizeof(vertex_bindings));
    sdata.Read(&divisors, sizeof(divisors));
    sdata.Read(multisampling);
    sdata.Read(tcs);
    sdata.Read(tes);
    sdata.Read(fragment);
    return true;
}

bool PipelineCache::LoadGraphicsPipeline(Serialization::Archive& ar) {
    graphics_key.Deserialize(ar);

    GraphicsPipeline::SerializationSupport sdata{};
    sdata.Deserialize(ar);

    for (int stage_idx = 0; stage_idx < MaxShaderStages; ++stage_idx) {
        const auto& hash = graphics_key.stage_hashes[stage_idx];
        if (!hash) {
            continue;
        }

        std::vector<u8> meta_blob;
        Storage::DataBase::Instance().Load(Storage::BlobType::ShaderMeta,
                                           fmt::format("{:#018x}", hash), meta_blob);
        if (meta_blob.empty()) {
            return false;
        }

        Serialization::Archive meta_ar{std::move(meta_blob)};

        if (!LoadPipelineStage(meta_ar, stage_idx)) {
            return false;
        }
    }

    const auto [it, is_new] = graphics_pipelines.try_emplace(graphics_key);
    ASSERT(is_new);

    it.value() = std::make_unique<GraphicsPipeline>(
        instance, scheduler, desc_heap, profile, graphics_key, *pipeline_cache, infos,
        runtime_infos, fetch_shader, modules, sdata, true, compiler.get());

    infos.fill(nullptr);
    modules.fill(nullptr);
    fetch_shader = nullptr;

    return true;
}

bool PipelineCache::LoadPipelineStage(Serialization::Archive& ar, size_t stage) {
    auto program = std::make_unique<Program>();
    Shader::StageSpecialization spec{};
    spec.info = &program->info;
    size_t perm_idx{};
    if (!LoadShaderMeta(ar, program->info, spec, perm_idx)) {
        return false;
    }

    std::vector<u32> spv{};
    Storage::DataBase::Instance().Load(Storage::BlobType::ShaderBinary,
                                       ShaderBinaryKey(program->info.pgm_hash, perm_idx),
                                       spv);
    if (spv.empty()) {
        return false;
    }
    // INFAMOUS_DUMP_SHADER=<hash>,<hash>: writes those shaders' cached SPIR-V to shader/dumps, for
    // looking into a costly shader without translating everything again.
    static const std::vector<u64> dump_hashes = [] {
        std::vector<u64> hashes;
        const char* env = std::getenv("INFAMOUS_DUMP_SHADER");
        while (env && *env) {
            char* end = nullptr;
            hashes.push_back(std::strtoull(env, &end, 16));
            env = *end == ',' ? end + 1 : nullptr;
        }
        return hashes;
    }();
    const u64 dump_hash = program->info.pgm_hash;
    if (std::ranges::find(dump_hashes, dump_hash) != dump_hashes.end()) {
        const auto dir = Common::FS::GetUserPath(Common::FS::PathType::ShaderDir) / "dumps";
        std::filesystem::create_directories(dir);
        Common::FS::IOFile file{dir / fmt::format("{:#018x}_{}_{}.spv", dump_hash, perm_idx,
                                                  static_cast<u32>(program->info.hw_stage)),
                                Common::FS::FileAccessMode::Create};
        file.WriteSpan(std::span<const u32>{spv});
    }
    // A replacement in shader/patch is used for shaders from the cache too, not only for ones
    // translated in this session.
    if (EmulatorSettings.IsPatchShaders()) {
        if (auto patch = GetShaderPatch(program->info.pgm_hash, program->info.hw_stage, perm_idx,
                                        "spv")) {
            LOG_INFO(Loader, "Loaded patch for cached {} shader {:#x}", program->info.hw_stage,
                     program->info.pgm_hash);
            spv = std::move(*patch);
        }
    }
    if (auto game = GetGameShader(program->info.pgm_hash, program->info.hw_stage, spv)) {
        spv = std::move(*game);
    }

    // Permutation hash depends on shader variation index. To prevent collisions, we need insert it
    // at the exact position rather than append

    vk::ShaderModule module{};

    auto [it_pgm, new_program] = program_cache.try_emplace(program->info.pgm_hash);
    if (new_program) {
        module = CompileSPV(spv, instance.GetDevice());
        it_pgm.value() = std::move(program);
    } else {
        // Pipeline keys name each stage's permutation by its index, so a permutation goes back to
        // the index it was stored at, where another pipeline may have loaded it already. It was
        // looked up among all of them instead, and as unbound resources compare equal to anything
        // that found permutations made with more of them bound at other indices: a quarter of
        // the cached compute pipelines in inFAMOUS Second Son were skipped as conflicts and
        // compiled in game, stalling the GPU thread for seconds.
        const auto& loaded = it_pgm.value()->modules;
        if (perm_idx < loaded.size() && loaded[perm_idx].spec.Valid()) {
            const auto& loaded_spec = loaded[perm_idx].spec;
            if (!(loaded_spec == spec) || !(spec == loaded_spec)) {
                LOG_WARNING(Render_Vulkan,
                            "Cached permutation {} of {}_{:x} differs from the one loaded, "
                            "skipping preload",
                            perm_idx, program->info.hw_stage, program->info.pgm_hash);
                return false;
            }
            module = loaded[perm_idx].module;
        } else {
            module = CompileSPV(spv, instance.GetDevice());
        }
        // The program loaded first is kept, and the one read for this stage goes away.
        spec.info = &it_pgm.value()->info;
    }
    it_pgm.value()->InsertPermut(module, std::move(spec), perm_idx);

    infos[stage] = &it_pgm.value()->info;
    modules[stage] = module;
    if (auto& fetch = it_pgm.value()->modules[perm_idx].spec.fetch_shader_data; !fetch.Empty()) {
        fetch_shader = &fetch;
    }

    return true;
}

void PipelineCache::WarmUp() {
    // Always on, whatever older configs or launchers say: without it every launch compiles all
    // shaders again in game, which is what makes the game hitch while moving around the world.
    Storage::DataBase::Instance().Open();

    // Cached shaders are only valid for the recompiler and host GPU that produced them, so a
    // cache from another recompiler or GPU is dropped and rebuilt instead of being used.
    std::vector<u8> profile_data{};
    std::vector<u8> revision_data{};
    Storage::DataBase::Instance().Load(Storage::BlobType::ShaderProfile, "profile", profile_data);
    Storage::DataBase::Instance().Load(Storage::BlobType::ShaderProfile, "revision", revision_data);
    const std::string_view revision{PipelineCacheRevision()};
    const bool same_build = std::string_view{reinterpret_cast<const char*>(revision_data.data()),
                                             revision_data.size()} == revision;
    Shader::Profile cached_profile{};
    const bool has_profile = profile_data.size() == sizeof(Shader::Profile);
    if (has_profile) {
        std::memcpy(&cached_profile, profile_data.data(), sizeof(cached_profile));
    }
    if (!same_build || !has_profile || cached_profile != profile) {
        if (!profile_data.empty()) {
            LOG_INFO(Render, "Pipeline cache was made by another build or GPU, "
                             "rebuilding it");
            Storage::DataBase::Instance().Clear();
        }
        Storage::DataBase::Instance().FinishPreload();

        profile_data.resize(sizeof(profile));
        std::memcpy(profile_data.data(), &profile, sizeof(profile));
        Storage::DataBase::Instance().Save(Storage::BlobType::ShaderProfile, "profile",
                                           std::move(profile_data));
        Storage::DataBase::Instance().Save(Storage::BlobType::ShaderProfile, "revision",
                                           std::vector<u8>(revision.begin(), revision.end()));
        return;
    }

    u32 num_pipelines{};
    u32 num_total_pipelines{};

    // This runs on the window's thread before the game starts. Windows takes a window that
    // doesn't answer for a few seconds for hung and offers to close it, so it is kept answering.
    Common::Perf::SampleCurrentThread("warmup");
    SCOPE_EXIT {
        Common::Perf::StopSamplingCurrentThread();
    };
    const auto preload_start = std::chrono::steady_clock::now();
    auto last_pump = preload_start;
    Storage::DataBase::Instance().ForEachBlob(
        Storage::BlobType::PipelineKey, [&](std::vector<u8>&& data) {
            ++num_total_pipelines;
            if (const auto now = std::chrono::steady_clock::now();
                now - last_pump >= std::chrono::milliseconds{50}) {
                last_pump = now;
                SDL_PumpEvents();
            }

            Serialization::Archive ar{std::move(data)};
            Serialization::Reader pldata{ar};

            u32 version{};
            pldata.Read(version);
            if (version != Serialization::PipelineKeyVersion) {
                return;
            }

            u32 is_compute{};
            pldata.Read(is_compute);

            bool result{};
            if (is_compute) {
                result = LoadComputePipeline(ar);
            } else {
                result = LoadGraphicsPipeline(ar);
            }

            if (result) {
                ++num_pipelines;
            }
        });

    instance.LogVramAt("pipelines preloaded");
    LOG_INFO(Render, "Preloaded {} pipelines in {:.1f} s", num_pipelines,
             std::chrono::duration<double>(std::chrono::steady_clock::now() - preload_start)
                 .count());
    if (num_total_pipelines > num_pipelines) {
        LOG_WARNING(Render, "{} stale pipelines were found. Consider re-generating the cache",
                    num_total_pipelines - num_pipelines);
    }

    Storage::DataBase::Instance().FinishPreload();

    // Some games produce a visible hitch when a cached compute pipeline is first
    // used while the asynchronous cache warm-up is still running. When the user
    // enables the cache warm-up option, finish compiling known pipelines before
    // returning to the guest so those waits happen during the game's loading
    // phase instead of during play. Pipelines first encountered later still need
    // to compile once at runtime.
    if (EmulatorSettings.IsPipelineCacheEnabled()) {
        const auto wait_start = std::chrono::steady_clock::now();
        for (auto& entry : graphics_pipelines) {
            entry.second->WaitReady();
        }
        for (auto& entry : compute_pipelines) {
            entry.second->WaitReady();
        }
        LOG_INFO(Render, "Finished warming {} cached pipelines before gameplay, waited {:.1f} s",
                 num_pipelines,
                 std::chrono::duration<double>(std::chrono::steady_clock::now() - wait_start)
                     .count());
    }
}

void PipelineCache::Sync() {
    Storage::DataBase::Instance().Close();
}

} // namespace Render::Vk

namespace Shader {

void Info::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer info{ar};

    info.Write(this, sizeof(InfoPersistent));
    // The per-draw copy that holds the walked user data: with the front lookup, the thread saving
    // may not be the one whose copy was filled (Shader::t_draw_fields).
    const auto* flat = &FlatBuf();
    for (const auto& fields : draw_fields) {
        if (fields.flattened_ud_buf.size() > flat->size()) {
            flat = &fields.flattened_ud_buf;
        }
    }
    info.Write(*flat);
    srt_info.Serialize(ar);
}

bool Info::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader info{ar};

    info.Read(this, sizeof(Shader::InfoPersistent));
    info.Read(FlatBuf());

    if (!srt_info.Deserialize(ar)) {
        return false;
    }
    // Saved from an empty copy by a build with the front lookup's bug: not loaded, made again
    // when the game first draws with it.
    if (FlatBuf().size() < srt_info.flattened_bufsize_dw) {
        return false;
    }
    for (auto& fields : draw_fields) {
        fields.flattened_ud_buf = FlatBuf();
    }
    return true;
}

void Gcn::FetchShaderData::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer fetch{ar};
    ar.Grow(6 + attributes.size() * sizeof(VertexAttribute));

    fetch.Write(size);
    fetch.Write(vertex_offset_sgpr);
    fetch.Write(instance_offset_sgpr);
    fetch.Write(attributes);
}

bool Gcn::FetchShaderData::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader fetch{ar};

    fetch.Read(size);
    fetch.Read(vertex_offset_sgpr);
    fetch.Read(instance_offset_sgpr);
    fetch.Read(attributes);

    return true;
}

void PersistentSrtInfo::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer srt{ar};

    srt.Write(this, sizeof(*this));
    if (walker_func_size) {
        srt.Write(reinterpret_cast<void*>(walker_func), walker_func_size);
    }
}

bool PersistentSrtInfo::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader srt{ar};

    srt.Read(this, sizeof(*this));

    if (walker_func_size) {
        walker_func = RegisterWalkerCode(ar.CurrPtr(), walker_func_size);
        ar.Advance(walker_func_size);
    }

    return true;
}

void StageSpecialization::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer spec{ar};

    spec.Write(start);
    spec.Write(runtime_info);

    spec.Write(bitset.to_string());

    if (!fetch_shader_data.Empty()) {
        spec.Write(sizeof(fetch_shader_data));
        fetch_shader_data.Serialize(ar);
    } else {
        spec.Write(size_t{0});
    }

    spec.Write(vs_attribs);
    spec.Write(buffers);
    spec.Write(images);
    spec.Write(fmasks);
    spec.Write(samplers);
}

bool StageSpecialization::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader spec{ar};

    spec.Read(start);
    spec.Read(runtime_info);

    std::string bits{};
    spec.Read(bits);
    bitset = std::bitset<MaxStageResources>(bits);

    u64 fetch_data_size{};
    spec.Read(fetch_data_size);

    if (fetch_data_size) {
        Gcn::FetchShaderData fetch_data;
        fetch_data.Deserialize(ar);
        fetch_shader_data = fetch_data;
    }

    spec.Read(vs_attribs);
    spec.Read(buffers);
    spec.Read(images);
    spec.Read(fmasks);
    spec.Read(samplers);

    return true;
}

} // namespace Shader
