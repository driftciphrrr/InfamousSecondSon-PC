// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#include <chrono>
#include <cstdlib>
#include <string>
#include <fmt/format.h>
#include "common/logging/log.h"
#include "core/memory.h"
#include "render/buffer_cache/buffer_cache.h"
#include "render/vulkan/vk_host_import.h"
#include "render/vulkan/vk_instance.h"

namespace Render::Vk {

namespace {

/// Tries one import of [ptr, ptr + size) with the handle type, frees it again, and says how it went.
std::string TryImport(const Instance& instance, u8* ptr, u64 size, u64 alignment,
                      vk::ExternalMemoryHandleTypeFlagBits type) {
    const vk::Device device = instance.GetDevice();
    const VAddr lo = reinterpret_cast<VAddr>(ptr) & ~(alignment - 1);
    const VAddr hi = (reinterpret_cast<VAddr>(ptr) + size + alignment - 1) & ~(alignment - 1);
    auto* const base = reinterpret_cast<void*>(lo);
    const u64 bytes = hi - lo;

    vk::MemoryHostPointerPropertiesEXT props{};
    const vk::Result props_result = device.getMemoryHostPointerPropertiesEXT(type, base, &props);
    if (props_result != vk::Result::eSuccess) {
        return fmt::format("pointer refused ({})", vk::to_string(props_result));
    }
    if (props.memoryTypeBits == 0) {
        return "no memory type offered";
    }
    const auto mem_props = instance.GetPhysicalDevice().getMemoryProperties();
    std::string types;
    u32 type_index = ~0u;
    for (u32 i = 0; i < mem_props.memoryTypeCount; ++i) {
        if (!(props.memoryTypeBits & (1u << i))) {
            continue;
        }
        const auto flags = mem_props.memoryTypes[i].propertyFlags;
        types += fmt::format("{}{} ({})", types.empty() ? "" : ", ", i, vk::to_string(flags));
        // Prefer a type the GPU sees coherently, as the game writes it without flushes.
        if (type_index == ~0u || (flags & vk::MemoryPropertyFlagBits::eHostCoherent)) {
            type_index = i;
        }
    }

    const vk::ImportMemoryHostPointerInfoEXT import_info{
        .handleType = type,
        .pHostPointer = base,
    };
    const vk::MemoryAllocateFlagsInfo flags_info{
        .pNext = &import_info,
        .flags = vk::MemoryAllocateFlagBits::eDeviceAddress,
    };
    const vk::MemoryAllocateInfo alloc_info{
        .pNext = &flags_info,
        .allocationSize = bytes,
        .memoryTypeIndex = type_index,
    };
    const auto start = std::chrono::steady_clock::now();
    vk::DeviceMemory memory{};
    const vk::Result alloc_result = device.allocateMemory(&alloc_info, nullptr, &memory);
    const double import_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
            .count();
    if (alloc_result != vk::Result::eSuccess) {
        return fmt::format("types offered [{}], import of {} MB failed ({}) in {:.2f} ms", types,
                           bytes >> 20, vk::to_string(alloc_result), import_ms);
    }

    // A buffer over it, as the buffer cache would make one.
    const vk::ExternalMemoryBufferCreateInfo external_info{.handleTypes = type};
    const vk::BufferCreateInfo buffer_info{
        .pNext = &external_info,
        .size = bytes,
        .usage = vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eUniformBuffer |
                 vk::BufferUsageFlagBits::eVertexBuffer | vk::BufferUsageFlagBits::eIndexBuffer |
                 vk::BufferUsageFlagBits::eTransferSrc | vk::BufferUsageFlagBits::eTransferDst |
                 vk::BufferUsageFlagBits::eShaderDeviceAddress,
    };
    vk::Buffer buffer{};
    std::string bound = "no buffer";
    if (device.createBuffer(&buffer_info, nullptr, &buffer) == vk::Result::eSuccess) {
        const vk::Result bind_result = device.bindBufferMemory(buffer, memory, 0);
        bound = bind_result == vk::Result::eSuccess
                    ? "buffer bound"
                    : fmt::format("buffer bind failed ({})", vk::to_string(bind_result));
        device.destroyBuffer(buffer);
    }
    const auto free_start = std::chrono::steady_clock::now();
    device.freeMemory(memory);
    const double free_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - free_start)
            .count();
    return fmt::format("imported {} MB as type {} in {:.2f} ms, {}, freed in {:.2f} ms "
                       "(types offered [{}])",
                       bytes >> 20, type_index, import_ms, bound, free_ms, types);
}

} // Anonymous namespace

void ProbeHostImport(const Instance& instance) {
    // Opt-in: importing and freeing 1 GB holds the draw recording thread ~0.4 s.
    if (const char* env = std::getenv("INFAMOUS_HOST_IMPORT_PROBE"); !env || env[0] != '1') {
        return;
    }
    if (!instance.IsExternalMemoryHostSupported()) {
        LOG_INFO(Render_Vulkan, "Host import probe: VK_EXT_external_memory_host not supported");
        return;
    }
    const auto props =
        instance.GetPhysicalDevice()
            .getProperties2<vk::PhysicalDeviceProperties2,
                            vk::PhysicalDeviceExternalMemoryHostPropertiesEXT>()
            .get<vk::PhysicalDeviceExternalMemoryHostPropertiesEXT>();
    const u64 alignment = props.minImportedHostPointerAlignment;
    LOG_INFO(Render_Vulkan, "Host import probe: pointers aligned to {} bytes", alignment);

    struct Region {
        const char* name;
        u8* ptr;
        u64 size;
    };
    auto* memory = Core::Memory::Instance();
    u8* const backing = memory->GetAddressSpace().BackingBase();
    const VAddr arena_lo = Render::g_particle_arena_lo.load(std::memory_order_relaxed);
    const VAddr arena_hi = Render::g_particle_arena_hi.load(std::memory_order_relaxed);
    const Region regions[] = {
        {"backing view, first 64 MB", backing, 64_MB},
        {"backing view, first 1 GB", backing, 1_GB},
        // The game's write faults land here most (docs/native/roadmap.md).
        {"hot fault region 0x2edb10000", reinterpret_cast<u8*>(0x2edb10000ULL), 0xd0000},
        {"particle arena", reinterpret_cast<u8*>(arena_lo), arena_hi - arena_lo},
    };
    for (const Region& region : regions) {
        if (region.ptr == nullptr || region.size == 0) {
            LOG_INFO(Render_Vulkan, "Host import probe: {}: not known yet", region.name);
            continue;
        }
        for (const auto type : {vk::ExternalMemoryHandleTypeFlagBits::eHostAllocationEXT,
                                vk::ExternalMemoryHandleTypeFlagBits::eHostMappedForeignMemoryEXT}) {
            LOG_INFO(Render_Vulkan, "Host import probe: {} at {}, {}: {}", region.name,
                     fmt::ptr(region.ptr), vk::to_string(type),
                     TryImport(instance, region.ptr, region.size, alignment, type));
        }
    }
}

} // namespace Render::Vk
