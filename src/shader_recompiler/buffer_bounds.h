// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <functional>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "common/types.h"

namespace Shader {

namespace IR {
struct Program;
}
struct Info;

/// How a shader computes the addresses it reads a buffer at, kept so the part of the buffer a
/// draw reads can be worked out on the CPU (EvalBufferBounds).
///
/// inFAMOUS Second Son's vertex shaders read a 16-bit table through a V# covering 2.6 GB, the
/// game's whole pool of GPU memory, at data[instance_record.y + vertex_id]. Binding all of it made
/// the buffer cache keep the whole pool in VRAM, 5.6 GB in use on an 8 GB card; each draw reads a
/// few hundred bytes.
struct BufferBounds {
    enum class Op : u8 {
        Imm,
        VertexId,
        InstanceId,
        BaseVertex,
        BaseInstance,
        UserData,
        Load, ///< imm: buffer index, a: address node, b: component, c: unit bytes, d: bytes.
        Add,
        Sub,
        Mul,
        Shl,
        Shr,
        And,
        Or,
        UMin,
        UMax,
        BitExtract, ///< imm: offset | count << 8.
    };
    struct Node {
        Op op;
        u8 a{}, b{}, c{}, d{};
        u32 imm{};
    };
    struct Access {
        u8 address;     ///< Node of the address, in units.
        u8 unit_bytes;  ///< Size of an address unit.
        u8 read_bytes;  ///< Bytes read from there.
    };

    u32 buffer{};
    std::vector<Node> nodes;
    std::vector<Access> accesses;
};

/// The buffers of a translated program whose every read has an address BufferBounds can express.
/// Written buffers are left out. `failure` gets why others weren't, for the log.
std::vector<BufferBounds> AnalyzeBufferBounds(const IR::Program& program, const Info& info,
                                              std::string* failure = nullptr);

struct BoundsContext {
    u64 vertex_lo{};
    u64 vertex_hi{};
    u64 instance{};
    u32 base_vertex{};
    u32 base_instance{};
    std::span<const u32> user_data;
    /// Reads `bytes` (1, 2 or 4) at a byte offset of a buffer of the shader. False if that can't
    /// be read reliably on the CPU, like memory the GPU wrote.
    std::function<bool(u32 buffer, u64 offset, u32 bytes, u32& value)> read;
};

/// The byte range [first, second) of the buffer reads may touch, or nothing if it can't be told.
std::optional<std::pair<u64, u64>> EvalBufferBounds(const BufferBounds& bounds,
                                                    const BoundsContext& ctx);

} // namespace Shader
