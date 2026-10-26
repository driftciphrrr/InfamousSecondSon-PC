// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <bit>
#include <map>
#include <set>
#include <fmt/format.h>

#include "shader_recompiler/buffer_bounds.h"
#include "shader_recompiler/info.h"
#include "shader_recompiler/ir/program.h"

namespace Shader {

namespace {

using Op = BufferBounds::Op;
using IR::Opcode;

constexpr size_t MaxNodes = 64;
constexpr u32 MaxDepth = 24;

/// The bytes a buffer load reads and the size of its address unit, or {0, 0} if not a load.
std::pair<u8, u8> LoadSize(Opcode op) {
    switch (op) {
    case Opcode::LoadBufferU8:
        return {1, 1};
    case Opcode::LoadBufferU16:
        return {2, 2};
    case Opcode::LoadBufferU32:
    case Opcode::LoadBufferF32:
        return {4, 4};
    case Opcode::LoadBufferU32x2:
    case Opcode::LoadBufferF32x2:
        return {4, 8};
    case Opcode::LoadBufferU32x3:
    case Opcode::LoadBufferF32x3:
        return {4, 12};
    case Opcode::LoadBufferU32x4:
    case Opcode::LoadBufferF32x4:
        return {4, 16};
    default:
        return {0, 0};
    }
}

class Converter {
public:
    explicit Converter(BufferBounds& bounds_, std::string& failure_)
        : bounds{bounds_}, failure{failure_} {}

    /// Node index of a value, or -1.
    int Convert(const IR::Value& value, u32 depth = 0) {
        if (depth > MaxDepth || bounds.nodes.size() >= MaxNodes) {
            return Fail("expression too deep");
        }
        if (value.IsImmediate()) {
            if (value.Type() != IR::Type::U32) {
                return Fail(fmt::format("immediate of type {}", value.Type()));
            }
            return Add({Op::Imm, 0, 0, 0, 0, value.U32()});
        }
        const IR::Inst* inst = value.Inst();
        const auto binary = [&](Op op) -> int {
            const int a = Convert(inst->Arg(0), depth + 1);
            const int b = a < 0 ? -1 : Convert(inst->Arg(1), depth + 1);
            if (b < 0) {
                return -1;
            }
            return Add({op, u8(a), u8(b)});
        };
        switch (inst->GetOpcode()) {
        case Opcode::GetAttributeU32:
            switch (inst->Arg(0).Attribute()) {
            case IR::Attribute::VertexId:
                return Add({Op::VertexId});
            case IR::Attribute::InstanceId:
                return Add({Op::InstanceId});
            case IR::Attribute::BaseVertex:
                return Add({Op::BaseVertex});
            case IR::Attribute::BaseInstance:
                return Add({Op::BaseInstance});
            default:
                return Fail(fmt::format("attribute {}", inst->Arg(0).Attribute()));
            }
        case Opcode::GetUserData:
            return Add({Op::UserData, 0, 0, 0, 0, static_cast<u32>(inst->Arg(0).ScalarReg())});
        case Opcode::IAdd32:
            return binary(Op::Add);
        case Opcode::ISub32:
            return binary(Op::Sub);
        case Opcode::IMul32:
            return binary(Op::Mul);
        case Opcode::ShiftLeftLogical32:
            return binary(Op::Shl);
        case Opcode::ShiftRightLogical32:
            return binary(Op::Shr);
        case Opcode::BitwiseAnd32:
            return binary(Op::And);
        case Opcode::BitwiseOr32:
            return binary(Op::Or);
        case Opcode::UMin32:
            return binary(Op::UMin);
        case Opcode::UMax32:
            return binary(Op::UMax);
        case Opcode::BitFieldUExtract: {
            if (!inst->Arg(1).IsImmediate() || !inst->Arg(2).IsImmediate()) {
                return Fail("bitfield extract at a varying position");
            }
            const int a = Convert(inst->Arg(0), depth + 1);
            if (a < 0) {
                return -1;
            }
            return Add({Op::BitExtract, u8(a), 0, 0, 0,
                        inst->Arg(1).U32() | (inst->Arg(2).U32() << 8)});
        }
        case Opcode::BitCastU32F32:
            return Convert(inst->Arg(0), depth + 1);
        case Opcode::ConvertU32U16:
        case Opcode::ConvertU32U8:
        case Opcode::LoadBufferU32:
        case Opcode::LoadBufferF32: {
            const IR::Inst* load = inst;
            if (inst->GetOpcode() == Opcode::ConvertU32U16 ||
                inst->GetOpcode() == Opcode::ConvertU32U8) {
                if (inst->Arg(0).IsImmediate()) {
                    return Fail("conversion of an immediate");
                }
                load = inst->Arg(0).Inst();
            }
            return ConvertLoad(*load, 0, depth);
        }
        case Opcode::CompositeExtractU32x2:
        case Opcode::CompositeExtractU32x3:
        case Opcode::CompositeExtractU32x4:
        case Opcode::CompositeExtractF32x2:
        case Opcode::CompositeExtractF32x3:
        case Opcode::CompositeExtractF32x4: {
            if (inst->Arg(0).IsImmediate() || !inst->Arg(1).IsImmediate()) {
                return Fail("composite extract of a non-load");
            }
            return ConvertLoad(*inst->Arg(0).Inst(), inst->Arg(1).U32(), depth);
        }
        default:
            return Fail(fmt::format("opcode {}", inst->GetOpcode()));
        }
    }

    /// A value loaded from a buffer: component `comp` of the load.
    int ConvertLoad(const IR::Inst& load, u32 comp, u32 depth) {
        const auto [unit, bytes] = LoadSize(load.GetOpcode());
        if (unit == 0 || !load.Arg(0).IsImmediate()) {
            return Fail(fmt::format("value from {}", load.GetOpcode()));
        }
        const u32 component_bytes = unit == 4 ? 4 : unit;
        if ((comp + 1) * component_bytes > bytes) {
            return Fail("component outside its load");
        }
        const int address = Convert(load.Arg(1), depth + 1);
        if (address < 0) {
            return -1;
        }
        return Add({Op::Load, u8(address), u8(comp), unit, u8(component_bytes),
                    load.Arg(0).U32()});
    }

private:
    int Add(BufferBounds::Node node) {
        bounds.nodes.push_back(node);
        return static_cast<int>(bounds.nodes.size() - 1);
    }

    int Fail(std::string reason) {
        if (failure.empty()) {
            failure = std::move(reason);
        }
        return -1;
    }

    BufferBounds& bounds;
    std::string& failure;
};

struct Interval {
    u64 lo;
    u64 hi;
    bool Single() const {
        return lo == hi;
    }
};

constexpr u64 U32Max = 0xFFFFFFFFULL;

class Evaluator {
public:
    Evaluator(const BufferBounds& bounds_, const BoundsContext& ctx_)
        : bounds{bounds_}, ctx{ctx_} {}

    std::optional<Interval> Eval(u32 index) {
        const auto& node = bounds.nodes[index];
        switch (node.op) {
        case Op::Imm:
            return Interval{node.imm, node.imm};
        case Op::VertexId:
            return Interval{ctx.vertex_lo, ctx.vertex_hi};
        case Op::InstanceId:
            return Interval{ctx.instance, ctx.instance};
        case Op::BaseVertex:
            return Interval{ctx.base_vertex, ctx.base_vertex};
        case Op::BaseInstance:
            return Interval{ctx.base_instance, ctx.base_instance};
        case Op::UserData:
            if (node.imm >= ctx.user_data.size()) {
                return std::nullopt;
            }
            return Interval{ctx.user_data[node.imm], ctx.user_data[node.imm]};
        case Op::Load: {
            const auto address = Eval(node.a);
            // A handful of addresses are each read; more and the result is anybody's guess.
            if (!address || address->hi - address->lo > 64) {
                return std::nullopt;
            }
            Interval result{U32Max, 0};
            for (u64 at = address->lo; at <= address->hi; ++at) {
                u32 value{};
                if (!ctx.read(node.imm, at * node.c + u64{node.b} * node.d, node.d, value)) {
                    return std::nullopt;
                }
                result.lo = std::min<u64>(result.lo, value);
                result.hi = std::max<u64>(result.hi, value);
            }
            return result;
        }
        case Op::BitExtract: {
            const auto a = Eval(node.a);
            if (!a) {
                return std::nullopt;
            }
            const u32 offset = node.imm & 0xFF;
            const u32 count = (node.imm >> 8) & 0xFF;
            const u64 mask = count >= 32 ? U32Max : ((1ULL << count) - 1);
            if (a->Single()) {
                const u64 value = (a->lo >> offset) & mask;
                return Interval{value, value};
            }
            return Interval{0, mask};
        }
        default:
            break;
        }
        const auto a = Eval(node.a);
        const auto b = a ? Eval(node.b) : std::nullopt;
        if (!b) {
            return std::nullopt;
        }
        Interval r{};
        switch (node.op) {
        case Op::Add:
            r = {a->lo + b->lo, a->hi + b->hi};
            break;
        case Op::Sub:
            if (a->lo < b->hi) {
                return std::nullopt;
            }
            r = {a->lo - b->hi, a->hi - b->lo};
            break;
        case Op::Mul:
            if ((a->hi != 0 && b->hi > U32Max / a->hi)) {
                return std::nullopt;
            }
            r = {a->lo * b->lo, a->hi * b->hi};
            break;
        case Op::Shl:
            if (!b->Single() || b->lo >= 32 || (a->hi << b->lo) > U32Max) {
                return std::nullopt;
            }
            r = {a->lo << b->lo, a->hi << b->lo};
            break;
        case Op::Shr:
            if (!b->Single() || b->lo >= 32) {
                return std::nullopt;
            }
            r = {a->lo >> b->lo, a->hi >> b->lo};
            break;
        case Op::And:
            if (a->Single() && b->Single()) {
                r = {a->lo & b->lo, a->lo & b->lo};
            } else {
                r = {0, std::min(a->hi, b->hi)};
            }
            break;
        case Op::Or:
            if (a->Single() && b->Single()) {
                r = {a->lo | b->lo, a->lo | b->lo};
            } else {
                const u64 top = std::max(a->hi, b->hi);
                r = {std::max(a->lo, b->lo), std::bit_ceil(top + 1) - 1};
            }
            break;
        case Op::UMin:
            r = {std::min(a->lo, b->lo), std::min(a->hi, b->hi)};
            break;
        case Op::UMax:
            r = {std::max(a->lo, b->lo), std::max(a->hi, b->hi)};
            break;
        default:
            return std::nullopt;
        }
        // 32-bit arithmetic that would wrap around can't be bounded this way.
        if (r.hi > U32Max) {
            return std::nullopt;
        }
        return r;
    }

private:
    const BufferBounds& bounds;
    const BoundsContext& ctx;
};

} // Anonymous namespace

std::vector<BufferBounds> AnalyzeBufferBounds(const IR::Program& program, const Info& info,
                                              std::string* failure) {
    std::map<u32, BufferBounds> found;
    std::set<u32> failed;
    std::string reason;
    for (const IR::Block* block : program.blocks) {
        for (const IR::Inst& inst : block->Instructions()) {
            const auto [unit, bytes] = LoadSize(inst.GetOpcode());
            const bool read_const = inst.GetOpcode() == Opcode::ReadConstBuffer;
            if (unit == 0 && !read_const) {
                continue;
            }
            if (!inst.Arg(0).IsImmediate()) {
                continue;
            }
            const u32 buffer = inst.Arg(0).U32();
            if (buffer >= info.buffers.size() || info.buffers[buffer].is_written ||
                info.buffers[buffer].IsSpecial() || failed.contains(buffer)) {
                continue;
            }
            auto& bounds = found[buffer];
            bounds.buffer = buffer;
            std::string why;
            Converter converter{bounds, why};
            const int address = converter.Convert(inst.Arg(1));
            if (address < 0) {
                if (reason.empty()) {
                    reason = fmt::format("buffer {}: {}", buffer, why);
                }
                failed.insert(buffer);
                found.erase(buffer);
                continue;
            }
            bounds.accesses.push_back({u8(address), read_const ? u8(4) : unit,
                                       read_const ? u8(4) : bytes});
        }
    }
    if (failure) {
        *failure = std::move(reason);
    }
    std::vector<BufferBounds> result;
    for (auto& [buffer, bounds] : found) {
        result.push_back(std::move(bounds));
    }
    return result;
}

std::optional<std::pair<u64, u64>> EvalBufferBounds(const BufferBounds& bounds,
                                                    const BoundsContext& ctx) {
    Evaluator eval{bounds, ctx};
    u64 lo = ~0ULL;
    u64 hi = 0;
    for (const auto& access : bounds.accesses) {
        const auto address = eval.Eval(access.address);
        if (!address) {
            return std::nullopt;
        }
        lo = std::min(lo, address->lo * access.unit_bytes);
        hi = std::max(hi, address->hi * access.unit_bytes + access.read_bytes);
    }
    if (lo > hi) {
        return std::pair<u64, u64>{0, 0};
    }
    return std::pair<u64, u64>{lo, hi};
}

} // namespace Shader
