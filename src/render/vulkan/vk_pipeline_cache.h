// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <unordered_set>
#include <variant>
#include <vector>
#include <tsl/robin_map.h>
#include "shader_translator/buffer_bounds.h"
#include "shader_translator/profile.h"
#include "shader_translator/recompiler.h"
#include "shader_translator/specialization.h"
#include "render/vulkan/vk_compute_pipeline.h"
#include "render/vulkan/vk_graphics_pipeline.h"
#include "render/vulkan/vk_resource_pool.h"
#include "vulkan/vulkan.hpp"

template <>
struct std::hash<vk::ShaderModule> {
    std::size_t operator()(const vk::ShaderModule& module) const noexcept {
        return std::hash<size_t>{}(reinterpret_cast<size_t>((VkShaderModule)module));
    }
};

namespace AmdGpu {
class Liverpool;
struct ComputeProgram;
} // namespace AmdGpu

namespace Serialization {
struct Archive;
}

namespace Shader {
struct Info;
}

namespace Render::Vk {

class Instance;
class Scheduler;
class ShaderCache;
class PipelineCompileJob;

/// A shader being translated on a compiler thread: a program met for the first time, or a new
/// permutation of one. Its draws are skipped until it is done, a frame or a few, instead of the
/// GPU thread stopping for the 5-70 ms a translation takes, which is what made the game hitch
/// when it showed something new.
struct PendingShader {
    std::shared_ptr<PipelineCompileJob> job;
    bool new_program{};
    /// Met ahead of its dispatch (PrefetchCompute): the compiler thread also builds its pipeline
    /// once, so the driver has it in its cache when the GPU thread builds it.
    bool prebuild_compute{};
    /// The user data of the draw it was met in, which translation reads instead of the registers.
    std::array<u32, Shader::ShaderParams::NumShaderUserData> user_data{};
    std::unique_ptr<Shader::Info> info;
    Shader::RuntimeInfo runtime_info{};
    Shader::Backend::Bindings start{};
    std::span<const u32> code;
    /// The permutation it will likely become, for the name of a shader patch.
    size_t perm_idx_hint{};
    /// For a permutation, made before translation like other lookups; for a new program, made
    /// by it.
    Shader::StageSpecialization spec;
    std::vector<u32> spv;
    vk::ShaderModule module{};
};

struct Program {
    struct Module {
        vk::ShaderModule module;
        Shader::StageSpecialization spec;
    };
    static constexpr size_t MaxPermutations = 8;
    using ModuleList = boost::container::small_vector<Module, MaxPermutations>;

    /// A flattened user data dword a specialization reads a sharp from, and what of it counts.
    /// Specializations only look at formats, strides, types and such, and at whether a sharp
    /// is set, not at addresses or sizes, which change from draw to draw with the same
    /// permutation. Comparing those made most lookups miss.
    struct SharpDword {
        u16 index;
        /// Whether the dword being zero or not counts, apart from the bits in mask.
        bool nonzero;
        /// The bits that count.
        u32 mask;

        bool Same(u32 a, u32 b) const noexcept {
            return ((a ^ b) & mask) == 0 && (!nonzero || (a == 0) == (b == 0));
        }
    };

    /// What a recent lookup of a permutation was given. Draws mostly use a program the way one
    /// of the few draws before did, and then the permutation is known without building a
    /// specialization to compare, which took a tenth of the GPU thread.
    struct LastLookup {
        bool valid{};
        size_t perm_idx{};
        VAddr pgm_base{};
        Shader::Backend::Bindings start{};
        Shader::RuntimeInfo runtime_info{};
        /// The flattened user data dwords listed in sharp_dwords, or all of them without a list.
        /// Kept in the lookup itself: up to eight are compared per stage of every draw, and
        /// following a pointer to each one's dwords missed the cache.
        boost::container::small_vector<u32, 24> user_data;
        /// The fetch shader and the vertex buffer sharps it loads, which are read from memory
        /// rather than from the flattened user data.
        std::vector<u32> fetch_code;
        std::vector<u32> vertex_sharps;

        bool Matches(const Shader::Info& info, const Shader::RuntimeInfo& runtime_info_,
                     const Shader::Backend::Bindings& start_,
                     const Shader::Gcn::FetchShaderData& fetch,
                     const std::vector<SharpDword>* sharp_dwords) const;
        void Remember(const Shader::Info& info, const Shader::RuntimeInfo& runtime_info_,
                      const Shader::Backend::Bindings& start_, size_t perm_idx_,
                      const Shader::Gcn::FetchShaderData& fetch,
                      const std::vector<SharpDword>* sharp_dwords);
    };

    /// Programs drawn with a few materials in turn alternate between as many lookups. With four
    /// remembered, 15% of lookups in inFAMOUS Second Son's city still missed and built a
    /// specialization.
    static constexpr size_t NumLastLookups = 8;

    Shader::Info info;
    ModuleList modules{};
    std::array<LastLookup, NumLastLookups> last_lookups{};
    size_t next_last_lookup{};
    /// The flattened user data dwords that specializations read sharps from. The others, like
    /// pointers and constants that change from draw to draw, can't change the permutation.
    std::vector<SharpDword> sharp_dwords;
    bool sharp_dwords_found{};
    /// Set when a sharp is read from past the flattened user data, so all of it is compared.
    bool compare_all_dwords{};
    /// Permutations being translated on compiler threads.
    std::vector<std::unique_ptr<PendingShader>> pending_permuts;
    /// Bumped by every lookup, which sets info's user data and flattened user data: a stage
    /// lookup remembered with this value still holds for info while it is unchanged.
    u64 lookup_serial{};

    /// Lists the dwords sharps are read from, once the resources of the program are known.
    void FindSharpDwords();

    /// The dwords lookups compare, or nullptr for all of them.
    const std::vector<SharpDword>* LookupDwords() const {
        return compare_all_dwords ? nullptr : &sharp_dwords;
    }

    Program() = default;
    Program(Shader::HwStage stage, Shader::SwStage l_stage, Shader::ShaderParams params)
        : info{stage, l_stage, params} {}

    void AddPermut(vk::ShaderModule module, Shader::StageSpecialization&& spec) {
        modules.emplace_back(module, std::move(spec));
    }

    void InsertPermut(vk::ShaderModule module, Shader::StageSpecialization&& spec,
                      size_t perm_idx) {
        modules.resize(std::max(modules.size(), perm_idx + 1)); // <-- beware of realloc
        modules[perm_idx] = {module, std::move(spec)};
    }
};

struct DrawIndirectParams {
    u16 vertex_sgpr_offset;
    u32 instance_sgpr_offset;
};

/// A compute shader of the game translated and built before the game starts, from the game
/// files: its registers come from the shader's header there, and buffer strides are read when it
/// runs (Info::generic_buffers), so the one translation serves every dispatch. Building them all
/// up front is what keeps new effects from stopping the game while their shaders build.
struct GenericCompute {
    u64 hash{};
    Shader::RuntimeInfo runtime_info{};
    Shader::Info info;
    vk::ShaderModule module{};
    ComputePipelineKey key{};
    /// Buffers whose V# format must suit untyped formatted loads and stores (bit = index).
    u64 format_loads{};
    u64 format_stores{};
};

/// The runtime info of a compute shader, from its registers.
void FillComputeRuntimeInfo(Shader::RuntimeInfo& info, const AmdGpu::ComputeProgram& cs_pgm);

class PipelineCache {
public:
    explicit PipelineCache(const Instance& instance, Scheduler& scheduler,
                           AmdGpu::Liverpool* liverpool, u32 sparse_page_shift);
    ~PipelineCache();

    void WarmUp();
    void Sync();

    bool LoadComputePipeline(Serialization::Archive& ar);
    bool LoadGraphicsPipeline(Serialization::Archive& ar);
    bool LoadPipelineStage(Serialization::Archive& ar, size_t stage);

    const GraphicsPipeline* GetGraphicsPipeline(const DrawIndirectParams params = {});

    const ComputePipeline* GetComputePipeline();

    /// Starts the work a dispatch further on in a command buffer will need: translating its
    /// shader and building its pipeline, on the compiler threads, so new effects do not stall
    /// the GPU thread one pipeline after another when it gets there. `cs` is the compute state
    /// the dispatch will have, as far as the command buffer shows; nothing is done if unsure.
    void PrefetchCompute(const AmdGpu::ComputeProgram& cs, const Shader::ShaderParams& params);

    /// Whether command buffers are worth scanning for PrefetchCompute: not once the game's
    /// compute shaders are all built ahead (GenericCompute).
    [[nodiscard]] bool WantsComputePrefetch() const {
        return prefetch_shaders && async_translate && !skip_must_run && generic_compute.empty();
    }

    /// How the vertex shader of the draw being bound addresses its buffers (BufferBounds), from
    /// translating it again the first time this is asked, or null if it can't be told. GPU thread,
    /// after GetGraphicsPipeline for the draw.
    const std::vector<Shader::BufferBounds>* GetBufferBounds(const Shader::Info& stage);

    using Result = std::tuple<const Shader::Info*, vk::ShaderModule, u64>;
    Result GetProgram(Shader::HwStage hw_stage, Shader::SwStage sw_stage,
                      const Shader::ShaderParams& params, Shader::Backend::Bindings& binding);

    std::optional<vk::ShaderModule> ReplaceShader(vk::ShaderModule module,
                                                  std::span<const u32> spv_code);

    static std::string GetShaderName(Shader::HwStage stage, u64 hash,
                                     std::optional<size_t> perm = {});

    auto& GetProfile() const {
        return profile;
    }

private:
    bool RefreshGraphicsKey();
    /// The key's parts made from registers alone (before the stages), and those after them.
    void BuildRegisterKey(bool db_enabled, bool skip_cb_binding);
    bool FinishGraphicsKey(bool db_enabled, bool skip_cb_binding);
    bool RefreshGraphicsStages();
    bool RefreshComputeKey();

    void DumpShader(std::span<const u32> code, u64 hash, Shader::HwStage stage, size_t perm_idx,
                    std::string_view ext);
    void BindPatchScratch(std::vector<u32>& code);
    std::optional<std::vector<u32>> GetGameShader(u64 hash, Shader::HwStage stage,
                                                  std::span<const u32> translated);
    std::optional<std::vector<u32>> GetShaderPatch(u64 hash, Shader::HwStage stage, size_t perm_idx,
                                                   std::string_view ext);
    vk::ShaderModule CompileModule(Shader::Info& info, Shader::RuntimeInfo& runtime_info,
                                   const std::span<const u32>& code, size_t perm_idx,
                                   Shader::Backend::Bindings& binding);
    const Shader::RuntimeInfo& BuildRuntimeInfo(Shader::HwStage stage, Shader::SwStage l_stage);

    /// Returns the pipeline once it can be used, or null to skip draws while it compiles.
    const GraphicsPipeline* ReadyGraphicsPipeline(GraphicsPipeline* pipeline);

    /// Translates and compiles a program met for the first time, on the GPU thread.
    Result CompileProgram(Shader::HwStage hw_stage, Shader::SwStage sw_stage,
                          const Shader::ShaderParams& params, Shader::RuntimeInfo& runtime_info,
                          Shader::Backend::Bindings& binding);

    /// Queues the translation of a new program (without spec) or permutation (with it).
    /// `prebuild` marks one met ahead of its use (PrefetchCompute).
    std::unique_ptr<PendingShader> StartTranslation(Shader::HwStage hw_stage,
                                                    Shader::SwStage sw_stage,
                                                    const Shader::ShaderParams& params,
                                                    const Shader::RuntimeInfo& runtime_info,
                                                    const Shader::Backend::Bindings& start,
                                                    size_t perm_idx_hint,
                                                    Shader::StageSpecialization* spec,
                                                    bool prebuild = false);

    /// Runs on a compiler thread.
    void TranslateShader(PendingShader& pending);

    /// Adds the translated permutations of a program to it.
    void FinishPermutations(Program& program, u64 hash);

    /// Whether work with this shader must not be skipped while it translates: dispatches, and
    /// draws whose shaders write memory, as games keep state there (GPU particles are emitted
    /// once, by such work) and skipping it loses that for good, not just for a frame.
    bool MustRun(Shader::HwStage hw_stage, const Shader::ShaderParams& params);
    /// Waits for a translation or pipeline build some must-run work needs.
    void WaitForMustRun(PipelineCompileJob& job, u64 hash, std::string_view what);

    /// Makes the game's compute shaders ready before it starts (GenericCompute): loads them
    /// translated by an earlier launch, or translates them from the game files when there are
    /// none or the recompiler changed, and builds their pipelines. Runs in WarmUp.
    void PrepareGenericCompute();
    /// The generic translation of a compute shader for this dispatch, if there is one and the
    /// dispatch's registers and buffers suit it.
    std::optional<Result> GetGenericCompute(const Shader::ShaderParams& params,
                                            const Shader::RuntimeInfo& runtime_info,
                                            Shader::Backend::Bindings& binding);

    /// Loads the driver's pipeline cache kept by an earlier launch.
    void LoadDriverCache();
    /// Writes the driver's pipeline cache out if it grew.
    void SaveDriverCache();
    void DriverCacheSaver(std::stop_token token);

    [[nodiscard]] bool IsPipelineCacheDirty() const {
        return num_new_pipelines > 0;
    }

private:
    const Instance& instance;
    Scheduler& scheduler;
    AmdGpu::Liverpool* liverpool;
    DescriptorHeap desc_heap;
    vk::UniquePipelineCache pipeline_cache;
    vk::UniquePipelineLayout pipeline_layout;
    Shader::Profile profile{};
    Shader::Pools pools;
    DrawIndirectParams draw_indirect_params{};
    tsl::robin_map<size_t, std::unique_ptr<Program>> program_cache;
    /// The program each hardware stage looked up last, by hash.
    std::array<std::pair<size_t, Program*>, 8> last_programs{};
    u64 program_lookup_counter{};
    /// Writes of each logical stage's runtime info (BuildRuntimeInfo).
    std::array<u64, MaxShaderStages> runtime_info_writes{};
    /// The last lookup of each hardware stage of a draw: with the same shader registers, register
    /// state (Liverpool's state serial), memory (no CPU write or DMA since), bindings before it
    /// and nothing else looked its program up since, it comes out the same, and is taken as it
    /// was without looking at the program's user data and sharps again. Most stages of most
    /// draws are as the draw before's. Every 64th is looked up anyway and compared; a
    /// difference turns it off. Off by default: in the city only ~28% of stage lookups were
    /// reused (vertex stage user data changes per draw) and draws/s fell ~9% (2026-10-20).
    /// INFAMOUS_STAGE_LOOKUP_MEMO=1 turns it on.
    struct StageLookupMemo {
        bool valid{};
        Shader::SwStage sw_stage{};
        AmdGpu::ShaderProgram regs{};
        u64 params_hash{};
        u64 state_serial{};
        u64 cpu_generation{};
        u64 memory_epoch{};
        u64 runtime_serial{};
        DrawIndirectParams indirect{};
        Shader::Backend::Bindings binding_in{};
        Shader::Backend::Bindings binding_out{};
        const Program* program{};
        u64 program_serial{};
        const Shader::Info* info{};
        vk::ShaderModule module{};
        u64 hash{};
        Shader::Gcn::FetchShaderData* fetch{};
    };
    std::array<StageLookupMemo, 6> stage_lookup_memos{};
    u32 stage_lookup_check{};
    bool stage_lookup_memo_off{};
    const bool stage_lookup_memo_env = [] {
        const char* env = std::getenv("INFAMOUS_STAGE_LOOKUP_MEMO");
        return env && env[0] == '1';
    }();
    const std::atomic<u64>* memory_epoch{};
    u64 stage_lookups_reused{};
    u64 stage_lookups_made{};

    /// How each hardware stage was looked up by the last GetGraphicsPipeline, and the pipeline it
    /// found: a repeat draw whose stages differ only in user data looks up those stages alone.
    struct StageRecord {
        bool valid{};
        Shader::SwStage sw_stage{};
        u64 params_hash{};
        Shader::Backend::Bindings binding_in{};
        Shader::Backend::Bindings binding_out{};
    };
    std::array<StageRecord, 6> stage_records{};
    const GraphicsPipeline* lookup_pipeline{};
    const GraphicsPipeline* FindGraphicsPipeline(DrawIndirectParams params);

public:
    /// For a draw with the register state of the draw before (Liverpool's state serial) whose
    /// pipeline was the last one found: looks up only the hardware stages in `changed_hw_stages`,
    /// whose registers differ only in user data, from where they started before. True if each
    /// came out as that pipeline's stage, so the pipeline is the draw's; otherwise the full
    /// lookup is to be made.
    bool RepeatLookup(const GraphicsPipeline* pipeline, u32 changed_hw_stages);
    /// The rasterizer's counter of game thread faults, DMA and mapping changes.
    void SetMemoryEpoch(const std::atomic<u64>* epoch) {
        memory_epoch = epoch;
    }
    /// Stage lookups taken as remembered and made, since the last call.
    std::pair<u64, u64> TakeStageLookupStats() {
        return {std::exchange(stage_lookups_reused, 0), std::exchange(stage_lookups_made, 0)};
    }
    /// Whether pipelines can be looked up on the GPU command thread ahead of the draw recording
    /// thread (Rasterizer::front_lookup): not when shaders are translated in place, which
    /// changes a program's info while the recording thread may be reading it.
    [[nodiscard]] bool CanLookUpAhead() const noexcept {
        return async_translate;
    }
    /// With lookups made ahead, the draw recording thread only reads buffer bounds the GPU
    /// command thread found (GetBufferBounds), never making them itself.
    void SetLookUpAhead(bool on) noexcept {
        look_up_ahead = on;
    }

private:
    tsl::robin_map<ComputePipelineKey, std::unique_ptr<ComputePipeline>> compute_pipelines;
    tsl::robin_map<GraphicsPipelineKey, std::unique_ptr<GraphicsPipeline>> graphics_pipelines;
    std::array<Shader::RuntimeInfo, MaxShaderStages> runtime_infos{};
    std::array<const Shader::Info*, MaxShaderStages> infos{};
    std::array<vk::ShaderModule, MaxShaderStages> modules{};
    Shader::Gcn::FetchShaderData* fetch_shader{};
    /// GetBufferBounds results by program hash; null for shaders it can't be told of.
    tsl::robin_map<u64, std::unique_ptr<std::vector<Shader::BufferBounds>>> buffer_bounds;
    /// Guards buffer_bounds when lookups are made ahead: both threads read it then.
    std::mutex buffer_bounds_mutex;
    bool look_up_ahead{};
    GraphicsPipelineKey graphics_key{};
    /// The register part of graphics_key and the register state serial it was made at.
    GraphicsPipelineKey reg_key{};
    u64 reg_key_serial{};
    bool reg_key_valid{};
    /// The pipeline found last and its key.
    GraphicsPipelineKey last_graphics_key{};
    GraphicsPipeline* last_graphics_pipeline{};
    /// A few pipelines found before the last one: passes alternate between a handful (an
    /// object's opaque and decal pipelines), which were each found again by hashing the key.
    static constexpr size_t NumRecentGraphics = 4;
    std::array<std::pair<GraphicsPipelineKey, GraphicsPipeline*>, NumRecentGraphics>
        recent_graphics{};
    size_t next_recent_graphics{};
    ComputePipelineKey compute_key{};
    u32 num_new_pipelines{}; // new pipelines added to the cache since the game start
    bool async_shader_compile{};
    /// Whether shaders met for the first time are translated on compiler threads.
    bool async_translate{};
    /// Set by GetProgram when a stage of the draw or dispatch is still being translated.
    bool program_pending{};
    /// Programs met for the first time that are being translated.
    tsl::robin_map<u64, std::unique_ptr<PendingShader>> pending_programs;
    /// Whether work with a shader is waited for rather than skipped, see MustRun; by its hash.
    tsl::robin_map<u64, bool> must_run_programs;
    /// INFAMOUS_SKIP_WRITING_SHADERS=1 skips must-run work too, as before.
    bool skip_must_run{};
    /// INFAMOUS_PREFETCH_SHADERS=0 turns PrefetchCompute off.
    bool prefetch_shaders{true};
    /// What PrefetchCompute did, logged now and then.
    struct PrefetchStats {
        u32 programs{};
        u32 permutations{};
        u32 pipelines{};
    } prefetch_stats;
    /// The game's compute shaders built before it started, by hash (see GenericCompute).
    tsl::robin_map<u64, std::unique_ptr<GenericCompute>> generic_compute;
    /// Set by GetProgram when it gave a generic compute shader, whose pipeline is not cached.
    bool generic_hit{};
    /// Dispatches of the generic shaders, and ones that couldn't use them, logged now and then.
    struct GenericStats {
        u64 used{};
        u64 other_registers{};
        u64 other_buffers{};
        u64 not_built{};
    } generic_stats;
    /// Shaders logged once for not suiting their generic translation.
    std::unordered_set<u64> generic_logged;
    /// Names of the files in the shader patch folder, read once rather than for every shader.
    std::unordered_set<std::string> shader_patches;
    std::filesystem::path driver_cache_path;
    size_t driver_cache_saved_size{};
    std::mutex driver_cache_mutex;

    // Only if Config::collectShadersForDebug()
    tsl::robin_map<vk::ShaderModule,
                   std::vector<std::variant<GraphicsPipelineKey, ComputePipelineKey>>>
        module_related_pipelines;

    // Declared last so it goes first on destruction, dropping queued compiles before the
    // pipelines and the Vulkan pipeline cache they refer to.
    std::unique_ptr<PipelineCompiler> compiler;

    /// Saves the driver's pipeline cache now and then, and a last time when stopped, which comes
    /// before the compiler and the cache go.
    std::jthread driver_cache_saver;
};

} // namespace Render::Vk
