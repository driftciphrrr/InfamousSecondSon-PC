// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstddef>
#include "common/assert.h"

#include <windows.h>

namespace Common {

void* ReserveMemoryPages(std::size_t size) noexcept {
    void* const base = VirtualAlloc(nullptr, size, MEM_RESERVE, PAGE_NOACCESS);
    ASSERT(base);
    return base;
}

void CommitMemoryPages(void* address, std::size_t size) noexcept {
    void* const result = VirtualAlloc(address, size, MEM_COMMIT, PAGE_READWRITE);
    ASSERT(result == address);
}

void ReleaseMemoryPages(void* base, [[maybe_unused]] std::size_t size) noexcept {
    if (!base) {
        return;
    }
    ASSERT(VirtualFree(base, 0, MEM_RELEASE));
}

} // namespace Common
