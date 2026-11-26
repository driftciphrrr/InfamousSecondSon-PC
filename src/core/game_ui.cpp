// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include <filesystem>
#include <fstream>

#include <windows.h>
#include <xbyak/xbyak.h>

#include <fmt/format.h>

#include "common/logging/log.h"
#include "common/path_util.h"
#include "core/cpu_patches.h"
#include "core/device_text.h"
#include "core/game_ui.h"
#include "imgui/pc_settings_layer.h"
#include "render/texture_cache/tex_replace.h"

namespace Core::GameUi {

namespace {

using Clock = std::chrono::steady_clock;

// eboot vaddrs (CUSA00004, Ghidra 2026-11-01; docs/RE_UI.md).
constexpr u64 MenuVtable = 0xcdfc10;
/// The game calls the input update through CMenu's input interface (its second base, at
/// menu + 0x5c8, vtable 0xcdff58): slot 0x10 holds a thunk that takes 0x5c8 off and jumps to the
/// update. The main vtable's own slot 0x280 is never called (the first build hooked it: no menu
/// ever showed in the log, 2026-11-01).
constexpr u64 InputInterfaceOff = 0x5c8;
constexpr u64 InputSlot = 0xcdff68;
constexpr u64 InputThunk = 0x27f3b0;
/// add rdi, -0x5c8; jmp FUN_0027f060
constexpr u8 InputThunkBytes[12] = {0x48, 0x81, 0xc7, 0x38, 0xfa, 0xff,
                                    0xff, 0xe9, 0xa4, 0xfc, 0xff, 0xff};
constexpr u64 UpdateFn = 0x27f060;    ///< CMenu input update
constexpr u64 SetFocusFn = 0x27e4d0;  ///< FUN_0027e4d0(menu, key)
constexpr u64 TopMenuGlobal = 0x1d1f800;
/// lea r15, [rip + TopMenuGlobal] in the menu push (FUN_0027d890 + 0x3b).
constexpr u64 TopMenuLeaAt = 0x27d8cb;
constexpr u8 TopMenuLea[7] = {0x4c, 0x8d, 0x3d, 0x2e, 0x1f, 0xaa, 0x01};
/// push rbp; mov rbp, rsp; push r15; push r14; push r13; push r12; push rbx; sub rsp, imm8
constexpr u8 UpdateStart[17] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41,
                                0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x38};
constexpr u8 SetFocusStart[17] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41,
                                  0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x28};

// CMenu fields.
constexpr u32 JoystickOff = 0x5c0;
constexpr u32 ItemsOff = 0x5d8;
constexpr u32 ItemCountOff = 0x5e0;
constexpr u32 ActionsOff = 0x5f0;
constexpr u32 ActionCountOff = 0x5f8;
constexpr u32 FocusOff = 0x608;
constexpr u32 JoyIdOff = 0x610;
constexpr u32 PauseMenuOff = 0x618;
/// The title screen's menu (seen 2026-11-23): it has the pause menu's flag as well.
constexpr u64 TitleMenuName = 0xa56cc745781f33e9ull;
constexpr u32 FrozenOff = 0x648;
/// The title menu only: how far its story text has scrolled, 0 until the game takes Continue (a
/// press during its fade-in is ignored; watched 2026-11-24).
constexpr u32 TitleScrollOff = 0x774;
// Any UI object.
constexpr u32 DataOff = 0x28;   ///< -> its data; name hash at data + 0x18
constexpr u32 ParentOff = 0x38;
constexpr u32 RectOff = 0x214;  ///< left, top, right, bottom
constexpr u32 MatrixOff = 0x1b0;
constexpr u32 HasFocusOff = 0x348;
constexpr s32 MenuKind = 0x2b;
constexpr s32 MaxItems = 512;

using UpdateFnT = void PS4_SYSV_ABI (*)(u8* menu);
using SetFocusFnT = void PS4_SYSV_ABI (*)(u8* menu, s64 key);
using BoolFnT = u8 PS4_SYSV_ABI (*)(u8* obj);
using KindFnT = s32 PS4_SYSV_ABI (*)(u8* obj);

std::atomic<bool> g_installed{false};
VAddr g_base = 0;
UpdateFnT g_original = nullptr;
SetFocusFnT g_set_focus = nullptr;

std::mutex g_mutex; ///< Guards the two below.
Snapshot g_snapshot;
struct Request {
    u64 menu = 0;
    u32 generation = 0;
    s64 key = -1;
} g_request;

// --- Script tracer (diagnostic, 2026-11-01) ---
// The Options page is built and run by the game's script VM (FUN_001aeae0), not by menu objects.
// A cave at the VM's opcode dispatch (jmp through the switch table at 0x1aeb5e) finds the VM
// that pushes the Brightness row's label hash (op 1 literal) and, while the pause menu is up,
// records every instruction that VM runs (the page script and the row helpers it calls,
// wherever they are): pc, instruction, VM stack top, three stack slots, script frame and the
// frame number. Written to the log folder as ui_code.bin (64 KB of code around the Brightness
// push, as loaded) and ui_trace_N.bin; arrow / WASD presses are logged with frame numbers.
constexpr u64 DispatchAt = 0x1aeb5e;
/// movsxd rcx, [rdi + rax*4]; add rcx, rdi; jmp rcx
constexpr u8 DispatchBytes[9] = {0x48, 0x63, 0x0c, 0x87, 0x48, 0x01, 0xf9, 0xff, 0xe1};
constexpr u64 GammaHash = 0xc15d4180f649637cull; ///< u_options_opt_gamma
constexpr u64 TraceCapacity = 1u << 20;          ///< 64 MB
constexpr u32 TraceChunks = 64;
struct TraceRecord {
    u64 pc, insn, sp, s1, s2, s3, frame, frame_number;
};
struct TraceRing {
    u64 found_pc;     ///< +0: the Brightness push, once seen
    u64 vm;           ///< +8: the VM that ran it (r15)
    u64 count;        ///< +16: records written
    u8 full;          ///< +24
    u8 armed;         ///< +25: record only while the pause menu is up
    u8 pad[6];
    u64 frame_number; ///< +32: set each frame by the overlay thread
    u8 pad2[24];
    TraceRecord records[TraceCapacity]; ///< +64
};
static_assert(offsetof(TraceRing, frame_number) == 32 && offsetof(TraceRing, records) == 64);
TraceRing* g_trace = nullptr;
/// INFAMOUS_UI_TRACE=1 records script steps (diagnostic); the Options redirect needs no trace.
bool g_trace_enabled = false;
std::atomic<u64> g_trace_until{0}; ///< Record script steps up to this frame.
bool g_code_dumped = false;
u32 g_trace_chunks = 0;
std::mutex g_trace_mutex; ///< Writing the files.

// --- PC rows in the game's own Options page ---
// The page's rows are made by one script function (the Options builder, docs/RE_UI.md): a run of
// "push label [, values]; load row helper; call" sequences. The cave below knows the builder's
// first 40 bytes and, when the VM enters it, continues in a copy of it instead (it only moves the
// VM's pc: the entry instruction reads the same bytes there). The copy is the builder with our
// rows put in after its last row, where no jump crosses, so nothing else in it moves. The pause
// page's own function is known too: it runs when Escape opens the menu, and the builder is found
// after it in the same loaded script, so the copy is ready before Options first opens.
struct ScriptHooks {
    u64 pause_pc;     ///< +0: the pause page function, last entered
    u64 builder_pc;   ///< +8: the Options builder, last entered
    u64 redirect_for; ///< +16: the builder our copy was made from
    u64 redirect_to;  ///< +24: the copy
    u64 redirects;    ///< +32: builds that ran our copy
    u64 module_env;   ///< +40: the closure frame of the page's functions: its script variables
};
ScriptHooks* g_hooks = nullptr;

/// The pause page's first 40 bytes (world_seaport.xpps 0x4300c8, world_village 0x7bb40,
/// core_common 0x6ac5c8: the same in all).
constexpr u64 PauseSig[5] = {0x0000000000100008ull, 0x0000004000000000ull, 0x0000082100000000ull,
                             0x00001a0d0004039eull, 0x0000081b20940078ull};
/// The Options builder's first 40 bytes (world_seaport 0x461364, world_village 0x8932c,
/// core_common 0x81c2d4).
constexpr u64 BuilderSig[5] = {0x0000000000000008ull, 0x0000000000000000ull, 0x0000000000000028ull,
                               0x0000041e00000421ull, 0x0000000000000000ull};
/// The open-world copy of the builder (CUSA00223 / CUSA00004 world packs, 2026-11-01 trace).
constexpr u64 BuilderSize = 0xc40;
constexpr u64 InsertAt = 0x9e8;          ///< after the last row's call and pop
/// The page's own rows ("Saved Data" header .. the last VIDEO row): replaced by ours on the PC
/// Settings page (no jump crosses either end, nothing in it is kept for later). It starts 4 bytes
/// off an 8-byte boundary, so ours start with a 4-byte no-op.
constexpr u64 RowsFrom = 0x40c;
constexpr u64 OptionsTitleHash = 0x43dd7d1c26072f41ull; ///< u_options_title
/// u_pause_panel_btn_settings: the pause screen's "[G] Options and Saves" prompt.
constexpr u64 SettingsPromptHash = 0xf7fb63ffb7fb4fdcull;
constexpr const char* PcPromptText = "[P] PC Settings";
constexpr u64 OptionsMenuName = 0xafd29c6e627df6f4ull;  ///< the Options page's CMenu
constexpr u64 PauseMenuName = 0x0db7e58f9dc7b9e7ull;    ///< the pause screen's CMenu (all its cards)
constexpr u64 VideoHeaderAt = 0x8b8;     ///< "VIDEO" header: push, reserve, load 0x220, call, pop
constexpr u64 VideoHeaderSize = 0x28;
constexpr u64 SubtitlesRowAt = 0x760;    ///< "Subtitles": push label, push values, load 0x250, ...
constexpr u64 SubtitlesRowSize = 0x38;
constexpr u64 CatVideoHash = 0xbf89e48f87cbcd39ull;  ///< u_options_cat_video
constexpr u64 SubtitlesHash = 0xb496fa38131ae240ull; ///< u_options_opt_subtitles

// --- Our text in the game's own text system ---
// FUN_00535fa0(text manager, id hash, 0) finds an id's language record (+8: "id\0Text", +0x18:
// its language pack); the text box formats the text after the id (FUN_00536350). A cave at its
// start answers our ids with records of our own (a real record's copy, our string at +8), and
// notes each of our ids asked for: a row's value text is asked for when the row shows a new value.
constexpr u64 TextLookupAt = 0x535fa0;
constexpr u64 TextManager = 0x7f78be0;
/// push rbp; mov rbp, rsp; push r15..r12; push rbx; sub rsp, 0x118
constexpr u8 TextLookupStart[20] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55,
                                    0x41, 0x54, 0x53, 0x48, 0x81, 0xec, 0x18, 0x01, 0x00, 0x00};
constexpr u64 MaxTexts = 512;
constexpr u64 SeenRing = 256;
struct TextHooks {
    u64 count; ///< +0: entries in use (written last)
    struct Entry {
        u64 hash;
        u64 record;
    } entries[MaxTexts]; ///< +8
    u64 seen_count;      ///< ids asked for
    u64 seen[SeenRing];
};
TextHooks* g_texts = nullptr;
using TextLookupFnT = u64 PS4_SYSV_ABI (*)(u64 manager, u64 hash, u64 flags);

class TextCave : public Xbyak::CodeGenerator {
public:
    TextCave(u8* code, size_t size, TextHooks* texts, const u8* return_to)
        : Xbyak::CodeGenerator(size, code) {
        Xbyak::Label loop, found, original;
        // rdi = manager, rsi = id, rdx = flags; rcx and r8-r11 are free (three arguments).
        mov(rax, reinterpret_cast<u64>(texts));
        mov(rcx, qword[rax]);
        lea(r8, ptr[rax + offsetof(TextHooks, entries)]);
        L(loop);
        test(rcx, rcx);
        jz(original, T_NEAR);
        cmp(rsi, qword[r8]);
        je(found, T_NEAR);
        add(r8, 16);
        dec(rcx);
        jmp(loop, T_NEAR);
        L(found);
        mov(r9, qword[rax + offsetof(TextHooks, seen_count)]);
        mov(r10, r9);
        and_(r10, SeenRing - 1);
        mov(qword[rax + r10 * 8 + offsetof(TextHooks, seen)], rsi);
        inc(r9);
        mov(qword[rax + offsetof(TextHooks, seen_count)], r9);
        mov(rax, qword[r8 + 8]);
        ret();
        L(original);
        // The function's own first instructions, then back into it.
        push(rbp);
        mov(rbp, rsp);
        push(r15);
        jmp(return_to, T_NEAR);
    }
};

void InstallTextHook(VAddr eboot_base) {
    u8* const site = reinterpret_cast<u8*>(eboot_base + TextLookupAt);
    if (std::memcmp(site, TextLookupStart, sizeof(TextLookupStart)) != 0) {
        LOG_INFO(Core, "Game UI: text lookup not the expected code - no PC rows");
        return;
    }
    auto* texts = static_cast<TextHooks*>(
        VirtualAlloc(nullptr, sizeof(TextHooks), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    u8* const cave = AllocateTrampolineSpace(site, 256);
    if (!texts || !cave) {
        return;
    }
    try {
        TextCave gen(cave, 256, texts, site + 6);
    } catch (const Xbyak::Error& e) {
        LOG_WARNING(Core, "Game UI: text cave failed ({})", static_cast<int>(e));
        return;
    }
    const s64 rel = reinterpret_cast<s64>(cave) - reinterpret_cast<s64>(site + 5);
    if (rel < INT32_MIN || rel > INT32_MAX) {
        return;
    }
    // jmp rel32 + a 1-byte nop over push rbp; mov rbp, rsp; push r15.
    u8 patch[6] = {0xe9, 0, 0, 0, 0, 0x90};
    const s32 rel32 = static_cast<s32>(rel);
    std::memcpy(patch + 1, &rel32, 4);
    DWORD old_protect = 0;
    if (!VirtualProtect(site, sizeof(patch), PAGE_EXECUTE_READWRITE, &old_protect)) {
        return;
    }
    std::memcpy(site, patch, sizeof(patch));
    VirtualProtect(site, sizeof(patch), old_protect, &old_protect);
    FlushInstructionCache(GetCurrentProcess(), site, sizeof(patch));
    g_texts = texts;
}

/// The game's name hash: lowercase, then h * 101 + c (docs/RE_UI.md).
u64 NameHash(std::string_view name) {
    u64 h = 0;
    for (const char c : name) {
        h = h * 101 + static_cast<u8>(std::tolower(static_cast<unsigned char>(c)));
    }
    return h;
}

class DispatchCave : public Xbyak::CodeGenerator {
public:
    DispatchCave(u8* code, size_t size, TraceRing* ring, ScriptHooks* hooks)
        : Xbyak::CodeGenerator(size, code) {
        Xbyak::Label done, have_vm, set_full, no_slots, not_entry, check_builder;
        // rax = opcode, rdi = switch table, r12 = instruction, r15 = VM; rcx is free.
        lea(rsp, ptr[rsp - 128]); // past any red zone
        pushfq();
        push(rax);
        push(rdx);
        push(rsi);
        push(r11);
        // Function entries (op 8): the pause page and the Options builder.
        cmp(eax, 8);
        jne(not_entry, T_NEAR);
        mov(rsi, reinterpret_cast<u64>(hooks));
        // The page's helpers and handlers, past the builder: a call gives the closure's frame as
        // the frame at their entry (trace 11-06). The builder itself comes in as a callback.
        {
            Xbyak::Label not_helper;
            mov(rdx, r12);
            sub(rdx, qword[rsi + 8]);
            cmp(rdx, 0x1000);
            jb(not_helper);
            cmp(rdx, 0x2000);
            jae(not_helper);
            mov(rdx, qword[r15 + 0x78]);
            mov(qword[rsi + 40], rdx);
            L(not_helper);
        }
        mov(rdx, qword[r12]);
        mov(rcx, BuilderSig[0]);
        cmp(rdx, rcx);
        je(check_builder, T_NEAR);
        mov(rcx, PauseSig[0]);
        cmp(rdx, rcx);
        jne(not_entry, T_NEAR);
        for (int k = 1; k < 5; ++k) {
            mov(rcx, PauseSig[k]);
            cmp(qword[r12 + 8 * k], rcx);
            jne(not_entry, T_NEAR);
        }
        mov(qword[rsi + 0], r12);
        jmp(not_entry, T_NEAR);
        L(check_builder);
        for (int k = 1; k < 5; ++k) {
            mov(rcx, BuilderSig[k]);
            cmp(qword[r12 + 8 * k], rcx);
            jne(not_entry, T_NEAR);
        }
        mov(qword[rsi + 8], r12);
        cmp(r12, qword[rsi + 16]);
        jne(not_entry, T_NEAR);
        // Continue in our copy: the entry instruction reads its operands at the VM's pc.
        mov(rdx, qword[rsi + 24]);
        add(rdx, 4);
        mov(qword[r15 + 0x20], rdx);
        inc(qword[rsi + 32]);
        L(not_entry);
        mov(r11, reinterpret_cast<u64>(ring));
        cmp(byte[r11 + 24], 0);
        jne(done, T_NEAR);
        mov(rdx, qword[r11 + 8]);
        test(rdx, rdx);
        jnz(have_vm, T_NEAR);
        // Not found yet: a push of the Brightness label hash (op 1, literal 8-aligned).
        cmp(eax, 1);
        jne(done, T_NEAR);
        lea(rcx, ptr[r12 + 11]);
        and_(rcx, -8);
        mov(rdx, GammaHash);
        cmp(qword[rcx], rdx);
        jne(done, T_NEAR);
        mov(qword[r11 + 0], r12);
        mov(qword[r11 + 8], r15);
        mov(rdx, r15);
        L(have_vm);
        cmp(byte[r11 + 25], 0);
        je(done, T_NEAR);
        mov(edx, 1);
        lock();
        xadd(qword[r11 + 16], rdx);
        cmp(rdx, TraceCapacity);
        jae(set_full, T_NEAR);
        shl(rdx, 6);
        lea(rdx, ptr[r11 + rdx + 64]);
        mov(qword[rdx], r12);
        mov(rcx, qword[r12]);
        mov(qword[rdx + 8], rcx);
        mov(rcx, qword[r11 + 32]);
        mov(qword[rdx + 56], rcx);
        mov(rsi, qword[r15 + 0x78]); // script frame
        mov(qword[rdx + 48], rsi);
        mov(rcx, qword[r15 + 0x40]); // stack top
        mov(qword[rdx + 16], rcx);
        // Stack slots only with the top 24 bytes to 1 MB above the stack's base (+0x38), compared
        // unsigned: the first build read address -1 when the top was near 0 (crash 2026-11-01).
        mov(rsi, rcx);
        sub(rsi, qword[r15 + 0x38]);
        cmp(rsi, 24);
        jb(no_slots, T_NEAR);
        cmp(rsi, 0x100000);
        ja(no_slots, T_NEAR);
        mov(rsi, qword[rcx - 8]);
        mov(qword[rdx + 24], rsi);
        mov(rsi, qword[rcx - 16]);
        mov(qword[rdx + 32], rsi);
        L(no_slots);
        mov(qword[rdx + 40], r15); // which VM: all are recorded, around key presses
        jmp(done, T_NEAR);
        L(set_full);
        mov(byte[r11 + 24], 1);
        L(done);
        pop(r11);
        pop(rsi);
        pop(rdx);
        pop(rax);
        popfq();
        lea(rsp, ptr[rsp + 128]);
        // The original dispatch.
        movsxd(rcx, dword[rdi + rax * 4]);
        add(rcx, rdi);
        jmp(rcx);
    }
};

void InstallTracer(VAddr eboot_base) {
    u8* const site = reinterpret_cast<u8*>(eboot_base + DispatchAt);
    if (std::memcmp(site, DispatchBytes, sizeof(DispatchBytes)) != 0) {
        LOG_INFO(Core, "Game UI: script dispatch not the expected code - no trace");
        return;
    }
    if (const char* v = std::getenv("INFAMOUS_UI_TRACE"); v && v[0] == '1') {
        g_trace_enabled = true;
    }
    auto* ring = static_cast<TraceRing*>(VirtualAlloc(
        nullptr, g_trace_enabled ? sizeof(TraceRing) : offsetof(TraceRing, records),
        MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    auto* hooks = static_cast<ScriptHooks*>(
        VirtualAlloc(nullptr, sizeof(ScriptHooks), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    u8* const cave = AllocateTrampolineSpace(site, 2048);
    if (!ring || !hooks || !cave) {
        LOG_WARNING(Core, "Game UI: no memory for the script hooks");
        return;
    }
    try {
        DispatchCave gen(cave, 2048, ring, hooks);
    } catch (const Xbyak::Error& e) {
        LOG_WARNING(Core, "Game UI: trace cave failed ({})", static_cast<int>(e));
        return;
    }
    const s64 rel = reinterpret_cast<s64>(cave) - reinterpret_cast<s64>(site + 5);
    if (rel < INT32_MIN || rel > INT32_MAX) {
        return;
    }
    // jmp rel32 + a 4-byte nop over the 9 bytes (the game has not started).
    u8 patch[9] = {0xe9, 0, 0, 0, 0, 0x0f, 0x1f, 0x40, 0x00};
    const s32 rel32 = static_cast<s32>(rel);
    std::memcpy(patch + 1, &rel32, 4);
    DWORD old_protect = 0;
    if (!VirtualProtect(site, sizeof(patch), PAGE_EXECUTE_READWRITE, &old_protect)) {
        return;
    }
    std::memcpy(site, patch, sizeof(patch));
    VirtualProtect(site, sizeof(patch), old_protect, &old_protect);
    FlushInstructionCache(GetCurrentProcess(), site, sizeof(patch));
    g_trace = ring;
    g_hooks = hooks;
    LOG_INFO(Core, "Game UI: script hooks in (Options rows{}); cave at {}",
             g_trace_enabled ? ", script trace" : "", fmt::ptr(cave));
}

void WriteLogFile(const std::string& name, const void* data, size_t size) {
    const auto path = Common::FS::GetUserPath(Common::FS::PathType::LogDir) / name;
    std::ofstream out{path, std::ios::binary | std::ios::trunc};
    out.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
}

/// Writes what the cave gathered: the code around the Brightness push once, the steps when the
/// ring is full or `flush` (the pause menu closed).
void DrainTrace(bool flush) {
    std::scoped_lock lock{g_trace_mutex};
    if (!g_trace || g_trace_chunks >= TraceChunks) {
        return;
    }
    const u64 found = g_trace->found_pc;
    if (found != 0 && !g_code_dumped) {
        g_code_dumped = true;
        // 32 KB each side, within the committed region it's in.
        MEMORY_BASIC_INFORMATION info{};
        VirtualQuery(reinterpret_cast<const void*>(found), &info, sizeof(info));
        const u64 region_lo = reinterpret_cast<u64>(info.BaseAddress);
        const u64 start = std::max(found - 0x8000, region_lo);
        const u64 end = std::min(found + 0x8000, region_lo + info.RegionSize);
        std::vector<u8> code(16 + (end - start));
        std::memcpy(code.data(), &start, 8);
        std::memcpy(code.data() + 8, &found, 8);
        std::memcpy(code.data() + 16, reinterpret_cast<const void*>(start), end - start);
        WriteLogFile("ui_code.bin", code.data(), code.size());
        LOG_INFO(Core, "Game UI: Options page code: Brightness push at {:#x}, VM {:#x} ({:#x}-{:#x} "
                       "dumped)",
                 found, g_trace->vm, start, end);
    }
    const u64 count = std::min<u64>(g_trace->count, TraceCapacity);
    if (count == 0 || (!g_trace->full && !flush)) {
        return;
    }
    const std::string name = fmt::format("ui_trace_{}.bin", g_trace_chunks++);
    WriteLogFile(name, g_trace->records, count * sizeof(TraceRecord));
    LOG_INFO(Core, "Game UI: {} script steps written to {}", count, name);
    g_trace->count = 0;
    g_trace->full = 0;
}

/// The builder at `at` is the open-world one this was made for (its size, its "VIDEO" header and
/// "Subtitles" row where expected).
bool BuilderMatches(const u8* at) {
    const auto qword = [at](u64 off) {
        u64 v;
        std::memcpy(&v, at + off, 8);
        return v;
    };
    const auto dword = [at](u64 off) {
        u32 v;
        std::memcpy(&v, at + off, 4);
        return v;
    };
    for (int k = 0; k < 5; ++k) {
        if (qword(8 * k) != BuilderSig[k]) {
            return false;
        }
    }
    return at[BuilderSize - 4] == 0x26 &&                                  // return
           at[VideoHeaderAt] == 0x01 && qword(VideoHeaderAt + 8) == CatVideoHash &&
           at[VideoHeaderAt + 0x14] == 0x07 && dword(VideoHeaderAt + 0x18) == 0x220 &&
           at[SubtitlesRowAt] == 0x01 && qword(SubtitlesRowAt + 8) == SubtitlesHash &&
           at[SubtitlesRowAt + 0x24] == 0x07 && dword(SubtitlesRowAt + 0x28) == 0x250;
}

/// The builder after the pause page in the same loaded script, within 4 MB.
const u8* FindBuilderAfter(const u8* pause) {
    MEMORY_BASIC_INFORMATION info{};
    if (!pause || VirtualQuery(pause, &info, sizeof(info)) == 0 || info.State != MEM_COMMIT) {
        return nullptr;
    }
    const u8* const region_end = static_cast<const u8*>(info.BaseAddress) + info.RegionSize;
    const u8* const end = std::min(region_end, pause + 0x400000);
    u8 sig[40];
    std::memcpy(sig, BuilderSig, sizeof(sig));
    for (const u8* at = pause; at + BuilderSize <= end; at += 4) {
        at = std::search(at, end, std::begin(sig), std::end(sig));
        if (at + BuilderSize > end) {
            break;
        }
        if (BuilderMatches(at)) {
            return at;
        }
    }
    return nullptr;
}

const u8* g_copy_source = nullptr;
std::vector<u8> g_copy_snapshot;
/// The PC Settings page: the game's Options page built by our copy (its rows ours only). Asked
/// for from the pause screen; ends when the Options page closes.
std::atomic<bool> g_pc_mode{false};
u64 g_pc_builds_at_start = 0;
bool g_pc_built = false;
size_t g_title_slot = SIZE_MAX; ///< the text entry for the page's title while in PC mode
u64 g_pc_copy = 0;
bool g_pc_seen_page = false;
/// A text id nothing asks for (the lookup is also called with -1 for "no text").
constexpr u64 InertId = 1;
u64 g_pc_builder = 0;

/// Our rows of the Options page: what each value id stands for, and each row's value table
/// (the order it is shown in starts at the current choice: a row starts at its table's first).
struct PcRow {
    std::string key;
    std::vector<u64> value_hashes; ///< in the settings' order
    u64* table = nullptr;          ///< {u64* values, u64 count, u64 7} + the values
    int current = 0;
    std::vector<std::string> names;
    int group = 0;
    bool live = true;
    int started_with = 0; ///< The choice when the page was first made.
    std::string locked;   ///< Why the rules hold it just now (empty = they don't).
    int last_asked = 0;   ///< The value text the game last asked for: its position in the row.
    u64 ignore_until = 0; ///< Menu updates: a fallback step just applied, late texts don't count.
};
std::vector<PcRow> g_pc_rows;
/// The rows change on the game's thread; the mouse asks about them from the overlay's.
std::mutex g_pc_rows_mutex;
/// Steps asked for with the mouse, until the game shows them or the time is up (game thread).
struct PcStep {
    int row;
    int from;
    int to;
    u64 due; ///< MenuUpdate count; 0 until it first sees the step
};
std::vector<PcStep> g_pc_steps;
std::unordered_map<u64, std::pair<size_t, int>> g_value_of; ///< value id -> row, choice
u64 g_seen_done = 0;          ///< text ids handled so far
u64 g_quiet_until = 0;        ///< frames (MenuUpdate calls) to ignore value ids until
u64 g_menu_updates = 0;
u64 g_builds_seen = 0;
u64 g_text_template[4] = {};  ///< a real language record, copied for ours

/// A real language record to copy for ours, once the text system has one.
bool GetTextTemplate() {
    if (g_text_template[1] != 0) {
        return true;
    }
    const auto lookup = reinterpret_cast<TextLookupFnT>(g_base + TextLookupAt);
    const u64 record = lookup(g_base + TextManager, 0xc6625c1fb39dfeba /* u_options_val_on */, 0);
    if (record == 0) {
        return false;
    }
    std::memcpy(g_text_template, reinterpret_cast<const void*>(record), sizeof(g_text_template));
    return true;
}

/// Our text: a record that answers `id` with `text`.
std::mutex g_text_mutex; ///< Adding our texts (game thread and the overlay's).

void AddText(u64 id, const std::string& text) {
    std::scoped_lock lock{g_text_mutex};
    if (!g_texts || g_texts->count >= MaxTexts) {
        return;
    }
    for (u64 i = 0; i < g_texts->count; ++i) {
        if (g_texts->entries[i].hash == id) {
            return;
        }
    }
    // "id\0Text\0" as the language packs keep it; never freed.
    auto* str = new char[text.size() + 3]{};
    str[0] = 'x';
    std::memcpy(str + 2, text.c_str(), text.size());
    auto* record = new u64[4];
    std::memcpy(record, g_text_template, sizeof(g_text_template));
    record[1] = reinterpret_cast<u64>(str);
    g_texts->entries[g_texts->count] = {id, reinterpret_cast<u64>(record)};
    std::atomic_thread_fence(std::memory_order_release);
    ++g_texts->count;
}

bool GetTextTemplate();
bool g_prompt_added = false;

/// The pause screen's "[G] Options and Saves" prompt gets "[P] PC Settings" after it, in the
/// game's own prompt bar and font (the KBM text prompts write keys as plain text there too).
void AddPcPrompt() {
    if (!g_texts || !GetTextTemplate()) {
        return;
    }
    const auto lookup = reinterpret_cast<TextLookupFnT>(g_base + TextLookupAt);
    DeviceText::Find([&](u64 hash) { return lookup(g_base + TextManager, hash, 0); });
    static const char* game_text = nullptr;
    if (g_prompt_added) {
        // The game's part follows the device (DeviceText); P is the keyboard's.
        static u64* ours = [] -> u64* {
            for (u64 i = 0; i < g_texts->count; ++i) {
                if (g_texts->entries[i].hash == SettingsPromptHash) {
                    return reinterpret_cast<u64*>(g_texts->entries[i].record);
                }
            }
            return nullptr;
        }();
        static auto shown = Render::TexReplace::InputDevice::KeyboardMouse;
        static std::string last = game_text;
        const auto device = Render::TexReplace::ActiveDevice();
        if (ours && (device != shown || last != game_text)) {
            shown = device;
            last = game_text;
            std::string text = last;
            if (device == Render::TexReplace::InputDevice::KeyboardMouse) {
                text += std::string{"     "} + PcPromptText;
            }
            auto* str = new char[text.size() + 3]{}; // never freed: a text box may still read it
            str[0] = 'x';
            std::memcpy(str + 2, text.c_str(), text.size());
            ours[1] = reinterpret_cast<u64>(str);
        }
        return;
    }
    const u64 record = lookup(g_base + TextManager, SettingsPromptHash, 0);
    if (record == 0) {
        return;
    }
    const char* id = *reinterpret_cast<const char* const*>(record + 8);
    if (!id) {
        return;
    }
    const char* text = id + std::strlen(id) + 1;
    game_text = text;
    g_prompt_added = true;
    AddText(SettingsPromptHash, std::string{text} + "     " + PcPromptText);
    LOG_INFO(Core, "Game UI: pause screen prompt \"{}\" gets \"{}\"", text, PcPromptText);
}

/// Writes each row's table so it starts at the current choice.
void FillTables() {
    for (auto& row : g_pc_rows) {
        const int n = static_cast<int>(row.value_hashes.size());
        u64* values = row.table + 3;
        for (int i = 0; i < n; ++i) {
            values[i] = row.value_hashes[(row.current + i) % n];
        }
        row.last_asked = row.current;
    }
}

/// The rows as the settings have them now: a rule may have moved or locked others.
void SyncPcRows() {
    const auto rows_now = ImGui::PcSettings::GameRows();
    std::scoped_lock pc_rows_lock{g_pc_rows_mutex};
    for (const auto& now : rows_now) {
        for (auto& row : g_pc_rows) {
            if (row.key == now.key) {
                row.current = now.index;
                row.locked = now.locked;
            }
        }
    }
}

/// The rows (header and settings) as script: copies of the page's own header and enum row with
/// our ids and tables in. Empty if the text hook or a language record isn't there.
std::vector<u8> MakePcRows(const u8* builder) {
    if (!g_texts || !GetTextTemplate()) {
        return {};
    }
    const auto rows = ImGui::PcSettings::GameRows();
    const auto& groups = ImGui::PcSettings::GameGroups();
    std::scoped_lock pc_rows_lock{g_pc_rows_mutex};
    g_pc_rows.clear();
    g_value_of.clear();
    std::vector<u8> code(4, 0); // op 0: no-op
    const auto put = [&](u64 at, u64 size, std::initializer_list<std::pair<u64, u64>> literals) {
        const size_t start = code.size();
        code.insert(code.end(), builder + at, builder + at + size);
        for (const auto& [offset, value] : literals) {
            std::memcpy(code.data() + start + offset, &value, 8);
        }
    };
    int group = -1;
    for (const auto& row : rows) {
        if (row.group != group) {
            group = row.group;
            const std::string& name = groups[std::clamp<size_t>(group, 0, groups.size() - 1)];
            const u64 id = NameHash("u_pc_group_" + name);
            AddText(id, name);
            put(VideoHeaderAt, VideoHeaderSize, {{8, id}});
        }
        PcRow pc{row.key, {}, nullptr, row.index};
        pc.names = row.names;
        pc.group = row.group;
        pc.live = row.live;
        pc.started_with = row.index;
        pc.locked = row.locked;
        const u64 label = NameHash("u_pc_" + row.key);
        AddText(label, row.label);
        for (size_t v = 0; v < row.names.size(); ++v) {
            const u64 id = NameHash("u_pc_" + row.key + "=" + std::to_string(v));
            // Blank: the game's row keeps the text it first asked for, so it showed DLAA with
            // Balanced set (11-06). The menu mouse draws what each row is set to.
            AddText(id, " ");
            pc.value_hashes.push_back(id);
            g_value_of[id] = {g_pc_rows.size(), static_cast<int>(v)};
        }
        pc.table = new u64[3 + pc.value_hashes.size()];
        pc.table[0] = reinterpret_cast<u64>(pc.table + 3);
        pc.table[1] = pc.value_hashes.size();
        pc.table[2] = 7;
        put(SubtitlesRowAt, SubtitlesRowSize,
            {{8, label}, {0x18, reinterpret_cast<u64>(pc.table)}});
        g_pc_rows.push_back(std::move(pc));
    }
    FillTables();
    return code;
}

/// Game thread, every pause menu frame: a value id of ours asked for after the page was built
/// is the row showing a new choice: saved and applied.
void HandleValueTexts() {
    ++g_menu_updates;
    if (!g_texts || !g_hooks) {
        return;
    }
    if (g_hooks->redirects != g_builds_seen) {
        // The page was (re)built: its rows ask for their first values now, not the player.
        g_builds_seen = g_hooks->redirects;
        g_quiet_until = g_menu_updates + 3;
    }
    const u64 seen = g_texts->seen_count;
    bool changed = false;
    for (; g_seen_done < seen; ++g_seen_done) {
        const u64 id = g_texts->seen[g_seen_done % SeenRing];
        const auto it = g_value_of.find(id);
        if (it == g_value_of.end()) {
            continue;
        }
        // A text asked for is the game's position in the row moving. Only how far counts: rules
        // move rows the game knows nothing of, so its position no longer says the choice.
        auto& row = g_pc_rows[it->second.first];
        const int asked = it->second.second;
        const int n = static_cast<int>(row.value_hashes.size());
        int delta = (asked - row.last_asked + n) % n;
        row.last_asked = asked;
        if (delta == 0 || g_menu_updates < g_quiet_until || g_menu_updates < row.ignore_until) {
            continue;
        }
        if (delta > n / 2) {
            delta -= n;
        }
        int to = (row.current + delta + n) % n;
        {
            std::scoped_lock pc_rows_lock{g_pc_rows_mutex};
            // The mouse's step that this shows.
            const int row_index = it->second.first;
            std::erase_if(g_pc_steps, [&](const PcStep& step) {
                if (step.row != row_index) {
                    return false;
                }
                to = step.to;
                return true;
            });
            row.current = to;
        }
        LOG_INFO(Core, "Game UI: PC row {} -> choice {}", row.key, to);
        ImGui::PcSettings::SetGameRow(row.key, to);
        changed = true;
    }
    {
        // A step the game hasn't shown after ~20 of its frames is applied here, so a click always
        // changes the setting, and the log says the page didn't ask for the value's text.
        std::vector<std::pair<int, int>> apply;
        {
            std::scoped_lock pc_rows_lock{g_pc_rows_mutex};
            std::erase_if(g_pc_steps, [&](PcStep& step) {
                if (step.row >= static_cast<int>(g_pc_rows.size())) {
                    return true;
                }
                if (step.due == 0) {
                    step.due = g_menu_updates + 8;
                    return false;
                }
                if (g_pc_rows[step.row].current != step.from) {
                    return true; // the game showed it
                }
                if (g_menu_updates < step.due) {
                    return false;
                }
                g_pc_rows[step.row].current = step.to;
                apply.emplace_back(step.row, step.to);
                return true;
            });
        }
        for (const auto& [row, to] : apply) {
            LOG_INFO(Core, "Game UI: PC row {} -> choice {} (the page didn't show it)",
                     g_pc_rows[row].key, to);
            ImGui::PcSettings::SetGameRow(g_pc_rows[row].key, to);
            g_pc_rows[row].ignore_until = g_menu_updates + 30;
            changed = true;
        }
    }
    if (changed) {
        SyncPcRows();
    }
    if (g_menu_updates >= g_quiet_until && g_menu_updates == g_quiet_until) {
        // Ready for the next build: tables start at the current choices again.
        FillTables();
    }
}

/// Game thread, while the pause menu shows: makes the builder's copy with our rows once the
/// builder is known, and points the cave at it (again if the script was loaded anew).
void PrepareOptionsCopy() {
    if (!g_hooks) {
        return;
    }
    const u8* builder = reinterpret_cast<const u8*>(g_hooks->builder_pc);
    if (!builder || !BuilderMatches(builder)) {
        builder = FindBuilderAfter(reinterpret_cast<const u8*>(g_hooks->pause_pc));
    }
    if (!builder) {
        return;
    }
    if (builder == g_copy_source &&
        std::memcmp(builder, g_copy_snapshot.data(), BuilderSize) == 0) {
        return;
    }
    const std::vector<u8> rows = MakePcRows(builder);
    // Instruction lengths depend on the address mod 8: the copy keeps the builder's, and the rows
    // (each from an 8-aligned place, to one) are a multiple of 8 long.
    if (rows.empty()) {
        return;
    }
    // The page's rows out, ours in: the rest keeps its place mod 8 (both 4 mod 8 long).
    const size_t total = BuilderSize - (InsertAt - RowsFrom) + rows.size();
    if (rows.size() % 8 != (InsertAt - RowsFrom) % 8) {
        return;
    }
    auto* buffer = static_cast<u8*>(
        VirtualAlloc(nullptr, total + 16, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!buffer) {
        return;
    }
    u8* const copy = buffer + (reinterpret_cast<u64>(builder) & 7);
    std::memcpy(copy, builder, RowsFrom);
    std::memcpy(copy + RowsFrom, rows.data(), rows.size());
    std::memcpy(copy + RowsFrom + rows.size(), builder + InsertAt, BuilderSize - InsertAt);
    g_copy_source = builder;
    g_copy_snapshot.assign(builder, builder + BuilderSize);
    if (g_title_slot == SIZE_MAX && g_texts && g_texts->count < MaxTexts) {
        AddText(InertId, "PC SETTINGS"); // its id is the Options title's while in PC mode
        g_title_slot = g_texts->count - 1;
    }
    // Old copies stay: a build may still be returning through one. The cave only goes to it
    // in PC mode.
    g_pc_copy = reinterpret_cast<u64>(copy);
    g_pc_builder = reinterpret_cast<u64>(builder);
    g_hooks->redirect_to = g_pc_copy;
    g_hooks->redirect_for = g_pc_mode ? g_pc_builder : 0;
    LOG_INFO(Core, "Game UI: Options builder at {:#x}: PC Settings copy at {} with {} rows "
                   "({} bytes)",
             reinterpret_cast<u64>(builder), fmt::ptr(copy), g_pc_rows.size(), rows.size());
}

// Game thread only.
u64 g_seen_menu = 0;
u64 g_seen_items = 0;
s32 g_seen_count = -1;
s32 g_seen_actions = -1;
u32 g_generation = 0;
s64 g_last_focus = -2;
u32 g_dumps = 0;
u32 g_focus_lines = 0;
/// The focused item's bytes last frame, to log what a value change writes (its value index).
u64 g_diff_item = 0;
std::vector<u8> g_diff_bytes;
u32 g_diff_lines = 0;
constexpr size_t DiffBytes = 0x600;

template <typename T>
T Read(const u8* p, u32 off) {
    T v;
    std::memcpy(&v, p + off, sizeof(T));
    return v;
}

u64 NameOf(const u8* obj) {
    const u8* data = Read<const u8*>(obj, DataOff);
    return data ? Read<u64>(data, 0x18) : 0;
}

s32 KindOf(u8* obj) {
    const u8* vtable = Read<const u8*>(obj, 0);
    return vtable ? reinterpret_cast<KindFnT>(Read<u64>(vtable, 0x28))(obj) : -1;
}

struct Action {
    s32 type;
    u32 mask;
    s64 from;
    s64 to;
};

std::vector<Action> ReadActions(const u8* menu) {
    std::vector<Action> out;
    const u8* arr = Read<const u8*>(menu, ActionsOff);
    const s32 n = Read<s32>(menu, ActionCountOff);
    if (!arr || n <= 0 || n > MaxItems) {
        return out;
    }
    out.resize(n);
    for (s32 i = 0; i < n; ++i) {
        const u8* a = arr + i * 24;
        out[i] = {Read<s32>(a, 0), Read<u32>(a, 4), Read<s64>(a, 8), Read<s64>(a, 16)};
    }
    return out;
}

/// Item keys the D-pad reaches from `focus` (navigation actions only).
std::unordered_set<s64> Reachable(const std::vector<Action>& actions, s64 focus) {
    std::unordered_set<s64> seen{focus};
    std::vector<s64> todo{focus};
    while (!todo.empty()) {
        const s64 at = todo.back();
        todo.pop_back();
        for (const auto& a : actions) {
            if (a.type == 0 && (a.from == -1 || a.from == at) && seen.insert(a.to).second) {
                todo.push_back(a.to);
            }
        }
    }
    return seen;
}

/// The menu whose joystick drives `menu` (walks parents while it has no joystick of its own), as
/// the update does, and whether that joystick is active.
bool JoystickActive(u8* menu) {
    u8* m = menu;
    for (int depth = 0; depth < 8 && m && Read<s32>(m, JoyIdOff) == -1; ++depth) {
        m = Read<u8*>(m, ParentOff);
        if (m && KindOf(m) != MenuKind) {
            return false;
        }
    }
    if (!m) {
        return false;
    }
    u8* joy = Read<u8*>(m, JoystickOff);
    if (!joy) {
        return false;
    }
    const u8* vtable = Read<const u8*>(joy, 0);
    return reinterpret_cast<BoolFnT>(Read<u64>(vtable, 0x60))(joy) != 0;
}

/// Readable bytes at `p`, up to `want` (stops at the end of its committed region).
size_t Readable(const u8* p, size_t want) {
    MEMORY_BASIC_INFORMATION info{};
    if (VirtualQuery(p, &info, sizeof(info)) == 0 || info.State != MEM_COMMIT ||
        (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) {
        return 0;
    }
    const auto end = static_cast<const u8*>(info.BaseAddress) + info.RegionSize;
    return std::min(want, static_cast<size_t>(end - p));
}

u64 VtableOf(const u8* obj) {
    const u64 vtable = Read<u64>(obj, 0);
    return vtable >= g_base ? vtable - g_base : vtable;
}

std::string Hex(const u8* p, size_t n) {
    std::string out;
    out.reserve(n * 2);
    for (size_t i = 0; i < n; ++i) {
        out += fmt::format("{:02x}", p[i]);
    }
    return out;
}

/// Everything about a menu, to map it offline (docs/RE_UI.md): no guest calls here.
void DumpMenu(u8* menu, const std::vector<Item>& items, const std::vector<Action>& actions) {
    if (g_dumps >= 80) {
        return;
    }
    ++g_dumps;
    LOG_INFO(Core, "Game UI: menu {:#x} gen {} name {:016x} vt {:#x} pause_menu {} joyid {} "
                   "items {} actions {} focus {:#x}",
             reinterpret_cast<u64>(menu) - g_base, g_generation, NameOf(menu), VtableOf(menu),
             Read<u8>(menu, PauseMenuOff), Read<s32>(menu, JoyIdOff), items.size(), actions.size(),
             Read<s64>(menu, FocusOff));
    const u8* arr = Read<const u8*>(menu, ItemsOff);
    bool plausible = items.size() >= 2;
    for (size_t i = 0; i < items.size(); ++i) {
        const u8* item = Read<const u8*>(arr, static_cast<u32>(i * 16 + 8));
        const auto& it = items[i];
        plausible = plausible && it.left >= -1.0f && it.right <= 1921.0f && it.top >= -1.0f &&
                    it.bottom <= 1081.0f && it.right > it.left && it.bottom > it.top;
        if (!item) {
            continue;
        }
        const u8* data = Read<const u8*>(item, DataOff);
        LOG_INFO(Core, "Game UI:   item {:#x} name {:016x} vt {:#x} rect ({:.1f} {:.1f} {:.1f} "
                       "{:.1f}) focus {} reach {} data {}",
                 it.key, NameOf(item), VtableOf(item), it.left, it.top, it.right, it.bottom,
                 Read<u8>(item, HasFocusOff), it.reachable,
                 data ? Hex(data, Readable(data, 0x60)) : std::string{"-"});
        const u8* parent = Read<const u8*>(item, ParentOff);
        for (int depth = 0; depth < 4 && parent && i < 3; ++depth) {
            LOG_INFO(Core, "Game UI:     parent {} name {:016x} vt {:#x} rect ({:.1f} {:.1f} "
                           "{:.1f} {:.1f}) m0 ({:.3f} {:.3f} {:.3f} {:.3f})",
                     depth, NameOf(parent), VtableOf(parent), Read<float>(parent, RectOff),
                     Read<float>(parent, RectOff + 4), Read<float>(parent, RectOff + 8),
                     Read<float>(parent, RectOff + 12), Read<float>(parent, MatrixOff),
                     Read<float>(parent, MatrixOff + 4), Read<float>(parent, MatrixOff + 8),
                     Read<float>(parent, MatrixOff + 12));
            parent = Read<const u8*>(parent, ParentOff);
        }
    }
    for (const auto& a : actions) {
        LOG_INFO(Core, "Game UI:   action type {} mask {:#x} from {:#x} to {:#x}", a.type, a.mask,
                 a.from, a.to);
    }
    LOG_INFO(Core, "Game UI:   rects {} as 1080p screen space", plausible ? "fit" : "don't fit");
}

/// Logs the dwords of the focused item that change while it stays focused (a value change on an
/// Options row: Left / Right), to find where a row keeps its value.
void DiffFocused(const u8* menu, s64 focus) {
    if (g_diff_lines >= 400) {
        return;
    }
    const u8* arr = Read<const u8*>(menu, ItemsOff);
    const s32 count = Read<s32>(menu, ItemCountOff);
    const u8* item = nullptr;
    for (s32 i = 0; i < count; ++i) {
        if (Read<s64>(arr, i * 16) == focus) {
            item = Read<const u8*>(arr, i * 16 + 8);
        }
    }
    if (!item) {
        g_diff_item = 0;
        return;
    }
    const size_t n = Readable(item, DiffBytes) & ~size_t{3};
    if (reinterpret_cast<u64>(item) != g_diff_item || g_diff_bytes.size() != n) {
        g_diff_item = reinterpret_cast<u64>(item);
        g_diff_bytes.assign(item, item + n);
        return;
    }
    for (size_t off = 0; off < n && g_diff_lines < 400; off += 4) {
        u32 was, now;
        std::memcpy(&was, g_diff_bytes.data() + off, 4);
        std::memcpy(&now, item + off, 4);
        if (was != now) {
            ++g_diff_lines;
            LOG_INFO(Core, "Game UI: focused {:#x} +{:#x}: {:#x} -> {:#x}", focus, off, was, now);
        }
    }
    g_diff_bytes.assign(item, item + n);
}

void PS4_SYSV_ABI MenuUpdate(u8* input) {
    u8* const menu = input ? input - InputInterfaceOff : nullptr;
    u8* const top = *reinterpret_cast<u8**>(g_base + TopMenuGlobal);
    if (menu == nullptr || menu != top) {
        g_original(menu);
        return;
    }
    const u8* arr = Read<const u8*>(menu, ItemsOff);
    const s32 count = Read<s32>(menu, ItemCountOff);
    const s32 action_count = Read<s32>(menu, ActionCountOff);
    if (count < 0 || count > MaxItems || (count > 0 && arr == nullptr)) {
        g_original(menu);
        return;
    }
    const bool changed = reinterpret_cast<u64>(menu) != g_seen_menu ||
                         reinterpret_cast<u64>(arr) != g_seen_items || count != g_seen_count ||
                         action_count != g_seen_actions;
    if (changed) {
        ++g_generation;
        g_seen_menu = reinterpret_cast<u64>(menu);
        g_seen_items = reinterpret_cast<u64>(arr);
        g_seen_count = count;
        g_seen_actions = action_count;
        g_last_focus = -2;
    }
    AddPcPrompt();
    PrepareOptionsCopy();
    HandleValueTexts();
    if (g_pc_mode && g_hooks) {
        if (g_hooks->redirects != g_pc_builds_at_start) {
            g_pc_built = true;
        }
        const bool on_page = NameOf(menu) == OptionsMenuName;
        g_pc_seen_page = g_pc_seen_page || (g_pc_built && on_page);
        // Built, shown, and the Options page has gone (back to the pause screen): PC mode ends.
        if (g_pc_seen_page && !on_page) {
            g_pc_mode = false;
            g_pc_built = false;
            g_pc_seen_page = false;
            g_hooks->redirect_for = 0;
            if (g_title_slot != SIZE_MAX) {
                g_texts->entries[g_title_slot].hash = InertId;
            }
            LOG_INFO(Core, "Game UI: PC Settings page closed");
        }
    }
    const auto actions = ReadActions(menu);
    const bool accepts = Read<s32>(menu, FrozenOff) < 1 && JoystickActive(menu);

    // A focus the pointer asked for, if still this menu and reachable by the D-pad.
    Request request;
    {
        std::scoped_lock lock{g_mutex};
        request = std::exchange(g_request, Request{});
    }
    const s64 focus_before = Read<s64>(menu, FocusOff);
    if (accepts && request.menu == reinterpret_cast<u64>(menu) &&
        request.generation == g_generation && request.key != focus_before &&
        Reachable(actions, focus_before).contains(request.key)) {
        g_set_focus(menu, request.key);
    }

    const s64 focus = Read<s64>(menu, FocusOff);
    const auto reach = Reachable(actions, focus);
    Snapshot snap;
    snap.menu = reinterpret_cast<u64>(menu);
    snap.generation = g_generation;
    snap.name = NameOf(menu);
    snap.focus = focus;
    snap.pause_menu = Read<u8>(menu, PauseMenuOff) != 0;
    snap.accepts_input = accepts;
    snap.story_scrolls = snap.name == TitleMenuName && Read<float>(menu, TitleScrollOff) > 0.0f;
    // The hub has 9 actions, among them 0x10 (log 11-06); an opened card 6.
    snap.hub_actions = std::ranges::any_of(actions, [](const Action& a) { return a.mask == 0x10; });
    snap.taken = Clock::now();
    snap.items.reserve(count);
    for (s32 i = 0; i < count; ++i) {
        const s64 key = Read<s64>(arr, i * 16);
        const u8* item = Read<const u8*>(arr, i * 16 + 8);
        Item it{key, 0, 0, 0, 0, key == focus, reach.contains(key)};
        if (item) {
            it.left = Read<float>(item, RectOff);
            it.top = Read<float>(item, RectOff + 4);
            it.right = Read<float>(item, RectOff + 8);
            it.bottom = Read<float>(item, RectOff + 12);
        }
        snap.items.push_back(it);
    }
    if (changed) {
        DumpMenu(menu, snap.items, actions);
    }
    if (focus == g_last_focus) {
        DiffFocused(menu, focus);
    }

    if (focus != g_last_focus) {
        if (g_last_focus != -2 && g_focus_lines < 300) {
            ++g_focus_lines;
            const auto it = std::find_if(snap.items.begin(), snap.items.end(),
                                         [&](const Item& i) { return i.key == focus; });
            if (it != snap.items.end()) {
                LOG_INFO(Core, "Game UI: focus {:#x} -> {:#x} rect ({:.1f} {:.1f} {:.1f} {:.1f}){}",
                         g_last_focus, focus, it->left, it->top, it->right, it->bottom,
                         focus != focus_before ? " (pointer)" : "");
            } else {
                LOG_INFO(Core, "Game UI: focus {:#x} -> {:#x} (not an item)", g_last_focus, focus);
            }
        }
        g_last_focus = focus;
    }
    {
        std::scoped_lock lock{g_mutex};
        g_snapshot = std::move(snap);
    }
    g_original(menu);
}

} // Anonymous namespace

void Install(VAddr eboot_base, u64 eboot_size) {
    if (g_installed.load() || eboot_size <= TopMenuGlobal + 8) {
        return;
    }
    if (const char* v = std::getenv("INFAMOUS_GAME_UI"); v && v[0] == '0') {
        LOG_INFO(Core, "Game UI: off (INFAMOUS_GAME_UI=0)");
        return;
    }
    auto* const slot = reinterpret_cast<u64*>(eboot_base + InputSlot);
    const bool matches =
        *slot == eboot_base + InputThunk &&
        std::memcmp(reinterpret_cast<const void*>(eboot_base + InputThunk), InputThunkBytes,
                    sizeof(InputThunkBytes)) == 0 &&
        std::memcmp(reinterpret_cast<const void*>(eboot_base + UpdateFn), UpdateStart,
                    sizeof(UpdateStart)) == 0 &&
        std::memcmp(reinterpret_cast<const void*>(eboot_base + SetFocusFn), SetFocusStart,
                    sizeof(SetFocusStart)) == 0 &&
        std::memcmp(reinterpret_cast<const void*>(eboot_base + TopMenuLeaAt), TopMenuLea,
                    sizeof(TopMenuLea)) == 0;
    if (!matches) {
        LOG_INFO(Core, "Game UI: the menu code isn't the one this was made for - pointer uses the "
                       "picture of the menu instead");
        return;
    }
    g_base = eboot_base;
    g_original = reinterpret_cast<UpdateFnT>(eboot_base + UpdateFn);
    g_set_focus = reinterpret_cast<SetFocusFnT>(eboot_base + SetFocusFn);
    DWORD old_protect = 0;
    if (!VirtualProtect(slot, sizeof(u64), PAGE_READWRITE, &old_protect)) {
        LOG_WARNING(Core, "Game UI: VirtualProtect failed - off");
        return;
    }
    *slot = reinterpret_cast<u64>(&MenuUpdate);
    VirtualProtect(slot, sizeof(u64), old_protect, &old_protect);
    g_installed.store(true, std::memory_order_release);
    InstallTracer(eboot_base);
    InstallTextHook(eboot_base);
    DeviceText::Install();
    LOG_INFO(Core, "Game UI: CMenu input hook in (slot {:#x}, vtable {:#x})", eboot_base + InputSlot,
             eboot_base + MenuVtable);
}

void OnFrame(bool menu_visible, u64 frame_number) {
    if (!g_trace) {
        return;
    }
    g_trace->frame_number = frame_number;
    if (g_hooks) {
        static u64 logged_redirects = 0;
        if (g_hooks->redirects != logged_redirects) {
            logged_redirects = g_hooks->redirects;
            LOG_INFO(Core, "Game UI: Options page built from our copy ({} times)", logged_redirects);
        }
    }
    if (!g_trace_enabled) {
        return;
    }
    const bool was = g_trace->armed != 0;
    // The frames after each key press, in every script VM: the Options page's VM runs nothing
    // while its selection moves (11-06 trace), and all of them all the time would be too much.
    const bool arm = menu_visible && frame_number < g_trace_until.load();
    g_trace->armed = arm ? 1 : 0;
    // Written in parts as it goes too, so a crash loses little.
    DrainTrace((was && !arm) || g_trace->count >= 200000);
}

void OnMenuKey(const char* key, u64 frame_number) {
    if (g_trace && g_trace_enabled) {
        g_trace_until.store(frame_number + 24);
        LOG_INFO(Core, "Game UI: key {} at frame {}", key, frame_number);
    }
}

bool PcPromptInGame() {
    return g_prompt_added && OptionsRowsReady();
}

void RequestPcPage() {
    if (!g_hooks || g_pc_copy == 0) {
        return;
    }
    g_pc_builds_at_start = g_hooks->redirects;
    g_pc_built = false;
    g_pc_seen_page = false;
    // The page shows the settings as they are now (settings.ini, live changes elsewhere).
    SyncPcRows();
    FillTables();
    if (g_title_slot != SIZE_MAX) {
        g_texts->entries[g_title_slot].hash = OptionsTitleHash;
    }
    g_hooks->redirect_for = g_pc_builder;
    g_pc_mode = true;
    LOG_INFO(Core, "Game UI: PC Settings page asked for");
}

bool PcPageShown() {
    return g_pc_mode.load(std::memory_order_relaxed) && OnSubPage();
}

bool OptionsRowsReady() {
    return g_hooks && g_pc_copy != 0 && g_texts != nullptr;
}

bool Installed() {
    return g_installed.load(std::memory_order_acquire);
}

std::optional<Snapshot> Latest() {
    std::scoped_lock lock{g_mutex};
    if (g_snapshot.menu == 0 || Clock::now() - g_snapshot.taken > std::chrono::milliseconds{250}) {
        return std::nullopt;
    }
    return g_snapshot;
}

bool TitleMenuUp() {
    const auto snap = Latest();
    return snap && snap->name == TitleMenuName && !snap->story_scrolls;
}

bool OnlyTitleOrNone() {
    const auto snap = Latest();
    return !snap || snap->name == TitleMenuName;
}

bool OnTitle() {
    const auto snap = Latest();
    return snap && snap->name == TitleMenuName;
}

bool PauseMenuUp() {
    const auto snap = Latest();
    return snap && snap->pause_menu && snap->name != TitleMenuName;
}

bool OnPauseScreen() {
    const auto snap = Latest();
    return snap && snap->name == PauseMenuName;
}

bool OnPauseHub() {
    const auto snap = Latest();
    return snap && snap->name == PauseMenuName && snap->hub_actions;
}

int PcRowCount() {
    std::scoped_lock lock{g_pc_rows_mutex};
    return static_cast<int>(g_pc_rows.size());
}

std::vector<PcValue> PcValueTexts() {
    std::scoped_lock lock{g_pc_rows_mutex};
    std::vector<PcValue> texts;
    texts.reserve(g_pc_rows.size() + 8);
    int group = -1;
    for (const auto& row : g_pc_rows) {
        if (row.group != group) {
            group = row.group;
            texts.emplace_back(); // its heading
        }
        if (!row.locked.empty()) {
            texts.push_back({row.locked, true});
            continue;
        }
        texts.push_back({row.current >= 0 && row.current < static_cast<int>(row.names.size())
                             ? row.names[row.current]
                             : std::string{},
                         false});
    }
    return texts;
}

namespace {
/// The page's script variables (docs/RE_UI.md): frame + 0x48 + slot.
constexpr u64 FrameVars = 0x48;
constexpr u64 ItemsSlot = 0xd0;    ///< the page's lines, an array object
constexpr u64 SelectedSlot = 0xd8; ///< s32, the selected line
/// In the Down handler, from the builder's start: load the selected line, push 1, add.
constexpr u64 DownLoadAt = 0x11cc;
constexpr u64 DownPushAt = 0x11d4;
constexpr u64 DownAddAt = 0x11dc;

u8* DownStepSite() {
    if (!g_hooks || g_hooks->builder_pc == 0) {
        return nullptr;
    }
    auto* const builder = reinterpret_cast<u8*>(g_hooks->builder_pc);
    if (Read<u64>(builder, DownLoadAt) != 0x000000d804010407ull ||
        Read<u32>(builder, DownPushAt) != 0x00040401u ||
        (Read<u32>(builder, DownAddAt) & 0xff) != 0x33) {
        return nullptr;
    }
    return builder + DownPushAt + 4;
}
} // Anonymous namespace

std::optional<int> OptionsSelection() {
    if (!OnSubPage()) {
        return std::nullopt;
    }
    static u32 logged = 0;
    const auto fail = [&](const char* why, u64 value) -> std::optional<int> {
        if (logged < 12) {
            ++logged;
            LOG_INFO(Core, "Game UI: Options selection unread: {} ({:#x}, builder {:#x})", why, value,
                     g_hooks ? g_hooks->builder_pc : 0);
        }
        return std::nullopt;
    };
    if (!DownStepSite()) {
        return fail("the Down handler isn't as expected", 0);
    }
    if (g_hooks->module_env == 0) {
        return fail("no script variables yet", 0);
    }
    const auto* env = reinterpret_cast<const u8*>(g_hooks->module_env);
    // The frame's variables: in it, or behind a pointer at that place (read 0 in it on 11-06).
    const u8* vars = env + FrameVars;
    constexpr u64 LowestPointer = 0x100000000ull;
    if (Read<u64>(vars, ItemsSlot) < LowestPointer) {
        vars = Read<const u8*>(env, FrameVars);
        MEMORY_BASIC_INFORMATION info{};
        if (reinterpret_cast<u64>(vars) < LowestPointer ||
            VirtualQuery(vars, &info, sizeof(info)) == 0 || info.State != MEM_COMMIT ||
            (info.Protect & (PAGE_READWRITE | PAGE_READONLY | PAGE_EXECUTE_READWRITE)) == 0) {
            return fail("no script variables behind", reinterpret_cast<u64>(vars));
        }
        if (Read<u64>(vars, ItemsSlot) < LowestPointer) {
            return fail("no lines in the variables at", reinterpret_cast<u64>(vars));
        }
    }
    const s32 selected = Read<s32>(vars, SelectedSlot);
    if (selected < 0 || selected > 255) {
        return fail("selected line out of range", static_cast<u32>(selected));
    }
    return selected;
}

bool SetDownStep(int step) {
    u8* const site = DownStepSite();
    if (!site) {
        return false;
    }
    // Scripts are loaded into ordinary memory; if this one isn't writable, the D-pad steps instead.
    MEMORY_BASIC_INFORMATION info{};
    if (VirtualQuery(site, &info, sizeof(info)) == 0 ||
        (info.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE)) == 0) {
        static bool logged = false;
        if (!std::exchange(logged, true)) {
            LOG_INFO(Core, "Game UI: Options script isn't writable ({:#x}): D-pad steps", info.Protect);
        }
        return false;
    }
    std::memcpy(site, &step, sizeof(step));
    return true;
}

int PcRowOfLine(int line) {
    std::scoped_lock lock{g_pc_rows_mutex};
    int at = -1;
    int group = -1;
    for (int i = 0; i < static_cast<int>(g_pc_rows.size()); ++i) {
        if (g_pc_rows[i].group != group) {
            group = g_pc_rows[i].group;
            ++at;
        }
        if (++at == line) {
            return i;
        }
    }
    return -1;
}

void PcStepAsked(int row, int step) {
    std::scoped_lock lock{g_pc_rows_mutex};
    if (row < 0 || row >= static_cast<int>(g_pc_rows.size()) || !g_pc_rows[row].locked.empty()) {
        return;
    }
    const int current = g_pc_rows[row].current;
    const int n = static_cast<int>(g_pc_rows[row].value_hashes.size());
    if (n > 0) {
        g_pc_steps.push_back({row, current, (current + step + n) % n, 0});
    }
}

bool OnSubPage() {
    const auto snap = Latest();
    return snap && snap->pause_menu && snap->name == OptionsMenuName;
}

void RequestFocus(u64 menu, u32 generation, s64 key) {
    std::scoped_lock lock{g_mutex};
    g_request = {menu, generation, key};
}

} // namespace Core::GameUi
