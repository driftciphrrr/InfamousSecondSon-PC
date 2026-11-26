// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <tuple>
#include <vector>
#include <fmt/format.h>
#include "common/ab_test.h"
#include "common/assert.h"
#include "render/deferred_free.h"
#include "render/vram_blocks.h"
#include "render/fast_paths.h"
#include "render/vulkan/liverpool_to_vk.h"
#include "render/vulkan/vk_instance.h"
#include "render/vulkan/vk_runtime.h"
#include "render/vulkan/vk_scheduler.h"
#include "render/texture_cache/blit_helper.h"
#include "render/texture_cache/image.h"
#include <vulkan/vulkan_format_traits.hpp>

#include <vk_mem_alloc.h>

namespace Render {

using namespace Render::Vk;

Common::IncrementalIdProvider<u64> Image::global_image_uid{};

static vk::ImageUsageFlags ImageUsageFlags(const Render::Vk::Instance& instance,
                                           const ImageInfo& info) {
    vk::ImageUsageFlags usage = vk::ImageUsageFlagBits::eTransferSrc |
                                vk::ImageUsageFlagBits::eTransferDst |
                                vk::ImageUsageFlagBits::eSampled;
    if (!info.props.is_block) {
        if (info.props.is_depth) {
            usage |= vk::ImageUsageFlagBits::eDepthStencilAttachment;
        } else {
            usage |= vk::ImageUsageFlagBits::eColorAttachment;
            if (instance.IsAttachmentFeedbackLoopLayoutSupported()) {
                usage |= vk::ImageUsageFlagBits::eAttachmentFeedbackLoopEXT;
            }
            // Always create images with storage flag to avoid needing re-creation in case of e.g
            // compute clears This sacrifices a bit of performance but is less work. ExtendedUsage
            // flag is also used. The exception here is for multisample images when storage is not
            // supported, where even with ExtendedUsage we may get only one supported sample back.
            if (info.num_samples == 1 || instance.IsMultisampleStorageImageSupported())
                usage |= vk::ImageUsageFlagBits::eStorage;
        }
    } else {
        // Similarly to above, we specify storage usage. This is typically not supported by
        // compressed formats, but may be used for uncompressed views. In order to satisfy this,
        // we will also specify the extended usage bit.
        usage |= vk::ImageUsageFlagBits::eStorage;
    }

    return usage;
}

static vk::ImageType ConvertImageType(AmdGpu::ImageType type) noexcept {
    switch (type) {
    case AmdGpu::ImageType::Color1D:
    case AmdGpu::ImageType::Color1DArray:
    case AmdGpu::ImageType::Color2D:
    case AmdGpu::ImageType::Color2DMsaa:
    case AmdGpu::ImageType::Color2DArray:
    case AmdGpu::ImageType::Cube:
        return vk::ImageType::e2D;
    case AmdGpu::ImageType::Color3D:
        return vk::ImageType::e3D;
    default:
        UNREACHABLE();
    }
}

static vk::FormatFeatureFlags2 FormatFeatureFlags(const vk::ImageUsageFlags usage_flags) {
    vk::FormatFeatureFlags2 feature_flags{};
    if (usage_flags & vk::ImageUsageFlagBits::eTransferSrc) {
        feature_flags |= vk::FormatFeatureFlagBits2::eTransferSrc;
    }
    if (usage_flags & vk::ImageUsageFlagBits::eTransferDst) {
        feature_flags |= vk::FormatFeatureFlagBits2::eTransferDst;
    }
    if (usage_flags & vk::ImageUsageFlagBits::eSampled) {
        feature_flags |= vk::FormatFeatureFlagBits2::eSampledImage;
    }
    if (usage_flags & vk::ImageUsageFlagBits::eColorAttachment) {
        feature_flags |= vk::FormatFeatureFlagBits2::eColorAttachment;
    }
    if (usage_flags & vk::ImageUsageFlagBits::eDepthStencilAttachment) {
        feature_flags |= vk::FormatFeatureFlagBits2::eDepthStencilAttachment;
    }
    // Note: StorageImage is intentionally ignored for now since it is always set, and can mess up
    // compatibility checks.
    return feature_flags;
}

namespace {
/// Video memory by what the images are, changed only as images are made and destroyed.
struct ShapeCount {
    s64 bytes{};
    s64 count{};
};
std::mutex shape_mutex;
std::map<std::tuple<bool, u32, u32, u32, u32, vk::Format>, ShapeCount> shape_bytes;

void CountShape(const vk::ImageCreateInfo& ci, s64 bytes) {
    if (bytes == 0) {
        return;
    }
    const bool target = bool(ci.usage & (vk::ImageUsageFlagBits::eColorAttachment |
                                         vk::ImageUsageFlagBits::eDepthStencilAttachment));
    std::scoped_lock lk{shape_mutex};
    auto& shape = shape_bytes[{target, ci.extent.width, ci.extent.height, ci.extent.depth,
                               ci.arrayLayers, ci.format}];
    shape.bytes += bytes;
    shape.count += bytes > 0 ? 1 : -1;
}
} // namespace

std::string DescribeImageVram() {
    std::scoped_lock lk{shape_mutex};
    s64 targets = 0, textures = 0;
    std::vector<std::pair<s64, std::string>> shapes;
    for (const auto& [key, shape] : shape_bytes) {
        const auto& [target, width, height, depth, layers, format] = key;
        (target ? targets : textures) += shape.bytes;
        if (shape.bytes >= 4 << 20) {
            shapes.emplace_back(shape.bytes,
                                fmt::format("{}{}x{}{}{} {} x{} {} MB", target ? "target " : "",
                                            width, height,
                                            depth > 1 ? fmt::format("x{}", depth) : "",
                                            layers > 1 ? fmt::format("[{}]", layers) : "",
                                            vk::to_string(format), shape.count, shape.bytes >> 20));
        }
    }
    std::ranges::sort(shapes, std::greater{});
    std::string text =
        fmt::format("targets {} MB, textures {} MB", targets >> 20, textures >> 20);
    for (size_t i = 0; i < std::min<size_t>(shapes.size(), 24); ++i) {
        text += "; " + shapes[i].second;
    }
    return text;
}

/// Textures only ever sampled (block-compressed ones) in blocks of memory of their own: among
/// targets and other long-lived images, the blocks they leave never went back to the driver (after
/// a switch from Epic to Low 1.1 GB of 2.5 was free space inside blocks, 11-24).
namespace {
constexpr u64 TextureBlockBytes = 16ull << 20;
constexpr u64 OwnTextureBytes = 4ull << 20;

/// One of two pools is in use; a texture_detail change goes on in the other (UseNextTexturePool).
std::atomic<u32> texture_pool_used{0};
std::array<VmaPool, 2> texture_pools{};

VmaPool TexturePool(VmaAllocator allocator, const vk::ImageCreateInfo& image_ci) {
    static std::once_flag once;
    auto& pools = texture_pools;
    std::call_once(once, [&] {
        const VkImageCreateInfo ci = static_cast<VkImageCreateInfo>(image_ci);
        const VmaAllocationCreateInfo alloc_ci = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        u32 memory_type = 0;
        if (vmaFindMemoryTypeIndexForImageInfo(allocator, &ci, &alloc_ci, &memory_type) !=
            VK_SUCCESS) {
            return;
        }
        const VmaPoolCreateInfo pool_ci = {
            .memoryTypeIndex = memory_type,
            .flags = VMA_POOL_CREATE_IGNORE_BUFFER_IMAGE_GRANULARITY_BIT,
            .blockSize = TextureBlockBytes,
        };
        for (auto& pool : pools) {
            if (vmaCreatePool(allocator, &pool_ci, &pool) != VK_SUCCESS) {
                pool = VK_NULL_HANDLE;
            }
        }
    });
    return pools[texture_pool_used.load(std::memory_order_relaxed) & 1];
}

u64 ApproximateBytes(const vk::ImageCreateInfo& ci) {
    const u64 blocks = u64{(ci.extent.width + 3) / 4} * ((ci.extent.height + 3) / 4);
    const u64 bytes = blocks * vk::blockSize(ci.format) * ci.arrayLayers;
    return ci.mipLevels > 1 ? bytes * 4 / 3 : bytes;
}
} // namespace

std::string DescribeTexturePools(VmaAllocator allocator) {
    std::string text;
    for (const auto pool : texture_pools) {
        if (pool) {
            VmaStatistics stats{};
            vmaGetPoolStatistics(allocator, pool, &stats);
            text += fmt::format("{}{} blocks {} MB, {} images {} MB", text.empty() ? "" : "; ",
                                stats.blockCount, stats.blockBytes >> 20, stats.allocationCount,
                                stats.allocationBytes >> 20);
        }
    }
    return text;
}

void UseNextTexturePool() {
    texture_pool_used.fetch_add(1, std::memory_order_relaxed);
}

UniqueImage::~UniqueImage() {
    CountShape(image_ci, -bytes);
    if (image) {
        DeferredFree::Instance().Image(allocator, image, allocation);
    }
    g_image_bytes.fetch_sub(bytes, std::memory_order_relaxed);
}

void UniqueImage::Destroy() {
    CountShape(image_ci, -bytes);
    if (image) {
        DeferredFree::Instance().Image(allocator, image, allocation);
        image = vk::Image{};
        allocation = {};
    }
    g_image_bytes.fetch_sub(std::exchange(bytes, 0), std::memory_order_relaxed);
}

void UniqueImage::Create(const vk::ImageCreateInfo& image_ci) {
    this->image_ci = image_ci;
    ASSERT(!image);
    // Render target sized images (1024x1024 and more, attachments) get memory of their own:
    // shared blocks go back to the driver only once empty, and these long-lived ones among the
    // streamed textures kept ~545 MB of freed texture space from going back (11-22).
    // Block-compressed textures are never attachments and stay in shared blocks.
    const bool attachment = bool(image_ci.usage & (vk::ImageUsageFlagBits::eColorAttachment |
                                                   vk::ImageUsageFlagBits::eDepthStencilAttachment));
    const bool own_memory =
        attachment && u64{image_ci.extent.width} * image_ci.extent.height >= 1024u * 1024u;
    const bool texture = vk::isCompressed(image_ci.format) && !attachment &&
                         image_ci.imageType == vk::ImageType::e2D && image_ci.arrayLayers == 1;
    const bool own_texture = texture && ApproximateBytes(image_ci) > OwnTextureBytes;
    VmaAllocationCreateInfo alloc_ci = {
        .flags = VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT |
                 (own_memory || own_texture ? VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT : 0u),
        .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
        .requiredFlags = 0,
        .preferredFlags = 0,
        .pool = texture && !own_texture ? TexturePool(allocator, image_ci) : VK_NULL_HANDLE,
        .pUserData = nullptr,
    };

    const VkImageCreateInfo image_ci_unsafe = static_cast<VkImageCreateInfo>(image_ci);
    VkImage unsafe_image{};
    VmaAllocationInfo alloc_info{};
    VkResult result = vmaCreateImage(allocator, &image_ci_unsafe, &alloc_ci, &unsafe_image,
                                     &allocation, &alloc_info);
    if (result != VK_SUCCESS && alloc_ci.pool) {
        alloc_ci.pool = VK_NULL_HANDLE;
        result = vmaCreateImage(allocator, &image_ci_unsafe, &alloc_ci, &unsafe_image, &allocation,
                                &alloc_info);
    }
    ASSERT_MSG(result == VK_SUCCESS, "Failed allocating image with error {}",
               vk::to_string(vk::Result{result}));
    image = vk::Image{unsafe_image};
    size_bytes = alloc_info.size;
    bytes = static_cast<s64>(alloc_info.size);
    g_image_bytes.fetch_add(bytes, std::memory_order_relaxed);
    CountShape(image_ci, bytes);
    // Taken off again by DeferredFree once the memory is given back.
    VramBlocks::Use(alloc_info.deviceMemory, static_cast<s64>(alloc_info.size));
}

Image::Image(const Render::Vk::Instance& instance, Render::Vk::Runtime& runtime_,
             Common::SlotVector<ImageView>& slot_image_views_, const ImageInfo& info_)
    : runtime{&runtime_}, slot_image_views{&slot_image_views_}, info{info_} {
    if (info.pixel_format == vk::Format::eUndefined) {
        return;
    }

    image_uid = global_image_uid.Next();
    vk::ImageCreateFlags flags{vk::ImageCreateFlagBits::eMutableFormat |
                               vk::ImageCreateFlagBits::eExtendedUsage};
    if (info.props.is_volume) {
        flags |= vk::ImageCreateFlagBits::e2DArrayCompatible;
        if (instance.Is2dViewOf3dSupported()) {
            flags |= vk::ImageCreateFlagBits::e2DViewCompatibleEXT;
        }
    }
    if (info.props.is_block && instance.IsBlockTexelViewSupported()) {
        flags |= vk::ImageCreateFlagBits::eBlockTexelViewCompatible;
    }

    usage_flags = ImageUsageFlags(instance, info);
    format_features = FormatFeatureFlags(usage_flags);
    if (info.props.is_depth) {
        aspect_mask = vk::ImageAspectFlagBits::eDepth;
        if (info.props.has_stencil) {
            aspect_mask |= vk::ImageAspectFlagBits::eStencil;
        }
    }

    constexpr auto tiling = vk::ImageTiling::eOptimal;
    const auto supported_format = instance.GetSupportedFormat(info.pixel_format, format_features);
    const vk::PhysicalDeviceImageFormatInfo2 format_info{
        .format = supported_format,
        .type = ConvertImageType(info.type),
        .tiling = tiling,
        .usage = usage_flags,
        .flags = flags,
    };
    const auto image_format_properties =
        instance.GetPhysicalDevice().getImageFormatProperties2(format_info);
    if (image_format_properties.result == vk::Result::eErrorFormatNotSupported) {
        LOG_ERROR(Render_Vulkan, "image format {} type {} is not supported (flags {}, usage {})",
                  vk::to_string(supported_format), vk::to_string(format_info.type),
                  vk::to_string(format_info.flags), vk::to_string(format_info.usage));
    }
    supported_samples = image_format_properties.result == vk::Result::eSuccess
                            ? image_format_properties.value.imageFormatProperties.sampleCounts
                            : vk::SampleCountFlagBits::e1;

    const vk::ImageCreateInfo image_ci = {
        .flags = flags,
        .imageType = ConvertImageType(info.type),
        .format = supported_format,
        .extent{
            .width = info.size.width,
            .height = info.size.height,
            .depth = info.size.depth,
        },
        .mipLevels = static_cast<u32>(info.resources.levels),
        .arrayLayers = static_cast<u32>(info.resources.layers),
        .samples = LiverpoolToVK::NumSamples(info.num_samples, supported_samples),
        .tiling = tiling,
        .usage = usage_flags,
        .initialLayout = vk::ImageLayout::eUndefined,
    };

    backing = &backing_images.emplace_back();
    backing->num_samples = info.num_samples;
    backing->image = UniqueImage{instance.GetDevice(), instance.GetAllocator()};
    backing->image.Create(image_ci);

    Render::Vk::SetObjectName(instance.GetDevice(), GetImage(),
                          "Image {}x{}x{} {} {} {:#x}:{:#x} L:{} M:{} S:{}", info.size.width,
                          info.size.height, info.size.depth, AmdGpu::NameOf(info.tile_mode),
                          vk::to_string(info.pixel_format), info.guest_address, info.guest_size,
                          info.resources.layers, info.resources.levels, info.num_samples);
}

Image::~Image() = default;

void Image::UseScaledBacking() {
    if (scaled && backing != &scaled->backing) {
        backing = &scaled->backing;
        if (g_on_backing_switch) {
            g_on_backing_switch(*this);
        }
    }
}

void Image::UseGuestBacking() {
    if (!IsScaled()) {
        return;
    }
    const auto it = std::ranges::find(backing_images, info.num_samples, &BackingImage::num_samples);
    backing = it != backing_images.end() ? std::addressof(*it) : &backing_images.front();
    if (g_on_backing_switch) {
        g_on_backing_switch(*this);
    }
}

u32 Image::BackingLevels() const {
    return IsScaled() ? scaled->levels : info.resources.levels;
}

ImageViewInfo Image::HostView(const ImageViewInfo& guest) const {
    if (IsScaled() && !guest.is_storage) {
        // A texture pack's picture of another size: guest level i is level i + shift. A view
        // from the first level starts at the first here too, so a larger picture's extra levels
        // are seen; one from a later level keeps the size the game asked for.
        const s32 shift = scaled->shift;
        const s32 levels = static_cast<s32>(scaled->levels);
        ImageViewInfo view = guest;
        const s32 guest_base = view.range.base.level;
        const s32 guest_end = guest_base + view.range.extent.levels;
        const s32 base = guest_base == 0 ? 0 : std::clamp(guest_base + shift, 0, levels - 1);
        const s32 end = std::clamp(guest_end + shift, base + 1, levels);
        view.range.base.level = static_cast<u32>(base);
        view.range.extent.levels = static_cast<u32>(end - base);
        view.min_lod = view.min_lod == 0
                           ? 0
                           : static_cast<u32>(std::max<s32>(
                                 static_cast<s32>(view.min_lod) + 256 * shift, 0));
        return view;
    }
    const u32 drop = info.host_mip_drop;
    if (drop == 0 || guest.is_storage) {
        return guest;
    }
    // Levels and minimum LOD count from the first level the image kept.
    ImageViewInfo view = guest;
    const u32 host_levels = info.resources.levels;
    const u32 guest_end = view.range.base.level + view.range.extent.levels;
    const u32 base = view.range.base.level > drop ? view.range.base.level - drop : 0;
    const u32 end = std::min(guest_end > drop ? guest_end - drop : 1u, host_levels);
    view.range.base.level = std::min<u32>(base, host_levels - 1);
    view.range.extent.levels = std::max<u32>(end, view.range.base.level + 1) - view.range.base.level;
    view.min_lod = view.min_lod > 256 * drop ? view.min_lod - 256 * drop : 0;
    return view;
}

const ImageView* Image::PeekView(const ImageViewInfo& guest_view) const {
    const ImageViewInfo view_info = HostView(guest_view);
    if (backing->num_samples > 1 != info.num_samples > 1) {
        return nullptr;
    }
    const auto& view_infos = backing->image_view_infos;
    const auto it = std::ranges::find(view_infos, view_info);
    if (it == view_infos.end()) {
        return nullptr;
    }
    return &(*slot_image_views)[backing->image_view_ids[std::distance(view_infos.begin(), it)]];
}

ImageView& Image::FindView(const ImageViewInfo& guest_view, bool ensure_guest_samples) {
    const ImageViewInfo view_info = HostView(guest_view);
    if (ensure_guest_samples && backing->num_samples > 1 != info.num_samples > 1) {
        runtime->SetBackingSamples(this, info.num_samples);
    }
    const auto& view_infos = backing->image_view_infos;
    const auto it = std::ranges::find(view_infos, view_info);
    if (it != view_infos.end()) {
        const auto view_id = backing->image_view_ids[std::distance(view_infos.begin(), it)];
        return (*slot_image_views)[view_id];
    }
    const auto view_id = slot_image_views->Insert(runtime->GetInstance(), view_info, *this);
    backing->image_view_infos.emplace_back(view_info);
    backing->image_view_ids.emplace_back(view_id);
    return (*slot_image_views)[view_id];
}

namespace {
// Accesses that always need a barrier before the next access, even of the same kind.
constexpr auto WriteAccessFlags = vk::AccessFlagBits2::eTransferWrite |
                                  vk::AccessFlagBits2::eShaderWrite |
                                  vk::AccessFlagBits2::eMemoryWrite;
// Every access that writes the image, attachment writes included.
constexpr auto AnyWriteAccessFlags =
    WriteAccessFlags | vk::AccessFlagBits2::eShaderStorageWrite |
    vk::AccessFlagBits2::eColorAttachmentWrite |
    vk::AccessFlagBits2::eDepthStencilAttachmentWrite | vk::AccessFlagBits2::eHostWrite;

// Shared reads: a transition into a read-only state makes the image visible to every read of any
// stage, so a later read of another kind in the same layout (an attachment read after a texture
// read, as in a depth or colour feedback draw) needs no barrier, which would end the render pass.
// INFAMOUS_SHARED_READS=0 or the Home key (fast paths) turn it off.
bool SharedReads() {
    static const bool enabled = [] {
        const char* env = std::getenv("INFAMOUS_SHARED_READS");
        return !(env && env[0] == '0');
    }();
    return enabled && FastPaths::Enabled() && AB_TEST_ON("shared_reads");
}
} // namespace

void Image::GetBarriers(Barriers& barriers, vk::ImageLayout dst_layout, vk::AccessFlags2 dst_mask,
                        vk::PipelineStageFlags2 dst_stage,
                        std::optional<SubresourceRange> subres_range) {
    auto& last = backing->last_read_transition;
    if (last.valid && last.layout == dst_layout && last.access_mask == dst_mask &&
        last.range == subres_range) {
        return;
    }
    TransitionStates(barriers, dst_layout, dst_mask, dst_stage, subres_range);
    last.layout = dst_layout;
    last.access_mask = dst_mask;
    last.range = subres_range;
    last.valid = !(dst_mask & WriteAccessFlags);
}

void Image::TransitionStates(Barriers& barriers, vk::ImageLayout dst_layout,
                             vk::AccessFlags2 dst_mask, vk::PipelineStageFlags2 dst_stage,
                             std::optional<SubresourceRange> subres_range) {
    auto& last_state = backing->state;
    auto& subresource_states = backing->subresource_states;
    if (IsScaled()) {
        // Ranges count the guest's levels, which this picture's don't match: it's only ever
        // sampled, so moving it as a whole is no loss.
        subres_range = std::nullopt;
    }

    constexpr auto write_flags = WriteAccessFlags;
    constexpr auto all_reads = vk::AccessFlagBits2::eMemoryRead;
    constexpr auto all_stages = vk::PipelineStageFlagBits2::eAllCommands;
    const bool shared_read = SharedReads() && !(dst_mask & AnyWriteAccessFlags);
    if (shared_read) {
        dst_mask |= all_reads;
        dst_stage = all_stages;
    }
    const auto is_current = [&](const State& state) {
        if (state.layout != dst_layout) {
            return false;
        }
        if (state.access_mask == dst_mask && !(state.access_mask & write_flags)) {
            return true;
        }
        // Read after read in the same layout, once the image was made visible to all reads.
        return shared_read && !(state.access_mask & AnyWriteAccessFlags) &&
               (state.access_mask & all_reads) && state.pl_stage == all_stages;
    };

    const bool needs_partial_transition =
        subres_range &&
        (subres_range->base != SubresourceBase{} || subres_range->extent != info.resources);
    const bool partially_transited = !subresource_states.empty();

    // The whole image is already in the requested state, so no subresource of it needs a barrier.
    // Tracking the subresources apart from here on would only make every later transition of the
    // image walk all of them, which took an eighth of the GPU thread's time in some games.
    if (!partially_transited && is_current(last_state)) {
        return;
    }

    if (needs_partial_transition || partially_transited) {
        if (!partially_transited) {
            subresource_states.resize(info.resources.levels * info.resources.layers);
            std::fill(subresource_states.begin(), subresource_states.end(), last_state);
        }

        // In case of partial transition, we need to change the specified subresources only.
        // Otherwise all subresources need to be set to the same state so we can use a full
        // resource transition for the next time.
        const u32 start_mip = needs_partial_transition ? subres_range->base.level : u16{0};
        const u32 end_mip = needs_partial_transition
                                ? subres_range->base.level + subres_range->extent.levels
                                : info.resources.levels;
        const u32 start_layer = needs_partial_transition ? subres_range->base.layer : u16{0};
        const u32 end_layer = needs_partial_transition
                                  ? subres_range->base.layer + subres_range->extent.layers
                                  : info.resources.layers;
        for (u32 mip = start_mip; mip < end_mip; ++mip) {
            for (u32 layer = start_layer; layer < end_layer; ++layer) {
                // NOTE: these loops may produce a lot of small barriers.
                // If this becomes a problem, we can optimize it by merging adjacent barriers.
                const auto subres_idx = mip * info.resources.layers + layer;
                ASSERT(subres_idx < subresource_states.size());
                auto& state = subresource_states[subres_idx];

                if (!is_current(state)) {
                    barriers.emplace_back(vk::ImageMemoryBarrier2{
                        .srcStageMask = state.pl_stage,
                        .srcAccessMask = state.access_mask,
                        .dstStageMask = dst_stage,
                        .dstAccessMask = dst_mask,
                        .oldLayout = state.layout,
                        .newLayout = dst_layout,
                        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                        .image = GetImage(),
                        .subresourceRange{
                            .aspectMask = aspect_mask,
                            .baseMipLevel = mip,
                            .levelCount = 1,
                            .baseArrayLayer = layer,
                            .layerCount = 1,
                        },
                    });
                    state.layout = dst_layout;
                    state.access_mask = dst_mask;
                    state.pl_stage = dst_stage;
                }
            }
        }

        if (!needs_partial_transition) {
            subresource_states.clear();
        } else if (std::ranges::all_of(subresource_states, [&](const State& state) {
                       return state.layout == dst_layout &&
                              (state.access_mask == dst_mask || (shared_read && is_current(state)));
                   })) {
            // Every subresource is back in one layout, so track the image as a whole again,
            // waiting on all the stages any of them was last used in.
            vk::PipelineStageFlags2 stages{};
            for (const State& state : subresource_states) {
                stages |= state.pl_stage;
            }
            subresource_states.clear();
            last_state.layout = dst_layout;
            last_state.access_mask = dst_mask;
            last_state.pl_stage = stages;
            return;
        }
    } else { // Full resource transition
        barriers.emplace_back(vk::ImageMemoryBarrier2{
            .srcStageMask = last_state.pl_stage,
            .srcAccessMask = last_state.access_mask,
            .dstStageMask = dst_stage,
            .dstAccessMask = dst_mask,
            .oldLayout = last_state.layout,
            .newLayout = dst_layout,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = GetImage(),
            .subresourceRange{
                .aspectMask = aspect_mask,
                .baseMipLevel = 0,
                .levelCount = VK_REMAINING_MIP_LEVELS,
                .baseArrayLayer = 0,
                .layerCount = VK_REMAINING_ARRAY_LAYERS,
            },
        });
    }

    last_state.layout = dst_layout;
    last_state.access_mask = dst_mask;
    last_state.pl_stage = dst_stage;
}

} // namespace Render
