// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Which draws could be merged with the draw before into one GPU command, and what it would take.
// Draw merging is how axylpup's inFAMOUS Second Son build ("native
// passes") draws most of a frame with a few multi-draws; before building it here, this tells
// whether this game's runs of draws differ only in buffer offsets (which an indirect multi-draw or
// device generated commands can carry per draw) or in buffers and textures themselves (which
// would need bindless resources or vertex pulling). Diagnostic only: it looks at what each draw
// recorded and changes nothing. Every 4th frame is looked at; logged every 600 frames.

#pragma once

#include <algorithm>
#include <array>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

#include <tsl/robin_map.h>

#include "common/logging/log.h"
#include "common/perf_profiler.h"
#include "common/types.h"
#include "render/vulkan/vk_common.h"

namespace Render::Vk {

class MergeCensus {
public:
    static constexpr u32 MaxVertexBuffers = 16;

    /// What a draw was recorded with.
    struct DrawState {
        const void* pipeline{};
        u64 pass{};
        u64 state_serial{};
        /// Descriptor types, buffers, image views and samplers.
        u64 handles{};
        /// Descriptor buffer offsets and ranges.
        u64 offsets{};
        /// Image views, samplers and layouts.
        u64 textures{};
        /// Push constants other than the buffer offsets, and those.
        u64 push_fixed{};
        u64 push_offsets{};
        u32 num_vb{};
        std::array<VkBuffer, MaxVertexBuffers> vb{};
        std::array<u64, MaxVertexBuffers> vb_offset{};
        std::array<u64, MaxVertexBuffers> vb_stride{};
        bool indexed{};
        VkBuffer ib{};
        u64 ib_offset{};
        u32 ib_type{};
        u64 vs_hash{};
    };

    /// How a draw differs from the draw before when it could be merged with it.
    enum Class : u32 {
        /// The same buffers at the same offsets: an indirect multi-draw as it is.
        SameBuffers,
        /// Vertex buffers moved by the same number of vertices: a multi-draw with vertexOffset.
        VertexShift,
        /// Other vertex buffer offsets: device generated commands binding them per draw.
        VertexOffsets,
        /// Descriptor buffer offsets differ too: the shaders must read them per draw.
        BufferOffsets,
        NumClasses,
    };
    /// Why a draw couldn't be merged with the draw before.
    enum Break : u32 {
        First,
        Pipeline,
        Pass,
        State,
        Handles,
        Textures,
        IndexBuffer,
        VertexBuffers,
        Push,
        NumBreaks,
    };

    /// Only with INFAMOUS_MERGE_CENSUS=1: it hashes every draw's descriptors on the census frames,
    /// work the GPU command thread does for nothing in play.
    [[nodiscard]] static bool Active() noexcept {
        static const bool enabled = [] {
            const char* env = std::getenv("INFAMOUS_MERGE_CENSUS");
            return env && env[0] == '1';
        }();
        return enabled && (Common::Perf::FrameNumber() & 3) == 0;
    }

    /// Work recorded between draws that no merged draw could pass over (indirect draws).
    void Interrupt() {
        have_last = false;
        EndRuns();
    }

    void Record(DrawState draw) {
        if (draw.handles == 0 && have_last && draw.pipeline == last.pipeline) {
            draw.handles = last.handles;
            draw.offsets = last.offsets;
            draw.textures = last.textures;
        }
        const u64 frame = Common::Perf::FrameNumber();
        if (frame != last_frame) {
            last_frame = frame;
            ++frames;
            have_last = false;
            EndRuns();
        }
        ++draws;
        const auto [mergeable, cls, why] = Compare(draw);
        if (mergeable) {
            ++classes[cls];
            ++vs_mergeable[draw.vs_hash];
            if (cls != BufferOffsets) {
                ++run_plain;
            } else {
                EndRun(run_plain, runs_plain);
            }
            ++run_any;
        } else {
            ++breaks[why];
            EndRuns();
        }
        last = draw;
        have_last = true;
        if (frame >= log_frame + 600) {
            Log();
            log_frame = frame;
        }
    }

private:
    struct Result {
        bool mergeable;
        Class cls;
        Break why;
    };

    Result Compare(const DrawState& draw) const {
        if (!have_last) {
            return {false, SameBuffers, First};
        }
        if (draw.pipeline != last.pipeline) {
            return {false, SameBuffers, Pipeline};
        }
        if (draw.pass != last.pass || draw.pass == 0) {
            return {false, SameBuffers, Pass};
        }
        if (draw.state_serial != last.state_serial) {
            return {false, SameBuffers, State};
        }
        if (draw.textures != last.textures) {
            return {false, SameBuffers, Textures};
        }
        if (draw.handles != last.handles) {
            return {false, SameBuffers, Handles};
        }
        if (draw.indexed != last.indexed ||
            (draw.indexed && (draw.ib != last.ib || draw.ib_type != last.ib_type ||
                              (draw.ib_offset - last.ib_offset) % (draw.ib_type ? 4 : 2) != 0))) {
            return {false, SameBuffers, IndexBuffer};
        }
        if (draw.num_vb != last.num_vb) {
            return {false, SameBuffers, VertexBuffers};
        }
        for (u32 i = 0; i < draw.num_vb; ++i) {
            if (draw.vb[i] != last.vb[i] || draw.vb_stride[i] != last.vb_stride[i]) {
                return {false, SameBuffers, VertexBuffers};
            }
        }
        if (draw.push_fixed != last.push_fixed) {
            return {false, SameBuffers, Push};
        }
        if (draw.offsets != last.offsets || draw.push_offsets != last.push_offsets) {
            return {true, BufferOffsets, First};
        }
        bool same = true;
        bool shift = true;
        s64 vertices = 0;
        bool have_vertices = false;
        for (u32 i = 0; i < draw.num_vb; ++i) {
            if (!draw.vb[i]) {
                continue;
            }
            const s64 delta = static_cast<s64>(draw.vb_offset[i] - last.vb_offset[i]);
            same &= delta == 0;
            const u64 stride = draw.vb_stride[i];
            if (stride == 0 || delta % static_cast<s64>(stride) != 0) {
                shift = false;
                continue;
            }
            const s64 n = delta / static_cast<s64>(stride);
            if (have_vertices && n != vertices) {
                shift = false;
            }
            vertices = n;
            have_vertices = true;
        }
        if (same) {
            return {true, SameBuffers, First};
        }
        return {true, shift ? VertexShift : VertexOffsets, First};
    }

    void EndRun(u64& run, std::array<u64, 6>& histogram) {
        if (run == 0) {
            return;
        }
        // A run counts the draws merged into the one before, so a run of n holds n + 1 draws.
        const u64 n = run + 1;
        const u32 bucket = n <= 3 ? 0 : n <= 7 ? 1 : n <= 15 ? 2 : n <= 63 ? 3 : n <= 255 ? 4 : 5;
        histogram[bucket] += n;
        run = 0;
    }

    void EndRuns() {
        EndRun(run_plain, runs_plain);
        EndRun(run_any, runs_any);
    }

    void Log() {
        if (frames == 0) {
            return;
        }
        const double f = static_cast<double>(frames);
        const auto per = [f](u64 n) { return static_cast<double>(n) / f; };
        const auto hist = [&](const std::array<u64, 6>& h) {
            return fmt::format("2-3: {:.0f}, 4-7: {:.0f}, 8-15: {:.0f}, 16-63: {:.0f}, 64-255: "
                               "{:.0f}, 256+: {:.0f}",
                               per(h[0]), per(h[1]), per(h[2]), per(h[3]), per(h[4]), per(h[5]));
        };
        std::vector<std::pair<u64, u64>> top(vs_mergeable.begin(), vs_mergeable.end());
        std::ranges::sort(top, [](const auto& a, const auto& b) { return a.second > b.second; });
        std::string top_text;
        for (size_t i = 0; i < std::min<size_t>(top.size(), 8); ++i) {
            top_text += fmt::format("{}{:#x}: {:.0f}", i ? ", " : "", top[i].first,
                                    per(top[i].second));
        }
        LOG_INFO(Render_Vulkan,
                 "Merge census over {} frames, per frame: {:.0f} draws; mergeable with the draw "
                 "before: {:.0f} with the same buffers, {:.0f} with vertex buffers shifted by "
                 "whole vertices, {:.0f} with other vertex buffer offsets, {:.0f} with other "
                 "descriptor buffer offsets; not mergeable as first in the frame {:.0f}, other "
                 "pipeline {:.0f}, render pass {:.0f}, state registers {:.0f}, buffers {:.0f}, "
                 "textures {:.0f}, index buffer {:.0f}, vertex buffers {:.0f}, push constants "
                 "{:.0f}",
                 frames, per(draws), per(classes[SameBuffers]), per(classes[VertexShift]),
                 per(classes[VertexOffsets]), per(classes[BufferOffsets]), per(breaks[First]),
                 per(breaks[Pipeline]), per(breaks[Pass]), per(breaks[State]),
                 per(breaks[Handles]), per(breaks[Textures]), per(breaks[IndexBuffer]), per(breaks[VertexBuffers]),
                 per(breaks[Push]));
        LOG_INFO(Render_Vulkan,
                 "Merge census: draws in runs by run length, without other descriptor offsets: "
                 "{}; with them: {}; vertex shaders with the most mergeable draws: {}",
                 hist(runs_plain), hist(runs_any), top_text);
        frames = 0;
        draws = 0;
        classes = {};
        breaks = {};
        runs_plain = {};
        runs_any = {};
        vs_mergeable.clear();
    }

    DrawState last{};
    bool have_last{};
    u64 last_frame{~0ULL};
    u64 log_frame{};
    u64 frames{};
    u64 draws{};
    std::array<u64, NumClasses> classes{};
    std::array<u64, NumBreaks> breaks{};
    u64 run_plain{};
    u64 run_any{};
    std::array<u64, 6> runs_plain{};
    std::array<u64, 6> runs_any{};
    tsl::robin_map<u64, u64> vs_mergeable;
};

} // namespace Render::Vk
