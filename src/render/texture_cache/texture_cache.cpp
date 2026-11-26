// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <chrono>
#include <cmath>
#include <map>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <limits>
#include <unordered_set>
#include <xxhash.h>
#include "common/path_util.h"

#include "common/assert.h"
#include "common/debug.h"
#include "common/div_ceil.h"
#include "common/hash.h"
#include "common/perf_profiler.h"
#include "core/emulator_settings.h"
#include "core/memory.h"
#include "render/buffer_cache/buffer_cache.h"
#include "render/page_manager.h"
#include "render/vram_blocks.h"

#include <vk_mem_alloc.h>
#include "render/vulkan/host_passes/pass_replace.h"
#include "render/vulkan/liverpool_to_vk.h"
#include "render/vulkan/vk_instance.h"
#include "render/vulkan/vk_runtime.h"
#include "render/vulkan/vk_scheduler.h"
#include "render/texture_cache/host_compatibility.h"
#include "render/texture_cache/tex_replace.h"
#include "render/texture_cache/texture_cache.h"
#include "render/texture_cache/tile_manager.h"

namespace Render {

// Same reason as the views: reserved address space, committed as it fills, so a streaming burst
// past 65535 images no longer ends the game. The collector still works towards its own targets.
static constexpr u32 MAX_IMAGES = 1u << 18;
// Running out ends the game: 12k images with 5.5 views each came within a streaming burst of 65535
// after 5 minutes of play. Reserved address space, committed as it fills.
static constexpr u32 MAX_IMAGE_VIEWS = 1u << 20;
// The number of views the garbage collector works towards.
static constexpr u32 TARGET_IMAGE_VIEWS = std::numeric_limits<u16>::max();
// The number of images the garbage collector works towards, as before the cap was raised.
static constexpr u32 TARGET_IMAGES = std::numeric_limits<u16>::max();
static constexpr u32 MAX_SAMPLERS = std::numeric_limits<u16>::max();

TextureCache::TextureCache(const Render::Vk::Instance& instance_, Render::Vk::Scheduler& scheduler_,
                           Render::Vk::Runtime& runtime_, AmdGpu::Liverpool* liverpool_,
                           BufferCache& buffer_cache_, PageManager& tracker_)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_}, liverpool{liverpool_},
      buffer_cache{buffer_cache_}, tracker{tracker_}, slot_images{MAX_IMAGES},
      slot_image_views{MAX_IMAGE_VIEWS}, slot_samplers{MAX_SAMPLERS},
      blit_helper{instance, scheduler},
      tile_manager{instance, scheduler, runtime, buffer_cache.GetStreamBuffer()},
      replacer{instance, scheduler, runtime},
      readback_linear_images{EmulatorSettings.IsReadbackLinearImagesEnabled()},
      binding_lookups(NumBindingLookups) {
    // An image moving to or from a texture pack's picture of another size: lookups and
    // descriptor sets made with its other views mustn't be used again.
    g_on_backing_switch = [this](const Image& image) {
        ++image_generation;
        StampPages(image.info.guest_address, image.info.guest_size);
    };

    u32 max_samplers = instance.GetMaxSamplerAllocationCount();
    trigger_gc_samplers = max_samplers * 3 / 4;
    pressure_gc_samplers = max_samplers * 7 / 8;
    critical_gc_samplers = max_samplers * 15 / 16;

    // Set up garbage collection parameters.
    if (!instance.CanReportMemoryUsage()) {
        trigger_gc_memory = 0;
        pressure_gc_memory = DEFAULT_PRESSURE_GC_MEMORY;
        critical_gc_memory = DEFAULT_CRITICAL_GC_MEMORY;
        return;
    }

    const s64 device_local_memory = static_cast<s64>(instance.GetTotalMemoryBudget());
    const s64 min_spacing_expected = device_local_memory - 1_GB;
    const s64 min_spacing_critical = device_local_memory - 512_MB;
    const s64 mem_threshold = std::min<s64>(device_local_memory, TARGET_GC_THRESHOLD);
    const s64 min_vacancy_expected = (6 * mem_threshold) / 10;
    const s64 min_vacancy_critical = (2 * mem_threshold) / 10;
    const s64 min_pressure_floor =
        std::clamp<s64>(device_local_memory / 4, 256_MB, DEFAULT_PRESSURE_GC_MEMORY);
    const s64 min_critical_floor =
        std::clamp<s64>(device_local_memory / 2, 512_MB, DEFAULT_CRITICAL_GC_MEMORY);
    pressure_gc_memory = static_cast<u64>(
        std::max<s64>(std::min(device_local_memory - min_vacancy_expected, min_spacing_expected),
                      min_pressure_floor));
    critical_gc_memory = static_cast<u64>(
        std::max<s64>(std::min(device_local_memory - min_vacancy_critical, min_spacing_critical),
                      min_critical_floor));
    trigger_gc_memory = static_cast<u64>((device_local_memory - mem_threshold) / 2);
    // Leave the cache alone until it fills a good part of the budget, on every card. Collecting
    // from a few GB on dropped textures the game went on to use again a moment later, when
    // turning the camera or moving back through an area, and loading them again is what made
    // it hitch. Only cards of 10 GB or more were spared that: on an 8 GB card (6.2 GB budget)
    // the game sat at 2.6-2.9 GB, over the 2.5 GB "pressured" mark, so textures unused for 80
    // ticks (a few frames) were dropped all the time: 500-600 MB evicted and 700+ MB uploaded
    // again every 10 s, with up to 130 frames over 25 ms. Now the marks are shares of the
    // budget, which also scales them down for 4 GB cards. The cache can't outgrow what the
    // guest holds in memory anyway.
    relaxed_gc = true;
    trigger_gc_memory = static_cast<u64>(device_local_memory) * 6 / 10;
    pressure_gc_memory =
        std::max(trigger_gc_memory, static_cast<u64>(device_local_memory) * 75 / 100);
    critical_gc_memory =
        std::max(pressure_gc_memory, static_cast<u64>(device_local_memory) * 88 / 100);
    LOG_INFO(Render_Vulkan,
             "Texture cache: memory budget {} MB, cleanup from {} MB, pressured from {} MB, "
             "critical from {} MB",
             device_local_memory >> 20, trigger_gc_memory >> 20, pressure_gc_memory >> 20,
             critical_gc_memory >> 20);
}

TextureCache::~TextureCache() {
    g_on_backing_switch = nullptr;
}

void TextureCache::ProcessDownloadImages() {
    std::unique_lock lk{download_images_mutex};
    for (const ImageId image_id : download_images) {
        DownloadImageMemory(image_id, true);
    }
    download_images.clear();
}

void TextureCache::DownloadImageMemory(ImageId image_id, bool sync) {
    Image& image = slot_images[image_id];
    // A host-scaled image (the sun shadow atlas) has no layout in guest memory to write back.
    // Nor one leaving its top mip levels out (host_mip_drop): its size is a lower level's.
    if (False(image.flags & ImageFlagBits::GpuModified) || image.info.host_scale != 1.0f ||
        image.info.host_mip_drop != 0) {
        return;
    }
    const u32 download_size = image.info.pitch * image.info.size.height * image.info.size.depth *
                              image.info.resources.layers * (image.info.num_bits / 8);
    ASSERT(download_size <= image.info.guest_size);
    const auto download =
        runtime.GetStagingPool().Request(download_size, MemoryType::HostCached, 16, !sync);
    const vk::BufferImageCopy image_download = {
        .bufferOffset = download.offset,
        .bufferRowLength = image.info.pitch,
        .bufferImageHeight = image.info.size.height,
        .imageSubresource =
            {
                .aspectMask = image.info.props.is_depth ? vk::ImageAspectFlagBits::eDepth
                                                        : vk::ImageAspectFlagBits::eColor,
                .mipLevel = 0,
                .baseArrayLayer = 0,
                .layerCount = image.info.resources.layers,
            },
        .imageOffset = {0, 0, 0},
        .imageExtent = {image.info.size.width, image.info.size.height, image.info.size.depth},
    };
    runtime.DownloadImage(&image, download.buffer, std::span{&image_download, 1});
    if (sync) {
        scheduler.Finish();
        download.Invalidate();
        Core::Memory::Instance()->TryWriteBacking(std::bit_cast<u8*>(image.info.guest_address),
                                                  download.mapped, download_size);
        buffer_cache.OnBackingWritten(image.info.guest_address, download_size);
    } else {
        scheduler.DeferPriorityOperation(
            [this, device_addr = image.info.guest_address, download, download_size] {
                download.Invalidate();
                Core::Memory::Instance()->TryWriteBacking(std::bit_cast<u8*>(device_addr),
                                                          download.mapped, download_size);
                buffer_cache.OnBackingWritten(device_addr, download_size);
                runtime.GetStagingPool().FreeDeferred(download);
            });
    }
}

void TextureCache::MarkAsMaybeDirty(ImageId image_id, Image& image) {
    if (image.hash == 0) {
        // Initialize hash
        const u8* addr = std::bit_cast<u8*>(image.info.guest_address);
        image.hash = XXH3_64bits(addr, image.info.guest_size);
    }
    image.flags |= ImageFlagBits::MaybeCpuDirty;
    UntrackImage(image_id);
}

void TextureCache::InvalidateMemory(VAddr addr, size_t size) {
    const auto pages_start = PageManager::GetPageAddr(addr);
    const auto pages_end = PageManager::GetNextPageAddr(addr + size - 1);

    SmallVector<ImageId, 8> image_ids;
    ForEachImageInRegion(pages_start, pages_end - pages_start,
                         [&](ImageId image_id, Image&) { image_ids.push_back(image_id); });

    for (const auto image_id : image_ids) {
        Image& image = slot_images[image_id];
        std::scoped_lock lk{image.mutex};

        const auto image_begin = image.info.guest_address;
        const auto image_end = image.info.guest_address + image.info.guest_size;
        if (image.Overlaps(addr, size)) {
            // Modified region overlaps image, so the image was definitely accessed by this fault.
            // Untrack the image, so that the range is unprotected and the guest can write freely.
            image.flags |= ImageFlagBits::CpuDirty;
            UntrackImage(image_id);
        } else if (pages_end < image_end) {
            // This page access may or may not modify the image.
            // We should not mark it as dirty now. If it really was modified
            // it will receive more invalidations on its other pages.
            // Remove tracking from this page only.
            UntrackImageHead(image_id);
        } else if (image_begin < pages_start) {
            // This page access does not modify the image but the page should be untracked.
            // We should not mark this image as dirty now. If it really was modified
            // it will receive more invalidations on its other pages.
            UntrackImageTail(image_id);
        } else {
            // Image begins and ends on this page so it can not receive any more invalidations.
            // We will check it's hash later to see if it really was modified.
            MarkAsMaybeDirty(image_id, image);
        }
    }
}

void TextureCache::InvalidateMemoryFromGPU(VAddr address, size_t max_size) {
    // Only consider images that match base address.
    // TODO: Maybe also consider subresources
    ForEachImageStartingAt(address, max_size, [&](ImageId image_id, Image& image) {
        // Ensure image is reuploaded when accessed again.
        image.flags |= ImageFlagBits::GpuDirty;
    });
}

void TextureCache::UnmapMemory(VAddr cpu_addr, size_t size) {
    SmallVector<ImageId, 16> deleted_images;
    ForEachImageInRegion(cpu_addr, size, [&](ImageId id, Image&) { deleted_images.push_back(id); });
    for (const ImageId id : deleted_images) {
        // TODO: Download image data back to host.
        FreeImage(id);
    }
}

ImageId TextureCache::ResolveDepthOverlap(const ImageInfo& requested_info, BindingType binding,
                                          ImageId cache_image_id) {
    auto& cache_image = slot_images[cache_image_id];

    if (!cache_image.info.props.is_depth && !requested_info.props.is_depth) {
        return {};
    }

    const bool stencil_match =
        requested_info.props.has_stencil == cache_image.info.props.has_stencil;
    const bool bpp_match = requested_info.num_bits == cache_image.info.num_bits;

    // If an image in the cache has less slices we need to expand it
    bool recreate = cache_image.info.resources < requested_info.resources;

    switch (binding) {
    case BindingType::Texture:
        // The guest requires a depth sampled texture, but cache can offer only Rxf. Need to
        // recreate the image.
        recreate |= requested_info.props.is_depth && !cache_image.info.props.is_depth;
        break;
    case BindingType::Storage:
        // If the guest is going to use previously created depth as storage, the image needs to be
        // recreated. (TODO: Probably a case with linear rgba8 aliasing is legit)
        recreate |= cache_image.info.props.is_depth;
        break;
    case BindingType::RenderTarget:
        // Render target can have only Rxf format. If the cache contains only Dx[S8] we need to
        // re-create the image.
        ASSERT(!requested_info.props.is_depth);
        recreate |= cache_image.info.props.is_depth;
        break;
    case BindingType::DepthTarget:
        // The guest has requested previously allocated texture to be bound as a depth target.
        // In this case we need to convert Rx float to a Dx[S8] as requested
        recreate |= !cache_image.info.props.is_depth;

        // The guest is trying to bind a depth target and cache has it. Need to be sure that aspects
        // and bpp match
        recreate |= cache_image.info.props.is_depth && !(stencil_match && bpp_match);
        break;
    default:
        break;
    }

    if (recreate) {
        auto new_info = requested_info;
        new_info.resources = std::max(requested_info.resources, cache_image.info.resources);
        new_info.UpdateSize();
        const auto new_image_id = slot_images.Insert(instance, runtime, slot_image_views, new_info);
        RegisterImage(new_image_id);

        // Inherit image usage
        auto& new_image = slot_images[new_image_id];
        new_image.usage = cache_image.usage;
        new_image.flags &= ~ImageFlagBits::Dirty;
        // When creating a depth buffer through overlap resolution don't clear it on first use.
        new_image.info.meta_info.htile_clear_mask = 0;
        runtime.CopyColorAndDepth(&cache_image, &new_image);

        // Free the cache image.
        FreeImage(cache_image_id);
        return new_image_id;
    }

    // Will be handled by view
    return cache_image_id;
}

std::tuple<ImageId, int, int> TextureCache::ResolveOverlap(const ImageInfo& image_info,
                                                           BindingType binding,
                                                           ImageId cache_image_id,
                                                           ImageId merged_image_id) {
    static constexpr u64 NUM_FRAMES_BEFORE_REMOVAL = 32;

    auto& cache_image = slot_images[cache_image_id];
    const bool safe_to_delete =
        scheduler.CurrentTick() - cache_image.tick_accessed_last > NUM_FRAMES_BEFORE_REMOVAL;

    // Equal address
    if (image_info.guest_address == cache_image.info.guest_address) {
        const u32 lhs_block_size = image_info.num_bits * image_info.num_samples;
        const u32 rhs_block_size = cache_image.info.num_bits * cache_image.info.num_samples;
        if (image_info.BlockDim() != cache_image.info.BlockDim() ||
            lhs_block_size != rhs_block_size) {
            // Very likely this kind of overlap is caused by allocation from a pool.
            if (safe_to_delete) {
                FreeImage(cache_image_id);
            }
            return {merged_image_id, -1, -1};
        }

        if (const auto depth_image_id = ResolveDepthOverlap(image_info, binding, cache_image_id)) {
            return {depth_image_id, -1, -1};
        }

        // Compressed view of uncompressed image with same block size.
        if (image_info.props.is_block && !cache_image.info.props.is_block) {
            return {ExpandImage(image_info, cache_image_id), -1, -1};
        }

        if (image_info.guest_size == cache_image.info.guest_size &&
            (image_info.type == AmdGpu::ImageType::Color3D ||
             cache_image.info.type == AmdGpu::ImageType::Color3D)) {
            return {ExpandImage(image_info, cache_image_id), -1, -1};
        }

        const bool pow2_padding_only =
            image_info.props.is_pow2 != cache_image.info.props.is_pow2 &&
            image_info.tile_mode == cache_image.info.tile_mode &&
            image_info.size == cache_image.info.size &&
            image_info.pitch == cache_image.info.pitch && image_info.resources.levels == 1 &&
            cache_image.info.resources.levels == 1 && image_info.resources.layers == 1 &&
            cache_image.info.resources.layers == 1;

        // Size and resources are less than or equal, use image view.
        if (image_info.pixel_format != cache_image.info.pixel_format ||
            image_info.guest_size <= cache_image.info.guest_size || pow2_padding_only) {
            auto result_id = merged_image_id ? merged_image_id : cache_image_id;
            const auto& result_image = slot_images[result_id];
            const bool is_compatible =
                IsVulkanFormatCompatible(result_image.info.pixel_format, image_info.pixel_format);
            return {is_compatible ? result_id : ImageId{}, -1, -1};
        }

        // Size and resources are greater, expand the image.
        if (image_info.type == cache_image.info.type &&
            image_info.resources > cache_image.info.resources) {
            return {ExpandImage(image_info, cache_image_id), -1, -1};
        }

        // Size is greater but resources are not, because the tiling mode is different.
        // Likely the address is reused for a image with a different tiling mode.
        if (image_info.tile_mode != cache_image.info.tile_mode) {
            if (safe_to_delete) {
                FreeImage(cache_image_id);
            }
            return {merged_image_id, -1, -1};
        }

        // texture_detail low | medium: one of them leaves its top mip levels out
        // (host_mip_drop), so a larger texture now at this address (memory reused after a
        // respawn, 11-22: 512x512 BC5 over an old 256x256) can show the same host size and
        // levels as the old. The memory holds another texture: the old one goes if nothing
        // but sampling ever used it, as when it's old enough.
        if (image_info.host_mip_drop != 0 || cache_image.info.host_mip_drop != 0) {
            const auto& usage = cache_image.usage;
            if (safe_to_delete || !(usage.render_target || usage.depth_target ||
                                    usage.storage || usage.vo_surface)) {
                FreeImage(cache_image_id);
            }
            return {merged_image_id, -1, -1};
        }

        // Enhanced debug logging for unreachable case
        // Calculate expected size based on format and dimensions
        u64 expected_size =
            (static_cast<u64>(image_info.size.width) * static_cast<u64>(image_info.size.height) *
             static_cast<u64>(image_info.size.depth) * static_cast<u64>(image_info.num_bits) / 8);
        LOG_ERROR(Render_Vulkan,
                  "Unresolvable image overlap with equal memory address:\n"
                  "=== OLD IMAGE (cached) ===\n"
                  "  Address:        {:#x}\n"
                  "  Size:           {:#x} bytes\n"
                  "  Format:         {}\n"
                  "  Type:           {}\n"
                  "  Width:          {}\n"
                  "  Height:         {}\n"
                  "  Depth:          {}\n"
                  "  Pitch:          {}\n"
                  "  Mip levels:     {}\n"
                  "  Array layers:   {}\n"
                  "  Samples:        {}\n"
                  "  Tile mode:      {:#x}\n"
                  "  Block size:     {} bits\n"
                  "  Is block-comp:  {}\n"
                  "  Guest size:     {:#x}\n"
                  "  Last accessed:  tick {}\n"
                  "  Safe to delete: {}\n"
                  "  isPow2:         {}\n"
                  "  Alt tile:       {}\n"
                  "\n"
                  "=== NEW IMAGE (requested) ===\n"
                  "  Address:        {:#x}\n"
                  "  Size:           {:#x} bytes\n"
                  "  Format:         {}\n"
                  "  Type:           {}\n"
                  "  Width:          {}\n"
                  "  Height:         {}\n"
                  "  Depth:          {}\n"
                  "  Pitch:          {}\n"
                  "  Mip levels:     {}\n"
                  "  Array layers:   {}\n"
                  "  Samples:        {}\n"
                  "  Tile mode:      {:#x}\n"
                  "  Block size:     {} bits\n"
                  "  Is block-comp:  {}\n"
                  "  Guest size:     {:#x}\n"
                  "  isPow2:         {}\n"
                  "  Alt tile:       {}\n"
                  "\n"
                  "=== COMPARISON ===\n"
                  "  Same format:           {}\n"
                  "  Same type:             {}\n"
                  "  Same tile mode:        {}\n"
                  "  Same block size:       {}\n"
                  "  Same BlockDim:         {}\n"
                  "  Same pitch:            {}\n"
                  "  Same pow2:             {}\n"
                  "  Same alt tile:         {}\n"
                  "  Old resources <= new:  {} (old: {}, new: {})\n"
                  "  Old size <= new size:  {}\n"
                  "  Expected size (calc):  {} bytes\n"
                  "  Size ratio (new/expected): {:.2f}x\n"
                  "  Size ratio (new/old):  {:.2f}x\n"
                  "  Old vs expected diff:  {} bytes ({:+.2f}%)\n"
                  "  New vs expected diff:  {} bytes ({:+.2f}%)\n"
                  "  Merged image ID:       {}\n"
                  "  Binding type:          {}\n"
                  "  Current tick:          {}\n"
                  "  Age (ticks since last access): {}",

                  // Old image details
                  cache_image.info.guest_address, cache_image.info.guest_size,
                  vk::to_string(cache_image.info.pixel_format),
                  static_cast<int>(cache_image.info.type), cache_image.info.size.width,
                  cache_image.info.size.height, cache_image.info.size.depth, cache_image.info.pitch,
                  cache_image.info.resources.levels, cache_image.info.resources.layers,
                  cache_image.info.num_samples, static_cast<u32>(cache_image.info.tile_mode),
                  cache_image.info.num_bits, +cache_image.info.props.is_block,
                  cache_image.info.guest_size, cache_image.tick_accessed_last, safe_to_delete,
                  bool(cache_image.info.props.is_pow2), cache_image.info.alt_tile,

                  // New image details
                  image_info.guest_address, image_info.guest_size,
                  vk::to_string(image_info.pixel_format), static_cast<int>(image_info.type),
                  image_info.size.width, image_info.size.height, image_info.size.depth,
                  image_info.pitch, image_info.resources.levels, image_info.resources.layers,
                  image_info.num_samples, static_cast<u32>(image_info.tile_mode),
                  image_info.num_bits, image_info.props.is_block, image_info.guest_size,
                  bool(image_info.props.is_pow2), image_info.alt_tile,

                  // Comparison
                  (image_info.pixel_format == cache_image.info.pixel_format),
                  (image_info.type == cache_image.info.type),
                  (image_info.tile_mode == cache_image.info.tile_mode),
                  (image_info.num_bits == cache_image.info.num_bits),
                  (image_info.BlockDim() == cache_image.info.BlockDim()),
                  (image_info.pitch == cache_image.info.pitch),
                  (image_info.props.is_pow2 == cache_image.info.props.is_pow2),
                  (image_info.alt_tile == cache_image.info.alt_tile),
                  (cache_image.info.resources <= image_info.resources),
                  cache_image.info.resources.levels, image_info.resources.levels,
                  (cache_image.info.guest_size <= image_info.guest_size), expected_size,

                  // Size ratios
                  static_cast<double>(image_info.guest_size) / expected_size,
                  static_cast<double>(image_info.guest_size) / cache_image.info.guest_size,

                  // Difference between actual and expected sizes with percentages
                  static_cast<s64>(cache_image.info.guest_size) - static_cast<s64>(expected_size),
                  (static_cast<double>(cache_image.info.guest_size) / expected_size - 1.0) * 100.0,

                  static_cast<s64>(image_info.guest_size) - static_cast<s64>(expected_size),
                  (static_cast<double>(image_info.guest_size) / expected_size - 1.0) * 100.0,

                  merged_image_id.index, static_cast<int>(binding), scheduler.CurrentTick(),
                  scheduler.CurrentTick() - cache_image.tick_accessed_last);

        UNREACHABLE_MSG("Encountered unresolvable image overlap with equal memory address.");
    }

    // Right overlap, the image requested is a possible subresource of the image from cache.
    if (image_info.guest_address > cache_image.info.guest_address) {
        if (auto mip = image_info.MipOf(cache_image.info); mip >= 0) {
            if (auto slice = image_info.SliceOf(cache_image.info, mip); slice >= 0) {
                return {cache_image_id, mip, slice};
            }
        }

        // Image isn't a subresource but a chance overlap.
        if (safe_to_delete) {
            FreeImage(cache_image_id);
        }

        return {{}, -1, -1};
    } else {
        // Left overlap, the image from cache is a possible subresource of the image requested
        if (auto mip = cache_image.info.MipOf(image_info); mip >= 0) {
            if (auto slice = cache_image.info.SliceOf(image_info, mip); slice >= 0) {
                // We have a larger image created and a separate one, representing a subres of it
                // bound as render target. In this case we need to rebind render target.
                if (cache_image.binding.is_target) {
                    cache_image.binding.needs_rebind = 1u;
                    if (merged_image_id) {
                        GetImage(merged_image_id).binding.is_target = 1u;
                    }

                    FreeImage(cache_image_id);
                    return {merged_image_id, -1, -1};
                }

                // We need to have a larger, already allocated image to copy this one into
                if (merged_image_id) {
                    auto& merged_image = slot_images[merged_image_id];
                    runtime.CopyMip(&cache_image, &merged_image, mip, slice);
                    FreeImage(cache_image_id);
                }
            }
        }
    }

    return {merged_image_id, -1, -1};
}

ImageId TextureCache::ExpandImage(const ImageInfo& info, ImageId image_id) {
    const auto new_image_id = slot_images.Insert(instance, runtime, slot_image_views, info);
    RegisterImage(new_image_id);

    auto& src_image = slot_images[image_id];
    auto& new_image = slot_images[new_image_id];

    RefreshImage(new_image);
    runtime.CopyImage(&src_image, &new_image);

    if (src_image.binding.is_bound || src_image.binding.is_target) {
        src_image.binding.needs_rebind = 1u;
    }

    FreeImage(image_id);
    TrackImage(new_image_id);
    return new_image_id;
}

ImageId TextureCache::FindImage(ImageDesc& desc, bool exact_fmt) {
    const auto& info = desc.info;
    ASSERT(info.guest_address != 0);

    ImageId image_id{};

    // Check for a perfect match first. It starts at the same address, so only the images listed
    // in that page need a look: walking every page a large texture covers, for every binding,
    // is only worth it when there are overlaps to resolve.
    ForEachImageStartingAt(
        info.guest_address, info.guest_size, [&](ImageId cache_id, Image& cache_image) {
            if (cache_image.info.guest_size != info.guest_size) {
                return;
            }
            if (cache_image.info.size != info.size) {
                return;
            }
            if (!IsVulkanFormatCompatible(cache_image.info.pixel_format, info.pixel_format) ||
                (cache_image.info.type != info.type && info.size != Extent3D{1, 1, 1})) {
                return;
            }
            if (exact_fmt && info.pixel_format != cache_image.info.pixel_format) {
                return;
            }
            image_id = cache_id;
        });

    // Try to resolve overlaps (if any)
    int view_mip{-1};
    int view_slice{-1};
    if (!image_id) {
        SmallVector<ImageId, 8> image_ids;
        ForEachImageInRegion(
            info.guest_address, info.guest_size,
            [&](ImageId image_id, Image& image) { image_ids.push_back(image_id); });
        for (const auto& cache_id : image_ids) {
            view_mip = -1;
            view_slice = -1;

            const auto& merged_info = image_id ? slot_images[image_id].info : info;
            auto [overlap_image_id, overlap_view_mip, overlap_view_slice] =
                ResolveOverlap(merged_info, desc.type, cache_id, image_id);
            if (overlap_image_id) {
                image_id = overlap_image_id;
                view_mip = overlap_view_mip;
                view_slice = overlap_view_slice;
            }
        }
    }

    if (image_id) {
        Image& image_resolved = slot_images[image_id];
        if (exact_fmt && info.pixel_format != image_resolved.info.pixel_format) {
            // Cannot reuse this image as we need the exact requested format.
            image_id = {};
        } else if (image_resolved.info.resources < info.resources) {
            // The image was clearly picked up wrong.
            FreeImage(image_id);
            image_id = {};
            LOG_WARNING(Render_Vulkan, "Image overlap resolve failed");
        }
    }
    // Create and register a new image
    if (!image_id) {
        image_id = slot_images.Insert(instance, runtime, slot_image_views, info);
        RegisterImage(image_id);
    }

    Image& image = slot_images[image_id];
    image.tick_accessed_last = scheduler.CurrentTick();
    TouchImage(image);

    // If the image requested is a subresource of the image from cache record its location.
    if (view_mip > 0) {
        // A level of the host image (MipOf on its layout); view infos count the guest's levels
        // (Image::HostView takes host_mip_drop off again).
        desc.view_info.range.base.level = view_mip + image.info.host_mip_drop;
    }
    if (view_slice > 0) {
        desc.view_info.range.base.layer = view_slice;
    }

    return image_id;
}

ImageId TextureCache::FindImageFromRange(VAddr address, size_t size, bool ensure_valid) {
    // Only images starting at the address qualify. Walking every page of the range instead made
    // this a fifth of the GPU thread's time, as texel buffers can span many megabytes.
    SmallVector<ImageId, 4> image_ids;
    ForEachImageStartingAt(address, size, [&](ImageId image_id, Image& image) {
        if (ensure_valid && !image.SafeToDownload()) {
            return;
        }
        image_ids.push_back(image_id);
    });
    if (image_ids.size() == 1) {
        // Sometimes image size might not exactly match with requested buffer size
        // If we only found 1 candidate image use it without too many questions.
        return image_ids.back();
    }
    if (!image_ids.empty()) {
        for (s32 i = 0; i < image_ids.size(); ++i) {
            Image& image = slot_images[image_ids[i]];
            if (image.info.guest_size == size) {
                return image_ids[i];
            }
        }
        LOG_WARNING(Render_Vulkan,
                    "Failed to find exact image match for copy addr={:#x}, size={:#x}", address,
                    size);
    }
    return {};
}

ImageView& TextureCache::FindTexture(ImageId image_id, const ImageDesc& desc) {
    Image& image = slot_images[image_id];
    if (desc.type == BindingType::Storage) {
        image.UseGuestBacking(); // a texture pack's picture is only sampled
        image.flags |= ImageFlagBits::GpuModified;
        if (readback_linear_images && (!image.info.props.is_tiled || image.info.size.width <= 8) &&
            image.info.guest_address != 0) {
            std::unique_lock lk{download_images_mutex};
            download_images.emplace(image_id);
        }
    }
    UpdateImage(image_id);
    return image.FindView(desc.view_info);
}

ImageView& TextureCache::FindRenderTarget(ImageId image_id, const ImageDesc& desc) {
    Image& image = slot_images[image_id];
    image.UseGuestBacking(); // a texture pack's picture is only sampled
    image.flags |= ImageFlagBits::GpuModified;
    if (readback_linear_images && (!image.info.props.is_tiled || image.info.size.width <= 8)) {
        std::unique_lock lk{download_images_mutex};
        download_images.emplace(image_id);
    }
    image.usage.render_target = 1u;
    UpdateImage(image_id);

    // Register meta data for this color buffer
    if (desc.info.meta_info.cmask_addr) {
        AddMeta(desc.info.meta_info.cmask_addr, MetaDataInfo{.type = MetaType::CMask});
        image.info.meta_info.cmask_addr = desc.info.meta_info.cmask_addr;
    }

    if (desc.info.meta_info.fmask_addr) {
        AddMeta(desc.info.meta_info.fmask_addr, MetaDataInfo{.type = MetaType::FMask});
        image.info.meta_info.fmask_addr = desc.info.meta_info.fmask_addr;
    }

    return image.FindView(desc.view_info, false);
}

ImageView& TextureCache::FindDepthTarget(ImageId image_id, const ImageDesc& desc) {
    Image& image = slot_images[image_id];
    image.UseGuestBacking();
    image.flags |= ImageFlagBits::GpuModified;
    image.usage.depth_target = 1u;
    UpdateImage(image_id);

    // Register meta data for this depth buffer
    if (desc.info.meta_info.htile_addr) {
        AddMeta(desc.info.meta_info.htile_addr,
                MetaDataInfo{.type = MetaType::HTile,
                             .clear_mask = image.info.meta_info.htile_clear_mask});
        image.info.meta_info.htile_addr = desc.info.meta_info.htile_addr;
    }

    // If there is a stencil attachment, link depth and stencil.
    if (desc.info.stencil_addr != 0) {
        ImageId stencil_id{};
        ForEachImageStartingAt(
            desc.info.stencil_addr, desc.info.stencil_size, [&](ImageId image_id, Image& image) {
                if (image.info.pixel_format == vk::Format::eUndefined ||
                    Render::Vk::LiverpoolToVK::IsFormatStencilCompatible(image.info.pixel_format)) {
                    stencil_id = image_id;
                }
            });
        if (!stencil_id) {
            ImageInfo info{};
            info.guest_address = desc.info.stencil_addr;
            info.guest_size = desc.info.stencil_size;
            info.size = desc.info.size;
            stencil_id = slot_images.Insert(instance, runtime, slot_image_views, info);
            RegisterImage(stencil_id);
        }
        Image& stencil_image = slot_images[stencil_id];
        TouchImage(stencil_image);
        stencil_image.AssociateDepth(image_id, image.image_uid);
    }

    // is_storage only says whether the draw writes depth. An attachment view never needs storage
    // usage, so one view serves both, and depth-writing and depth-testing-only draws can stay in
    // one render pass instead of each switch beginning a new one.
    ImageViewInfo view_info = desc.view_info;
    view_info.is_storage = false;
    return image.FindView(view_info, false);
}

void TextureCache::RefreshImage(Image& image) {
    if (False(image.flags & ImageFlagBits::Dirty) || image.info.num_samples > 1) {
        return;
    }

    if (image.info.host_scale != 1.0f) {
        // The sun shadow atlas at another size than the guest's: only the GPU fills it (each
        // cascade's tile is cleared by a draw before its casters), so nothing to upload.
        image.flags &= ~ImageFlagBits::Dirty;
        return;
    }

    RENDERER_TRACE;
    TRACE_HINT(fmt::format("{:x}:{:x}", image.info.guest_address, image.info.guest_size));
    Common::Perf::ScopedStall stall{Common::Perf::Stall::TextureUpload};

    if (True(image.flags & ImageFlagBits::MaybeCpuDirty) &&
        False(image.flags & ImageFlagBits::CpuDirty)) {
        // The image size should be less than page size to be considered MaybeCpuDirty
        // So this calculation should be very uncommon and reasonably fast
        // For now we'll just check up to 64 first pixels
        const auto addr = std::bit_cast<u8*>(image.info.guest_address);
        const u32 w = std::min(image.info.size.width, u32(8));
        const u32 h = std::min(image.info.size.height, u32(8));

        const u32 s_w = image.info.props.is_block ? Common::DivCeil(w, 4u) : w;
        const u32 s_h = image.info.props.is_block ? Common::DivCeil(h, 4u) : h;
        const u32 size = s_w * s_h * (image.info.num_bits / 8);
        const u64 hash = XXH3_64bits(addr, size);
        if (image.hash == hash) {
            image.flags &= ~ImageFlagBits::MaybeCpuDirty;
            return;
        }
        image.hash = hash;
    }

    const u32 num_layers = image.info.resources.layers;
    const u32 num_mips = image.info.resources.levels;
    const bool is_gpu_modified = True(image.flags & ImageFlagBits::GpuModified);
    const bool is_gpu_dirty = True(image.flags & ImageFlagBits::GpuDirty);

    SmallVector<vk::BufferImageCopy, 14> image_copies;
    for (u32 m = 0; m < num_mips; m++) {
        const u32 width = std::max(image.info.size.width >> m, 1u);
        const u32 height = std::max(image.info.size.height >> m, 1u);
        const u32 depth =
            image.info.props.is_volume ? std::max(image.info.size.depth >> m, 1u) : 1u;
        const auto [mip_size, mip_pitch, mip_height, mip_offset] = image.info.mips_layout[m];
        const u32 extent_width = mip_pitch ? std::min<u32>(mip_pitch, width) : width;
        const u32 extent_height = mip_height ? std::min<u32>(mip_height, height) : height;
        image_copies.push_back({
            .bufferOffset = mip_offset,
            .bufferRowLength = mip_pitch,
            .bufferImageHeight = mip_height,
            .imageSubresource{
                .aspectMask = image.aspect_mask & ~vk::ImageAspectFlagBits::eStencil,
                .mipLevel = m,
                .baseArrayLayer = 0,
                .layerCount = num_layers,
            },
            .imageOffset = {0, 0, 0},
            .imageExtent = {extent_width, extent_height, depth},
        });
    }

    if (image_copies.empty()) {
        image.flags &= ~ImageFlagBits::Dirty;
        return;
    }

    scheduler.EndRendering();
    // The game's data goes to the game-shaped image; a texture pack's picture of another size
    // for the new data, if any, is chosen again below.
    image.UseGuestBacking();

    // Textures the game loads from memory can be dumped and replaced, by their data.
    std::optional<u64> data_hash;
    bool scaled_replacement = false;
    if (image.info.props.is_block && image.info.resources.layers == 1 &&
        image.info.resources.levels > 1) {
        // How many the pack can't know: their data came by GPU copies.
        static u32 from_memory = 0, from_gpu = 0;
        ++(is_gpu_modified ? from_gpu : from_memory);
        if ((from_memory + from_gpu) % 1000 == 0) {
            LOG_INFO(Render_Vulkan, "Block-compressed uploads: {} from memory, {} from GPU copies",
                     from_memory, from_gpu);
        }
    }
    image.pack_pending = 0;
    if (!is_gpu_modified && image.info.host_mip_drop == 0 && replacer.Wants(image)) {
        data_hash = TextureReplacer::Hash(image);
        if (replacer.HasScaled(image, *data_hash)) {
            // Sampled from its own image; the game's data is uploaded as well, for every
            // other use of this one (copies, render targets).
            scaled_replacement = true;
        } else if (replacer.TryReplace(image, *data_hash)) {
            return;
        }
    }

    const auto [in_buffer, in_offset] =
        buffer_cache.ObtainBufferForImage(image.info.guest_address, image.info.guest_size);
    const auto [buffer, offset] = tile_manager.DetileImage(in_buffer, in_offset, image.info);
    // Detiled levels are packed from the first one kept: with top levels left out
    // (host_mip_drop) each starts that much earlier than in the guest's layout.
    const u64 skipped = image.info.props.is_tiled && image.info.host_mip_drop != 0
                            ? image.info.mips_layout[0].offset
                            : 0;
    for (auto& copy : image_copies) {
        copy.bufferOffset += offset - skipped;
    }

    runtime.UploadImage(&image, buffer, image_copies);
    stall.AddBytes(image.info.guest_size);
    if (scaled_replacement &&
        (replacer.QueueScaled(image, slot_images.GetSlotId(image).index, *data_hash) ||
         image.IsScaled())) {
        return;
    }
    if (data_hash) {
        replacer.Dump(image, *data_hash);
    }
    if (TexReplace::Enabled()) [[unlikely]] {
        ApplyTexReplace(image);
    }
}

void TextureCache::ApplyTexReplace(Image& image) {
    // Keyboard and mouse icons over the game's button glyphs: the listed rectangles of the
    // texture just uploaded get the pictures, after every upload, so the game's own never show.
    // Keyboard / mouse or Xbox pictures, whichever device was used last; a PlayStation pad keeps
    // the game's own.
    const auto* target = TexReplace::Find(image.info); // also remembers it for device switches
    const auto* patches = target ? TexReplace::ActivePatches(*target) : nullptr;
    if (!patches || patches->empty()) {
        return;
    }
    u64 total = 0;
    for (const auto& patch : *patches) {
        total += Common::AlignUp(patch.rgba.size(), 16);
    }
    if (total == 0) {
        return;
    }
    const auto staging =
        runtime.GetStagingPool().Request(total, MemoryType::HostUncached, 16);
    const bool swap = TexReplace::SwapRedBlue(image.info);
    SmallVector<vk::BufferImageCopy, 32> copies;
    u64 offset = 0;
    for (const auto& patch : *patches) {
        u8* out = staging.mapped + offset;
        std::memcpy(out, patch.rgba.data(), patch.rgba.size());
        if (swap) {
            for (size_t i = 0; i + 3 < patch.rgba.size(); i += 4) {
                std::swap(out[i], out[i + 2]);
            }
        }
        copies.push_back({
            .bufferOffset = staging.offset + offset,
            .bufferRowLength = 0,
            .bufferImageHeight = 0,
            .imageSubresource{
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .mipLevel = 0,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
            .imageOffset = {static_cast<s32>(patch.x), static_cast<s32>(patch.y), 0},
            .imageExtent = {patch.width, patch.height, 1},
        });
        offset += Common::AlignUp(patch.rgba.size(), 16);
    }
    staging.Flush();
    runtime.UploadImage(&image, staging.buffer, copies);
}

vk::Sampler TextureCache::GetSampler(const AmdGpu::Sampler& sharp,
                                     AmdGpu::BorderColorBuffer border_color_base,
                                     const bool is_depth) {
    static_assert(sizeof(AmdGpu::Sampler) == 16);
    const auto words = std::bit_cast<std::array<u64, 2>>(sharp);
    const u64 quick = (words[0] * 0x9E3779B97F4A7C15ull) ^ (words[1] + u64{is_depth});
    auto& recent = recent_samplers[(quick ^ (quick >> 31)) % recent_samplers.size()];
    if (recent.tick == gc_tick && recent.is_depth == is_depth &&
        std::memcmp(&recent.sharp, &sharp, sizeof(sharp)) == 0) {
        return recent.handle;
    }
    // Compare and plain uses of one S# need separate samplers.
    const u64 hash = HashCombine(XXH3_64bits(&sharp, sizeof(sharp)), u64{is_depth} |
                                    (u64{static_cast<u8>(TextureQuality())} << 8));
    const auto [it, new_sampler] = samplers.try_emplace(hash);
    if (new_sampler) {
        it->second = slot_samplers.Insert(instance, sharp, border_color_base, is_depth);
        Sampler& sampler = slot_samplers[it->second];
        sampler.hash = hash;
        sampler_lru_cache.Insert(sampler, gc_tick);
    }

    Sampler& sampler = slot_samplers[it->second];
    sampler_lru_cache.Touch(sampler, gc_tick);
    recent = {sharp, is_depth, gc_tick, sampler.Handle()};
    return sampler.Handle();
}

std::optional<vk::Sampler> TextureCache::FindSampler(const AmdGpu::Sampler& sharp,
                                                     const bool is_depth) {
    const auto words = std::bit_cast<std::array<u64, 2>>(sharp);
    const u64 quick = (words[0] * 0x9E3779B97F4A7C15ull) ^ (words[1] + u64{is_depth});
    const auto& recent = recent_samplers[(quick ^ (quick >> 31)) % recent_samplers.size()];
    if (recent.tick == gc_tick && recent.is_depth == is_depth &&
        std::memcmp(&recent.sharp, &sharp, sizeof(sharp)) == 0) {
        return recent.handle;
    }
    const u64 hash = HashCombine(XXH3_64bits(&sharp, sizeof(sharp)), u64{is_depth} |
                                    (u64{static_cast<u8>(TextureQuality())} << 8));
    const auto it = samplers.find(hash);
    if (it == samplers.end()) {
        return std::nullopt;
    }
    return slot_samplers[it->second].Handle();
}

u64 TextureCache::HashBindingKey(std::span<const u32> key) {
    u64 hash = key.size();
    for (const u32 dword : key) {
        hash = (hash ^ dword) * 0x9E3779B97F4A7C15ULL;
        hash ^= hash >> 32;
    }
    return hash;
}

TextureCache::BindingLookup* TextureCache::FindBindingLookup(std::span<const u32> key) {
    const u64 set = HashBindingKey(key) % (NumBindingLookups / 2);
    BindingLookup* const entries = &binding_lookups[set * 2];
    for (u32 way = 0; way < 2; ++way) {
        BindingLookup& lookup = entries[way];
        if (lookup.generation != 0 && lookup.key_size == key.size() &&
            std::equal(key.begin(), key.end(), lookup.key.begin())) {
            return &lookup;
        }
    }
    return nullptr;
}

TextureCache::BindingLookup& TextureCache::BindingLookupToReplace(std::span<const u32> key) {
    const u64 set = HashBindingKey(key) % (NumBindingLookups / 2);
    BindingLookup* const entries = &binding_lookups[set * 2];
    return entries[0].generation <= entries[1].generation ? entries[0] : entries[1];
}

bool TextureCache::UseBindingLookup(BindingLookup& lookup, std::span<const u32> key,
                                    ImageDesc& desc) {
    if (lookup.generation != image_generation) {
        // Images were added or removed since, but it holds unless one was over this memory. The
        // image found overlaps it, so its own removal shows here too.
        bool changed = false;
        ForEachPage(lookup.address, lookup.size, [&](u64 page) {
            const u64* stamp = page_stamps.find(page);
            changed |= stamp && *stamp > lookup.generation;
        });
        if (changed) {
            return false;
        }
        Common::Perf::Count(Common::Perf::Counter::TextureLookupsKept);
        // Holds as of now: later uses take the fast path until images change again, instead of
        // walking the pages of the texture each time (a 4K texture spans 256 of them).
        lookup.generation = image_generation;
    }
    desc = lookup.desc;
    // FindImage marks the image it finds as used.
    Image& image = slot_images[lookup.image_id];
    image.tick_accessed_last = scheduler.CurrentTick();
    TouchImage(image);
    return true;
}

void TextureCache::RememberBindingLookup(BindingLookup& lookup, std::span<const u32> key,
                                         const ImageDesc& desc, ImageId image_id) {
    ASSERT(key.size() <= lookup.key.size());
    std::ranges::copy(key, lookup.key.begin());
    lookup.key_size = key.size();
    lookup.generation = image_generation;
    lookup.image_id = image_id;
    lookup.desc = desc;
    lookup.address = desc.info.guest_address;
    lookup.size = std::max<u64>(desc.info.guest_size, 1);
}

void TextureCache::StampPages(VAddr address, u64 size) {
    ForEachPage(address, std::max<u64>(size, 1),
                [this](u64 page) { page_stamps[page] = image_generation; });
}

void TextureCache::RegisterImage(ImageId image_id) {
    Image& image = slot_images[image_id];
    ASSERT_MSG(False(image.flags & ImageFlagBits::Registered),
               "Trying to register an already registered image");
    image.flags |= ImageFlagBits::Registered;
    ++image_generation;
    StampPages(image.info.guest_address, image.info.guest_size);
    total_used_memory += Common::AlignUp(image.info.guest_size, 1024);
    image_bytes += image.info.guest_size;
    ++image_count;
    image_lru_cache.Insert(image, gc_tick);
    const auto& info = image.info;
    ASSERT_MSG((info.guest_address & 0xff) == 0, "Trying to register an unaligned image");
    ForEachPage(info.guest_address, info.guest_size, [this, image_id, info](u64 page) {
        // Counted first, so a fault seeing no image here also misses the image's tracking.
        if (page < NumImagePageCounts) {
            image_page_counts[page].fetch_add(1, std::memory_order_seq_cst);
        }
        page_table[page].entries.emplace_back(BucketEntry{
            .key = u32(info.guest_address >> 8),
            .size = info.guest_size,
            .id = image_id,
        });
    });
}

void TextureCache::UnregisterImage(ImageId image_id) {
    Image& image = slot_images[image_id];
    ASSERT_MSG(True(image.flags & ImageFlagBits::Registered),
               "Trying to unregister an already unregistered image");
    image.flags &= ~ImageFlagBits::Registered;
    ++image_generation;
    StampPages(image.info.guest_address, image.info.guest_size);
    image_lru_cache.Free(image);
    total_used_memory -= Common::AlignUp(image.info.guest_size, 1024);
    image_bytes -= image.info.guest_size;
    --image_count;
    ForEachPage(image.info.guest_address, image.info.guest_size, [this, image_id](u64 page) {
        const auto page_it = page_table.find(page);
        ASSERT_MSG(page_it, "Unregistering unregistered page={:#x}", page << Traits::PAGE_BITS);
        auto& entries = page_it->entries;
        const auto vector_it = std::ranges::find(entries, image_id, &BucketEntry::id);
        ASSERT_MSG(vector_it != entries.end(), "Unregistering unregistered image in page={:#x}",
                   page << Traits::PAGE_BITS);
        entries.erase(vector_it);
        if (page < NumImagePageCounts) {
            image_page_counts[page].fetch_sub(1, std::memory_order_seq_cst);
        }
    });
}

void TextureCache::TrackImage(ImageId image_id) {
    auto& image = slot_images[image_id];
    if (False(image.flags & ImageFlagBits::Registered)) {
        return;
    }
    const auto image_begin = image.info.guest_address;
    const auto image_end = image.info.guest_address + image.info.guest_size;
    if (image_begin == image.track_addr && image_end == image.track_addr_end) {
        return;
    }

    std::scoped_lock lk{image.mutex};
    if (image.IsUntracked()) {
        tracker.UpdatePageWatchers(image_begin, image.info.guest_size, PageOp::Track);
    } else {
        if (image_begin < image.track_addr) {
            tracker.UpdatePageWatchers(image_begin, image.track_addr - image_begin, PageOp::Track);
        }
        if (image.track_addr_end < image_end) {
            tracker.UpdatePageWatchers(image.track_addr_end, image_end - image.track_addr_end,
                                       PageOp::Track);
        }
    }
    image.track_addr = image_begin;
    image.track_addr_end = image_end;
}

void TextureCache::UntrackImage(ImageId image_id) {
    auto& image = slot_images[image_id];
    if (image.IsUntracked()) {
        return;
    }
    const auto addr = image.track_addr;
    const auto size = image.track_addr_end - image.track_addr;
    if (size != 0) {
        tracker.UpdatePageWatchers(addr, size, PageOp::Untrack);
    }
    image.track_addr = 0;
    image.track_addr_end = 0;
}

void TextureCache::UntrackImageHead(ImageId image_id) {
    auto& image = slot_images[image_id];
    const auto image_begin = image.info.guest_address;
    if (image.IsUntracked() || image_begin < image.track_addr) {
        return;
    }
    const auto addr = tracker.GetNextPageAddr(image_begin);
    const auto size = addr - image_begin;
    tracker.UpdatePageWatchers(image_begin, size, PageOp::Untrack);

    image.track_addr = addr;
    if (image.track_addr == image.track_addr_end) {
        // This image spans only 2 pages and both are modified,
        // but the image itself was not directly affected.
        // Cehck its hash later.
        MarkAsMaybeDirty(image_id, image);
    }
}

void TextureCache::UntrackImageTail(ImageId image_id) {
    auto& image = slot_images[image_id];
    const auto image_end = image.info.guest_address + image.info.guest_size;
    if (image.IsUntracked() || image.track_addr_end < image_end) {
        return;
    }
    ASSERT(image.track_addr_end != 0);
    const auto addr = tracker.GetPageAddr(image_end);
    const auto size = image_end - addr;
    image.track_addr_end = addr;
    if (image.track_addr == image.track_addr_end) {
        // This image spans only 2 pages and both are modified,
        // but the image itself was not directly affected.
        // Cehck its hash later.
        MarkAsMaybeDirty(image_id, image);
    }
    tracker.UpdatePageWatchers(addr, size, PageOp::Untrack);
}

void TextureCache::CollectImagesForSlots() {
    // Images and their views live in slot vectors of fixed size, so their number alone can call
    // for a collection, however little memory they use. Running out of slots ends emulation.
    const double fill = std::max(static_cast<double>(slot_images.Size()) / TARGET_IMAGES,
                                 static_cast<double>(slot_image_views.Size()) / TARGET_IMAGE_VIEWS);
    if (fill < 0.25) {
        return;
    }
    // Past a quarter full, drop images unused for some seconds. Past half full, drop anything
    // not used in the last frames, and more of them at a time.
    const bool critical = fill >= 0.5;
    const u64 min_age = std::min<u64>(critical ? 60 : 600, gc_tick);
    size_t num_deletions = critical ? 512 : 64;
    size_t num_examined = 0;
    image_lru_cache.ForEachItemBelow(gc_tick - min_age, [&](Image& image) {
        if (num_deletions == 0 || ++num_examined > 8192) {
            return true;
        }
        const bool download = image.SafeToDownload();
        if (download && image.info.IsTiled()) {
            // Tiled images can't be downloaded yet, so they have to stay.
            return false;
        }
        Common::Perf::ScopedStall evict{Common::Perf::Stall::TextureEvict, image.info.guest_size};
        const auto image_id = slot_images.GetSlotId(image);
        if (download) {
            DownloadImageMemory(image_id);
        }
        FreeImage(image_id);
        --num_deletions;
        return false;
    });
    if (gc_tick - last_slot_report >= 600) {
        last_slot_report = gc_tick;
        LOG_INFO(Render_Vulkan, "Texture cache: {} images and {} views in use, freeing old ones",
                 slot_images.Size(), slot_image_views.Size());
    }
}

void TextureCache::GarbageCollectImages() {
    // Asking the driver goes down to the OS, twice, at each submission done on stage B. The sum
    // kept by image allocations does in between.
    if (instance.CanReportMemoryUsage() && gc_tick % 16 == 0) {
        total_used_memory = instance.GetDeviceMemoryUsage();
        // The limits below come from the budget at startup. Memory other programs took since,
        // like a browser, counts as used: an 8 GB card overflowed into system memory in a
        // mission with a browser open, and the GPU took 25-125 ms a frame instead of 12-17.
        const u64 startup_budget = instance.GetTotalMemoryBudget();
        const u64 live_budget = instance.GetLiveMemoryBudget();
        if (live_budget < startup_budget) {
            total_used_memory += startup_budget - live_budget;
        }
    }
    CollectImagesForSlots();
    if (total_used_memory < trigger_gc_memory) {
        return;
    }
    bool pressured = false;
    bool aggresive = false;
    u64 ticks_to_destroy = 0;
    size_t num_deletions = 0;

    const auto configure = [&](bool allow_aggressive) {
        pressured = total_used_memory >= pressure_gc_memory;
        aggresive = allow_aggressive && total_used_memory >= critical_gc_memory;
        // Ticks advance once per guest submission, about once a frame. With memory to spare,
        // only textures unused for a long while go, so ones that just left the view stay.
        if (relaxed_gc) {
            ticks_to_destroy = aggresive ? 160 : pressured ? 600 : 3600;
        } else {
            ticks_to_destroy = aggresive ? 160 : pressured ? 80 : 16;
        }
        ticks_to_destroy = std::min(ticks_to_destroy, gc_tick);
        num_deletions = aggresive ? 40 : pressured ? 20 : 10;
    };
    const auto clean_up = [&](Image& image) {
        if (num_deletions == 0) {
            return true;
        }
        --num_deletions;
        const bool download = image.SafeToDownload();
        const bool tiled = image.info.IsTiled();
        if (tiled && download) {
            // This is a workaround for now. We can't handle non-linear image downloads.
            return false;
        }
        if (download && !pressured) {
            return false;
        }
        Common::Perf::ScopedStall evict{Common::Perf::Stall::TextureEvict, image.info.guest_size};
        const auto image_id = slot_images.GetSlotId(image);
        if (download) {
            DownloadImageMemory(image_id);
        }
        FreeImage(image_id);
        if (total_used_memory < critical_gc_memory) {
            if (aggresive) {
                num_deletions >>= 2;
                aggresive = false;
                return false;
            }
            if (pressured && total_used_memory < pressure_gc_memory) {
                num_deletions >>= 1;
                pressured = false;
            }
        }
        return false;
    };

    // Try to remove anything old enough and not high priority.
    configure(false);
    image_lru_cache.ForEachItemBelow(gc_tick - ticks_to_destroy, clean_up);

    if (total_used_memory >= critical_gc_memory) {
        // If we are still over the critical limit, run an aggressive GC
        configure(true);
        image_lru_cache.ForEachItemBelow(gc_tick - ticks_to_destroy, clean_up);
    }
}

void TextureCache::GarbageCollectSamplers() {
    total_used_samplers = samplers.size();
    if (total_used_samplers < trigger_gc_samplers) {
        return;
    }
    bool pressured = false;
    bool aggresive = false;
    u64 ticks_to_destroy = 0;
    size_t num_deletions = 0;

    const auto configure = [&](bool allow_aggressive) {
        pressured = total_used_samplers >= pressure_gc_samplers;
        aggresive = allow_aggressive && total_used_samplers >= critical_gc_samplers;
        ticks_to_destroy = aggresive ? 160 : pressured ? 80 : 16;
        ticks_to_destroy = std::min(ticks_to_destroy, gc_tick);
        num_deletions = aggresive ? 40 : pressured ? 20 : 10;
    };
    const auto clean_up = [&](Sampler& sampler) {
        if (num_deletions == 0) {
            return true;
        }
        --num_deletions;
        sampler_lru_cache.Free(sampler);
        samplers.erase(sampler.hash);
        const auto sampler_id = slot_samplers.GetSlotId(sampler);
        slot_samplers.Erase(sampler_id);
        return false;
    };

    // Try to remove anything old enough and not high priority.
    configure(false);
    sampler_lru_cache.ForEachItemBelow(gc_tick - ticks_to_destroy, clean_up);

    if (total_used_samplers >= critical_gc_samplers) {
        // If we are still over the critical limit, run an aggressive GC
        configure(true);
        sampler_lru_cache.ForEachItemBelow(gc_tick - ticks_to_destroy, clean_up);
    }
}

void TextureCache::DumpRecentImages() {
    const std::time_t now = std::time(nullptr);
    std::tm local{};
    localtime_s(&local, &now);
    char stamp[32];
    std::strftime(stamp, sizeof(stamp), "frame_%Y%m%d_%H%M%S", &local);
    const auto folder =
        Common::FS::GetUserPath(Common::FS::PathType::SystemDir) / "textures" / stamp;
    // Pictures with alpha now in the cache, whenever last used: remembered texture lookups don't
    // touch an image, so "used in the last few frames" missed nearly all of what is on screen
    // (13 textures, none of the UI, 11-04). Only hashes no earlier dump has are written, so a
    // press takes a moment and the folder holds what's new; list.txt names them all.
    const auto textures = Common::FS::GetUserPath(Common::FS::PathType::SystemDir) / "textures";
    static std::unordered_set<u64> seen = [&textures] {
        std::unordered_set<u64> set;
        std::error_code error;
        for (const auto& dir : std::filesystem::directory_iterator{textures, error}) {
            std::error_code inner;
            if (!dir.is_directory(inner)) {
                continue;
            }
            for (const auto& entry : std::filesystem::directory_iterator{dir.path(), inner}) {
                const auto name = entry.path().filename().string();
                if (name.size() >= 16) {
                    set.insert(std::strtoull(name.substr(0, 16).c_str(), nullptr, 16));
                }
            }
        }
        return set;
    }();
    const auto has_alpha = [](vk::Format format) {
        switch (format) {
        case vk::Format::eBc2UnormBlock:
        case vk::Format::eBc2SrgbBlock:
        case vk::Format::eBc3UnormBlock:
        case vk::Format::eBc3SrgbBlock:
        case vk::Format::eBc7UnormBlock:
        case vk::Format::eBc7SrgbBlock:
        case vk::Format::eR8G8B8A8Unorm:
        case vk::Format::eR8G8B8A8Srgb:
        case vk::Format::eB8G8R8A8Unorm:
        case vk::Format::eB8G8R8A8Srgb:
            return true;
        default:
            return false;
        }
    };
    std::error_code error;
    std::filesystem::create_directories(folder, error);
    std::ofstream list{folder / "list.txt"};
    u32 total = 0;
    u32 count = 0;
    static std::unordered_set<u64> seen_addresses;
    // Why pictures were left out, logged: a press on the HUD's D-pad icon (11-12) found 1 of 1.
    u32 visited = 0, skipped_ms = 0, skipped_format = 0, skipped_size = 0, skipped_target = 0;
    std::map<std::string, u32> formats_left_out;
    image_lru_cache.ForEachItemBelow(~u64{0} >> 1, [&](Image& image) {
        ++visited;
        // Small pictures in any format (HUD icons may have no alpha format of their own).
        const bool small = image.info.size.width <= 256 && image.info.size.height <= 256;
        if (image.info.num_samples > 1 || image.info.props.is_volume) {
            ++skipped_ms;
            return;
        }
        if (image.usage.render_target || image.usage.depth_target) {
            ++skipped_target;
            return;
        }
        if (image.info.size.width > 2048 || image.info.size.height > 2048) {
            ++skipped_size;
            return;
        }
        if (!small && !has_alpha(image.info.pixel_format)) {
            ++skipped_format;
            ++formats_left_out[vk::to_string(image.info.pixel_format)];
            return;
        }
        if (True(image.flags & ImageFlagBits::GpuModified)) {
            // The game loads UI pictures with the GPU's copies (the button atlas is one, so the
            // first version of this listed none). Reading their guest memory here on the draw
            // recording thread could fault and wait on itself: named by address instead.
            const u64 address = image.info.guest_address;
            list << fmt::format("{:016x} {}x{} {} gpu tick {} of {}\n", address,
                                image.info.size.width, image.info.size.height,
                                vk::to_string(image.info.pixel_format), image.tick, gc_tick);
            ++total;
            if (image.info.size.width <= 1024 && image.info.size.height <= 1024 &&
                seen_addresses.insert(address).second &&
                replacer.DumpForTrace(image, address, folder)) {
                ++count;
            }
            return;
        }
        const u64 hash = TextureReplacer::Hash(image);
        list << fmt::format("{:016x} {}x{} {} tick {} of {}\n", hash, image.info.size.width,
                            image.info.size.height, vk::to_string(image.info.pixel_format),
                            image.tick, gc_tick);
        ++total;
        if (seen.insert(hash).second) {
            replacer.DumpToFolder(image, hash, folder);
            ++count;
        }
    });
    LOG_INFO(Render_Vulkan, "Frame dump: {} of {} pictures with alpha are new, to {}", count, total,
             folder.string());
    std::string formats;
    for (const auto& [name, n] : formats_left_out) {
        formats += fmt::format(" {} {}", name, n);
    }
    LOG_INFO(Render_Vulkan,
             "Frame dump: {} images in the cache's list (tick {}), left out: {} multisampled or "
             "volume, {} targets, {} too big, {} by format:{}",
             visited, gc_tick, skipped_ms, skipped_target, skipped_size, skipped_format, formats);
}

void TextureCache::RunGarbageCollector() {
    {
        static const auto start = std::chrono::steady_clock::now();
        const auto seconds =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        Render::Vk::PassReplace::g_effects_time.store(
            static_cast<float>(std::fmod(seconds, 1024.0)), std::memory_order_relaxed);
    }
    if (TextureReplacer::TakeFrameDumpRequest()) {
        DumpRecentImages();
    }
    if (TakeTextureQualityChange()) {
        // texture_detail changed in PC settings: the textures the game loaded from memory whose
        // host size depends on it go, and are made again at the new size from memory where they
        // are next used (a short hitch). Samplers are keyed by the level (GetSampler); the old
        // ones age out. Render targets and storage images stay.
        // Textures only ever sampled count even when GpuModified: they get that from GPU copies
        // of the game's data (ExpandImage, CopyMip, copies between images inherit the flag), so
        // remaking them from memory loses nothing. Only 22 of ~5300 went at the first try (11-22)
        // when every GpuModified one was kept.
        std::vector<ImageId> stale;
        u32 not_block = 0, one_level = 0, small = 0, other_type = 0, written = 0,
            gpu_modified = 0;
        // Every registered image, by slot: the LRU list was left after about 10 of ~4600 (11-22),
        // so it can't be trusted to reach them all.
        const auto visit = [&](Image& image) {
            // Every block-compressed one, whatever its size: small ones hold the texture pack's
            // pictures at Epic, and the blocks of memory they share with the rest only go back to
            // the driver once nothing is left in them (a switch to Low freed 1.2 GB of images and
            // 120 MB of memory, 11-24).
            const auto& info = image.info;
            const bool packed = image.scaled || image.pack_pending != 0;
            if (info.host_mip_drop == 0 && !packed) {
                const bool from_gpu = True(image.flags & ImageFlagBits::GpuModified);
                if (!info.props.is_block) {
                    ++not_block;
                    return false;
                }
                if (info.resources.levels <= 1 && from_gpu) {
                    ++one_level;
                    return false;
                }
                if (from_gpu && info.type != AmdGpu::ImageType::Color2D &&
                    info.type != AmdGpu::ImageType::Color2DArray) {
                    ++other_type;
                    return false;
                }
                if (info.resources.layers >= 64 && (info.resources.layers < 512 ||
                                                    TextureQuality() != TextureQualityLevel::Low)) {
                    ++other_type; // The probes, 176 MB: their size changes with Low only.
                    return false;
                }
                if (std::max(info.size.width, info.size.height) < 512 && from_gpu) {
                    ++small;
                    return false;
                }
            }
            if (image.usage.render_target || image.usage.depth_target || image.usage.storage ||
                image.usage.vo_surface) {
                ++written;
                return false;
            }
            if (True(image.flags & ImageFlagBits::GpuModified)) {
                ++gpu_modified;
            }
            stale.push_back(slot_images.GetSlotId(image));
            return false;
        };
        for (u32 index = 0; index < slot_images.Capacity(); ++index) {
            const ImageId id{index};
            if (slot_images.IsAllocated(id) &&
                True(slot_images[id].flags & ImageFlagBits::Registered)) {
                visit(slot_images[id]);
            }
        }
        UseNextTexturePool();
        for (const ImageId id : stale) {
            Image& image = slot_images[id];
            // Not written back (DownloadImageMemory): the data is the game's, still in memory.
            image.flags &= ~ImageFlagBits::GpuModified;
            FreeImage(id);
        }
        // Texture sets remembered by the rasterizer hold the old samplers (and views): none of
        // them is taken again (ImagesUnchangedSince).
        ForgetRememberedBindings();
        LOG_INFO(Render_Vulkan,
                 "Texture quality {} from now: {} textures to be made again ({} of them GPU "
                 "copied); kept: {} not block-compressed, {} one level, {} under 512, {} not 2D, "
                 "{} written by the GPU",
                 static_cast<int>(TextureQuality()), stale.size(), gpu_modified, not_block,
                 one_level, small, other_type, written);
    }
    if (TakeShadowScaleChange()) {
        // shadow_detail changed in PC settings: the shadow maps are made again at the new size.
        // Their contents aren't kept (not written back to memory either): the game draws the
        // sun's again every frame and the spot lights' as they're next updated.
        // Found by address through the page table (every image registered over that memory):
        // the sun's by the game's own T#, the spot lights' by the address noted when first drawn.
        // Each map is at most 8192x8192 D32 (256 MB) on the host but its guest memory is the
        // game's 2048x2048 (x4 layers for the spot lights).
        const VAddr sun = SunShadowAtlasAddress();
        const VAddr spot = SpotShadowAtlasAddress();
        std::vector<ImageId> stale;
        constexpr size_t MapBytes = size_t{2048} * 2048 * 4;
        for (const auto& [address, bytes] : {std::pair{sun, MapBytes}, std::pair{spot, MapBytes * 4}}) {
            if (address == 0) {
                continue;
            }
            ForEachImageInRegion(address, bytes, [&](ImageId id, Image& image) {
                if (image.info.guest_address == address && image.info.props.is_depth &&
                    std::ranges::find(stale, id) == stale.end()) {
                    stale.push_back(id);
                }
            });
        }
        for (const ImageId id : stale) {
            Image& image = slot_images[id];
            image.flags &= ~ImageFlagBits::GpuModified;
            FreeImage(id);
        }
        LOG_INFO(Render_Vulkan, "Shadow maps {}x / {}x of 2048 from now ({} made again)",
                 SunShadowScale(), SpotShadowScale(), stale.size());
    }
    // Texture pack pictures read since the last frame, between submissions.
    for (const auto& ready : replacer.TakeReady()) {
        const ImageId id{ready.slot};
        if (!slot_images.IsAllocated(id)) {
            continue;
        }
        Image& image = slot_images[id];
        if (True(image.flags & ImageFlagBits::Registered) &&
            False(image.flags & (ImageFlagBits::GpuModified | ImageFlagBits::GpuDirty |
                                 ImageFlagBits::CpuDirty))) {
            scheduler.EndRendering();
            replacer.ApplyReady(image, ready);
        }
    }
    GarbageCollectImages();
    GarbageCollectSamplers();
    if (gc_tick - last_compact_tick >= 300) {
        last_compact_tick = gc_tick;
        CompactVram();
    }
    ++gc_tick;
}

void TextureCache::CompactVram() {
    constexpr u64 MinSlack = 128ull << 20;  // free space in blocks worth acting on
    constexpr u64 MinBlock = 8ull << 20;    // smaller ones are a single allocation's own memory
    constexpr u64 MaxFreedBytes = 64ull << 20; // textures made again per pass (a short hitch)
    constexpr u64 RetryTicks = 3600;

    const auto blocks = VramBlocks::Snapshot();
    u64 slack = 0;
    for (const auto& [memory, block] : blocks) {
        if (block.device_local && block.size >= MinBlock && block.size > block.used) {
            slack += block.size - block.used;
        }
    }
    if (slack < MinSlack) {
        return;
    }
    for (auto it = compact_tried.begin(); it != compact_tried.end();) {
        if (gc_tick - it->second >= RetryTicks) {
            compact_tried.erase(it++);
        } else {
            ++it;
        }
    }

    // Textures that can be made again from memory, by block: the game's block-compressed data,
    // never written by the GPU (a copy of a render target would come back stale), and unused
    // for a while (one on screen would be loaded again at once: a hitch each pass).
    constexpr u64 ColdTicks = 3600;
    struct Textures {
        u64 bytes = 0;
        std::vector<ImageId> ids;
    };
    absl::flat_hash_map<VkDeviceMemory, Textures> by_block;
    for (u32 index = 0; index < slot_images.Capacity(); ++index) {
        const ImageId id{index};
        if (!slot_images.IsAllocated(id)) {
            continue;
        }
        Image& image = slot_images[id];
        const auto& usage = image.usage;
        const u64 last_used = static_cast<const Common::LRUNode<>&>(image).tick;
        if (False(image.flags & ImageFlagBits::Registered) ||
            True(image.flags & ImageFlagBits::GpuModified) || !image.info.props.is_block ||
            usage.render_target || usage.depth_target || usage.storage || usage.vo_surface ||
            image.scaled || image.backing_images.size() != 1 || image.info.host_scale != 1.0f ||
            gc_tick - last_used < ColdTicks) {
            continue;
        }
        const UniqueImage& unique = image.backing_images.front().image;
        if (!unique.allocation) {
            continue;
        }
        VmaAllocationInfo info{};
        vmaGetAllocationInfo(unique.allocator, unique.allocation, &info);
        auto& textures = by_block[info.deviceMemory];
        textures.bytes += info.size;
        textures.ids.push_back(id);
    }

    // Blocks at most half used, all of it by such textures, emptiest first.
    std::vector<std::pair<u64, VkDeviceMemory>> candidates;
    for (const auto& [memory, block] : blocks) {
        const auto it = by_block.find(memory);
        if (!block.device_local || block.size < MinBlock || block.used * 2 > block.size ||
            it == by_block.end() ||
            it->second.bytes < block.used || compact_tried.contains(memory)) {
            continue;
        }
        candidates.emplace_back(block.used, memory);
    }
    std::ranges::sort(candidates);

    u64 freed_bytes = 0;
    u32 freed_blocks = 0, freed_images = 0;
    for (const auto& [used, memory] : candidates) {
        if (freed_bytes >= MaxFreedBytes) {
            break;
        }
        for (const ImageId id : by_block[memory].ids) {
            FreeImage(id);
            ++freed_images;
        }
        compact_tried[memory] = gc_tick;
        freed_bytes += used;
        ++freed_blocks;
    }
    if (freed_blocks != 0) {
        LOG_INFO(Render_Vulkan,
                 "VRAM compaction: {} MB free inside blocks; {} textures ({} MB) made again "
                 "elsewhere to give back {} blocks",
                 slack >> 20, freed_images, freed_bytes >> 20, freed_blocks);
    }
}

void TextureCache::DeleteImage(ImageId image_id) {
    Image& image = slot_images[image_id];
    ASSERT_MSG(image.IsUntracked(), "Image was not untracked");
    ASSERT_MSG(False(image.flags & ImageFlagBits::Registered), "Image was not unregistered");

    // Remove any registered meta areas.
    const auto& meta_info = image.info.meta_info;
    if (meta_info.cmask_addr) {
        surface_metas.erase(meta_info.cmask_addr);
    }
    if (meta_info.fmask_addr) {
        surface_metas.erase(meta_info.fmask_addr);
    }
    if (meta_info.htile_addr) {
        surface_metas.erase(meta_info.htile_addr);
    }

    {
        std::unique_lock lk{download_images_mutex};
        if (download_images.contains(image_id)) {
            download_images.erase(image_id);
        }
    }

    // Reclaim image and any image views it references.
    scheduler.DeferOperation([this, image_id] {
        Image& image = slot_images[image_id];
        for (auto& backing : image.backing_images) {
            for (const ImageViewId image_view_id : backing.image_view_ids) {
                slot_image_views.Erase(image_view_id);
            }
        }
        if (image.scaled) {
            for (const ImageViewId image_view_id : image.scaled->backing.image_view_ids) {
                slot_image_views.Erase(image_view_id);
            }
        }
        slot_images.Erase(image_id);
    });
}

} // namespace Render
