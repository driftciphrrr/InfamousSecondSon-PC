// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Texture dumping and replacement, keyed by a hash of the texture's data in guest memory.
//
// Dumping (INFAMOUS_DUMP_TEXTURES=1, settings.ini [Advanced] dump_textures = true) writes each
// texture the game loads from memory once, to textures\dump\: a .dds in the texture's own format
// with all its mips, to replace it from, and a .png of its first mip, to find it by.
// Replacement loads textures\replace\<hash>*.dds, in the same format as the texture it replaces,
// in place of the game's data. A file named as dumped (<hash>_<W>x<H>_<format>.dds, W x H the
// game's size) may be larger or smaller than the game's texture by a power of two a side (1/8x
// to 4x: a texture pack, tools\texture_pack.py). Those are block-compressed colour textures
// only, sampled from an image of their own (Image::scaled) while the game's data stays in the
// game-shaped one for every other use.

#pragma once

#include <atomic>
#include <filesystem>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "common/types.h"

namespace Render::Vk {
class Instance;
class Scheduler;
class Runtime;
} // namespace Render::Vk

namespace Render {

struct Image;

class TextureReplacer {
public:
    explicit TextureReplacer(const Render::Vk::Instance& instance, Render::Vk::Scheduler& scheduler,
                             Render::Vk::Runtime& runtime);
    ~TextureReplacer();

    /// Whether the image's data has to be hashed, for dumping or because a replacement of its
    /// size exists.
    [[nodiscard]] bool Wants(const Image& image) const;

    /// Hashes the image's data in guest memory.
    [[nodiscard]] static u64 Hash(const Image& image);

    /// Uploads the replacement for the hash into the image, if there is one that fits it.
    bool TryReplace(Image& image, u64 hash);

    /// Whether the replacement for the hash is a larger or smaller picture the image can take.
    [[nodiscard]] bool HasScaled(const Image& image, u64 hash) const;
    /// Makes the image sample its replacement of another size, once the game's data went into
    /// the image itself. False if it doesn't load or fit.
    bool TryReplaceScaled(Image& image, u64 hash);

    /// Writes the image, just uploaded, to the dump folder unless done before.
    void Dump(Image& image, u64 hash);

    /// Asks for every texture used in the frames just made to be written out (a hotkey), to find
    /// the one on screen. Any thread.
    static void RequestFrameDump();
    /// GPU command thread: whether a frame dump was asked for since the last call.
    static bool TakeFrameDumpRequest();

    /// Writes a texture of a frame dump to the folder, whether dumped before or not.
    void DumpToFolder(Image& image, u64 hash, const std::filesystem::path& folder);
    /// Saves an image as the frame trace reaches it, named by `name` (see FrameTrace).
    bool DumpForTrace(Image& image, u64 name, const std::filesystem::path& folder);

private:
    struct Replacement {
        std::filesystem::path path;
        u32 width{};
        u32 height{};
        /// The size of the game's texture it replaces: from the file's name when it gives one,
        /// else the file's own.
        u32 guest_width{};
        u32 guest_height{};
        u32 header_dxgi{};
        std::shared_ptr<const std::vector<u8>> data; ///< Loaded on first use.
        u32 data_offset{};
        u32 num_mips{};
        u32 dxgi_format{};
        bool failed{};
        bool used{}; ///< Logged when first swapped in.
    };

    void ScanReplacements();
    /// Copies the image out and writes it to the folder once the GPU is done. False if skipped:
    /// a format it can't write, or more than max_pending bytes waiting to be written.
    bool WriteDump(Image& image, u64 hash, const std::filesystem::path& folder, u64 max_pending);
    bool Load(Replacement& replacement);

    const Render::Vk::Instance& instance;
    Render::Vk::Scheduler& scheduler;
    Render::Vk::Runtime& runtime;
    bool dump_enabled{};
    std::filesystem::path dump_dir;
    std::unordered_set<u64> dumped;
    u32 num_dumped{};
    /// Dumps by guest address: memory dumped with other contents again and again holds video
    /// frames or other streamed pictures, not textures.
    std::unordered_map<u64, u32> dumps_at;
    /// Bytes of dumps waiting for the GPU or to be written out.
    std::shared_ptr<std::atomic<u64>> pending_bytes = std::make_shared<std::atomic<u64>>(0);
    std::unordered_map<u64, Replacement> replacements;
    /// What the replacements fit (the game's size), so other textures aren't hashed: width << 40 | height << 16 |
    /// DXGI format with the sRGB bit cleared. Hashing copies the whole texture out of guest
    /// memory, which was most of the time of load hitches when every 256x256 texture was hashed.
    std::unordered_set<u64> replacement_shapes;
};

} // namespace Render
