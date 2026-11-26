// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <bit>
#include <cstdio>
#include <optional>
#include <string_view>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>

#ifdef _WIN32
#include <windows.h>
#endif
#include "render/vulkan/vk_common.h"

#include <stb_image_write.h>
#include <vulkan/vulkan_format_traits.hpp>
#include <xxhash.h>

#include "common/elf_info.h"
#include "common/logging/log.h"
#include "common/path_util.h"
#include "core/memory.h"
#include "render/buffer_cache/buffer.h"
#include "render/vulkan/vk_instance.h"
#include "render/vulkan/vk_runtime.h"
#include "render/vulkan/vk_scheduler.h"
#include "render/texture_cache/image.h"
#include "render/texture_cache/tex_replace.h"
#include "render/texture_cache/sampler.h"
#include "render/texture_cache/texture_replacer.h"

namespace Render {

namespace {

constexpr u32 MaxDumps = 50000;
/// Video memory a pack of larger pictures is used from.
constexpr u64 MinPackMemory = 5ull << 30;
/// UI art fits; bigger pictures are video frames and scene textures.
constexpr u32 MaxDumpSize = 2048;
/// Host memory the readbacks of dumps may take before the writer catches up.
constexpr u64 MaxPendingBytes = 256ull << 20;
/// The same for a frame dump, which writes a few hundred textures at once.
constexpr u64 MaxFramePendingBytes = 1024ull << 20;

/// The DXGI format a .dds file names for a Vulkan format, 0 for formats not dumped as .dds.
u32 ToDxgi(vk::Format format) {
    switch (format) {
    case vk::Format::eBc1RgbaUnormBlock:
    case vk::Format::eBc1RgbUnormBlock:
        return 71;
    case vk::Format::eBc1RgbaSrgbBlock:
    case vk::Format::eBc1RgbSrgbBlock:
        return 72;
    case vk::Format::eBc2UnormBlock:
        return 74;
    case vk::Format::eBc2SrgbBlock:
        return 75;
    case vk::Format::eBc3UnormBlock:
        return 77;
    case vk::Format::eBc3SrgbBlock:
        return 78;
    case vk::Format::eBc4UnormBlock:
        return 80;
    case vk::Format::eBc4SnormBlock:
        return 81;
    case vk::Format::eBc5UnormBlock:
        return 83;
    case vk::Format::eBc5SnormBlock:
        return 84;
    case vk::Format::eBc6HUfloatBlock:
        return 95;
    case vk::Format::eBc6HSfloatBlock:
        return 96;
    case vk::Format::eBc7UnormBlock:
        return 98;
    case vk::Format::eBc7SrgbBlock:
        return 99;
    case vk::Format::eR8G8B8A8Unorm:
        return 28;
    case vk::Format::eR8G8B8A8Srgb:
        return 29;
    case vk::Format::eB8G8R8A8Unorm:
        return 87;
    case vk::Format::eB8G8R8A8Srgb:
        return 91;
    case vk::Format::eR8Unorm:
        return 61;
    case vk::Format::eR8G8Unorm:
        return 49;
    case vk::Format::eR16G16B16A16Sfloat:
        return 10;
    case vk::Format::eA2B10G10R10UnormPack32:
        return 24;
    case vk::Format::eR32Sfloat:
        return 41;
    default:
        return 0;
    }
}

/// A texture's size and format as replacements are matched by. Unorm and sRGB of a format store
/// the same data, and their DXGI numbers only differ in the lowest bit.
u64 Shape(u32 width, u32 height, u32 dxgi_format) {
    return u64{width} << 40 | u64{height} << 16 | (dxgi_format | 1);
}

bool IsSrgb(vk::Format format) {
    const std::string_view name = vk::componentNumericFormat(format, 0);
    return name == "SRGB";
}

u64 MipBytes(vk::Format format, u32 width, u32 height, u32 mip) {
    const auto block = vk::blockExtent(format);
    const u32 w = std::max(width >> mip, 1u);
    const u32 h = std::max(height >> mip, 1u);
    return u64{(w + block[0] - 1) / block[0]} * ((h + block[1] - 1) / block[1]) *
           vk::blockSize(format);
}

void WriteDds(const std::filesystem::path& path, u32 dxgi_format, u32 width, u32 height,
              u32 num_mips, std::span<const u8> data, u64 mip0_bytes) {
    std::array<u32, 32> header{};
    header[0] = 0x20534444; // "DDS "
    header[1] = 124;
    header[2] = 0x1 | 0x2 | 0x4 | 0x1000 | 0x20000 | 0x80000;
    header[3] = height;
    header[4] = width;
    header[5] = static_cast<u32>(mip0_bytes);
    header[7] = num_mips;
    header[19] = 32;         // Pixel format size.
    header[20] = 0x4;        // Four CC.
    header[21] = 0x30315844; // "DX10"
    header[27] = 0x1000 | (num_mips > 1 ? 0x8 | 0x400000 : 0);
    const std::array<u32, 5> dx10{dxgi_format, 3, 0, 1, 0};
    std::ofstream file{path, std::ios::binary};
    file.write(reinterpret_cast<const char*>(header.data()), sizeof(header));
    file.write(reinterpret_cast<const char*>(dx10.data()), sizeof(dx10));
    file.write(reinterpret_cast<const char*>(data.data()), data.size());
}

/// What a dump keeps alive until the GPU is done copying the texture out.
struct DumpJob {
    std::filesystem::path stem;
    vk::Format format{};
    u32 width{};
    u32 height{};
    u32 num_mips{};
    u32 dxgi_format{};
    u64 mip0_bytes{};
    u64 dds_bytes{};
    std::unique_ptr<Buffer> dds_buffer;
    std::unique_ptr<Buffer> png_buffer;
    std::unique_ptr<UniqueImage> png_image;
};

/// Writes dumps on a thread of its own: encoding hundreds of .png files of a frame dump on the
/// scheduler's priority thread held up the game's frame labels behind it (froze the game).
class DumpWriter {
public:
    static void Push(std::function<void()> work) {
        static DumpWriter writer;
        {
            std::scoped_lock lock{writer.mutex};
            writer.queue.push_back(std::move(work));
        }
        writer.cv.notify_one();
    }

private:
    DumpWriter() : thread{[this](std::stop_token stop) { Run(stop); }} {}

    void Run(std::stop_token stop) {
        while (true) {
            std::function<void()> work;
            {
                std::unique_lock lock{mutex};
                cv.wait(lock, stop, [this] { return !queue.empty(); });
                if (queue.empty()) {
                    return;
                }
                work = std::move(queue.front());
                queue.pop_front();
            }
            work();
        }
    }

    std::mutex mutex;
    std::condition_variable_any cv;
    std::deque<std::function<void()>> queue;
    std::jthread thread;
};

void SaveDump(DumpJob& job) {
    if (job.dds_buffer) {
        job.dds_buffer->Invalidate(0, job.dds_bytes);
        WriteDds(job.stem.string() + ".dds", job.dxgi_format, job.width, job.height,
                 job.num_mips, job.dds_buffer->mapped_data.first(job.dds_bytes), job.mip0_bytes);
    }
    if (job.png_buffer) {
        job.png_buffer->Invalidate(0, u64{job.width} * job.height * 4);
        const auto path = job.stem.string() + ".png";
        stbi_write_png(path.c_str(), static_cast<int>(job.width), static_cast<int>(job.height),
                       4, job.png_buffer->mapped_data.data(), static_cast<int>(job.width * 4));
    }
}

} // Anonymous namespace

TextureReplacer::TextureReplacer(const Render::Vk::Instance& instance_, Render::Vk::Scheduler& scheduler_,
                                 Render::Vk::Runtime& runtime_)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_} {
    const char* dump_env = std::getenv("INFAMOUS_DUMP_TEXTURES");
    dump_enabled = dump_env && dump_env[0] == '1';
    const auto textures_dir = Common::FS::GetUserPath(Common::FS::PathType::SystemDir) / "textures";
    if (dump_enabled) {
        dump_dir = textures_dir / "dump";
        std::filesystem::create_directories(dump_dir);
        // Textures dumped in earlier runs aren't written again.
        for (const auto& entry : std::filesystem::directory_iterator{dump_dir}) {
            const auto name = entry.path().filename().string();
            if (name.size() >= 16) {
                dumped.insert(std::strtoull(name.substr(0, 16).c_str(), nullptr, 16));
            }
        }
        LOG_INFO(Render_Vulkan, "Dumping textures to {} ({} dumped before)", dump_dir.string(),
                 dumped.size());
    }
    std::error_code error;
    std::filesystem::create_directories(textures_dir / "replace", error);
    ScanReplacements();
    reader = std::jthread{[this](std::stop_token stop) { ReaderThread(stop); }};
}

TextureReplacer::~TextureReplacer() = default;

void TextureReplacer::ScanReplacements() {
    // The key pictures that come with the app (next to the exe: they stayed behind in the old
    // data folder when it moved, 11-08), then the player's own, which win.
    std::wstring exe(MAX_PATH, L' ');
    exe.resize(GetModuleFileNameW(nullptr, exe.data(), static_cast<DWORD>(exe.size())));
    const auto shipped_dir = std::filesystem::path(exe).parent_path() / "tex_replace" / "dds";
    const auto replace_dir =
        Common::FS::GetUserPath(Common::FS::PathType::SystemDir) / "textures" / "replace";
    std::error_code error;
    u32 num_scaled = 0;
    u32 num_left = 0;
    // A pack of larger pictures is for texture_detail = epic (PackOn: it changes while playing);
    // INFAMOUS_TEXTURE_PACK=0 | 1 decides it whatever the detail.
    const char* pack_env = std::getenv("INFAMOUS_TEXTURE_PACK");
    pack_forced = pack_env && pack_env[0] && pack_env[0] != '0';
    const bool larger = pack_env && pack_env[0] ? pack_forced
                                                : instance.GetTotalMemoryBudget() >= MinPackMemory;
    const auto xbox_dir = shipped_dir / "xbox";
    struct Found {
        const std::filesystem::path* dir;
        std::filesystem::path path;
        std::array<u32, 37> header{};
        bool ok{};
    };
    std::vector<Found> found;
    for (const auto& dir : {&shipped_dir, &xbox_dir, &replace_dir}) {
        for (const auto& entry : std::filesystem::directory_iterator{*dir, error}) {
            if (entry.path().extension() == ".dds" && entry.path().filename().string().size() >= 16) {
                found.push_back({dir, entry.path()});
            }
        }
    }
    // A whole pack is over 10,000 files: their headers are read by several threads.
    {
        std::atomic<size_t> next{0};
        std::vector<std::jthread> threads;
        for (size_t i = 0; i < std::min<size_t>(8, found.size() / 64 + 1); ++i) {
            threads.emplace_back([&] {
                for (size_t at; (at = next.fetch_add(1)) < found.size();) {
                    auto& item = found[at];
                    std::ifstream file{item.path, std::ios::binary};
                    item.ok = file.read(reinterpret_cast<char*>(item.header.data()),
                                        sizeof(item.header)) &&
                              item.header[0] == 0x20534444 && item.header[21] == 0x30315844;
                }
            });
        }
    }
    for (const auto& item : found) {
        const auto& dir = *item.dir;
        const auto& path = item.path;
        const auto& header = item.header;
        const auto name = path.filename().string();
        char* end{};
        const u64 hash = std::strtoull(name.substr(0, 16).c_str(), &end, 16);
        if (!item.ok) {
            LOG_WARNING(Render_Vulkan, "Texture replacement {} isn't a .dds file with a DX10 header",
                        name);
            continue;
        }
        Replacement replacement{.path = path, .width = header[4], .height = header[3]};
        // Copies of the key prompts left in the player's own folder by older builds count too.
        replacement.kbm_only = dir == shipped_dir || name.find("_kbm.") != std::string::npos ||
                               name.ends_with("_q.dds");
        replacement.header_dxgi = header[32];
        // A texture pack's file keeps the dump's name, <hash>_<W>x<H>_..., W x H the game's
        // size, which may differ from the file's own.
        replacement.guest_width = replacement.width;
        replacement.guest_height = replacement.height;
        if (u32 w = 0, h = 0; name.size() > 17 && name[16] == '_' &&
                              std::sscanf(name.c_str() + 17, "%ux%u", &w, &h) == 2 && w && h) {
            replacement.guest_width = w;
            replacement.guest_height = h;
        }
        if (replacement.guest_width != replacement.width ||
            replacement.guest_height != replacement.height) {
            // Larger pictures take several times the video memory.
            if (!larger && replacement.width > replacement.guest_width) {
                ++num_left;
                continue;
            }
            ++num_scaled;
        }
        replacement_shapes.insert(
            Shape(replacement.guest_width, replacement.guest_height, header[32]));
        if (dir == xbox_dir) {
            xbox_replacements.insert_or_assign(hash, std::move(replacement));
        } else {
            replacements.insert_or_assign(hash, std::move(replacement));
        }
    }
    if (num_left != 0) {
        LOG_INFO(Render_Vulkan, "{} larger texture replacements left out (under 5 GB of video memory, or turned off)",
                 num_left);
    }
    if (!replacements.empty()) {
        LOG_INFO(Render_Vulkan, "{} texture replacements in {} ({} of another size)",
                 replacements.size(), replace_dir.string(), num_scaled);
    }
}

namespace {
/// Button prompt pictures (128x128 BC3, as the heal / execute and aim prompts): each new one is
/// kept in textures\prompts, so a prompt seen once while playing (Subdue's triangle) can get our
/// key picture without a dump run.
bool IsPromptShape(const Image& image) {
    return image.info.size.width == 128 && image.info.size.height == 128 &&
           image.info.resources.layers == 1 &&
           (image.info.pixel_format == vk::Format::eBc3UnormBlock ||
            image.info.pixel_format == vk::Format::eBc3SrgbBlock);
}
} // Anonymous namespace

bool TextureReplacer::Wants(const Image& image) const {
    if (image.info.num_samples > 1 || image.info.props.is_volume) {
        return false;
    }
    if (dump_enabled || IsPromptShape(image)) {
        return true;
    }
    // Replacements are single 2D pictures.
    return image.info.resources.layers == 1 &&
           replacement_shapes.contains(Shape(image.info.size.width, image.info.size.height,
                                             ToDxgi(image.info.pixel_format)));
}

u64 TextureReplacer::Hash(const Image& image) {
    // Grown as needed and never cleared: zeroing it before every copy took a sixth of the time.
    thread_local std::unique_ptr<u8[]> data;
    thread_local u64 capacity = 0;
    const u64 size = image.info.guest_size;
    if (size > capacity) {
        data = std::make_unique_for_overwrite<u8[]>(size);
        capacity = size;
    }
    Core::Memory::Instance()->CopySparseMemory(image.info.guest_address, data.get(), size);
    return XXH3_64bits(data.get(), size);
}

bool TextureReplacer::Load(Replacement& replacement) {
    if (replacement.data || replacement.failed) {
        return !replacement.failed;
    }
    replacement.failed = true;
    std::ifstream file{replacement.path, std::ios::binary | std::ios::ate};
    const auto size = static_cast<size_t>(file.tellg());
    auto data = std::make_shared<std::vector<u8>>(size);
    file.seekg(0);
    if (size < 148 || !file.read(reinterpret_cast<char*>(data->data()), size)) {
        LOG_ERROR(Render_Vulkan, "Couldn't read texture replacement {}", replacement.path.string());
        return false;
    }
    return Parse(replacement, std::move(data));
}

bool TextureReplacer::Parse(Replacement& replacement, std::shared_ptr<const std::vector<u8>> data) {
    u32 header[37];
    std::memcpy(header, data->data(), sizeof(header));
    if (header[21] != 0x30315844) {
        LOG_ERROR(Render_Vulkan, "Texture replacement {} needs a DX10 .dds header",
                  replacement.path.string());
        replacement.failed = true;
        return false;
    }
    replacement.num_mips = std::max(header[7], 1u);
    replacement.dxgi_format = header[32];
    replacement.data_offset = 148;
    replacement.data = std::move(data);
    replacement.failed = false;
    return true;
}

void TextureReplacer::ReaderThread(std::stop_token stop) {
    /// Pictures read and not uploaded yet: the reader waits above this.
    constexpr u64 MaxReady = 256ull << 20;
    while (true) {
        ReadRequest request;
        {
            std::unique_lock lock{read_mutex};
            read_cv.wait(lock, stop,
                         [&] { return !read_queue.empty() && read_done_bytes < MaxReady; });
            if (stop.stop_requested()) {
                return;
            }
            request = std::move(read_queue.front());
            read_queue.pop_front();
        }
        std::ifstream file{request.path, std::ios::binary | std::ios::ate};
        const auto size = file ? static_cast<size_t>(file.tellg()) : 0;
        auto data = std::make_shared<std::vector<u8>>(size);
        file.seekg(0);
        if (size < 148 || !file.read(reinterpret_cast<char*>(data->data()), size)) {
            LOG_ERROR(Render_Vulkan, "Couldn't read texture replacement {}", request.path.string());
            continue;
        }
        std::scoped_lock lock{read_mutex};
        read_done_bytes += size;
        read_done.push_back({request.slot, request.image_uid, request.hash, size, std::move(data)});
    }
}

bool TextureReplacer::QueueScaled(Image& image, u32 slot, u64 hash) {
    if (image.scaled && image.scaled->hash == hash) {
        image.UseScaledBacking();
        return false;
    }
    const Replacement* const found = Find(hash);
    if (!found || found->failed) {
        return false;
    }
    image.pack_pending = hash;
    {
        std::scoped_lock lock{read_mutex};
        read_queue.push_back({slot, image.image_uid, hash, found->path});
    }
    read_cv.notify_one();
    return true;
}

std::vector<TextureReplacer::Ready> TextureReplacer::TakeReady() {
    /// What a frame uploads of them at most (but always one). 24 MB made the frames of a quick
    /// turn 30-37 ms long, the game's threads waiting at their faults meanwhile.
    constexpr u64 MaxFrameBytes = 8ull << 20;
    std::vector<Ready> taken;
    std::scoped_lock lock{read_mutex};
    u64 bytes = 0;
    while (!read_done.empty() && (taken.empty() || bytes + read_done.front().bytes <= MaxFrameBytes)) {
        bytes += read_done.front().bytes;
        taken.push_back(std::move(read_done.front()));
        read_done.pop_front();
    }
    read_done_bytes -= bytes;
    if (bytes != 0) {
        read_cv.notify_one();
    }
    return taken;
}

bool TextureReplacer::ApplyReady(Image& image, const Ready& ready) {
    if (image.image_uid != ready.image_uid || image.pack_pending != ready.hash) {
        return false;
    }
    image.pack_pending = 0;
    if (!PackOn()) {
        return false; // The detail went down while it was read.
    }
    // The last of the video memory is left to the game.
    if (instance.GetDeviceMemoryUsage() + ready.bytes > instance.GetTotalMemoryBudget() / 100 * 85) {
        if (!std::exchange(no_memory_logged, true)) {
            LOG_WARNING(Render_Vulkan, "Texture pack: video memory is nearly full, the rest is left out");
        }
        return false;
    }
    Replacement* const found = Find(ready.hash);
    return found && Parse(*found, ready.data) && TryReplaceScaled(image, ready.hash);
}

TextureReplacer::Replacement* TextureReplacer::Find(u64 hash) {
    using Render::TexReplace::InputDevice;
    constexpr u64 AimTag = 0x54ef48c24738b708;   // L2
    constexpr u64 SprayTag = 0xcc2070fa955f1b8e; // R2
    if (hash == AimTag && Render::TexReplace::Spraying()) {
        hash = SprayTag;
    }
    const auto it = replacements.find(hash);
    if (it == replacements.end()) {
        return nullptr;
    }
    if (it->second.kbm_only) {
        switch (Render::TexReplace::ActiveDevice()) {
        case InputDevice::KeyboardMouse:
            break;
        case InputDevice::Xbox: {
            const auto xbox = xbox_replacements.find(hash);
            return xbox != xbox_replacements.end() ? &xbox->second : nullptr;
        }
        default:
            return nullptr;
        }
    }
    return &it->second;
}

bool TextureReplacer::TryReplace(Image& image, u64 hash) {
    if (const auto it = replacements.find(hash);
        it != replacements.end() && it->second.kbm_only) {
        // A key prompt: the picture follows the device used last; re-uploaded on a switch.
        Render::TexReplace::RememberSwitchable(image.info.guest_address,
                                               static_cast<u32>(image.info.guest_size));
    }
    Replacement* const found = Find(hash);
    if (!found) {
        return false;
    }
    auto& replacement = *found;
    const auto format = image.info.pixel_format;
    const u32 width = image.info.size.width;
    const u32 height = image.info.size.height;
    // A picture of another size is for TryReplaceScaled: below Epic every one of a texture pack
    // was read whole here, on the draw recording thread, to be turned down (stalls up to 2 s).
    if (replacement.width != replacement.guest_width ||
        replacement.height != replacement.guest_height) {
        return false;
    }
    if (!Load(replacement)) {
        return false;
    }
    const u32 dxgi_format = ToDxgi(format);
    // Unorm and sRGB of a format store the same data.
    const bool same_format = dxgi_format == replacement.dxgi_format ||
                             (dxgi_format != 0 && (dxgi_format | 1) == (replacement.dxgi_format | 1));
    if (replacement.width != width || replacement.height != height || !same_format) {
        if (!std::exchange(replacement.failed, true)) {
            LOG_ERROR(Render_Vulkan,
                      "Texture replacement {} is {}x{} DXGI {}, the texture {}x{} {} (DXGI {})",
                      replacement.path.filename().string(), replacement.width, replacement.height,
                      replacement.dxgi_format, width, height, vk::to_string(format), dxgi_format);
        }
        return false;
    }

    const u32 num_mips = std::min<u32>(replacement.num_mips, image.info.resources.levels);
    std::vector<vk::BufferImageCopy> copies;
    u64 offset = 0;
    for (u32 mip = 0; mip < num_mips; ++mip) {
        copies.push_back({
            .bufferOffset = offset,
            .bufferRowLength = 0,
            .bufferImageHeight = 0,
            .imageSubresource{
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .mipLevel = mip,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
            .imageOffset = {0, 0, 0},
            .imageExtent = {std::max(width >> mip, 1u), std::max(height >> mip, 1u), 1},
        });
        offset += MipBytes(format, width, height, mip);
    }
    const auto& data = *replacement.data;
    if (replacement.data_offset + offset > data.size()) {
        LOG_ERROR(Render_Vulkan, "Texture replacement {} is too short for its mips",
                  replacement.path.filename().string());
        replacement.failed = true;
        return false;
    }
    const auto staging =
        runtime.GetStagingPool().Request(offset, MemoryType::HostUncached, vk::blockSize(format));
    std::memcpy(staging.mapped, data.data() + replacement.data_offset, offset);
    staging.Flush();
    for (auto& copy : copies) {
        copy.bufferOffset += staging.offset;
    }
    runtime.UploadImage(&image, staging.buffer, copies);
    if (!std::exchange(replacement.used, true)) {
        LOG_INFO(Render_Vulkan, "Replaced texture {:016x} with {}", hash,
                 replacement.path.filename().string());
    }
    return true;
}

namespace {
/// log2 of a over b when a is b times a power of two (or b over a, negated), else nullopt.
std::optional<s32> PowerOfTwoShift(u32 a, u32 b) {
    if (a == 0 || b == 0) {
        return std::nullopt;
    }
    const u32 big = std::max(a, b);
    const u32 small = std::min(a, b);
    if (big % small != 0 || !std::has_single_bit(big / small)) {
        return std::nullopt;
    }
    const s32 shift = std::countr_zero(big / small);
    return a >= b ? shift : -shift;
}

/// Pictures of another size are only for what sampling a picture of another size can't break:
/// block-compressed colour textures (art, not data a shader reads texel by texel), one 2D layer.
bool CanScale(const Image& image) {
    const auto& info = image.info;
    return info.props.is_block && !info.props.is_depth && !info.props.is_volume &&
           info.type == AmdGpu::ImageType::Color2D && info.resources.layers == 1 &&
           info.num_samples == 1 && info.host_scale == 1.0f && info.host_mip_drop == 0 &&
           !image.backing_images.empty() && ToDxgi(info.pixel_format) != 0;
}

constexpr s32 MinScaleShift = -3; ///< 1/8 a side.
constexpr s32 MaxScaleShift = 2;  ///< 4x a side.
constexpr u32 MaxScaledSize = 16384;
} // Anonymous namespace

bool TextureReplacer::PackOn() const {
    return pack_forced || TextureQuality() == TextureQualityLevel::Epic;
}

bool TextureReplacer::HasScaled(const Image& image, u64 hash) const {
    const Replacement* const found = Find(hash);
    if (!found) {
        return false;
    }
    const auto& replacement = *found;
    if (replacement.width > replacement.guest_width && !PackOn()) {
        return false;
    }
    return (replacement.width != image.info.size.width ||
            replacement.height != image.info.size.height) &&
           replacement.guest_width == image.info.size.width &&
           replacement.guest_height == image.info.size.height && !replacement.failed &&
           CanScale(image);
}

bool TextureReplacer::TryReplaceScaled(Image& image, u64 hash) {
    Replacement* const found = Find(hash);
    if (!found) {
        return false;
    }
    auto& replacement = *found;
    const auto format = image.info.pixel_format;
    const u32 width = image.info.size.width;
    const u32 height = image.info.size.height;
    if (!Load(replacement)) {
        return false;
    }
    const auto fail = [&](std::string_view why) {
        if (!std::exchange(replacement.failed, true)) {
            LOG_ERROR(Render_Vulkan, "Texture replacement {} ({}x{} DXGI {}) for {}x{} {}: {}",
                      replacement.path.filename().string(), replacement.width,
                      replacement.height, replacement.dxgi_format, width, height,
                      vk::to_string(format), why);
        }
        return false;
    };
    const u32 dxgi_format = ToDxgi(format);
    if ((dxgi_format | 1) != (replacement.dxgi_format | 1)) {
        return fail("not the texture's format");
    }
    const auto shift_x = PowerOfTwoShift(replacement.width, width);
    const auto shift_y = PowerOfTwoShift(replacement.height, height);
    if (!shift_x || shift_x != shift_y) {
        return fail("not the same power of two larger or smaller on both sides");
    }
    const s32 shift = *shift_x;
    if (shift < MinScaleShift || shift > MaxScaleShift ||
        std::max(replacement.width, replacement.height) > MaxScaledSize) {
        return fail("scaled more than 1/8x to 4x a side, or over 16384");
    }
    const u32 full_chain = std::bit_width(std::max(replacement.width, replacement.height));
    const u32 levels = std::min(replacement.num_mips, full_chain);

    u64 bytes = 0;
    std::vector<vk::BufferImageCopy> copies;
    for (u32 mip = 0; mip < levels; ++mip) {
        copies.push_back({
            .bufferOffset = bytes,
            .bufferRowLength = 0,
            .bufferImageHeight = 0,
            .imageSubresource{
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .mipLevel = mip,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
            .imageOffset = {0, 0, 0},
            .imageExtent = {std::max(replacement.width >> mip, 1u),
                            std::max(replacement.height >> mip, 1u), 1},
        });
        bytes += MipBytes(format, replacement.width, replacement.height, mip);
    }
    const auto& data = *replacement.data;
    if (replacement.data_offset + bytes > data.size()) {
        return fail("too short for its mips");
    }

    auto& scaled = image.scaled;
    if (scaled && scaled->hash == hash) {
        // Made for this data before (the image's memory was written with the same again).
        image.UseScaledBacking();
        return true;
    }
    if (scaled) {
        // Another picture before: its image and views go once the GPU is done with them.
        image.UseGuestBacking();
        auto old = std::shared_ptr<Image::ScaledBacking>(std::move(scaled));
        scheduler.DeferOperation([old, views = image.slot_image_views] {
            for (const auto view_id : old->backing.image_view_ids) {
                views->Erase(view_id);
            }
        });
    }

    const auto& guest = image.backing_images.front().image;
    auto image_ci = guest.image_ci;
    image_ci.extent = vk::Extent3D{replacement.width, replacement.height, 1};
    image_ci.mipLevels = levels;
    scaled = std::make_unique<Image::ScaledBacking>();
    scaled->hash = hash;
    scaled->shift = shift;
    scaled->levels = levels;
    scaled->backing.num_samples = image.info.num_samples;
    scaled->backing.image = UniqueImage{guest.device, guest.allocator};
    scaled->backing.image.Create(image_ci);
    Render::Vk::SetObjectName(instance.GetDevice(), scaled->backing.image.image,
                              "Image {}x{} {} {:#x} (texture pack {}x{})", width, height,
                              vk::to_string(format), image.info.guest_address,
                              replacement.width, replacement.height);
    image.UseScaledBacking();

    const auto staging =
        runtime.GetStagingPool().Request(bytes, MemoryType::HostUncached, vk::blockSize(format));
    std::memcpy(staging.mapped, data.data() + replacement.data_offset, bytes);
    staging.Flush();
    for (auto& copy : copies) {
        copy.bufferOffset += staging.offset;
    }
    runtime.UploadImage(&image, staging.buffer, copies);
    // A pack's files are large: read again from disk if the image is made again, rather than
    // held in memory all along.
    replacement.data.reset();
    ++num_packed;
    if (!std::exchange(replacement.used, true) && (num_packed <= 200 || num_packed % 100 == 0)) {
        LOG_INFO(Render_Vulkan,
                 "Replaced texture {:016x} {}x{} with {} at {}x{} ({} levels, {}{}x)", hash, width,
                 height, replacement.path.filename().string(), replacement.width,
                 replacement.height, levels, shift < 0 ? "1/" : "", 1u << std::abs(shift));
    }
    if (num_packed % 500 == 0) {
        LOG_INFO(Render_Vulkan, "Texture pack: {} pictures loaded", num_packed);
    }
    return true;
}

namespace {
std::atomic<bool> frame_dump_requested{false};

bool Dumpable(const Image& image, u32 max_size = MaxDumpSize) {
    const auto& info = image.info;
    return info.resources.layers == 1 && info.size.width >= 8 && info.size.height >= 8 &&
           info.size.width <= max_size && info.size.height <= max_size &&
           ((bool(image.aspect_mask & vk::ImageAspectFlagBits::eColor) &&
             vk::componentCount(info.pixel_format) != 0) ||
            info.pixel_format == vk::Format::eD32Sfloat ||
            info.pixel_format == vk::Format::eD32SfloatS8Uint);
}
} // Anonymous namespace

void TextureReplacer::RequestFrameDump() {
    frame_dump_requested.store(true, std::memory_order_relaxed);
}

bool TextureReplacer::TakeFrameDumpRequest() {
    return frame_dump_requested.exchange(false, std::memory_order_relaxed);
}

void TextureReplacer::DumpToFolder(Image& image, u64 hash, const std::filesystem::path& folder) {
    if (Dumpable(image)) {
        WriteDump(image, hash, folder, MaxFramePendingBytes);
    }
}

bool TextureReplacer::DumpForTrace(Image& image, u64 name, const std::filesystem::path& folder) {
    // The particles' sprites, every layer.
    if (image.info.resources.layers > 1 && image.info.size.width <= 64) {
        for (u32 layer = 0; layer < image.info.resources.layers; ++layer) {
            WriteDump(image, (name << 16) | layer, folder, MaxFramePendingBytes, layer);
        }
        return true;
    }
    // Render targets of the whole screen too, so larger than textures dumped otherwise.
    return Dumpable(image, 4096) && WriteDump(image, name, folder, MaxFramePendingBytes);
}

void TextureReplacer::Dump(Image& image, u64 hash) {
    if (!dump_enabled && IsPromptShape(image)) {
        static const auto prompt_dir = [] {
            auto dir = Common::FS::GetUserPath(Common::FS::PathType::SystemDir) / "textures" /
                       "prompts";
            std::error_code error;
            std::filesystem::create_directories(dir, error);
            return dir;
        }();
        static std::unordered_set<u64> kept = [] {
            std::unordered_set<u64> set;
            std::error_code error;
            for (const auto& entry : std::filesystem::directory_iterator{prompt_dir, error}) {
                const auto name = entry.path().filename().string();
                if (name.size() >= 16) {
                    set.insert(std::strtoull(name.substr(0, 16).c_str(), nullptr, 16));
                }
            }
            return set;
        }();
        if (kept.size() < 600 && !kept.contains(hash) &&
            WriteDump(image, hash, prompt_dir, MaxPendingBytes)) {
            kept.insert(hash);
        }
        return;
    }
    if (!dump_enabled || num_dumped >= MaxDumps || dumped.contains(hash) || !Dumpable(image)) {
        return;
    }
    // Font atlases gain glyphs as text is shown, so small pictures are dumped more often.
    auto& dumps_here = dumps_at[image.info.guest_address];
    if (dumps_here >= (image.info.size.width < 1024 && image.info.size.height < 1024 ? 32u : 2u)) {
        return;
    }
    if (WriteDump(image, hash, dump_dir, MaxPendingBytes)) {
        ++dumps_here;
        dumped.insert(hash);
        ++num_dumped;
    }
}

bool TextureReplacer::WriteDump(Image& image, u64 hash, const std::filesystem::path& folder,
                                u64 max_pending, u32 layer) {
    const auto& info = image.info;
    // The game-shaped image, which the sizes below describe, not a texture pack's picture.
    struct GuestBackingScope {
        Image& image;
        bool scaled = image.IsScaled();
        ~GuestBackingScope() {
            if (scaled) {
                image.UseScaledBacking();
            }
        }
    } guest_scope{image};
    image.UseGuestBacking();
    // Depth maps (frame traces: the shadow atlas) are saved as their depth, a float .dds.
    const bool depth = info.pixel_format == vk::Format::eD32Sfloat ||
                       info.pixel_format == vk::Format::eD32SfloatS8Uint;
    const auto format = depth ? vk::Format::eR32Sfloat : info.pixel_format;
    const auto aspect = depth ? vk::ImageAspectFlagBits::eDepth : vk::ImageAspectFlagBits::eColor;
    const u32 width = info.size.width;
    const u32 height = info.size.height;
    // Skipped while the writer is behind; dumped when next loaded.
    const u64 job_bytes = info.guest_size + u64{width} * height * 4;
    if (pending_bytes->load(std::memory_order_relaxed) + job_bytes > max_pending) {
        return false;
    }
    const bool blit =
        !depth && instance.IsFormatSupported(format, vk::FormatFeatureFlagBits2::eBlitSrc);
    if (!ToDxgi(format) && !blit) {
        return false;
    }
    pending_bytes->fetch_add(job_bytes, std::memory_order_relaxed);

    std::error_code error;
    std::filesystem::create_directories(folder, error);
    auto job = std::make_shared<DumpJob>();
    job->stem = folder / fmt::format("{:016x}_{}x{}_{}", hash, width, height,
                                     vk::to_string(format));
    job->format = format;
    job->width = width;
    job->height = height;
    job->num_mips = depth ? 1 : info.resources.levels;
    job->dxgi_format = ToDxgi(format);
    job->mip0_bytes = MipBytes(format, width, height, 0);

    scheduler.EndRendering();
    runtime.Transit(&image, vk::ImageLayout::eTransferSrcOptimal,
                    vk::PipelineStageFlagBits2::eAllTransfer, vk::AccessFlagBits2::eTransferRead);
    runtime.FlushBarriers();
    const auto cmdbuf = scheduler.CommandBuffer();

    if (job->dxgi_format) {
        std::vector<vk::BufferImageCopy> copies;
        for (u32 mip = 0; mip < job->num_mips; ++mip) {
            copies.push_back({
                .bufferOffset = job->dds_bytes,
                .bufferRowLength = 0,
                .bufferImageHeight = 0,
                .imageSubresource{
                    .aspectMask = aspect,
                    .mipLevel = mip,
                    .baseArrayLayer = layer,
                    .layerCount = 1,
                },
                .imageOffset = {0, 0, 0},
                .imageExtent = {std::max(width >> mip, 1u), std::max(height >> mip, 1u), 1},
            });
            job->dds_bytes += MipBytes(format, width, height, mip);
        }
        job->dds_buffer =
            std::make_unique<Buffer>(instance, 0, job->dds_bytes, MemoryType::HostCached);
        cmdbuf.copyImageToBuffer(image.GetImage(), vk::ImageLayout::eTransferSrcOptimal,
                                 job->dds_buffer->Handle(), copies);
    }

    if (blit) {
        // To 8 bits a channel, in the same color space, for a .png to look at.
        const auto png_format =
            IsSrgb(format) ? vk::Format::eR8G8B8A8Srgb : vk::Format::eR8G8B8A8Unorm;
        job->png_image =
            std::make_unique<UniqueImage>(instance.GetDevice(), instance.GetAllocator());
        job->png_image->Create(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D,
            .format = png_format,
            .extent = {width, height, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eTransferSrc,
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        const vk::Image png_image = *job->png_image;
        const vk::ImageSubresourceRange range{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
        const auto barrier = [&](vk::ImageLayout from, vk::ImageLayout to,
                                 vk::AccessFlags2 src_access, vk::AccessFlags2 dst_access) {
            const vk::ImageMemoryBarrier2 image_barrier{
                .srcStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
                .srcAccessMask = src_access,
                .dstStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
                .dstAccessMask = dst_access,
                .oldLayout = from,
                .newLayout = to,
                .image = png_image,
                .subresourceRange = range,
            };
            cmdbuf.pipelineBarrier2(vk::DependencyInfo{
                .imageMemoryBarrierCount = 1,
                .pImageMemoryBarriers = &image_barrier,
            });
        };
        barrier(vk::ImageLayout::eUndefined, vk::ImageLayout::eTransferDstOptimal, {},
                vk::AccessFlagBits2::eTransferWrite);
        const vk::ImageBlit region{
            .srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
            .srcOffsets = std::array{vk::Offset3D{0, 0, 0},
                                     vk::Offset3D{s32(width), s32(height), 1}},
            .dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
            .dstOffsets = std::array{vk::Offset3D{0, 0, 0},
                                     vk::Offset3D{s32(width), s32(height), 1}},
        };
        cmdbuf.blitImage(image.GetImage(), vk::ImageLayout::eTransferSrcOptimal, png_image,
                         vk::ImageLayout::eTransferDstOptimal, region, vk::Filter::eNearest);
        barrier(vk::ImageLayout::eTransferDstOptimal, vk::ImageLayout::eTransferSrcOptimal,
                vk::AccessFlagBits2::eTransferWrite, vk::AccessFlagBits2::eTransferRead);
        job->png_buffer = std::make_unique<Buffer>(instance, 0, u64{width} * height * 4,
                                                   MemoryType::HostCached);
        const vk::BufferImageCopy copy{
            .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
            .imageExtent = {width, height, 1},
        };
        cmdbuf.copyImageToBuffer(png_image, vk::ImageLayout::eTransferSrcOptimal,
                                 job->png_buffer->Handle(), copy);
    }

    // The copies are read on the CPU once the GPU is done with them.
    const vk::MemoryBarrier2 host_barrier{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
        .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eHost,
        .dstAccessMask = vk::AccessFlagBits2::eHostRead,
    };
    cmdbuf.pipelineBarrier2(vk::DependencyInfo{
        .memoryBarrierCount = 1,
        .pMemoryBarriers = &host_barrier,
    });
    scheduler.DeferPriorityOperation(
        [job = std::move(job), pending = pending_bytes, job_bytes]() mutable {
            DumpWriter::Push([job = std::move(job), pending, job_bytes]() mutable {
                SaveDump(*job);
                job.reset();
                pending->fetch_sub(job_bytes, std::memory_order_relaxed);
            });
        });
    return true;
}

} // namespace Render
