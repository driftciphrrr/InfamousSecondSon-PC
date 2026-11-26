// SPDX-FileCopyrightText: Copyright 2026 InfamousSecondSon-PC
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstring>
#include <future>
#include <mutex>
#include <numbers>
#include <random>
#include <thread>
#include <vector>

#include <xxhash.h>

#include "common/logging/log.h"
#include "render/buffer_cache/buffer.h"
#include "render/texture_cache/image.h"
#include "render/vulkan/host_passes/game_textures.h"
#include "render/vulkan/vk_instance.h"
#include "render/vulkan/vk_runtime.h"
#include "render/vulkan/vk_scheduler.h"

namespace Render::Vk::GameTextures {

namespace {

constexpr u32 WaveSize = 256;
constexpr u32 WaveFrames = 48; // water.frag's kFrames.
constexpr u32 WaveLevels = 9;
/// The loop lasts this many periods of a wave as long as the tile (water.frag's kLoop).
constexpr float WaveLoop = 3.0f;

using Complex = std::complex<float>;

/// In place, inverse, not normalized.
void Fft(Complex* data, u32 n, u32 stride, std::vector<Complex>& line) {
    line.resize(n);
    const u32 bits = std::countr_zero(n);
    for (u32 i = 0; i < n; ++i) {
        u32 r = 0;
        for (u32 b = 0; b < bits; ++b) {
            r |= ((i >> b) & 1) << (bits - 1 - b);
        }
        line[r] = data[i * stride];
    }
    for (u32 len = 2; len <= n; len *= 2) {
        const float angle = 2.0f * std::numbers::pi_v<float> / static_cast<float>(len);
        for (u32 k = 0; k < len / 2; ++k) {
            const Complex w = std::polar(1.0f, angle * static_cast<float>(k));
            for (u32 i = k; i < n; i += len) {
                const Complex a = line[i];
                const Complex b = line[i + len / 2] * w;
                line[i] = a + b;
                line[i + len / 2] = a - b;
            }
        }
    }
    for (u32 i = 0; i < n; ++i) {
        data[i * stride] = line[i];
    }
}

void Fft2(std::vector<Complex>& field, std::vector<Complex>& line) {
    for (u32 y = 0; y < WaveSize; ++y) {
        Fft(&field[y * WaveSize], WaveSize, 1, line);
    }
    for (u32 x = 0; x < WaveSize; ++x) {
        Fft(&field[x], WaveSize, WaveSize, line);
    }
}

u16 Half(float value) {
    const u32 bits = std::bit_cast<u32>(value);
    const u32 sign = (bits >> 16) & 0x8000;
    const s32 exponent = static_cast<s32>((bits >> 23) & 0xff) - 127 + 15;
    if (exponent <= 0) {
        return static_cast<u16>(sign);
    }
    const u32 rounded = (static_cast<u32>(exponent) << 10 | ((bits >> 13) & 0x3ff)) + ((bits >> 12) & 1);
    return static_cast<u16>(sign | std::min<u32>(rounded, 0x7bff));
}

/// Every level of every moment, level by level: 4 half floats a texel.
std::vector<u16> MakeWaves() {
    const auto start = std::chrono::steady_clock::now();
    const auto at = [](s32 k) { return static_cast<u32>(k) & (WaveSize - 1); };
    const s32 half = WaveSize / 2;
    // Waves as long as a third to a fiftieth of the tile, each size adding the same slope, two
    // thirds of them running with the wind (+x). Longer ones would show the tile's repeats.
    std::vector<Complex> h0(WaveSize * WaveSize);
    std::mt19937 random{20261125};
    std::normal_distribution<float> normal;
    double slopes = 0.0;
    double heights = 0.0;
    for (s32 ky = -half; ky < half; ++ky) {
        for (s32 kx = -half; kx < half; ++kx) {
            const float k = std::hypot(static_cast<float>(kx), static_cast<float>(ky));
            const Complex gauss{normal(random), normal(random)};
            if (k < 2.5f || k > 64.0f) {
                continue;
            }
            const float along = static_cast<float>(kx) / k;
            const float spread = 0.22f + (along > 0.0f ? 0.78f * along * along : 0.0f);
            const float low = 1.0f - std::exp(-std::pow(k / 4.5f, 3.0f));
            const float high = std::exp(-std::pow(k / 42.0f, 4.0f));
            const float amplitude = std::sqrt(spread) * low * high / (k * k);
            const Complex value = gauss * amplitude;
            h0[at(ky) * WaveSize + at(kx)] = value;
            slopes += 2.0 * std::norm(value) * k * k;
            heights += 2.0 * std::norm(value);
        }
    }
    const float slope_scale = static_cast<float>(1.0 / std::sqrt(slopes));
    const float height_scale = static_cast<float>(1.0 / std::sqrt(heights));

    std::array<u64, WaveLevels + 1> level_at{};
    for (u32 level = 0; level < WaveLevels; ++level) {
        const u64 side = WaveSize >> level;
        level_at[level + 1] = level_at[level] + side * side * WaveFrames * 4;
    }
    std::vector<u16> out(level_at[WaveLevels]);
    std::atomic<u32> next{0};
    const auto work = [&] {
        std::vector<Complex> slope(WaveSize * WaveSize), height(WaveSize * WaveSize), line;
        std::vector<float> level(WaveSize * WaveSize * 4);
        for (u32 frame; (frame = next.fetch_add(1)) < WaveFrames;) {
            const float turn = 2.0f * std::numbers::pi_v<float> * static_cast<float>(frame) / WaveFrames;
            for (s32 ky = -half; ky < half; ++ky) {
                for (s32 kx = -half; kx < half; ++kx) {
                    const u32 i = at(ky) * WaveSize + at(kx);
                    const Complex a = h0[i];
                    const Complex b = std::conj(h0[at(-ky) * WaveSize + at(-kx)]);
                    // Deep water: the frequency grows with the root of k; whole turns a loop.
                    const float k = std::hypot(static_cast<float>(kx), static_cast<float>(ky));
                    const float turns = std::round(WaveLoop * std::sqrt(k));
                    const Complex h = a * std::polar(1.0f, -turn * turns) + b * std::polar(1.0f, turn * turns);
                    // Two real fields in one transform: x's slope + i * y's.
                    const Complex sx = h * Complex{0.0f, static_cast<float>(kx)};
                    const Complex sy = h * Complex{0.0f, static_cast<float>(ky)};
                    slope[i] = (sx + Complex{0.0f, 1.0f} * sy) * slope_scale;
                    height[i] = h * height_scale;
                }
            }
            Fft2(slope, line);
            Fft2(height, line);
            for (u32 i = 0; i < WaveSize * WaveSize; ++i) {
                const float x = slope[i].real();
                const float y = slope[i].imag();
                level[i * 4 + 0] = x;
                level[i * 4 + 1] = y;
                level[i * 4 + 2] = height[i].real();
                level[i * 4 + 3] = x * x + y * y;
            }
            for (u32 l = 0; l < WaveLevels; ++l) {
                const u32 side = WaveSize >> l;
                u16* to = &out[level_at[l] + u64{side} * side * 4 * frame];
                for (u32 i = 0; i < side * side * 4; ++i) {
                    to[i] = Half(level[i]);
                }
                const u32 next_side = side / 2;
                for (u32 y = 0; y < next_side; ++y) {
                    for (u32 x = 0; x < next_side; ++x) {
                        for (u32 c = 0; c < 4; ++c) {
                            const u32 from = (y * 2 * side + x * 2) * 4 + c;
                            level[(y * next_side + x) * 4 + c] =
                                0.25f * (level[from] + level[from + 4] + level[from + side * 4] +
                                         level[from + side * 4 + 4]);
                        }
                    }
                }
            }
        }
    };
    {
        std::vector<std::jthread> threads;
        for (u32 i = 0; i < std::clamp(std::thread::hardware_concurrency() / 2, 1u, 6u); ++i) {
            threads.emplace_back(work);
        }
    }
    LOG_INFO(Render_Vulkan, "Water waves: {} moments of {}x{} made in {:.0f} ms, {} MB", WaveFrames,
             WaveSize, WaveSize,
             std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count(),
             out.size() * 2 >> 20);
    return out;
}

std::once_flag started;
std::future<std::vector<u16>> making;
Render::UniqueImage& WaveImage() {
    static Render::UniqueImage& image = *new Render::UniqueImage;
    return image;
}
std::atomic<VkImageView> waves_view{};

} // Anonymous namespace

void StartWaves() {
    std::call_once(started, [] { making = std::async(std::launch::async, MakeWaves); });
}

void EnsureWaves(const Instance& instance, Scheduler& scheduler, Runtime& runtime) {
    if (waves_view.load(std::memory_order_relaxed)) {
        return;
    }
    StartWaves();
    const std::vector<u16> data = making.get();
    const vk::Device device = instance.GetDevice();
    constexpr vk::Format format = vk::Format::eR16G16B16A16Sfloat;
    auto& image = WaveImage();
    image = Render::UniqueImage{device, instance.GetAllocator()};
    image.device = device;
    image.Create(vk::ImageCreateInfo{
        .imageType = vk::ImageType::e2D,
        .format = format,
        .extent = {WaveSize, WaveSize, 1},
        .mipLevels = WaveLevels,
        .arrayLayers = WaveFrames,
        .samples = vk::SampleCountFlagBits::e1,
        .usage = vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eSampled,
        .initialLayout = vk::ImageLayout::eUndefined,
    });
    SetObjectName(device, image.image, "Water waves");
    const vk::ImageSubresourceRange range{
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .levelCount = WaveLevels,
        .layerCount = WaveFrames,
    };
    const u64 bytes = data.size() * sizeof(u16);
    const auto staging = runtime.GetStagingPool().Request(bytes, MemoryType::HostUncached, 16);
    std::memcpy(staging.mapped, data.data(), bytes);
    staging.Flush();
    std::vector<vk::BufferImageCopy> copies;
    u64 offset = staging.offset;
    for (u32 level = 0; level < WaveLevels; ++level) {
        const u32 side = WaveSize >> level;
        copies.push_back({
            .bufferOffset = offset,
            .imageSubresource = {.aspectMask = vk::ImageAspectFlagBits::eColor,
                                 .mipLevel = level,
                                 .layerCount = WaveFrames},
            .imageExtent = {side, side, 1},
        });
        offset += u64{side} * side * WaveFrames * 8;
    }
    scheduler.EndRendering();
    runtime.FlushBarriers();
    const auto cmdbuf = scheduler.CommandBuffer();
    const vk::ImageMemoryBarrier2 to_write{
        .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
        .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .oldLayout = vk::ImageLayout::eUndefined,
        .newLayout = vk::ImageLayout::eTransferDstOptimal,
        .image = image,
        .subresourceRange = range,
    };
    cmdbuf.pipelineBarrier2(vk::DependencyInfo{.imageMemoryBarrierCount = 1,
                                               .pImageMemoryBarriers = &to_write});
    cmdbuf.copyBufferToImage(staging.buffer->Handle(), image, vk::ImageLayout::eTransferDstOptimal, copies);
    const vk::ImageMemoryBarrier2 to_read{
        .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
        .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eFragmentShader,
        .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
        .oldLayout = vk::ImageLayout::eTransferDstOptimal,
        .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
        .image = image,
        .subresourceRange = range,
    };
    cmdbuf.pipelineBarrier2(vk::DependencyInfo{.imageMemoryBarrierCount = 1,
                                               .pImageMemoryBarriers = &to_read});
    auto [result, view] = device.createImageView(vk::ImageViewCreateInfo{
        .image = image,
        .viewType = vk::ImageViewType::e2DArray,
        .format = format,
        .subresourceRange = range,
    });
    if (result != vk::Result::eSuccess) {
        LOG_ERROR(Render_Vulkan, "Water waves: no view ({})", vk::to_string(result));
        return;
    }
    waves_view.store(view, std::memory_order_release);
}

vk::ImageView Waves() {
    return waves_view.load(std::memory_order_acquire);
}

namespace {

struct SpriteArt {
    u64 hash; ///< XXH3 of its 16x16 mip.
    u8 art;   ///< particle_effects.frag's kArt.
};

constexpr SpriteArt KnownSprites[] = {
#include "render/vulkan/host_passes/sprite_art.inc"
};

constexpr u32 SpriteLayers = 16;               ///< The game's, at 512.
constexpr u32 TableLayer = SpriteLayers;       ///< particle_effects.frag's kTableLayer.
constexpr u32 NoiseLayer = SpriteLayers + 1;   ///< kNoiseLayer.
constexpr u32 OurLayers = SpriteLayers + 2;
constexpr u32 SpriteLevels = 7;
constexpr u32 MaxLayers = 256;
constexpr u32 NoiseCells = 16; ///< Across the noise's layer.

/// BC3 of one block of alpha, black.
void AlphaBlock(const std::array<u8, 16>& a, u8* out) {
    const auto [lo, hi] = std::ranges::minmax(a);
    std::memset(out, 0, 16);
    out[0] = hi;
    out[1] = lo;
    if (hi == lo) {
        return;
    }
    u64 bits = 0;
    for (u32 i = 0; i < 16; ++i) {
        // Eight steps: 0 is hi, 1 is lo, 2-7 between.
        const u32 step = static_cast<u32>(std::lround((hi - a[i]) * 7.0f / (hi - lo)));
        const u64 index = step == 0 ? 0 : step == 7 ? 1 : step + 1;
        bits |= index << (3 * i);
    }
    std::memcpy(out + 2, &bits, 6);
}

/// A level of the noise's layer: smooth noise that tiles.
void NoiseLevel(u32 side, std::vector<u8>& out) {
    std::array<float, NoiseCells * NoiseCells> grid;
    std::mt19937 random{1234567};
    for (float& v : grid) {
        v = std::uniform_real_distribution<float>{0.0f, 1.0f}(random);
    }
    const auto at = [&](float x, float y) {
        const float fx = std::floor(x), fy = std::floor(y);
        float u = x - fx, v = y - fy;
        u = u * u * (3.0f - 2.0f * u);
        v = v * v * (3.0f - 2.0f * v);
        const u32 x0 = static_cast<u32>(static_cast<s32>(fx) + NoiseCells) % NoiseCells;
        const u32 y0 = static_cast<u32>(static_cast<s32>(fy) + NoiseCells) % NoiseCells;
        const u32 x1 = (x0 + 1) % NoiseCells, y1 = (y0 + 1) % NoiseCells;
        return std::lerp(std::lerp(grid[y0 * NoiseCells + x0], grid[y0 * NoiseCells + x1], u),
                         std::lerp(grid[y1 * NoiseCells + x0], grid[y1 * NoiseCells + x1], u), v);
    };
    const float scale = static_cast<float>(NoiseCells) / static_cast<float>(side);
    for (u32 by = 0; by < side; by += 4) {
        for (u32 bx = 0; bx < side; bx += 4) {
            std::array<u8, 16> a;
            for (u32 i = 0; i < 16; ++i) {
                a[i] = static_cast<u8>(std::lround(
                    255.0f * at((bx + i % 4 + 0.5f) * scale, (by + i / 4 + 0.5f) * scale)));
            }
            const size_t to = out.size();
            out.resize(to + 16);
            AlphaBlock(a, &out[to]);
        }
    }
}

struct SpriteState {
    Render::UniqueImage image;
    std::atomic<VkImageView> view{};
    bool refused = false;
    u32 calls = 0;
    u64 table_hash = 0;
    /// The layers' small mips on their way from the GPU.
    std::unique_ptr<Render::Buffer> read;
    std::atomic<bool> read_done{};
    bool reading = false;
};

SpriteState& SpritesState() {
    static SpriteState& state = *new SpriteState;
    return state;
}

u32 FingerprintBytes(u32 kind) {
    return SpriteSizes[kind] == 64 ? 16 * 16 * 4 : 16 * 16;
}

/// Uploads blocks into a layer of our array. The image is in eTransferDstOptimal.
void UploadLayer(Runtime& runtime, vk::CommandBuffer cmdbuf, vk::Image image, u32 layer,
                 u32 levels, const std::vector<u8>& blocks) {
    const auto staging = runtime.GetStagingPool().Request(blocks.size(), MemoryType::HostUncached, 16);
    std::memcpy(staging.mapped, blocks.data(), blocks.size());
    staging.Flush();
    std::vector<vk::BufferImageCopy> copies;
    u64 offset = staging.offset;
    for (u32 level = 0; level < levels; ++level) {
        const u32 side = 512u >> level;
        copies.push_back({
            .bufferOffset = offset,
            .imageSubresource = {.aspectMask = vk::ImageAspectFlagBits::eColor,
                                 .mipLevel = level,
                                 .baseArrayLayer = layer,
                                 .layerCount = 1},
            .imageExtent = {side, side, 1},
        });
        offset += u64{side} * side;
    }
    cmdbuf.copyBufferToImage(staging.buffer->Handle(), image, vk::ImageLayout::eTransferDstOptimal,
                             copies);
}

} // Anonymous namespace

void UpdateSprites(const Instance& instance, Scheduler& scheduler, Runtime& runtime,
                   const std::array<Render::Image*, SpriteKinds>& arrays) {
    auto& state = SpritesState();
    if (state.refused) {
        return;
    }
    std::array<u32, SpriteKinds> small_level{};
    for (u32 kind = 0; kind < SpriteKinds; ++kind) {
        const auto& ci = arrays[kind]->backing->image.image_ci;
        const u32 want_levels = std::countr_zero(SpriteSizes[kind] / 16u) + 1;
        if (ci.extent.width != SpriteSizes[kind] || ci.extent.height != SpriteSizes[kind] ||
            ci.mipLevels < want_levels || ci.arrayLayers > MaxLayers ||
            ci.format != (kind == 3 ? vk::Format::eR8G8B8A8Unorm : vk::Format::eBc3UnormBlock) ||
            (kind == 0 && (ci.mipLevels != SpriteLevels || ci.arrayLayers != SpriteLayers))) {
            LOG_WARNING(Render_Vulkan, "Sprites: {} wide array is {}x{} {}, {} mips, {} layers: ours not used",
                        SpriteSizes[kind], ci.extent.width, ci.extent.height,
                        vk::to_string(ci.format), ci.mipLevels, ci.arrayLayers);
            state.refused = true;
            state.view.store({}, std::memory_order_release);
            return;
        }
        small_level[kind] = want_levels - 1;
    }
    const u32 call = state.calls++;
    const bool first = !state.image.image;
    const bool got = state.reading && state.read_done.load(std::memory_order_acquire);
    const bool copy = first || call % 64 == 0;
    const bool read = !state.reading && call % 64 == 0;
    if (!copy && !got && !read) {
        return;
    }
    const vk::Device device = instance.GetDevice();
    if (first) {
        state.image = Render::UniqueImage{device, instance.GetAllocator()};
        state.image.device = device;
        state.image.Create(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D,
            .format = vk::Format::eBc3UnormBlock,
            .extent = {512, 512, 1},
            .mipLevels = SpriteLevels,
            .arrayLayers = OurLayers,
            .samples = vk::SampleCountFlagBits::e1,
            .usage = vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eSampled,
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        SetObjectName(device, state.image.image, "Sprites 512 and table");
    }
    std::vector<u8> table;
    if (got) {
        state.reading = false;
        std::array<std::array<u8, MaxLayers>, SpriteKinds> art{};
        static const bool dump = std::getenv("INFAMOUS_SPRITE_ART") != nullptr;
        u32 known = 0, all = 0;
        const u8* from = state.read->mapped_data.data();
        for (u32 kind = 0; kind < SpriteKinds; ++kind) {
            const u32 bytes = FingerprintBytes(kind);
            const u32 layers = arrays[kind]->backing->image.image_ci.arrayLayers;
            for (u32 layer = 0; layer < layers; ++layer, from += bytes) {
                if (std::all_of(from, from + bytes, [](u8 v) { return v == 0; })) {
                    continue;
                }
                const u64 hash = XXH3_64bits(from, bytes);
                const auto it = std::ranges::lower_bound(KnownSprites, hash, {}, &SpriteArt::hash);
                const bool found = it != std::end(KnownSprites) && it->hash == hash;
                art[kind][layer] = found ? it->art : 0;
                ++all;
                known += found;
                if (dump) {
                    LOG_INFO(Render_Vulkan, "Sprite art: kind {} layer {} {:016x}", kind, layer, hash);
                }
            }
        }
        const u64 hash = XXH3_64bits(art.data(), sizeof(art));
        if (hash != state.table_hash) {
            state.table_hash = hash;
            LOG_INFO(Render_Vulkan, "Sprites: {} of {} known by what they show", known, all);
            // A block a sprite: across its layer (128 a row), down its kind (two rows each).
            table.assign(512 * 512, 0);
            for (u32 kind = 0; kind < SpriteKinds; ++kind) {
                for (u32 layer = 0; layer < MaxLayers; ++layer) {
                    std::array<u8, 16> a;
                    a.fill(art[kind][layer]);
                    AlphaBlock(a, &table[((kind * 2 + layer / 128) * 128 + layer % 128) * 16]);
                }
            }
        }
    }
    scheduler.EndRendering();
    const auto cmdbuf = scheduler.CommandBuffer();
    if (copy || read) {
        for (Render::Image* array : arrays) {
            runtime.Transit(array, vk::ImageLayout::eTransferSrcOptimal,
                            vk::PipelineStageFlagBits2::eAllTransfer,
                            vk::AccessFlagBits2::eTransferRead);
        }
        runtime.FlushBarriers();
    }
    if (copy || !table.empty()) {
        const vk::ImageSubresourceRange range{
            .aspectMask = vk::ImageAspectFlagBits::eColor,
            .levelCount = SpriteLevels,
            .layerCount = OurLayers,
        };
        const vk::ImageMemoryBarrier2 to_write{
            .srcStageMask = vk::PipelineStageFlagBits2::eFragmentShader,
            .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .oldLayout = first ? vk::ImageLayout::eUndefined : vk::ImageLayout::eShaderReadOnlyOptimal,
            .newLayout = vk::ImageLayout::eTransferDstOptimal,
            .image = state.image,
            .subresourceRange = range,
        };
        cmdbuf.pipelineBarrier2(vk::DependencyInfo{.imageMemoryBarrierCount = 1,
                                                   .pImageMemoryBarriers = &to_write});
        if (copy) {
            std::vector<vk::ImageCopy> copies;
            for (u32 level = 0; level < SpriteLevels; ++level) {
                const vk::ImageSubresourceLayers part{
                    .aspectMask = vk::ImageAspectFlagBits::eColor,
                    .mipLevel = level,
                    .layerCount = SpriteLayers,
                };
                copies.push_back({.srcSubresource = part,
                                  .dstSubresource = part,
                                  .extent = {512u >> level, 512u >> level, 1}});
            }
            cmdbuf.copyImage(arrays[0]->GetImage(), vk::ImageLayout::eTransferSrcOptimal, state.image,
                             vk::ImageLayout::eTransferDstOptimal, copies);
        }
        if (first) {
            std::vector<u8> noise;
            for (u32 level = 0; level < SpriteLevels; ++level) {
                NoiseLevel(512u >> level, noise);
            }
            UploadLayer(runtime, cmdbuf, state.image, NoiseLayer, SpriteLevels, noise);
            UploadLayer(runtime, cmdbuf, state.image, TableLayer, 1, std::vector<u8>(512 * 512, 0));
        }
        if (!table.empty()) {
            UploadLayer(runtime, cmdbuf, state.image, TableLayer, 1, table);
        }
        const vk::ImageMemoryBarrier2 to_read{
            .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eFragmentShader |
                            vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
            .oldLayout = vk::ImageLayout::eTransferDstOptimal,
            .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            .image = state.image,
            .subresourceRange = range,
        };
        cmdbuf.pipelineBarrier2(vk::DependencyInfo{.imageMemoryBarrierCount = 1,
                                                   .pImageMemoryBarriers = &to_read});
    }
    if (read) {
        if (!state.read) {
            u64 bytes = 0;
            for (u32 kind = 0; kind < SpriteKinds; ++kind) {
                bytes += u64{FingerprintBytes(kind)} * MaxLayers;
            }
            state.read = std::make_unique<Render::Buffer>(instance, 0, bytes, MemoryType::HostCached);
        }
        u64 offset = 0;
        for (u32 kind = 0; kind < SpriteKinds; ++kind) {
            const u32 layers = arrays[kind]->backing->image.image_ci.arrayLayers;
            const vk::BufferImageCopy region{
                .bufferOffset = offset,
                .imageSubresource = {.aspectMask = vk::ImageAspectFlagBits::eColor,
                                     .mipLevel = small_level[kind],
                                     .layerCount = layers},
                .imageExtent = {16, 16, 1},
            };
            cmdbuf.copyImageToBuffer(arrays[kind]->GetImage(), vk::ImageLayout::eTransferSrcOptimal,
                                     state.read->Handle(), region);
            offset += u64{FingerprintBytes(kind)} * layers;
        }
        const vk::MemoryBarrier2 host_barrier{
            .srcStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eHost,
            .dstAccessMask = vk::AccessFlagBits2::eHostRead,
        };
        cmdbuf.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount = 1,
                                                   .pMemoryBarriers = &host_barrier});
        state.reading = true;
        state.read_done.store(false, std::memory_order_relaxed);
        scheduler.DeferPriorityOperation(
            [] { SpritesState().read_done.store(true, std::memory_order_release); });
    }
    if (first) {
        auto [result, view] = device.createImageView(vk::ImageViewCreateInfo{
            .image = state.image,
            .viewType = vk::ImageViewType::e2DArray,
            .format = vk::Format::eBc3UnormBlock,
            .subresourceRange = {.aspectMask = vk::ImageAspectFlagBits::eColor,
                                 .levelCount = SpriteLevels,
                                 .layerCount = OurLayers},
        });
        if (result != vk::Result::eSuccess) {
            LOG_ERROR(Render_Vulkan, "Sprites: no view ({})", vk::to_string(result));
            state.refused = true;
            return;
        }
        state.view.store(view, std::memory_order_release);
    }
}

vk::ImageView Sprites() {
    return SpritesState().view.load(std::memory_order_acquire);
}

} // namespace Render::Vk::GameTextures
