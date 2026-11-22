// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <functional>
#include <string>
#include <vector>
#include <mutex>
#include <numeric>

#include <fmt/format.h>

#include "common/alignment.h"
#include "common/assert.h"
#include "render/buffer_cache/buffer.h"
#include "render/deferred_free.h"
#include "render/vram_blocks.h"
#include "render/vulkan/vk_instance.h"
#include "render/vulkan/vk_platform.h"
#include "render/vulkan/vk_scheduler.h"

#include <vk_mem_alloc.h>

namespace Render {

namespace {
/// Video memory held by buffers, by name: what VMA holds besides images (11-22: ~1.1 GB more
/// after a texture_detail change, with image memory down 600 MB).
std::mutex tally_mutex;
std::vector<std::pair<std::string, s64>> tally_entries;

int TallyKey(std::string_view name) {
    std::scoped_lock lock{tally_mutex};
    for (size_t i = 0; i < tally_entries.size(); ++i) {
        if (tally_entries[i].first == name) {
            return static_cast<int>(i);
        }
    }
    tally_entries.emplace_back(std::string{name}, 0);
    return static_cast<int>(tally_entries.size() - 1);
}

void TallyAdd(int key, s64 bytes) {
    std::scoped_lock lock{tally_mutex};
    tally_entries[key].second += bytes;
}
} // Anonymous namespace

std::string DescribeBufferVram() {
    std::vector<std::pair<std::string, s64>> entries;
    {
        std::scoped_lock lock{tally_mutex};
        entries = tally_entries;
    }
    std::ranges::sort(entries, std::greater{}, &std::pair<std::string, s64>::second);
    std::string text;
    for (const auto& [name, bytes] : entries) {
        if (bytes >= (1 << 20)) {
            text += fmt::format("{}{} {} MB", text.empty() ? "" : ", ", name, bytes >> 20);
        }
    }
    return text;
}

std::string_view BufferTypeName(MemoryType type) {
    switch (type) {
    case MemoryType::HostUncached:
        return "HostUncached";
    case MemoryType::HostCached:
        return "HostCached";
    case MemoryType::Stream:
        return "Stream";
    case MemoryType::DeviceLocal:
        return "DeviceLocal";
    case MemoryType::Sparse:
        return "Sparse";
    default:
        return "Invalid";
    }
}

[[nodiscard]] VkMemoryPropertyFlags MemoryUsagePreferredVmaFlags(MemoryType type) {
    return type != MemoryType::DeviceLocal ? VK_MEMORY_PROPERTY_HOST_COHERENT_BIT
                                           : VkMemoryPropertyFlagBits{};
}

[[nodiscard]] VmaAllocationCreateFlags MemoryUsageVmaFlags(MemoryType type) {
    switch (type) {
    case MemoryType::HostUncached:
    case MemoryType::Stream:
        return VMA_ALLOCATION_CREATE_MAPPED_BIT |
               VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT;
    case MemoryType::HostCached:
        return VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT;
    case MemoryType::DeviceLocal:
    default:
        return {};
    }
}

[[nodiscard]] VmaMemoryUsage MemoryUsageVma(MemoryType type) {
    switch (type) {
    case MemoryType::DeviceLocal:
    case MemoryType::Stream:
        return VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    case MemoryType::HostUncached:
    case MemoryType::HostCached:
        return VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
    default:
        return VMA_MEMORY_USAGE_UNKNOWN;
    }
}

UniqueBuffer::UniqueBuffer(vk::Device device_, VmaAllocator allocator_)
    : device{device_}, allocator{allocator_} {}

UniqueBuffer::~UniqueBuffer() {
    Destroy();
}

namespace {
struct FreedBuffer {
    u64 address;
    u64 size;
    std::chrono::steady_clock::time_point when;
};
std::mutex freed_mutex;
std::array<FreedBuffer, 256> freed_buffers{};
size_t freed_next = 0;
} // Anonymous namespace

std::string DescribeFreedBufferAddress(u64 address) {
    std::scoped_lock lock{freed_mutex};
    std::string text;
    const auto now = std::chrono::steady_clock::now();
    for (const auto& f : freed_buffers) {
        if (f.size != 0 && address >= f.address && address < f.address + f.size) {
            text += fmt::format("{}FREED buffer {:#x}+{:#x} (+{:#x}), {} ms ago; ",
                                text.empty() ? "" : "or ", f.address, f.size, address - f.address,
                                std::chrono::duration_cast<std::chrono::milliseconds>(now - f.when)
                                    .count());
        }
    }
    return text;
}

void UniqueBuffer::Destroy() {
    if (bda_addr != 0 && bda_size != 0) {
        std::scoped_lock lock{freed_mutex};
        freed_buffers[freed_next] = {bda_addr, bda_size, std::chrono::steady_clock::now()};
        freed_next = (freed_next + 1) % freed_buffers.size();
    }
    if (allocation) {
        DeferredFree::Instance().Buffer(allocator, buffer, allocation);
    } else if (buffer) {
        device.destroyBuffer(buffer);
    }
    buffer = VK_NULL_HANDLE;
    allocation = VK_NULL_HANDLE;
    bda_addr = 0;
    bda_size = 0;
    if (tally >= 0) {
        TallyAdd(tally, -static_cast<s64>(std::exchange(tally_bytes, 0)));
        tally = -1;
    }
}

void UniqueBuffer::Create(vk::BufferCreateInfo& buffer_ci, MemoryType mem_type,
                          VmaAllocationInfo* out_alloc_info) {
    const bool with_bda = bool(buffer_ci.usage & vk::BufferUsageFlagBits::eShaderDeviceAddress);
    if (mem_type != MemoryType::Sparse) {
        const VmaAllocationCreateFlags bda_flag =
            with_bda ? VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT : 0;
        const VmaAllocationCreateInfo alloc_ci = {
            .flags =
                VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT | bda_flag | MemoryUsageVmaFlags(mem_type),
            .usage = MemoryUsageVma(mem_type),
            .requiredFlags = 0,
            .preferredFlags = MemoryUsagePreferredVmaFlags(mem_type),
            .pool = VK_NULL_HANDLE,
            .pUserData = nullptr,
        };

        const VkBufferCreateInfo buffer_ci_unsafe = static_cast<VkBufferCreateInfo>(buffer_ci);
        VkBuffer unsafe_buffer{};
        VkResult result = vmaCreateBuffer(allocator, &buffer_ci_unsafe, &alloc_ci, &unsafe_buffer,
                                          &allocation, out_alloc_info);
        ASSERT_MSG(result == VK_SUCCESS, "Failed allocating buffer with error {}",
                   vk::to_string(vk::Result{result}));
        buffer = vk::Buffer{unsafe_buffer};
        // Taken off again by DeferredFree once the memory is given back.
        VmaAllocationInfo info{};
        vmaGetAllocationInfo(allocator, allocation, &info);
        VramBlocks::Use(info.deviceMemory, static_cast<s64>(info.size));
    } else {
        buffer_ci.flags |=
            vk::BufferCreateFlagBits::eSparseBinding | vk::BufferCreateFlagBits::eSparseResidency;
        buffer = Render::Vk::Check(device.createBuffer(buffer_ci));
    }

    if (with_bda) {
        const vk::BufferDeviceAddressInfo bda_info = {
            .buffer = buffer,
        };
        auto bda_result = device.getBufferAddress(bda_info);
        ASSERT_MSG(bda_result != 0, "Failed to get buffer device address");
        bda_addr = bda_result;
        bda_size = buffer_ci.size;
    }
}

Buffer::Buffer(const Render::Vk::Instance& instance, VAddr cpu_addr_, u64 size_bytes_,
               MemoryType mem_type_, std::string_view debug_name)
    : cpu_addr{cpu_addr_}, size_bytes{size_bytes_}, mem_type{mem_type_},
      buffer{instance.GetDevice(), instance.GetAllocator()} {

    vk::BufferCreateInfo buffer_ci = {
        .size = size_bytes,
        .usage = AllFlags,
        .sharingMode = vk::SharingMode::eExclusive,
    };
    VmaAllocationInfo alloc_info{};
    buffer.Create(buffer_ci, mem_type, &alloc_info);

    const auto device = instance.GetDevice();
    if (!debug_name.empty()) {
        Render::Vk::SetObjectName(device, Handle(), debug_name);
    } else {
        Render::Vk::SetObjectName(device, Handle(), "Buffer {:#x}:{:#x}", cpu_addr, size_bytes);
    }

    if (mem_type != MemoryType::Sparse) {
        VkMemoryPropertyFlags property_flags{};
        vmaGetAllocationMemoryProperties(instance.GetAllocator(), buffer.allocation,
                                         &property_flags);
        if (alloc_info.pMappedData) {
            mapped_data = std::span<u8>{std::bit_cast<u8*>(alloc_info.pMappedData), size_bytes};
        }
        is_coherent = property_flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        if (property_flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) {
            // Named by kind: the text before an address or size ("Buffer 0x..", "X:0x..").
            std::string_view kind = debug_name.empty()
                                        ? (cpu_addr != 0 ? "guest memory" : "unnamed")
                                        : debug_name;
            if (const auto cut = kind.find_first_of("0123456789"); cut != kind.npos && cut > 0) {
                kind = kind.substr(0, cut);
            }
            buffer.tally = TallyKey(fmt::format("{} ({})", kind, BufferTypeName(mem_type)));
            buffer.tally_bytes = alloc_info.size;
            TallyAdd(buffer.tally, static_cast<s64>(alloc_info.size));
        }
    }
}

void Buffer::Flush(u64 offset, u64 size) {
    if (mapped_data.empty() || is_coherent) {
        return;
    }
    vmaFlushAllocation(buffer.allocator, buffer.allocation, offset, size);
}

void Buffer::Invalidate(u64 offset, u64 size) {
    if (mapped_data.empty() || is_coherent) {
        return;
    }
    vmaInvalidateAllocation(buffer.allocator, buffer.allocation, offset, size);
}

constexpr u64 WATCHES_INITIAL_RESERVE = 0x100;
constexpr u64 WATCHES_RESERVE_CHUNK = 0x100;

StreamBuffer::StreamBuffer(const Render::Vk::Instance& instance, Render::Vk::Scheduler& scheduler_,
                           MemoryType mem_type, u64 size_bytes)
    : Buffer{instance, 0, size_bytes, mem_type}, scheduler{scheduler_},
      non_coherent_atom_size{instance.NonCoherentAtomSize()} {
    ReserveWatches(current_watches, WATCHES_INITIAL_RESERVE);
    ReserveWatches(previous_watches, WATCHES_INITIAL_RESERVE);
    Render::Vk::SetObjectName(instance.GetDevice(), Handle(), "StreamBuffer({}):{:#x}",
                          BufferTypeName(mem_type), size_bytes);
}

bool StreamBuffer::PrepareMap(u64 size, u64 alignment, bool allow_wait) {
    if (!mapped_data.empty() && !is_coherent) {
        size = Common::AlignUp(size, non_coherent_atom_size);
        alignment =
            alignment > 0 ? std::lcm(alignment, non_coherent_atom_size) : non_coherent_atom_size;
    }

    if (size > this->size_bytes) {
        return false;
    }

    if (alignment > 0) {
        offset = Common::AlignUp(offset, alignment);
    }

    if (offset + size > this->size_bytes) {
        // The buffer would overflow, save the amount of used watches and reset the state.
        invalidation_mark = current_watch_cursor;
        current_watch_cursor = 0;
        offset = 0;
        ++wraps;

        // Swap watches and reset waiting cursors.
        std::swap(previous_watches, current_watches);
        wait_cursor = 0;
        wait_bound = 0;
    }

    if (!WaitPendingOperations(offset + size, allow_wait)) {
        return false;
    }

    mapped_size = size;
    return true;
}

std::pair<u8*, u64> StreamBuffer::Map(u64 size, u64 alignment, bool allow_wait) {
    if (!PrepareMap(size, alignment, allow_wait)) {
        return {nullptr, 0};
    }
    u8* const data = mapped_data.empty() ? nullptr : mapped_data.data() + offset;
    return {data, offset};
}

void StreamBuffer::Commit() {
    if (mem_type == MemoryType::HostCached) {
        Invalidate(offset, mapped_size);
    } else {
        Flush(offset, mapped_size);
    }
    AdvanceAndWatch();
}

std::optional<u64> StreamBuffer::Reserve(u64 size, u64 alignment, bool allow_wait) {
    if (!PrepareMap(size, alignment, allow_wait)) {
        return std::nullopt;
    }
    const u64 reserved_offset = offset;
    AdvanceAndWatch();
    return reserved_offset;
}

void StreamBuffer::AdvanceAndWatch() {
    offset += mapped_size;
    const u64 tick = scheduler.CurrentTick();
    last_tick = tick;

    // Extend the last watch if it belongs to the same tick.
    if (current_watch_cursor != 0 && current_watches[current_watch_cursor - 1].tick == tick) {
        current_watches[current_watch_cursor - 1].upper_bound = offset;
        return;
    }

    if (current_watch_cursor + 1 >= current_watches.size()) {
        // Ensure that there are enough watches.
        ReserveWatches(current_watches, WATCHES_RESERVE_CHUNK);
    }

    auto& watch = current_watches[current_watch_cursor++];
    watch.upper_bound = offset;
    watch.tick = tick;
}

void StreamBuffer::ReserveWatches(std::vector<Watch>& watches, std::size_t grow_size) {
    watches.resize(watches.size() + grow_size);
}

bool StreamBuffer::WaitPendingOperations(u64 requested_upper_bound, bool allow_wait) {
    if (!invalidation_mark) {
        return true;
    }
    while (requested_upper_bound > wait_bound && wait_cursor < *invalidation_mark) {
        auto& watch = previous_watches[wait_cursor];
        if (!scheduler.IsFree(watch.tick) && !allow_wait) {
            return false;
        }
        scheduler.Wait(watch.tick);
        wait_bound = watch.upper_bound;
        ++wait_cursor;
    }
    return true;
}

} // namespace Render
