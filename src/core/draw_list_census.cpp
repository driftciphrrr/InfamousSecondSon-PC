// SPDX-FileCopyrightText: Copyright 2026 InfamousSecondSon-PC
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <fmt/format.h>
#include <windows.h>
#include <xbyak/xbyak.h>
#include "common/logging/log.h"
#include "core/cpu_patches.h"
#include "core/draw_list_census.h"

namespace Core::DrawListCensus {
namespace {

constexpr u64 ListDraw = 0x198670;
/// push rbp; mov rbp, rsp; push r15 - relocated into the cave.
constexpr u8 Prologue[] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57};

constexpr u64 ListContext = 0x8;
constexpr u64 ListRange = 0x18;     ///< s32 begin, s32 end
constexpr u64 ContextKeys = 0x4dc0; ///< u64* sort keys
constexpr u64 ContextRecords = 0x4db8; ///< 0x80-byte renderer records

VAddr g_base{};

struct CallerStats {
    u64 calls{};
    u64 entries{};
    u64 groups{};
};

struct RecordStats {
    u64 groups{};
    u64 entries{};
    u64 object{};  ///< record +0x8: what 0x448260 is given
    u64 vtable{};  ///< *(record +0x8), when it reads as a pointer into the eboot
};

/// A program (renderer object +0x10) seen in a group: 0x11f3c0 binds +0x30, +0x38, +0x48
/// (0x165b0) and +0x40 (0x16690), taken for the fetch shader, VS and PS structs.
struct ProgramSample {
    u64 object{};
    u64 program{};
    std::array<u64, 4> pointers{}; ///< +0x30, +0x38, +0x40, +0x48
};
std::vector<ProgramSample> g_programs;
bool g_programs_logged{};

std::mutex g_mutex;
std::map<u64, CallerStats> g_callers;  ///< by return address (eboot offset)
std::map<u64, RecordStats> g_records;  ///< by record index (key & 0xffff)
std::jthread g_reporter;

bool InEboot(u64 address, u64 size) {
    return address >= g_base && address < g_base + size;
}
u64 g_eboot_size{};

/// Called at the list draw's entry, before any of its code, on the game's render threads.
void PS4_SYSV_ABI OnListDraw(u64 list, u64 mask, u64 return_address) {
    const u64 context = *reinterpret_cast<const u64*>(list + ListContext);
    const s32 begin = *reinterpret_cast<const s32*>(list + ListRange);
    const s32 end = *reinterpret_cast<const s32*>(list + ListRange + 4);
    const u64 caller = return_address - g_base;
    if (context == 0 || end <= begin) {
        std::scoped_lock lock{g_mutex};
        ++g_callers[caller].calls;
        return;
    }
    const auto* keys = *reinterpret_cast<const u64* const*>(context + ContextKeys);
    const u64 records = *reinterpret_cast<const u64*>(context + ContextRecords);
    // Groups as the list draw makes them: consecutive keys equal under the mask.
    struct Group {
        u16 record;
        u32 entries;
    };
    std::vector<Group> groups;
    for (s32 i = begin; i < end;) {
        s32 j = i + 1;
        while (j < end && ((keys[j] ^ keys[i]) & mask) == 0) {
            ++j;
        }
        groups.push_back({static_cast<u16>(keys[i] & 0xffff), static_cast<u32>(j - i)});
        i = j;
    }
    std::scoped_lock lock{g_mutex};
    auto& stats = g_callers[caller];
    ++stats.calls;
    stats.entries += static_cast<u64>(end - begin);
    stats.groups += groups.size();
    for (const Group& group : groups) {
        auto& record = g_records[group.record];
        ++record.groups;
        record.entries += group.entries;
        if (record.object == 0 && records != 0) {
            record.object = *reinterpret_cast<const u64*>(records + u64{group.record} * 0x80 + 8);
            if (record.object != 0) {
                const u64 vtable = *reinterpret_cast<const u64*>(record.object);
                record.vtable = InEboot(vtable, g_eboot_size) ? vtable - g_base : 0;
                const u64 program = *reinterpret_cast<const u64*>(record.object + 0x10);
                if (program != 0 && g_programs.size() < 4 &&
                    std::ranges::none_of(g_programs, [&](const ProgramSample& p) {
                        return p.program == program;
                    })) {
                    ProgramSample sample{record.object, program, {}};
                    for (size_t i = 0; i < 4; ++i) {
                        sample.pointers[i] =
                            *reinterpret_cast<const u64*>(program + 0x30 + 8 * i);
                    }
                    g_programs.push_back(sample);
                }
            }
        }
    }
}

class EntryCave : public Xbyak::CodeGenerator {
public:
    EntryCave(u8* code, size_t size, const u8* return_to) : Xbyak::CodeGenerator(size, code) {
        // At the entry rsp is 8 mod 16. Nine pushes make it 0 for the call.
        for (const auto& reg : {rdi, rsi, rdx, rcx, r8, r9, rax, r10, r11}) {
            push(reg);
        }
        mov(rdx, qword[rsp + 9 * 8]); // the list draw's return address
        mov(rax, reinterpret_cast<u64>(&OnListDraw));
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

bool Readable(u64 address, u64 size) {
    MEMORY_BASIC_INFORMATION info{};
    if (address == 0 || VirtualQuery(reinterpret_cast<void*>(address), &info, sizeof(info)) == 0) {
        return false;
    }
    constexpr DWORD ReadableMask = PAGE_READONLY | PAGE_READWRITE | PAGE_EXECUTE_READ |
                                   PAGE_EXECUTE_READWRITE | PAGE_WRITECOPY;
    const u64 end = reinterpret_cast<u64>(info.BaseAddress) + info.RegionSize;
    return info.State == MEM_COMMIT && (info.Protect & ReadableMask) != 0 &&
           (info.Protect & PAGE_GUARD) == 0 && address + size <= end;
}

/// The struct's first 12 dwords, and which dword pairs (lo, hi) read as a GCN program
/// address ((lo << 8) | ((hi & 0xff) << 40)) with the PS4 shader binary's "OrbShdr"
/// signature within 64 KB after it.
std::string DescribeShaderStruct(u64 address) {
    if (!Readable(address, 48)) {
        return fmt::format("{:#x} (not readable)", address);
    }
    const auto* words = reinterpret_cast<const u32*>(address);
    std::string text = fmt::format("{:#x} [", address);
    for (int i = 0; i < 12; ++i) {
        text += fmt::format("{}{:08x}", i ? " " : "", words[i]);
    }
    text += "]";
    for (int k = 0; k + 1 < 12; ++k) {
        const u64 code = (u64{words[k]} << 8) | (u64{words[k + 1] & 0xff} << 40);
        if (code < 0x100000 || !Readable(code, 0x10000)) {
            continue;
        }
        const auto* bytes = reinterpret_cast<const char*>(code);
        for (u64 at = 0; at + 7 <= 0x10000; at += 4) {
            if (std::memcmp(bytes + at, "OrbShdr", 7) == 0) {
                text += fmt::format(" code at dwords {}/{}: {:#x}, OrbShdr +{:#x}", k, k + 1,
                                    code, at);
                break;
            }
        }
    }
    return text;
}

void Report() {
    std::map<u64, CallerStats> callers;
    std::map<u64, RecordStats> records;
    {
        std::scoped_lock lock{g_mutex};
        callers.swap(g_callers);
        records.swap(g_records);
    }
    std::string text;
    for (const auto& [caller, stats] : callers) {
        text += fmt::format("{}{:#x}: {} calls, {} entries in {} groups", text.empty() ? "" : "; ",
                            caller, stats.calls, stats.entries, stats.groups);
    }
    LOG_INFO(Core, "Draw list census (10 s): {}", text.empty() ? "no calls" : text);
    std::vector<std::pair<u64, RecordStats>> sorted(records.begin(), records.end());
    std::ranges::sort(sorted, [](const auto& a, const auto& b) {
        return a.second.entries > b.second.entries;
    });
    std::string top;
    for (size_t i = 0; i < std::min<size_t>(sorted.size(), 16); ++i) {
        const auto& [index, stats] = sorted[i];
        top += fmt::format("{}record {} (vtable {:#x}): {} entries in {} groups", i ? "; " : "",
                           index, stats.vtable, stats.entries, stats.groups);
    }
    LOG_INFO(Core, "Draw list census: {} renderer records used; most entries: {}", sorted.size(),
             top.empty() ? "-" : top);
    std::vector<ProgramSample> programs;
    {
        std::scoped_lock lock{g_mutex};
        if (!g_programs_logged && g_programs.size() == 4) {
            programs = g_programs;
            g_programs_logged = true;
        }
    }
    static constexpr const char* Names[] = {"+0x30", "+0x38", "+0x40", "+0x48"};
    for (const ProgramSample& sample : programs) {
        for (size_t i = 0; i < 4; ++i) {
            LOG_INFO(Core, "Draw list census: object {:#x} program {:#x} {}: {}", sample.object,
                     sample.program, Names[i], DescribeShaderStruct(sample.pointers[i]));
        }
    }
}

} // Anonymous namespace

void Install(VAddr eboot_base, u64 eboot_size) {
    const char* env = std::getenv("INFAMOUS_DRAW_LIST_CENSUS");
    if (!env || env[0] != '1' || g_base != 0) {
        return;
    }
    // The shadow caster probe hooks the same entry.
    if (const char* ab = std::getenv("INFAMOUS_AB"); ab && std::strcmp(ab, "shadow_casters") == 0) {
        LOG_WARNING(Core, "Draw list census: off while INFAMOUS_AB=shadow_casters hooks the same entry");
        return;
    }
    u8* const site = reinterpret_cast<u8*>(eboot_base + ListDraw);
    if (eboot_size <= ListDraw + sizeof(Prologue) ||
        std::memcmp(site, Prologue, sizeof(Prologue)) != 0) {
        LOG_WARNING(Core, "Draw list census: the list draw is not at {:#x}", ListDraw);
        return;
    }
    constexpr size_t CaveSize = 128;
    u8* const cave = AllocateTrampolineSpace(site, CaveSize);
    if (cave == nullptr) {
        LOG_WARNING(Core, "Draw list census: no trampoline space");
        return;
    }
    try {
        EntryCave gen(cave, CaveSize, site + sizeof(Prologue));
    } catch (const Xbyak::Error& e) {
        LOG_WARNING(Core, "Draw list census: cave generation failed ({})", static_cast<int>(e));
        return;
    }
    const s64 rel = reinterpret_cast<s64>(cave) - reinterpret_cast<s64>(site + 5);
    if (rel < INT32_MIN || rel > INT32_MAX) {
        LOG_WARNING(Core, "Draw list census: cave out of jump range");
        return;
    }
    g_base = eboot_base;
    g_eboot_size = eboot_size;
    u8 patch[sizeof(Prologue)] = {0xe9, 0, 0, 0, 0, 0x90};
    const s32 rel32 = static_cast<s32>(rel);
    std::memcpy(patch + 1, &rel32, sizeof(rel32));
    DWORD old_protect = 0;
    if (!VirtualProtect(site, sizeof(patch), PAGE_EXECUTE_READWRITE, &old_protect)) {
        LOG_WARNING(Core, "Draw list census: VirtualProtect failed");
        return;
    }
    std::memcpy(site, patch, sizeof(patch));
    VirtualProtect(site, sizeof(patch), old_protect, &old_protect);
    FlushInstructionCache(GetCurrentProcess(), site, sizeof(patch));
    LOG_INFO(Core, "Draw list census: list draw hooked at {:#x}", eboot_base + ListDraw);
    g_reporter = std::jthread{[](std::stop_token token) {
        while (!token.stop_requested()) {
            std::this_thread::sleep_for(std::chrono::seconds{10});
            Report();
        }
    }};
}

} // namespace Core::DrawListCensus
