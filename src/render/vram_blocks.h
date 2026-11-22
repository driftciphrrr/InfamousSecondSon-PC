// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <mutex>
#include <unordered_map>
#include <vector>

#include "render/vulkan/vk_common.h"

#include "common/types.h"

namespace Render::VramBlocks {

/// Each block of video memory VMA took from the driver (its device memory callbacks) and how
/// much of it live images and buffers use, so the texture cache can find blocks held by a few
/// textures only and make those textures again elsewhere (TextureCache::CompactVram). VMA hands a
/// block back only once it's empty: textures freed and made again left 390-545 MB of free space
/// inside blocks (11-22).
struct Block {
    u64 size{};
    u64 used{};
    bool device_local{}; ///< Video memory; the upload and readback rings' blocks aren't.
};

struct State {
    std::mutex mutex;
    std::unordered_map<VkDeviceMemory, Block> blocks;
};

inline State& Get() {
    static State state;
    return state;
}

inline void OnAllocate(VkDeviceMemory memory, u64 size, bool device_local) {
    auto& s = Get();
    std::scoped_lock lock{s.mutex};
    s.blocks[memory] = Block{.size = size, .used = 0, .device_local = device_local};
}

inline void OnFree(VkDeviceMemory memory) {
    auto& s = Get();
    std::scoped_lock lock{s.mutex};
    s.blocks.erase(memory);
}

/// An allocation made in (bytes > 0) or freed from (bytes < 0) a block.
inline void Use(VkDeviceMemory memory, s64 bytes) {
    if (memory == VK_NULL_HANDLE) {
        return;
    }
    auto& s = Get();
    std::scoped_lock lock{s.mutex};
    const auto it = s.blocks.find(memory);
    if (it != s.blocks.end()) {
        it->second.used = static_cast<u64>(static_cast<s64>(it->second.used) + bytes);
    }
}

inline std::vector<std::pair<VkDeviceMemory, Block>> Snapshot() {
    auto& s = Get();
    std::scoped_lock lock{s.mutex};
    return {s.blocks.begin(), s.blocks.end()};
}

} // namespace Render::VramBlocks
