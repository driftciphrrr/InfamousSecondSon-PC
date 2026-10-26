// SPDX-FileCopyrightText: 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <vector>
#include "common/object_pool.h"
#include "common/spin_lock.h"

namespace Common {

template <class Traits>
class MultiLevelPageTable final {
    using Entry = typename Traits::Entry;

    static constexpr size_t L1_BITS = Traits::L1_BITS;
    static constexpr size_t L2_BITS = Traits::ADDRESS_SPACE_BITS - L1_BITS - Traits::PAGE_BITS;
    static constexpr size_t NUM_L1_ENTRIES = 1ULL << L2_BITS;
    static constexpr bool NULL_CHECK = Traits::NULL_CHECK;

    using L1Page = std::array<Entry, NUM_L1_ENTRIES>;

public:
    struct EntryRange {
        const Entry* entries;
        size_t size;
    };

    explicit MultiLevelPageTable(size_t chunk_size = 64)
        : top_level{1ULL << L1_BITS, nullptr}, page_alloc{chunk_size} {}

    ~MultiLevelPageTable() noexcept = default;

    [[nodiscard]] Entry* find(size_t page) {
        const size_t l1_page = page >> L2_BITS;
        const size_t l2_page = page & (NUM_L1_ENTRIES - 1);
        if (!top_level[l1_page]) [[unlikely]] {
            return nullptr;
        }
        return &(*top_level[l1_page])[l2_page];
    }

    [[nodiscard]] const Entry* find(size_t page) const {
        const size_t l1_page = page >> L2_BITS;
        const size_t l2_page = page & (NUM_L1_ENTRIES - 1);
        if (!top_level[l1_page]) [[unlikely]] {
            return nullptr;
        }
        return &(*top_level[l1_page])[l2_page];
    }

    /// Returns entries from the requested page up to the end of its L1 page. An absent L1 page
    /// returns a null entry pointer and the same span size, allowing sparse range walkers to skip
    /// the entire unmapped span without repeating a top-level lookup for every page.
    [[nodiscard]] EntryRange find_range(size_t page) const {
        const size_t l1_page = page >> L2_BITS;
        const size_t l2_page = page & (NUM_L1_ENTRIES - 1);
        const size_t range_size = NUM_L1_ENTRIES - l2_page;
        if (!top_level[l1_page]) [[unlikely]] {
            return {nullptr, range_size};
        }
        return {(*top_level[l1_page]).data() + l2_page, range_size};
    }

    void reserve(size_t start_page, size_t end_page) {
        const size_t start_l1_page = start_page >> L2_BITS;
        const size_t end_l1_page = end_page >> L2_BITS;
        for (size_t l1_page = start_l1_page; l1_page <= end_l1_page; ++l1_page) {
            if (!top_level[l1_page]) {
                top_level[l1_page] = page_alloc.Create();
            }
        }
    }

    [[nodiscard]] const Entry& operator[](size_t page) const {
        const size_t l1_page = page >> L2_BITS;
        const size_t l2_page = page & (NUM_L1_ENTRIES - 1);
        if (NULL_CHECK && !top_level[l1_page]) [[unlikely]] {
            top_lock.lock();
            if (!top_level[l1_page]) {
                top_level[l1_page] = page_alloc.Create();
            }
            top_lock.unlock();
        }
        return (*top_level[l1_page])[l2_page];
    }

    [[nodiscard]] Entry& operator[](size_t page) {
        const size_t l1_page = page >> L2_BITS;
        const size_t l2_page = page & (NUM_L1_ENTRIES - 1);
        if (NULL_CHECK && !top_level[l1_page]) [[unlikely]] {
            top_lock.lock();
            if (!top_level[l1_page]) {
                top_level[l1_page] = page_alloc.Create();
            }
            top_lock.unlock();
        }
        return (*top_level[l1_page])[l2_page];
    }

private:
    std::vector<L1Page*> top_level{};
    mutable Common::SpinLock top_lock{};
    Common::ObjectPool<L1Page> page_alloc;
};

} // namespace Common
