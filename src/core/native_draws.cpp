// SPDX-FileCopyrightText: Copyright 2026 InfamousSecondSon-PC
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <optional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <fmt/format.h>
#include <windows.h>
#include <xbyak/xbyak.h>
#include "common/ab_test.h"
#include "common/logging/log.h"
#include "core/cpu_patches.h"
#include "core/native_draws.h"

namespace Core::NativeDraws {
namespace {

constexpr u64 InstancedDraw = 0x43d480;
/// In 0x43d480, right after its draw call (0x623c60): mov rax, [rip + 0x960897] (the stack
/// guard's address, 0xd9de00), 7 bytes; r12 = the command buffer (dc +0x8).
constexpr u64 DrawReturn = 0x43d562;
constexpr u8 DrawReturnBytes[] = {0x48, 0x8b, 0x05, 0x97, 0x08, 0x96, 0x00};
constexpr u64 StackGuardPointer = 0xd9de00;
constexpr u64 CbWritePointer = 0x10; ///< in the command buffer (dc +0x8)
/// push rbp; mov rbp, rsp; push r15 - relocated into the cave.
constexpr u8 Prologue[] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57};

constexpr u64 DcWritePointer = 0x18; ///< dc +0x8 is the Gnm command buffer; +0x18 its write pointer
constexpr u64 ObjectProgram = 0x10;
constexpr u64 ProgramVs = 0x38;
constexpr u64 ProgramPs = 0x40;
constexpr u64 PartIndexAddress = 0x58;
constexpr u64 PartIndexCount = 0x68;
/// How far after the capture's start its draw packet may be: the constants, user data and
/// state packets the call writes first.
constexpr VAddr MaxPacketDistance = 0x2000;

struct Capture {
    VAddr index_address{};
    u32 index_count{};
    u32 instances{};
    VAddr vs_code{};
    VAddr ps_code{};
    u64 seq{}; ///< when captured, to drop the oldest
};

std::atomic<bool> g_active{};
bool g_replace{};
VAddr g_base{};

/// PM4 type 3 opcodes (render/amdgpu/pm4_opcodes.h).
constexpr u32 OpNop = 0x10, OpIndexBase = 0x26, OpDrawIndex2 = 0x27, OpIndexType = 0x2a,
              OpNumInstances = 0x2f, OpIndexBufferSize = 0x13, OpSetContextReg = 0x69,
              OpSetShReg = 0x76, OpSetUconfigReg = 0x79, OpDmaData = 0x50;

/// The draw being made on this thread: where its packets begin (0 when not converted).
thread_local VAddr t_begin{};

/// Step 4a: a register as the engine's data says the draw sets it, built at 0x43d480's entry
/// and compared at its end with what the call's packets wrote.
struct Expected {
    NativeDraw::Kind kind;
    u32 offset;
    u32 value;
};
/// Gnmx VsShader / PsShader register words (after common data and a reserved dword) and the
/// registers they go to: SH offsets from 0x2c00, context from 0xa000.
struct ShaderField {
    const char* name;
    NativeDraw::Kind kind;
    u32 offset;
    u32 word;
};
constexpr ShaderField VsFields[] = {
    {"VS PGM_LO", NativeDraw::Kind::Sh, 0x48, 2},
    {"VS PGM_HI", NativeDraw::Kind::Sh, 0x49, 3},
    {"VS RSRC1", NativeDraw::Kind::Sh, 0x4a, 4},
    {"VS RSRC2", NativeDraw::Kind::Sh, 0x4b, 5},
    {"SPI_VS_OUT_CONFIG", NativeDraw::Kind::Context, 0x1b1, 6},
    {"SPI_SHADER_POS_FORMAT", NativeDraw::Kind::Context, 0x1c3, 7},
    {"PA_CL_VS_OUT_CNTL", NativeDraw::Kind::Context, 0x207, 8},
};
constexpr ShaderField PsFields[] = {
    {"PS PGM_LO", NativeDraw::Kind::Sh, 0x08, 2},
    {"PS PGM_HI", NativeDraw::Kind::Sh, 0x09, 3},
    {"PS RSRC1", NativeDraw::Kind::Sh, 0x0a, 4},
    {"PS RSRC2", NativeDraw::Kind::Sh, 0x0b, 5},
    {"SPI_SHADER_Z_FORMAT", NativeDraw::Kind::Context, 0x1c4, 6},
    {"SPI_SHADER_COL_FORMAT", NativeDraw::Kind::Context, 0x1c5, 7},
    {"SPI_PS_INPUT_ENA", NativeDraw::Kind::Context, 0x1b3, 8},
    {"SPI_PS_INPUT_ADDR", NativeDraw::Kind::Context, 0x1b4, 9},
    {"SPI_PS_IN_CONTROL", NativeDraw::Kind::Context, 0x1b6, 10},
    {"SPI_BARYC_CNTL", NativeDraw::Kind::Context, 0x1b8, 11},
    {"DB_SHADER_CONTROL", NativeDraw::Kind::Context, 0x203, 12},
    {"CB_SHADER_MASK", NativeDraw::Kind::Context, 0x08f, 13},
};
/// The other fields compared: the primitive type 0x43d480 sets (0x623740(cb, 4): a triangle
/// list to VGT_PRIMITIVE_TYPE), the instance count, and the draw's index buffer and count.
enum ExtraField : u32 { PrimType, Instances, IndexAddress, IndexCount, NumExtra };
constexpr const char* ExtraNames[] = {"VGT_PRIMITIVE_TYPE", "instances", "index address",
                                      "index count"};
constexpr size_t NumFields = std::size(VsFields) + std::size(PsFields) + NumExtra;

struct ExpectedDraw {
    bool valid{};
    std::array<u32, std::size(VsFields)> vs{};
    std::array<u32, std::size(PsFields)> ps{};
    u32 instances{};
    VAddr index_address{};
    u32 index_count{};
};
thread_local ExpectedDraw t_expected{};

/// Step 4b: the binder's commit (0x14ad0), as Gnmx's lightweight constant update engine does
/// it per stage: the staging table (binder +0x90 + stage * 0x1800, map[0] dwords) is copied to
/// new memory, whose address goes to the user SGPR pair map[+7], and base + u16 dword offset
/// to the pairs in map[+8], +9, +0xa, +0xb (offsets at +0x16, +0x1a, +0x1c, +0x1e). 0xff: none.
/// Checked against what the call wrote, for VS and PS.
constexpr u64 BinderInCb = 0x120;       ///< the binder (dc +0x128) from the command buffer (dc +0x8)
constexpr u64 BinderMaps = 0xc180;      ///< + stage * 8: the bound shader's offset table
constexpr u64 BinderStaging = 0x90;     ///< + stage * 0x1800: the staging table
struct StageCheck {
    const char* name;
    u32 stage;
    u32 user_data; ///< SPI_SHADER_USER_DATA_*_0, SH offset
};
constexpr StageCheck Stages[] = {{"VS", 2, 0x4c}, {"PS", 1, 0x0c}};
constexpr u32 PointerFields[][2] = {{0x8, 0x16}, {0x9, 0x1a}, {0xa, 0x1c}, {0xb, 0x1e}};
/// Per stage: table pointer written / not; table content equal / different to the staging;
/// derived pointers equal / different / not written.
struct StageStats {
    u64 table_written{}, table_absent{}, content_equal{}, content_differ{};
    u64 pointer_equal{}, pointer_differ{}, pointer_absent{};
};

/// Per field: written by the call and equal, written and different, not written by the call
/// (set before it, by an earlier draw of the group).
struct FieldStats {
    u64 equal{};
    u64 differ{};
    u64 absent{};
};

/// Native draws by marker address, then retired once made.
std::map<VAddr, std::unique_ptr<NativeDraw>> g_draws;
std::deque<std::unique_ptr<NativeDraw>> g_retired;
/// The shader prefetch's destination, skipped by the decoder (liverpool.cpp SkippedDmaData).
constexpr u32 SkippedDmaDestination = 0x3022c;
std::mutex g_mutex;
/// By where their packets begin. Taken out when matched; old ones dropped as the map grows.
std::map<VAddr, Capture> g_captures;
/// Capture order: (packet start, seq), oldest first.
std::deque<std::pair<VAddr, u64>> g_order;
u64 g_seq{};

struct Stats {
    u64 captured{};
    u64 decoded{};          ///< indexed draws decoded
    u64 matched{};          ///< a capture found there, everything equal
    u64 mismatched{};       ///< a capture found there with the same index buffer, something else differs
    u64 index_differs{};    ///< the nearest capture before it has another index buffer
    u64 dropped{};          ///< captures never matched
    u64 diff_count{}, diff_instances{}, diff_vs{}, diff_ps{};
    u64 converted{};        ///< step 2: made into a marker
    u64 left{};             ///< step 2: left as the game wrote them (A/B off half)
    u64 rejected_span{};    ///< not contiguous (another command buffer chunk) or too long
    u64 rejected_packet{};  ///< a packet step 2 doesn't take, or no draw last
    u64 replayed{};         ///< markers the GPU command thread ran
    u64 marker_missing{};   ///< a marker without its capture
    std::array<FieldStats, NumFields> fields{};
    std::array<StageStats, 2> stages{};
    /// Step 2 rejections by the packet's opcode (0x100: a hinted context register, 0x101: a body
    /// reading as a NOP payload, 0x102: not type 3, 0x103: runs past the write pointer, 0x104: no draw).
    std::array<u64, 0x105> rejected_by{};
};
Stats g_stats;
std::jthread g_reporter;

/// The code address in a Gnmx VsShader / PsShader struct (dwords 2/3: SPI_SHADER_PGM_LO/HI).
VAddr ShaderCode(VAddr shader) {
    if (shader == 0) {
        return 0;
    }
    const auto* words = reinterpret_cast<const u32*>(shader);
    return (VAddr{words[2]} << 8) | (VAddr{words[3] & 0xff} << 40);
}

/// At 0x43d480's entry, on the game's render threads.
void PS4_SYSV_ABI OnInstancedDraw(u64 object, u64 dc, u64 /*instance_data*/, u64 instances,
                                  u64 part) {
    if (object == 0 || dc == 0 || part == 0) {
        return;
    }
    const VAddr begin = *reinterpret_cast<const VAddr*>(dc + DcWritePointer);
    const VAddr program = *reinterpret_cast<const VAddr*>(object + ObjectProgram);
    Capture capture{
        .index_address = *reinterpret_cast<const VAddr*>(part + PartIndexAddress),
        .index_count = *reinterpret_cast<const u32*>(part + PartIndexCount),
        .instances = static_cast<u32>(instances),
        .vs_code = program ? ShaderCode(*reinterpret_cast<const VAddr*>(program + ProgramVs)) : 0,
        .ps_code = program ? ShaderCode(*reinterpret_cast<const VAddr*>(program + ProgramPs)) : 0,
    };
    t_begin = begin;
    t_expected = {};
    if (g_replace && program != 0) {
        const VAddr vs = *reinterpret_cast<const VAddr*>(program + ProgramVs);
        const VAddr ps = *reinterpret_cast<const VAddr*>(program + ProgramPs);
        if (vs != 0 && ps != 0) {
            t_expected.valid = true;
            for (size_t i = 0; i < std::size(VsFields); ++i) {
                t_expected.vs[i] = reinterpret_cast<const u32*>(vs)[VsFields[i].word];
            }
            for (size_t i = 0; i < std::size(PsFields); ++i) {
                t_expected.ps[i] = reinterpret_cast<const u32*>(ps)[PsFields[i].word];
            }
            t_expected.instances = capture.instances;
            t_expected.index_address = capture.index_address;
            t_expected.index_count = capture.index_count;
        }
    }
    std::scoped_lock lock{g_mutex};
    ++g_stats.captured;
    capture.seq = ++g_seq;
    g_captures[begin] = capture;
    g_order.emplace_back(begin, capture.seq);
    // Unmatched ones (drawn some other way, or in a new command buffer chunk) don't pile up:
    // the oldest go. An entry whose capture was matched or replaced since is just skipped.
    while (g_order.size() > 65536) {
        const auto [old_begin, old_seq] = g_order.front();
        g_order.pop_front();
        if (const auto it = g_captures.find(old_begin);
            it != g_captures.end() && it->second.seq == old_seq) {
            g_captures.erase(it);
            ++g_stats.dropped;
        }
    }
}

/// Whether a context register write is one the decoder reads hints after (render target and
/// depth target setup, ContextRegs::CbColor*Base / Cmask, DbZInfo): those stay in the stream.
bool HintedContextReg(u32 offset, u32 count) {
    const u32 end = offset + count;
    const auto overlaps = [&](u32 lo, u32 hi) { return offset < hi && end > lo; };
    return overlaps(0x318, 0x390) || overlaps(0x10, 0x18);
}

/// At 0x43d480's end, after its draw call, on the game's render threads: the packets the call
/// wrote, [t_begin, the write pointer), become a marker and a capture.
void PS4_SYSV_ABI OnDrawMade(u64 cb) {
    const VAddr begin = std::exchange(t_begin, 0);
    if (!g_replace || begin == 0 || cb == 0) {
        return;
    }
    if (!AB_TEST_ON("native_draws")) {
        std::scoped_lock lock{g_mutex};
        ++g_stats.left;
        return;
    }
    const VAddr end = *reinterpret_cast<const VAddr*>(cb + CbWritePointer);
    const u64 words = (end - begin) / 4;
    // A new chunk (the write pointer jumped), or more than one NOP can hold.
    if (end <= begin || (end - begin) % 4 != 0 || words < 4 || words > 0x3000) {
        std::scoped_lock lock{g_mutex};
        ++g_stats.rejected_span;
        return;
    }
    auto* const dwords = reinterpret_cast<u32*>(begin);
    auto draw = std::make_unique<NativeDraw>();
    const auto add = [&](NativeDraw::Kind kind, u32 offset, const u32* values, u32 count) {
        draw->writes.push_back({kind, static_cast<u16>(count), offset,
                                static_cast<u32>(draw->values.size())});
        draw->values.insert(draw->values.end(), values, values + count);
    };
    u64 at = 0;
    bool ok = true;
    bool drew = false;
    u32 why = 0x104;
    u64 draw_at = 0;
    std::vector<u64> hidden; ///< the packets taken, by dword offset
    while (at < words) {
        const u32 header = dwords[at];
        if ((header >> 30) != 3) {
            ok = false;
            why = 0x102;
            break;
        }
        const u32 length = ((header >> 16) & 0x3fff) + 2;
        const u32 opcode = (header >> 8) & 0xff;
        if (at + length > words) {
            ok = false;
            why = 0x103;
            break;
        }
        // A packet hidden as a NOP must not read as one of the decoder's NOP payloads.
        if (opcode != OpNop && (dwords[at + 1] >> 16) == 0x6875) {
            ok = false;
            why = 0x101;
            break;
        }
        const u32* const body = dwords + at + 1;
        switch (opcode) {
        case OpNop:
            break;
        case OpSetContextReg:
            if (length < 3 || HintedContextReg(body[0] & 0xffff, length - 2)) {
                ok = false;
                why = 0x100;
                break;
            }
            add(NativeDraw::Kind::Context, body[0] & 0xffff, body + 1, length - 2);
            break;
        case OpSetShReg:
            add(NativeDraw::Kind::Sh, body[0] & 0xffff, body + 1, length - 2);
            break;
        case OpSetUconfigReg:
            add(NativeDraw::Kind::Uconfig, body[0] & 0xffff, body + 1, length - 2);
            break;
        case OpIndexType:
            add(NativeDraw::Kind::IndexType, 0, body, 1);
            break;
        case OpNumInstances:
            add(NativeDraw::Kind::NumInstances, 0, body, 1);
            break;
        case OpIndexBase:
            add(NativeDraw::Kind::IndexBase, 0, body, 2);
            break;
        case OpIndexBufferSize:
            add(NativeDraw::Kind::IndexBufferSize, 0, body, 1);
            break;
        case OpDmaData:
            // The binder's commit prefetches the shaders' code (0x623630): skipped by the
            // decoder, so dropped. Any other DMA leaves the draw as written.
            if (length != 7 || body[3] != SkippedDmaDestination) {
                ok = false;
                why = opcode;
            }
            break;
        case OpDrawIndex2:
            if (length != 6) {
                ok = false;
                why = opcode;
                break;
            }
            std::copy(dwords + at, dwords + at + 6, draw->draw.begin());
            drew = true;
            draw_at = at;
            break;
        default:
            ok = false;
            why = opcode;
        }
        if (!ok) {
            break;
        }
        if (opcode != OpNop) {
            hidden.push_back(at);
        }
        at += length;
        // What the call writes after its draw stays in the stream, after the marker.
        if (drew) {
            break;
        }
    }
    if (!ok || !drew) {
        std::scoped_lock lock{g_mutex};
        ++g_stats.rejected_packet;
        ++g_stats.rejected_by[why];
        return;
    }
    const VAddr marker = begin + draw_at * 4;
    // Step 4a: what the engine's data says against what the call wrote, field by field.
    std::array<int, NumFields> verdict{}; // 0 absent, 1 equal, 2 differ
    const ExpectedDraw expected = std::exchange(t_expected, {});
    if (expected.valid) {
        const auto written = [&](NativeDraw::Kind kind, u32 offset) -> std::optional<u32> {
            std::optional<u32> last;
            for (const auto& write : draw->writes) {
                if (write.kind == kind && offset >= write.offset &&
                    offset < write.offset + write.count) {
                    last = draw->values[write.first + (offset - write.offset)];
                }
            }
            return last;
        };
        const auto judge = [](std::optional<u32> got, u32 want) {
            return !got ? 0 : *got == want ? 1 : 2;
        };
        size_t f = 0;
        for (size_t i = 0; i < std::size(VsFields); ++i, ++f) {
            verdict[f] = judge(written(VsFields[i].kind, VsFields[i].offset), expected.vs[i]);
        }
        for (size_t i = 0; i < std::size(PsFields); ++i, ++f) {
            verdict[f] = judge(written(PsFields[i].kind, PsFields[i].offset), expected.ps[i]);
        }
        verdict[f + PrimType] = judge(written(NativeDraw::Kind::Uconfig, 0x242), 4);
        verdict[f + Instances] =
            judge(written(NativeDraw::Kind::NumInstances, 0), expected.instances);
        const VAddr index_address =
            (VAddr{draw->draw[2]} & ~VAddr{1}) | (VAddr{draw->draw[3] & 0xff} << 32);
        verdict[f + IndexAddress] = index_address == expected.index_address ? 1 : 2;
        verdict[f + IndexCount] = draw->draw[4] == expected.index_count ? 1 : 2;
    }
    // Step 4b: the user data the commit wrote against the binder's model.
    std::array<StageStats, 2> stage_stats{};
    const VAddr binder = cb + BinderInCb;
    for (size_t si = 0; si < std::size(Stages); ++si) {
        const auto& stage = Stages[si];
        auto& st = stage_stats[si];
        const auto* map = *reinterpret_cast<const u8* const*>(binder + BinderMaps + stage.stage * 8);
        if (map == nullptr || map[7] == 0xff) {
            continue;
        }
        const auto sgpr_pair = [&](u32 sgpr) -> std::optional<VAddr> {
            std::optional<u32> lo, hi;
            for (const auto& write : draw->writes) {
                if (write.kind != NativeDraw::Kind::Sh) {
                    continue;
                }
                const u32 reg = stage.user_data + sgpr;
                for (u32 r : {reg, reg + 1}) {
                    if (r >= write.offset && r < write.offset + write.count) {
                        (r == reg ? lo : hi) = draw->values[write.first + (r - write.offset)];
                    }
                }
            }
            if (!lo || !hi) {
                return std::nullopt;
            }
            return VAddr{*lo} | (VAddr{*hi} << 32);
        };
        const auto table = sgpr_pair(map[7]);
        if (!table) {
            ++st.table_absent;
            continue;
        }
        ++st.table_written;
        const u16 size = *reinterpret_cast<const u16*>(map);
        const auto* staging =
            reinterpret_cast<const u32*>(binder + BinderStaging + stage.stage * 0x1800);
        (std::memcmp(reinterpret_cast<const void*>(*table), staging, size * 4u) == 0
             ? st.content_equal
             : st.content_differ)++;
        for (const auto& [field, offset_at] : PointerFields) {
            if (map[field] == 0xff) {
                continue;
            }
            const auto pointer = sgpr_pair(map[field]);
            const u16 offset = *reinterpret_cast<const u16*>(map + offset_at);
            if (!pointer) {
                ++st.pointer_absent;
            } else if (*pointer == *table + offset * 4u) {
                ++st.pointer_equal;
            } else {
                ++st.pointer_differ;
            }
        }
    }
    {
        std::scoped_lock lock{g_mutex};
        for (size_t si = 0; si < std::size(Stages); ++si) {
            auto& to = g_stats.stages[si];
            const auto& from = stage_stats[si];
            to.table_written += from.table_written;
            to.table_absent += from.table_absent;
            to.content_equal += from.content_equal;
            to.content_differ += from.content_differ;
            to.pointer_equal += from.pointer_equal;
            to.pointer_differ += from.pointer_differ;
            to.pointer_absent += from.pointer_absent;
        }
        if (expected.valid) {
            for (size_t i = 0; i < NumFields; ++i) {
                auto& field = g_stats.fields[i];
                (verdict[i] == 0 ? field.absent : verdict[i] == 1 ? field.equal : field.differ)++;
            }
        }
        ++g_stats.converted;
        g_draws[marker] = std::move(draw);
    }
    // Each packet taken becomes a NOP of its own length, so the embedded data between them is
    // never touched. The draw becomes the marker: its first data dword (max_size, kept in the
    // capture) the magic. Nothing reads the range before the game submits it.
    for (const u64 at_packet : hidden) {
        const u32 header = dwords[at_packet];
        dwords[at_packet] = (header & 0xffff0000u) | (OpNop << 8);
    }
    dwords[draw_at + 1] = MarkerMagic;
}

class ExitCave : public Xbyak::CodeGenerator {
public:
    ExitCave(u8* code, size_t size, VAddr guard_pointer, const u8* return_to)
        : Xbyak::CodeGenerator(size, code) {
        // Mid-function: rsp is 16-aligned here (the function's frame), so an odd number of
        // pushes would misalign it. Ten pushes keep it aligned for the call.
        for (const auto& reg : {rdi, rsi, rdx, rcx, r8, r9, rax, r10, r11, r12}) {
            push(reg);
        }
        mov(rdi, r12);
        mov(rax, reinterpret_cast<u64>(&OnDrawMade));
        call(rax);
        for (const auto& reg : {r12, r11, r10, rax, r9, r8, rcx, rdx, rsi, rdi}) {
            pop(reg);
        }
        // The relocated instruction: mov rax, [rip + disp] with its target made absolute.
        mov(rax, guard_pointer);
        mov(rax, qword[rax]);
        jmp(return_to, T_NEAR);
    }
};

class EntryCave : public Xbyak::CodeGenerator {
public:
    EntryCave(u8* code, size_t size, const u8* return_to) : Xbyak::CodeGenerator(size, code) {
        // rdi, rsi, rdx, rcx, r8 are the arguments; kept for the function itself. At the entry
        // rsp is 8 mod 16; nine pushes make it 0 for the call.
        for (const auto& reg : {rdi, rsi, rdx, rcx, r8, r9, rax, r10, r11}) {
            push(reg);
        }
        mov(rax, reinterpret_cast<u64>(&OnInstancedDraw));
        call(rax);
        for (const auto& reg : {r11, r10, rax, r9, r8, rcx, rdx, rsi, rdi}) {
            pop(reg);
        }
        push(rbp);
        mov(rbp, rsp);
        push(r15);
        jmp(return_to, T_NEAR);
    }
};

void Report() {
    Stats stats;
    size_t pending{};
    {
        std::scoped_lock lock{g_mutex};
        stats = std::exchange(g_stats, {});
        pending = g_captures.size();
    }
    LOG_INFO(Core,
             "Native draws (10 s): {} instanced draws captured; of {} indexed draws decoded, {} "
             "matched a capture and {} found one with something different (index count {}, "
             "instances {}, VS {}, PS {}), {} had another index buffer than the capture before "
             "them; {} captures dropped unmatched, {} waiting",
             stats.captured, stats.decoded, stats.matched, stats.mismatched, stats.diff_count,
             stats.diff_instances, stats.diff_vs, stats.diff_ps, stats.index_differs,
             stats.dropped, pending);
    if (g_replace) {
        LOG_INFO(Core,
                 "Native draws (10 s): {} made into markers, {} left as written (A/B), {} not "
                 "contiguous, {} with packets not taken; {} native draws made, {} markers without one",
                 stats.converted, stats.left, stats.rejected_span, stats.rejected_packet,
                 stats.replayed, stats.marker_missing);
        std::string why;
        for (u32 i = 0; i < stats.rejected_by.size(); ++i) {
            if (stats.rejected_by[i] != 0) {
                why += fmt::format("{}{:#x}: {}", why.empty() ? "" : ", ", i, stats.rejected_by[i]);
            }
        }
        if (!why.empty()) {
            LOG_INFO(Core, "Native draws: not taken, by opcode: {}", why);
        }
        std::string fields;
        for (size_t i = 0; i < NumFields; ++i) {
            const char* name = i < std::size(VsFields) ? VsFields[i].name
                               : i < std::size(VsFields) + std::size(PsFields)
                                   ? PsFields[i - std::size(VsFields)].name
                                   : ExtraNames[i - std::size(VsFields) - std::size(PsFields)];
            const auto& field = stats.fields[i];
            fields += fmt::format("{}{} {}/{}/{}", i ? ", " : "", name, field.equal, field.differ,
                                  field.absent);
        }
        LOG_INFO(Core, "Native draws: from the engine's data against the call's packets "
                       "(equal/different/not written by the call): {}",
                 fields);
        for (size_t si = 0; si < std::size(Stages); ++si) {
            const auto& st = stats.stages[si];
            LOG_INFO(Core,
                     "Native draws: {} user data against the binder's model: table pointer "
                     "written {} / not {}, table equal to the staging {} / different {}, "
                     "pointers into it equal {} / different {} / not written {}",
                     Stages[si].name, st.table_written, st.table_absent, st.content_equal,
                     st.content_differ, st.pointer_equal, st.pointer_differ, st.pointer_absent);
        }
    }
}

} // Anonymous namespace

const NativeDraw* TakeNativeDraw(VAddr marker) {
    std::scoped_lock lock{g_mutex};
    const auto it = g_draws.find(marker);
    if (it == g_draws.end()) {
        ++g_stats.marker_missing;
        return nullptr;
    }
    ++g_stats.replayed;
    auto draw = std::move(it->second);
    g_draws.erase(it);
    const NativeDraw* const made = draw.get();
    // Kept a while after it is made, as the caller reads it.
    g_retired.push_back(std::move(draw));
    while (g_retired.size() > 16384) {
        g_retired.pop_front();
    }
    return made;
}

bool Active() {
    return g_active.load(std::memory_order_relaxed);
}

void OnDecodedDraw(VAddr packet, VAddr index_address, u32 index_count, u32 instances,
                   VAddr vs_code, VAddr ps_code) {
    std::scoped_lock lock{g_mutex};
    ++g_stats.decoded;
    auto it = g_captures.upper_bound(packet);
    if (it == g_captures.begin()) {
        return;
    }
    --it;
    if (packet - it->first > MaxPacketDistance) {
        return;
    }
    const Capture& capture = it->second;
    if (capture.index_address != index_address) {
        ++g_stats.index_differs;
        return;
    }
    const bool count = capture.index_count == index_count;
    const bool inst = std::max<u32>(capture.instances, 1) == std::max<u32>(instances, 1);
    const bool vs = capture.vs_code == vs_code;
    const bool ps = capture.ps_code == ps_code;
    if (count && inst && vs && ps) {
        ++g_stats.matched;
    } else {
        ++g_stats.mismatched;
        g_stats.diff_count += count ? 0 : 1;
        g_stats.diff_instances += inst ? 0 : 1;
        g_stats.diff_vs += vs ? 0 : 1;
        g_stats.diff_ps += ps ? 0 : 1;
    }
    g_captures.erase(it);
}

void Install(VAddr eboot_base, u64 eboot_size) {
    const char* env = std::getenv("INFAMOUS_NATIVE_DRAWS");
    if (!env || (env[0] != '1' && env[0] != '2') || Active()) {
        return;
    }
    u8* const site = reinterpret_cast<u8*>(eboot_base + InstancedDraw);
    if (eboot_size <= InstancedDraw + sizeof(Prologue) ||
        std::memcmp(site, Prologue, sizeof(Prologue)) != 0) {
        LOG_WARNING(Core, "Native draws: the instanced draw is not at {:#x}", InstancedDraw);
        return;
    }
    constexpr size_t CaveSize = 128;
    u8* const cave = AllocateTrampolineSpace(site, CaveSize);
    if (cave == nullptr) {
        LOG_WARNING(Core, "Native draws: no trampoline space");
        return;
    }
    try {
        EntryCave gen(cave, CaveSize, site + sizeof(Prologue));
    } catch (const Xbyak::Error& e) {
        LOG_WARNING(Core, "Native draws: cave generation failed ({})", static_cast<int>(e));
        return;
    }
    const s64 rel = reinterpret_cast<s64>(cave) - reinterpret_cast<s64>(site + 5);
    if (rel < INT32_MIN || rel > INT32_MAX) {
        LOG_WARNING(Core, "Native draws: cave out of jump range");
        return;
    }
    u8 patch[sizeof(Prologue)] = {0xe9, 0, 0, 0, 0, 0x90};
    const s32 rel32 = static_cast<s32>(rel);
    std::memcpy(patch + 1, &rel32, sizeof(rel32));
    DWORD old_protect = 0;
    if (!VirtualProtect(site, sizeof(patch), PAGE_EXECUTE_READWRITE, &old_protect)) {
        LOG_WARNING(Core, "Native draws: VirtualProtect failed");
        return;
    }
    std::memcpy(site, patch, sizeof(patch));
    VirtualProtect(site, sizeof(patch), old_protect, &old_protect);
    FlushInstructionCache(GetCurrentProcess(), site, sizeof(patch));
    g_replace = env[0] == '2';
    if (g_replace) {
        u8* const exit_site = reinterpret_cast<u8*>(eboot_base + DrawReturn);
        u8* const exit_cave = AllocateTrampolineSpace(exit_site, CaveSize);
        bool hooked = false;
        if (std::memcmp(exit_site, DrawReturnBytes, sizeof(DrawReturnBytes)) == 0 && exit_cave) {
            try {
                ExitCave gen(exit_cave, CaveSize, eboot_base + StackGuardPointer,
                             exit_site + sizeof(DrawReturnBytes));
                const s64 exit_rel =
                    reinterpret_cast<s64>(exit_cave) - reinterpret_cast<s64>(exit_site + 5);
                if (exit_rel >= INT32_MIN && exit_rel <= INT32_MAX) {
                    u8 jump[sizeof(DrawReturnBytes)] = {0xe9, 0, 0, 0, 0, 0x90, 0x90};
                    const s32 exit_rel32 = static_cast<s32>(exit_rel);
                    std::memcpy(jump + 1, &exit_rel32, sizeof(exit_rel32));
                    DWORD exit_protect = 0;
                    if (VirtualProtect(exit_site, sizeof(jump), PAGE_EXECUTE_READWRITE,
                                       &exit_protect)) {
                        std::memcpy(exit_site, jump, sizeof(jump));
                        VirtualProtect(exit_site, sizeof(jump), exit_protect, &exit_protect);
                        FlushInstructionCache(GetCurrentProcess(), exit_site, sizeof(jump));
                        hooked = true;
                    }
                }
            } catch (const Xbyak::Error&) {
            }
        }
        if (!hooked) {
            LOG_WARNING(Core, "Native draws: the draw's end not hooked, step 2 off");
            g_replace = false;
        }
    }
    g_base = eboot_base;
    g_active.store(true, std::memory_order_relaxed);
    LOG_INFO(Core, "Native draws: capturing the instanced draw at {:#x}{}",
             eboot_base + InstancedDraw, g_replace ? ", drawn from its capture (step 2)" : "");
    g_reporter = std::jthread{[](std::stop_token token) {
        while (!token.stop_requested()) {
            std::this_thread::sleep_for(std::chrono::seconds{10});
            Report();
        }
    }};
}

} // namespace Core::NativeDraws
