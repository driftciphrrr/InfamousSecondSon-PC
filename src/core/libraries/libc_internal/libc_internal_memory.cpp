// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdlib>
#include <mutex>
#include <unordered_map>

#include "common/assert.h"
#include "common/logging/log.h"
#include "common/singleton.h"
#include "core/libraries/error_codes.h"
#include "core/libraries/libs.h"
#include "core/linker.h"
#include "libc_internal_memory.h"

namespace Libraries::LibcInternal {

namespace {
struct GuestAllocation {
    void PS4_SYSV_ABI (*heap_free)(void*) = nullptr;
    bool host_allocated = false;
};

std::mutex g_guest_allocations_mutex;
std::unordered_map<void*, GuestAllocation> g_guest_allocations;
} // namespace

void* PS4_SYSV_ABI internal_memset(void* s, int c, size_t n) {
    return std::memset(s, c, n);
}

void* PS4_SYSV_ABI internal_memcpy(void* dest, const void* src, size_t n) {
    return std::memcpy(dest, src, n);
}

s32 PS4_SYSV_ABI internal_memcpy_s(void* dest, size_t destsz, const void* src, size_t count) {
#ifdef _WIN64
    return memcpy_s(dest, destsz, src, count);
#else
    std::memcpy(dest, src, count);
    return 0; // ALL OK
#endif
}

s32 PS4_SYSV_ABI internal_memcmp(const void* s1, const void* s2, size_t n) {
    return std::memcmp(s1, s2, n);
}

void* PS4_SYSV_ABI internal_malloc(u64 size) {
    const auto* linker = Common::Singleton<Core::Linker>::Instance();
    const auto heap_api = linker ? linker->GetHeapAPI() : nullptr;

    GuestAllocation allocation{};
    void* result = nullptr;
    if (heap_api && heap_api->heap_malloc) {
        result = heap_api->heap_malloc(size);
        allocation.heap_free = heap_api->heap_free;
    } else {
        result = std::malloc(size);
        allocation.host_allocated = true;
    }

    if (result) {
        std::scoped_lock lock{g_guest_allocations_mutex};
        g_guest_allocations[result] = allocation;
    }
    return result;
}

void PS4_SYSV_ABI internal_free(void* ptr) {
    if (!ptr) {
        return;
    }

    GuestAllocation allocation{};
    bool tracked = false;
    {
        std::scoped_lock lock{g_guest_allocations_mutex};
        const auto it = g_guest_allocations.find(ptr);
        if (it != g_guest_allocations.end()) {
            allocation = it->second;
            g_guest_allocations.erase(it);
            tracked = true;
        }
    }

    if (tracked) {
        if (allocation.host_allocated) {
            std::free(ptr);
        } else if (allocation.heap_free) {
            allocation.heap_free(ptr);
        }
        // If a guest heap supplied malloc but no free callback, don't pass its pointer
        // to the unrelated host allocator.
        return;
    }

    const auto* linker = Common::Singleton<Core::Linker>::Instance();
    const auto heap_api = linker ? linker->GetHeapAPI() : nullptr;
    if (heap_api && heap_api->heap_free) {
        heap_api->heap_free(ptr);
    } else {
        std::free(ptr);
    }
}

static u64 g_mspace_atomic_id_mask = 0;
static u64 g_mstate_table[64] = {0};

struct HeapInfoInfo {
    u64 size = sizeof(HeapInfoInfo);
    u32 flag;
    u32 getSegmentInfo;
    u64* mspace_atomic_id_mask;
    u64* mstate_table;
};

void PS4_SYSV_ABI sceLibcHeapGetTraceInfo(HeapInfoInfo* info) {
    info->mspace_atomic_id_mask = &g_mspace_atomic_id_mask;
    info->mstate_table = g_mstate_table;
    info->getSegmentInfo = 0;
}

void RegisterlibSceLibcInternalMemory(Core::Loader::SymbolsResolver* sym) {

    LIB_FUNCTION("NFLs+dRJGNg", "libSceLibcInternal", 1, "libSceLibcInternal", internal_memcpy_s);
    LIB_FUNCTION("Q3VBxCXhUHs", "libSceLibcInternal", 1, "libSceLibcInternal", internal_memcpy);
    LIB_FUNCTION("8zTFvBIAIN8", "libSceLibcInternal", 1, "libSceLibcInternal", internal_memset);
    LIB_FUNCTION("DfivPArhucg", "libSceLibcInternal", 1, "libSceLibcInternal", internal_memcmp);
    LIB_FUNCTION("gQX+4GDQjpM", "libSceLibcInternal", 1, "libSceLibcInternal", internal_malloc);
    LIB_FUNCTION("tIhsqj0qsFE", "libSceLibcInternal", 1, "libSceLibcInternal", internal_free);

    LIB_FUNCTION("NWtTN10cJzE", "libSceLibcInternalExt", 1, "libSceLibcInternal",
                 sceLibcHeapGetTraceInfo);
}

} // namespace Libraries::LibcInternal
