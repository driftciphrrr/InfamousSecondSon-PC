// SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>

#include "common/lru_cache.h"
#include "common/multi_level_page_table.h"
#include "common/perf_profiler.h"
#include "common/slot_vector.h"
#include "shader_translator/resource.h"
#include "render/texture_cache/blit_helper.h"
#include "render/texture_cache/image.h"
#include "render/texture_cache/image_view.h"
#include "render/texture_cache/sampler.h"
#include "render/texture_cache/texture_replacer.h"
#include "render/texture_cache/tile_manager.h"

namespace AmdGpu {
struct Liverpool;
}

namespace Render::Vk {
class Runtime;
}

namespace Render {

class BufferCache;
class PageManager;

class TextureCache {
    static constexpr s64 DEFAULT_PRESSURE_GC_MEMORY = 1_GB + 512_MB;
    static constexpr s64 DEFAULT_CRITICAL_GC_MEMORY = 3_GB;
    static constexpr s64 TARGET_GC_THRESHOLD = 8_GB;

    struct BucketEntry {
        u32 key;
        u32 size;
        ImageId id;

        bool Overlaps(VAddr addr, size_t size) const noexcept {
            const VAddr base = Address();
            return base < (addr + size) && addr < (base + this->size);
        }

        VAddr Address() const noexcept {
            return VAddr(key) << 8;
        }
    };

    struct alignas(64) Bucket {
        SmallVector<BucketEntry, 4, u32> entries;
    };
    static_assert(sizeof(Bucket) == 64);

    struct Traits {
        using Entry = Bucket;
        static constexpr size_t ADDRESS_SPACE_BITS = 40;
        static constexpr size_t L1_BITS = 10;
        static constexpr size_t PAGE_BITS = 18;
        static constexpr bool NULL_CHECK = true;
    };
    using PageTable = Common::MultiLevelPageTable<Traits>;
    /// The image_generation an image was last registered or unregistered over each page in.
    struct StampTraits {
        using Entry = u64;
        static constexpr size_t ADDRESS_SPACE_BITS = Traits::ADDRESS_SPACE_BITS;
        static constexpr size_t L1_BITS = Traits::L1_BITS;
        static constexpr size_t PAGE_BITS = Traits::PAGE_BITS;
        static constexpr bool NULL_CHECK = true;
    };
    using StampTable = Common::MultiLevelPageTable<StampTraits>;

public:
    enum class BindingType : u32 {
        Texture,
        Storage,
        RenderTarget,
        DepthTarget,
        VideoOut,
    };

    struct ImageDesc {
        ImageInfo info;
        ImageViewInfo view_info;
        BindingType type{BindingType::Texture};

        ImageDesc() = default;
        ImageDesc(const AmdGpu::Image& image, const Shader::ImageResource& desc)
            : info{image, desc}, view_info{image, desc},
              type{desc.is_written ? BindingType::Storage : BindingType::Texture} {}
        ImageDesc(const AmdGpu::ColorBuffer& buffer, AmdGpu::CbDbExtent hint)
            : info{buffer, hint}, view_info{buffer}, type{BindingType::RenderTarget} {}
        ImageDesc(const AmdGpu::DepthBuffer& buffer, AmdGpu::DepthView view,
                  AmdGpu::DepthControl ctl, VAddr htile_address, AmdGpu::CbDbExtent hint,
                  bool write_buffer = false)
            : info{buffer, view.NumSlices(), htile_address, hint, write_buffer},
              view_info{buffer, view, ctl}, type{BindingType::DepthTarget} {}
        ImageDesc(const Libraries::VideoOut::BufferAttributeGroup& group, VAddr cpu_address)
            : info{group, cpu_address}, type{BindingType::VideoOut} {}
    };
    static_assert(std::is_trivially_destructible_v<ImageDesc>);

public:
    TextureCache(const Render::Vk::Instance& instance, Render::Vk::Scheduler& scheduler,
                 Render::Vk::Runtime& runtime, AmdGpu::Liverpool* liverpool, BufferCache& buffer_cache,
                 PageManager& tracker);
    ~TextureCache();

    TileManager& GetTileManager() noexcept {
        return tile_manager;
    }

    /// Invalidates any image in the logical page range.
    void InvalidateMemory(VAddr addr, size_t size);

    /// Marks an image as dirty if it exists at the provided address.
    void InvalidateMemoryFromGPU(VAddr address, size_t max_size);

    /// Evicts any images that overlap the unmapped range.
    void UnmapMemory(VAddr cpu_addr, size_t size);

    /// Schedules a copy of pending images for download back to CPU memory.
    void ProcessDownloadImages();

    /// Retrieves the image handle of the image with the provided attributes.
    [[nodiscard]] ImageId FindImage(ImageDesc& desc, bool exact_fmt = false);

    /// Retrieves the image a binding refers to, as FindImage does for the descriptor make_desc
    /// builds. Building it and finding the image took a good part of every draw, so the
    /// descriptor it came out as and the image are remembered for the key that make_desc builds
    /// it from. They are used again until an image is added or removed, which is all that can
    /// change what FindImage finds for it.
    template <typename MakeDesc>
    [[nodiscard]] ImageId FindImageCached(std::span<const u32> key, ImageDesc& desc,
                                          MakeDesc&& make_desc) {
        BindingLookup* lookup = FindBindingLookup(key);
        Common::Perf::Count(Common::Perf::Counter::TextureLookups);
        if (lookup && UseBindingLookup(*lookup, key, desc)) {
            Common::Perf::Count(Common::Perf::Counter::TextureLookupsHit);
            return lookup->image_id;
        }
        make_desc(desc);
        const ImageId image_id = FindImage(desc);
        RememberBindingLookup(lookup ? *lookup : BindingLookupToReplace(key), key, desc, image_id);
        return image_id;
    }

    /// For draw workers, while nothing changes the cache: what a binding's key found, if it
    /// still holds as FindImageCached would take it, without marking anything used.
    [[nodiscard]] std::optional<std::pair<ImageId, ImageDesc>> PeekBindingLookup(
        std::span<const u32> key) {
        const BindingLookup* const found = FindBindingLookup(key);
        if (!found) {
            return std::nullopt;
        }
        const BindingLookup& lookup = *found;
        if (lookup.generation != image_generation) {
            // As UseBindingLookup checks it: no image added or removed over its memory since.
            bool changed = false;
            ForEachPage(lookup.address, lookup.size, [&](u64 page) {
                const u64* stamp = page_stamps.find(page);
                changed |= stamp && *stamp > lookup.generation;
            });
            if (changed) {
                return std::nullopt;
            }
        }
        return std::pair{lookup.image_id, lookup.desc};
    }

    /// Retrieves image whose address matches provided
    [[nodiscard]] ImageId FindImageFromRange(VAddr address, size_t size, bool ensure_valid = true);

    /// Whether any image starts at the address (one FindImageFromRange could return), only
    /// looked up.
    [[nodiscard]] bool HasImageStartingAt(VAddr address, size_t size) {
        bool found = false;
        ForEachImageStartingAt(address, size, [&](ImageId, Image&) { found = true; });
        return found;
    }

    /// The 2D image of one layer and sample starting at the address with this size, if any.
    /// `prefer`: of several there (memory the game reuses for another format), the one it
    /// accepts; else the first.
    template <typename Prefer = std::nullptr_t>
    [[nodiscard]] ImageId FindImageAtSize(VAddr address, u32 width, u32 height,
                                          Prefer prefer = nullptr) {
        ImageId found{};
        ImageId preferred{};
        ForEachImageStartingAt(address, 1, [&](ImageId image_id, Image& image) {
            if (image.info.size.width == width && image.info.size.height == height &&
                image.info.resources.layers == 1 && image.info.num_samples == 1 &&
                !image.info.props.is_volume) {
                if (!found) {
                    found = image_id;
                }
                if constexpr (!std::is_same_v<Prefer, std::nullptr_t>) {
                    if (!preferred && prefer(image)) {
                        preferred = image_id;
                    }
                }
            }
        });
        return preferred ? preferred : found;
    }

    /// Retrieves an image view with the properties of the specified image id.
    [[nodiscard]] ImageView& FindTexture(ImageId image_id, const ImageDesc& desc);

    /// Retrieves the render target with specified properties
    [[nodiscard]] ImageView& FindRenderTarget(ImageId image_id, const ImageDesc& desc);

    /// Retrieves the depth target with specified properties
    [[nodiscard]] ImageView& FindDepthTarget(ImageId image_id, const ImageDesc& desc);

    /// Updates image contents if it was modified by CPU.
    void UpdateImage(ImageId image_id) {
        Image& image = slot_images[image_id];
        TouchImage(image);
        TrackImage(image_id);
        RefreshImage(image);
    }

    /// Resolves overlap between existing cache image and pending merged image
    [[nodiscard]] std::tuple<ImageId, int, int> ResolveOverlap(const ImageInfo& info,
                                                               BindingType binding,
                                                               ImageId cache_img_id,
                                                               ImageId merged_image_id);

    /// Resolves depth overlap and either re-creates the image or returns existing one
    [[nodiscard]] ImageId ResolveDepthOverlap(const ImageInfo& requested_info, BindingType binding,
                                              ImageId cache_img_id);

    /// Creates a new image with provided image info and copies subresources from image_id
    [[nodiscard]] ImageId ExpandImage(const ImageInfo& info, ImageId image_id);

    /// Reuploads image contents.
    void RefreshImage(Image& image);
    /// Copies the keyboard and mouse icons over the button glyphs of an uploaded texture
    /// (TexReplace).
    void ApplyTexReplace(Image& image);

    /// Retrieves the sampler that matches the provided S# descriptor.
    [[nodiscard]] vk::Sampler GetSampler(const AmdGpu::Sampler& sampler,
                                         AmdGpu::BorderColorBuffer border_color_base,
                                         bool is_depth);

    /// Draw workers: the sampler GetSampler would return if it exists already, without marking
    /// it used; nothing if it would be made.
    [[nodiscard]] std::optional<vk::Sampler> FindSampler(const AmdGpu::Sampler& sampler,
                                                         bool is_depth);

    /// Retrieves the image with the specified id.
    [[nodiscard]] Image& GetImage(ImageId id) {
        auto& image = slot_images[id];
        TouchImage(image);
        return image;
    }

    /// Draw workers: the image without marking it used. Touching moves it in the LRU list, which
    /// has no lock: workers doing that at once with each other and stage B cut the list short
    /// (the texture_detail scan reached ~10 of ~4600 images, 11-22), and the garbage collector
    /// then never saw most images. Stage B marks them used as it replays the piece (UpdateImage).
    [[nodiscard]] Image& PeekImage(ImageId id) {
        return slot_images[id];
    }

    /// Retrieves the image view with the specified id.
    [[nodiscard]] ImageView& GetImageView(ImageId id) {
        return slot_image_views[id];
    }

    /// Get the associated depth stencil image if it is still valid.
    ImageId GetAssociatedDepth(Image& image) {
        if (!image.depth_id) {
            return {};
        }
        if (slot_images.IsAllocated(image.depth_id)) {
            auto& depth_image = slot_images[image.depth_id];
            if (depth_image.image_uid == image.depth_uid &&
                depth_image.flags & ImageFlagBits::Registered) {
                return image.depth_id;
            }
        }
        // The linked depth image is no longer valid, disassociate it.
        image.DisassociateDepth();
        return {};
    }

    enum class MetaType {
        CMask,
        FMask,
        HTile,
    };

    /// Returns meta type if the specified address is a metadata surface.
    std::optional<MetaType> IsMeta(VAddr address) const {
        if (!MayBeMeta(address)) {
            return std::nullopt;
        }
        auto it = surface_metas.find(address);
        if (it != surface_metas.end()) {
            return it->second.type;
        }
        return std::nullopt;
    }

    /// Returns true if a slice of the specified metadata surface has been cleared.
    bool IsMetaCleared(VAddr address, u32 slice) const {
        if (!MayBeMeta(address)) {
            return false;
        }
        const auto& it = surface_metas.find(address);
        if (it != surface_metas.end()) {
            return it->second.clear_mask & (1u << slice);
        }
        return false;
    }

    /// Clears all slices of the specified metadata surface.
    bool ClearMeta(VAddr address) {
        if (!MayBeMeta(address)) {
            return false;
        }
        auto it = surface_metas.find(address);
        if (it != surface_metas.end()) {
            it->second.clear_mask = u32(-1);
            ++meta_clear_generation;
            return true;
        }
        return false;
    }

    /// Updates the state of a slice of the specified metadata surface.
    bool TouchMeta(VAddr address, u32 slice, bool is_clear) {
        if (!MayBeMeta(address)) {
            return false;
        }
        auto it = surface_metas.find(address);
        if (it != surface_metas.end()) {
            if (is_clear) {
                it->second.clear_mask |= 1u << slice;
                ++meta_clear_generation;
            } else {
                it->second.clear_mask &= ~(1u << slice);
            }
            return true;
        }
        return false;
    }

    /// Runs the garbage collector.
    void RunGarbageCollector();

    /// Frees the textures holding up mostly empty blocks of video memory, to be made again in
    /// other blocks when next used, so VMA can give those blocks back (Render::VramBlocks).
    void CompactVram();

    /// Lookups and texture sets remembered before now are never taken again (their samplers
    /// changed with texture_detail): a new generation no earlier one is "unchanged since".
    void ForgetRememberedBindings() noexcept {
        remembered_floor = ++image_generation;
    }

    /// Changes whenever an image is registered or unregistered, so lookups made before can be
    /// told apart from ones that could now find another image.
    [[nodiscard]] u64 ImageGeneration() const noexcept {
        return image_generation;
    }

    /// Returns true if no image was added or removed over any of the ranges since the
    /// generation.
    [[nodiscard]] bool ImagesUnchangedSince(u64 generation,
                                            std::span<const std::pair<VAddr, u64>> ranges) {
        if (generation == image_generation) {
            return true;
        }
        if (generation == 0 || generation < remembered_floor) {
            return false;
        }
        for (const auto& [address, size] : ranges) {
            bool changed = false;
            ForEachPage(address, std::max<u64>(size, 1), [&](u64 page) {
                const u64* stamp = page_stamps.find(page);
                changed |= stamp && *stamp > generation;
            });
            if (changed) {
                return false;
            }
        }
        return true;
    }

    /// Guest size of the images in the cache, and how many there are.
    [[nodiscard]] std::pair<u64, u64> ImageMemory() const noexcept {
        return {image_bytes, image_count};
    }

    /// Changes whenever a metadata surface is marked cleared, which makes the next draw to its
    /// image clear it.
    [[nodiscard]] u64 MetaClearGeneration() const noexcept {
        return meta_clear_generation;
    }

    /// Saves the image as a picture for the frame trace, see FrameTrace.
    bool DumpForTrace(ImageId image_id, u64 name, const std::filesystem::path& folder) {
        return replacer.DumpForTrace(slot_images[image_id], name, folder);
    }

    /// Calls func for every image starting at the address that ForEachImageInRegion would report
    /// for the region, in the same order. Such images are all listed in the page the address is
    /// in, so unlike ForEachImageInRegion this doesn't walk every page the region covers.
    template <typename Func>
    void ForEachImageStartingAt(VAddr cpu_addr, size_t size, Func&& func) {
        if (size == 0) {
            return;
        }
        auto* const bucket = page_table.find(cpu_addr >> Traits::PAGE_BITS);
        if (bucket == nullptr) {
            return;
        }
        for (const auto& entry : bucket->entries) {
            if (entry.Address() != Common::AlignDown(cpu_addr, 256) || entry.size == 0) {
                continue;
            }
            Image& image = slot_images[entry.id];
            if (image.info.guest_address == cpu_addr) {
                func(entry.id, image);
            }
        }
    }

    template <typename Func>
    void ForEachImageInRegion(VAddr cpu_addr, size_t size, Func&& func) {
        using FuncReturn = typename std::invoke_result<Func, ImageId, Image&>::type;
        static constexpr bool BOOL_BREAK = std::is_same_v<FuncReturn, bool>;
        const u64 first_page = cpu_addr >> Traits::PAGE_BITS;
        ForEachPage(cpu_addr, size, [this, first_page, cpu_addr, size, func](u64 page) {
            const auto it = page_table.find(page);
            if (it == nullptr) {
                if constexpr (BOOL_BREAK) {
                    return false;
                } else {
                    return;
                }
            }
            for (const auto& entry : it->entries) {
                const u64 base_page = entry.Address() >> Traits::PAGE_BITS;
                if (page != std::max(first_page, base_page)) {
                    continue;
                }
                if (!entry.Overlaps(cpu_addr, size)) {
                    continue;
                }
                Image& image = slot_images[entry.id];
                if constexpr (BOOL_BREAK) {
                    if (func(entry.id, image)) {
                        return true;
                    }
                } else {
                    func(entry.id, image);
                }
            }
            if constexpr (BOOL_BREAK) {
                return false;
            }
        });
    }

private:
    /// Iterate over all page indices in a range
    template <typename Func>
    static void ForEachPage(PAddr addr, size_t size, Func&& func) {
        static constexpr bool RETURNS_BOOL = std::is_same_v<std::invoke_result_t<Func, u64>, bool>;
        const u64 page_end = (addr + size - 1) >> Traits::PAGE_BITS;
        for (u64 page = addr >> Traits::PAGE_BITS; page <= page_end; ++page) {
            if constexpr (RETURNS_BOOL) {
                if (func(page)) {
                    break;
                }
            } else {
                func(page);
            }
        }
    }

    /// Copies image memory back to CPU.
    void DownloadImageMemory(ImageId image_id, bool sync = false);

    /// Register image in the page table
    void RegisterImage(ImageId image);

    /// Unregister image from the page table
    void UnregisterImage(ImageId image);

    /// Track CPU reads and writes for image
    void TrackImage(ImageId image_id);

    /// Stop tracking CPU reads and writes for image
    void UntrackImage(ImageId image_id);
    void UntrackImageHead(ImageId image_id);
    void UntrackImageTail(ImageId image_id);

    void MarkAsMaybeDirty(ImageId image_id, Image& image);

    /// Removes the image and any views/surface metas that reference it.
    void DeleteImage(ImageId image_id);

    /// Touch the image in the LRU cache.
    void TouchImage(Image& image) {
        // An id kept somewhere can outlive the image, whose slot stays until the GPU is done with
        // it. Touching that would put it back in the LRU list, and the garbage collector would
        // free it a second time.
        if (False(image.flags & ImageFlagBits::Registered)) {
            return;
        }
        image_lru_cache.Touch(image, gc_tick);
    }

    /// Removes image from the cache and schedules it for deletion.
    void FreeImage(ImageId image_id) {
        if (False(slot_images[image_id].flags & ImageFlagBits::Registered)) {
            return;
        }
        {
            std::scoped_lock lk{slot_images[image_id].mutex};
            UntrackImage(image_id);
        }
        UnregisterImage(image_id);
        DeleteImage(image_id);
    }

    void GarbageCollectImages();

    static constexpr size_t MaxBindingKeyDwords = 24;
    /// Was 16384: the view down from the Space Needle has thousands of textures, and three keys on
    /// one pair of entries take them from each other every frame (~120 worker stops a frame).
    static constexpr size_t NumBindingLookups = 65536;

    /// What a binding's key found, see FindImageCached.
    struct BindingLookup {
        std::array<u32, MaxBindingKeyDwords> key{};
        size_t key_size{};
        /// The image_generation it was found in, 0 for none.
        u64 generation{};
        ImageId image_id{};
        ImageDesc desc{};
        /// The memory the image was looked up for: only images added or removed over it can
        /// change what FindImage finds (page_stamps).
        VAddr address{};
        u64 size{};
    };

    static u64 HashBindingKey(std::span<const u32> key);

    /// Fills in the descriptor from the lookup and returns true if it is for the key and still
    /// valid.
    /// The entry holding a key, if any. Two entries per hash: with one, about 1000 keys in use
    /// had ~60 sharing an entry, each taking it from the other every frame and stopping the
    /// draw workers there.
    [[nodiscard]] BindingLookup* FindBindingLookup(std::span<const u32> key);

    /// The entry a key not held goes in: a free one, else the one found valid longest ago.
    [[nodiscard]] BindingLookup& BindingLookupToReplace(std::span<const u32> key);

    bool UseBindingLookup(BindingLookup& lookup, std::span<const u32> key, ImageDesc& desc);

    void RememberBindingLookup(BindingLookup& lookup, std::span<const u32> key,
                               const ImageDesc& desc, ImageId image_id);

    /// Notes in page_stamps that an image was added or removed over the memory.
    void StampPages(VAddr address, u64 size);

    /// Frees images that went unused for a while once their slots start running out.
    void CollectImagesForSlots();
    void GarbageCollectSamplers();
    /// Writes every texture the game loaded from memory that was used in the last few
    /// submissions to a folder of its own (frame dump hotkey).
    void DumpRecentImages();

private:
    const Render::Vk::Instance& instance;
    Render::Vk::Scheduler& scheduler;
    Render::Vk::Runtime& runtime;
    AmdGpu::Liverpool* liverpool;
    BufferCache& buffer_cache;
    PageManager& tracker;
    PageTable page_table;
    Common::SlotVector<Image> slot_images;
    Common::SlotVector<ImageView> slot_image_views;
    Common::SlotVector<Sampler> slot_samplers;
    BlitHelper blit_helper;
    TileManager tile_manager;
    TextureReplacer replacer;
    absl::flat_hash_map<u64, SamplerId> samplers;
    absl::flat_hash_set<ImageId> download_images;
    u64 total_used_memory = 0;
    u64 image_bytes = 0;
    u64 image_count = 0;
    u64 trigger_gc_memory = 0;
    u64 pressure_gc_memory = 0;
    u64 critical_gc_memory = 0;
    bool relaxed_gc = false;
    u64 last_slot_report = 0;
    u64 total_used_samplers = 0;
    u64 trigger_gc_samplers = 0;
    u64 pressure_gc_samplers = 0;
    u64 critical_gc_samplers = 0;
    u64 gc_tick = 0;
    /// Samplers found this tick, by their S#: draws bind a few samplers over and over, and each
    /// was hashed and moved up the LRU list again. One found and touched this tick isn't
    /// collected before the tick ends.
    struct RecentSampler {
        AmdGpu::Sampler sharp{};
        bool is_depth{};
        u64 tick = ~u64{0};
        vk::Sampler handle{};
    };
    std::array<RecentSampler, 64> recent_samplers{};
    Common::LRUCache<Image> image_lru_cache;
    Common::LRUCache<Sampler> sampler_lru_cache;
    const bool readback_linear_images;
    std::mutex download_images_mutex;
    struct MetaDataInfo {
        MetaType type;
        s32 clear_mask = -1;
    };
    absl::flat_hash_map<VAddr, MetaDataInfo> surface_metas;
    /// A bit per hash of every address ever added to surface_metas: nearly all addresses asked
    /// about aren't there (each dispatch asks about each of its buffers, twice). Bits stay set
    /// when metadata goes, which only means a look in the map.
    std::array<u64, 1024> meta_filter{};
    [[nodiscard]] static u32 MetaFilterBit(VAddr address) noexcept {
        return static_cast<u32>(((address >> 8) * 0x9E3779B97F4A7C15ULL) >> 48);
    }
    [[nodiscard]] bool MayBeMeta(VAddr address) const noexcept {
        const u32 bit = MetaFilterBit(address);
        return (meta_filter[bit / 64] >> (bit % 64)) & 1;
    }
    void AddMeta(VAddr address, MetaDataInfo info) {
        const u32 bit = MetaFilterBit(address);
        meta_filter[bit / 64] |= u64{1} << (bit % 64);
        surface_metas.emplace(address, info);
    }
    std::vector<BindingLookup> binding_lookups;
    /// Changes whenever an image is added to or removed from the page table.
    u64 image_generation{1};
    /// Generations below it are never "unchanged since" (ForgetRememberedBindings).
    u64 remembered_floor{0};
    /// Blocks CompactVram freed textures from, and the tick: not tried again for a while (one
    /// holding memory the tally can't see would be emptied of textures over and over).
    absl::flat_hash_map<VkDeviceMemory, u64> compact_tried;
    u64 last_compact_tick{0};
    /// See StampTraits. Binding lookups were dropped whenever any image anywhere was added or
    /// removed, several times a frame while the city streams, so most draws looked their
    /// textures up again; now only ones over the pages that changed are.
    StampTable page_stamps;
    u64 meta_clear_generation{};

public:
    /// Whether an image may lie on the memory, told without the cache's lock: game threads'
    /// page faults on memory with no image skip the texture cache, and so the lock the draw
    /// recording thread holds for every draw (Rasterizer::cache_mutex).
    [[nodiscard]] bool MayHaveImages(VAddr address, u64 size) const {
        const u64 first = address >> Traits::PAGE_BITS;
        const u64 last = (address + std::max<u64>(size, 1) - 1) >> Traits::PAGE_BITS;
        if (last >= NumImagePageCounts) {
            return true;
        }
        for (u64 page = first; page <= last; ++page) {
            if (image_page_counts[page].load(std::memory_order_acquire) != 0) {
                return true;
            }
        }
        return false;
    }

private:
    /// Registered images on each page of the first 1 TB of guest memory (2^22 pages of 256 KB).
    static constexpr u64 NumImagePageCounts = u64{1} << 22;
    std::unique_ptr<std::atomic<u32>[]> image_page_counts =
        std::make_unique<std::atomic<u32>[]>(NumImagePageCounts);
};

} // namespace Render
