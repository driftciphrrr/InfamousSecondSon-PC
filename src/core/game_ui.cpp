// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_set>
#include <utility>

#include <windows.h>

#include <fmt/format.h>

#include "common/logging/log.h"
#include "core/game_ui.h"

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
constexpr u32 FrozenOff = 0x648;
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
/// The top menu, its parents and its data, last frame: the game's lists (Options) are run by its
/// script, not by menu items, so the selected row lives somewhere around them. Small integers
/// that change are logged (a row index moves by one per D-pad press).
struct Watched {
    const u8* at;
    std::vector<u8> bytes;
};
std::vector<Watched> g_watched;
u64 g_watched_menu = 0;
u32 g_watch_lines = 0;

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

void WatchSmallInts(const u8* menu) {
    if (g_watch_lines >= 600) {
        return;
    }
    if (reinterpret_cast<u64>(menu) != g_watched_menu) {
        g_watched_menu = reinterpret_cast<u64>(menu);
        g_watched.clear();
        const auto add = [](const u8* p, size_t n) {
            if (p) {
                const size_t ok = Readable(p, n) & ~size_t{3};
                g_watched.push_back({p, std::vector<u8>(p, p + ok)});
            }
        };
        add(menu, 0x680);
        add(Read<const u8*>(menu, DataOff), 0x200);
        const u8* parent = Read<const u8*>(menu, ParentOff);
        for (int depth = 0; depth < 3 && parent; ++depth) {
            add(parent, 0x800);
            parent = Read<const u8*>(parent, ParentOff);
        }
        return;
    }
    for (size_t w = 0; w < g_watched.size(); ++w) {
        auto& [at, bytes] = g_watched[w];
        for (size_t off = 0; off < bytes.size(); off += 4) {
            s32 was, now;
            std::memcpy(&was, bytes.data() + off, 4);
            std::memcpy(&now, at + off, 4);
            if (was != now && was >= -1 && was <= 64 && now >= -1 && now <= 64 &&
                g_watch_lines < 600) {
                ++g_watch_lines;
                LOG_INFO(Core, "Game UI: menu {:016x} block {} (vt {:#x}) +{:#x}: {} -> {}",
                         NameOf(menu), w, VtableOf(at), off, was, now);
            }
        }
        std::memcpy(bytes.data(), at, bytes.size());
    }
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
    WatchSmallInts(menu);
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
    LOG_INFO(Core, "Game UI: CMenu input hook in (slot {:#x}, vtable {:#x})", eboot_base + InputSlot,
             eboot_base + MenuVtable);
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

void RequestFocus(u64 menu, u32 generation, s64 key) {
    std::scoped_lock lock{g_mutex};
    g_request = {menu, generation, key};
}

} // namespace Core::GameUi
