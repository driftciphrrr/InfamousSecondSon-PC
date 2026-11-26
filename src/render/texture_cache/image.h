// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>

#include "common/enum.h"
#include "common/incremental_id.h"
#include "common/lru_cache.h"
#include "common/small_vector.h"
#include "common/types.h"
#include "render/vulkan/vk_common.h"
#include "render/texture_cache/image_info.h"
#include "render/texture_cache/image_view.h"

namespace Render::Vk {
class Instance;
class Runtime;
} // namespace Render::Vk

VK_DEFINE_HANDLE(VmaAllocation)
VK_DEFINE_HANDLE(VmaAllocator)

namespace Render {

enum ImageFlagBits : u32 {
    Empty = 0,
    MaybeCpuDirty = 1 << 0, ///< The page this image is in was touched before the image address
    CpuDirty = 1 << 1,      ///< Contents have been modified from the CPU
    GpuDirty = 1 << 2, ///< Contents have been modified from the GPU (valid data in buffer cache)
    Dirty = MaybeCpuDirty | CpuDirty | GpuDirty,
    GpuModified = 1 << 3, ///< Contents have been modified from the GPU
    Registered = 1 << 6,  ///< True when the image is registered
};
DECLARE_ENUM_FLAG_OPERATORS(ImageFlagBits)

/// Video memory held by the texture cache's images now, for the VRAM line of the log.
inline std::atomic<s64> g_image_bytes{0};
/// The images holding it by shape: targets and textures, largest first.
std::string DescribeImageVram();
/// Textures made from now on go to the other pool of memory: called as all of them are freed, so
/// the new ones don't settle in the holes of the old blocks and keep those from being given back.
void UseNextTexturePool();
std::string DescribeTexturePools(VmaAllocator allocator);

struct Image;
/// Called when an image switches between its game-shaped and scaled backing (Image::scaled),
/// so lookups and descriptor sets made with the other one's views aren't used again. Set by the
/// texture cache.
inline std::function<void(const Image&)> g_on_backing_switch;

struct UniqueImage {
    explicit UniqueImage() = default;
    explicit UniqueImage(vk::Device device, VmaAllocator allocator)
        : device{device}, allocator{allocator} {}
    ~UniqueImage();

    UniqueImage(const UniqueImage&) = delete;
    UniqueImage& operator=(const UniqueImage&) = delete;

    UniqueImage(UniqueImage&& other)
        : allocator{std::exchange(other.allocator, VK_NULL_HANDLE)},
          allocation{std::exchange(other.allocation, VK_NULL_HANDLE)},
          image{std::exchange(other.image, VK_NULL_HANDLE)}, image_ci{std::move(other.image_ci)},
          bytes{std::exchange(other.bytes, 0)} {}
    UniqueImage& operator=(UniqueImage&& other) {
        image = std::exchange(other.image, VK_NULL_HANDLE);
        allocator = std::exchange(other.allocator, VK_NULL_HANDLE);
        allocation = std::exchange(other.allocation, VK_NULL_HANDLE);
        image_ci = std::move(other.image_ci);
        bytes = std::exchange(other.bytes, 0);
        return *this;
    }

    void Create(const vk::ImageCreateInfo& image_ci);

    void Destroy();

    operator vk::Image() const {
        return image;
    }

    operator bool() const {
        return image;
    }

public:
    vk::Device device{};
    VmaAllocator allocator{};
    VmaAllocation allocation{};
    vk::Image image{};
    vk::ImageCreateInfo image_ci{};
    vk::DeviceSize size_bytes{};
    s64 bytes{}; ///< Counted in g_image_bytes until destroyed.
};

struct Image : public Common::LRUNode<> {
    explicit Image(const Render::Vk::Instance& instance, Render::Vk::Runtime& runtime,
                   Common::SlotVector<ImageView>& slot_image_views, const ImageInfo& info);
    ~Image();

    Image(const Image&) = delete;
    Image& operator=(const Image&) = delete;

    Image(Image&&) = delete;
    Image& operator=(Image&&) = delete;

    bool Overlaps(VAddr addr, size_t size) const noexcept {
        return info.guest_address < (addr + size) && addr < (info.guest_address + info.guest_size);
    }

    vk::Image GetImage() const {
        return backing->image.image;
    }

    bool IsUntracked() {
        return track_addr == 0 || track_addr_end == 0;
    }

    bool SafeToDownload() const {
        return True(flags & ImageFlagBits::GpuModified) && False(flags & ImageFlagBits::Dirty);
    }

    void AssociateDepth(ImageId depth_image_id, u64 depth_image_uid) {
        depth_id = depth_image_id;
        depth_uid = depth_image_uid;
    }

    void DisassociateDepth() {
        depth_id = {};
        depth_uid = {};
    }

    ImageView& FindView(const ImageViewInfo& view_info, bool ensure_guest_samples = true);
    /// A view as the guest describes it, on this image: its levels moved by the ones the image
    /// left out (info.host_mip_drop).
    ImageViewInfo HostView(const ImageViewInfo& guest) const;
    /// The view made already for this view info, if any and the samples need no change; makes
    /// nothing (for draw workers).
    const ImageView* PeekView(const ImageViewInfo& view_info) const;

    using Barriers = SmallVector<vk::ImageMemoryBarrier2, 32>;
    void GetBarriers(Barriers& out_barriers, vk::ImageLayout dst_layout, vk::AccessFlags2 dst_mask,
                     vk::PipelineStageFlags2 dst_stage,
                     std::optional<SubresourceRange> subres_range = {});

private:
    void TransitionStates(Barriers& out_barriers, vk::ImageLayout dst_layout,
                          vk::AccessFlags2 dst_mask, vk::PipelineStageFlags2 dst_stage,
                          std::optional<SubresourceRange> subres_range);

public:
    Render::Vk::Runtime* runtime;
    Common::SlotVector<ImageView>* slot_image_views;
    std::mutex mutex;
    ImageInfo info;
    vk::ImageAspectFlags aspect_mask = vk::ImageAspectFlagBits::eColor;
    vk::SampleCountFlags supported_samples = vk::SampleCountFlagBits::e1;
    ImageFlagBits flags = ImageFlagBits::Dirty;
    VAddr track_addr = 0;
    VAddr track_addr_end = 0;
    ImageId depth_id{};
    u64 depth_uid{};

    vk::ImageUsageFlags usage_flags;
    vk::FormatFeatureFlags2 format_features;
    struct State {
        vk::PipelineStageFlags2 pl_stage = vk::PipelineStageFlagBits2::eAllCommands;
        vk::AccessFlags2 access_mask = vk::AccessFlagBits2::eNone;
        vk::ImageLayout layout = vk::ImageLayout::eUndefined;
    };
    struct BackingImage {
        UniqueImage image;
        State state;
        std::vector<State> subresource_states;
        /// The last transition asked of this backing, if it didn't include writes. Asking for
        /// the same again before any other transition finds every subresource it covers already
        /// there, which is what most draws ask for their textures.
        struct {
            vk::ImageLayout layout{};
            vk::AccessFlags2 access_mask{};
            std::optional<SubresourceRange> range{};
            bool valid{};
        } last_read_transition;
        SmallVector<ImageViewInfo, 2> image_view_infos;
        SmallVector<ImageViewId, 2> image_view_ids;
        u32 num_samples;
    };
    SmallVector<BackingImage, 2> backing_images;
    BackingImage* backing{};

    /// A texture pack's picture at another size than the game's (TextureReplacer): a backing of
    /// its own, sampled in place of the game-shaped one, which keeps the game's data for every
    /// other use. Level i of the game's is level i + shift here (2x: shift 1, 0.5x: shift -1).
    struct ScaledBacking {
        BackingImage backing;
        u64 hash{};      ///< Of the game's data it replaces.
        s32 shift{};     ///< log2 of its size over the game's.
        u32 levels{};
    };
    std::unique_ptr<ScaledBacking> scaled;
    /// Hash of the data whose texture pack file is being read for this image, 0 for none.
    u64 pack_pending{};

    bool IsScaled() const {
        return scaled && backing == &scaled->backing;
    }
    /// Samples the scaled picture from now on.
    void UseScaledBacking();
    /// Back to the game-shaped image (its data is the game's own), for any use but sampling.
    void UseGuestBacking();
    /// Mip levels of the image in use.
    u32 BackingLevels() const;
    u64 image_uid{};
    /// Liverpool::GuestFlushEpoch of its last barrier as a target sampled by its own draw.
    u64 feedback_epoch{~u64{0}};
    u64 lru_id{};
    u64 tick_accessed_last{};
    u64 hash{};

    struct {
        u32 texture : 1;
        u32 storage : 1;
        u32 render_target : 1;
        u32 depth_target : 1;
        u32 vo_surface : 1;
    } usage{};

    struct {
        u32 is_bound : 1;
        u32 is_target : 1;
        u32 needs_rebind : 1;
        u32 force_general : 1;
    } binding{};

private:
    static Common::IncrementalIdProvider<u64> global_image_uid;
};

} // namespace Render
