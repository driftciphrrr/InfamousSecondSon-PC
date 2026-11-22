// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#include <memory>
#include "common/alignment.h"
#include "common/types.h"
#include "render/buffer_cache/region_definitions.h"

namespace Render::Vk {
class Rasterizer;
}

namespace Render {

struct UffdImpl;
struct SignalImpl;

/// What the GPU-side thread was doing when it changed page protection, for the protect tally
/// (INFAMOUS_PROTECT_TALLY=1, page_manager.cpp).
enum class ProtectSource : u8 {
    Other,
    DrawRead,
    DrawWritten,
    DrawWindow,
    DispatchRead,
    DispatchWritten,
    DispatchWindow,
    Count,
};
inline thread_local bool t_in_dispatch = false;
inline thread_local ProtectSource t_protect_source = ProtectSource::Other;

/// Sets t_protect_source for a scope.
struct ProtectSourceScope {
    ProtectSource saved;
    explicit ProtectSourceScope(bool written, bool window) : saved{t_protect_source} {
        t_protect_source =
            window    ? (t_in_dispatch ? ProtectSource::DispatchWindow : ProtectSource::DrawWindow)
            : written ? (t_in_dispatch ? ProtectSource::DispatchWritten : ProtectSource::DrawWritten)
                      : (t_in_dispatch ? ProtectSource::DispatchRead : ProtectSource::DrawRead);
    }
    ~ProtectSourceScope() {
        t_protect_source = saved;
    }
};

enum class PageOp : s8 {
    None = 0,
    Track = 1,
    Untrack = -1,
};

class PageManager {
    static constexpr size_t PM_PAGE_BITS = 12;
    static constexpr size_t PM_PAGE_SIZE = 1ULL << PM_PAGE_BITS;

public:
    explicit PageManager(Render::Vk::Rasterizer* rasterizer);
    ~PageManager();

    /// Register a range of mapped gpu memory.
    void OnGpuMap(VAddr address, size_t size);

    /// Unregister a range of gpu memory that was unmapped.
    void OnGpuUnmap(VAddr address, size_t size);

    /// Waits for the read protections made ahead by the helper thread to be in place: before the
    /// game can learn GPU work is done, and before memory is unmapped.
    void FlushDeferredProtects() const;

    /// Updates watches in the pages touching the specified region.
    void UpdatePageWatchers(VAddr addr, u64 size, PageOp write_op) const;

    /// Updates watches in the pages touching the inclusive bounds using a mask.
    void UpdatePageWatchersForRegion(VAddr base_addr, const Bounds& bounds,
                                     const RegionBits& write_mask, const RegionBits& read_mask,
                                     PageOp write_op, PageOp read_op) const;

    /// Returns page aligned address.
    static constexpr VAddr GetPageAddr(VAddr addr) {
        return Common::AlignDown(addr, PM_PAGE_SIZE);
    }

    /// Returns address of the next page.
    static constexpr VAddr GetNextPageAddr(VAddr addr) {
        return Common::AlignUp(addr + 1, PM_PAGE_SIZE);
    }

private:
    friend struct UffdImpl;
    friend struct SignalImpl;
    struct Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace Render
