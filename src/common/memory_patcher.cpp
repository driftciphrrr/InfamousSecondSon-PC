// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <string_view>
#include <fmt/format.h>
#include <codecvt>
#include <cstdlib>
#include <filesystem>
#include <utility>
#include <windows.h>
#include <fstream>
#include <sstream>
#include <string>
#include <cstring>
#include <thread>
#include <nlohmann/json.hpp>
#include <pugixml.hpp>
#include "common/assert.h"
#include "common/elf_info.h"
#include "common/logging/log.h"
#include "common/path_util.h"
#include "common/types.h"
#include "core/cpu_patches.h"
#include "core/emulator_settings.h"
#include "core/emulator_state.h"
#include "core/file_format/psf.h"
#include "memory_patcher.h"

namespace Render {
void PS4_SYSV_ABI ParticleArenaDiscardHook(); // buffer_cache.cpp
}

namespace MemoryPatcher {

EXPORT uintptr_t g_eboot_address;
uint64_t g_eboot_image_size;
std::string g_eboot_name;
std::string g_game_serial;
std::string patch_file;
bool patches_applied = false;
const volatile u32* g_particle_counts_refused = nullptr;
std::vector<patchInfo> pending_patches;

std::string toHex(u64 value, size_t byteSize) {
    std::stringstream ss;
    ss << std::hex << std::setfill('0') << std::setw(byteSize * 2) << value;
    return ss.str();
}

static bool isHexSym(const std::string& s) {
    return (s.size() >= 2 && (s[0] == '$' || s[0] == '#'));
}

static bool isHex0x(const std::string& s) {
    return (s.size() >= 3 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X'));
}

// possible prefixes == (s == `0x` || s == `#` || s == `$`) will be interpet as hex value, else is
// decimal
static int convertNumBase(const std::string& s) {
    return (isHex0x(s) || isHexSym(s)) ? 16 : 10;
}

std::string convertValueToHex(const std::string type, const std::string valueStr) {
    std::string result;

    if (type == "byte") {
        const u32 value = std::stoul(valueStr, nullptr, convertNumBase(valueStr));
        result = toHex(value, 1);
    } else if (type == "bytes16") {
        const u32 value = std::stoul(valueStr, nullptr, convertNumBase(valueStr));
        result = toHex(value, 2);
    } else if (type == "bytes32") {
        const u32 value = std::stoul(valueStr, nullptr, convertNumBase(valueStr));
        result = toHex(value, 4);
    } else if (type == "bytes64") {
        const u64 value = std::stoull(valueStr, nullptr, convertNumBase(valueStr));
        result = toHex(value, 8);
    } else if (type == "float32") {
        union {
            float f;
            uint32_t i;
        } floatUnion;
        floatUnion.f = std::stof(valueStr);
        result = toHex(std::byteswap(floatUnion.i), sizeof(floatUnion.i));
    } else if (type == "float64") {
        union {
            double d;
            uint64_t i;
        } doubleUnion;
        doubleUnion.d = std::stod(valueStr);
        result = toHex(std::byteswap(doubleUnion.i), sizeof(doubleUnion.i));
    } else if (type == "utf8") {
        std::vector<unsigned char> byteArray =
            std::vector<unsigned char>(valueStr.begin(), valueStr.end());
        byteArray.push_back('\0');
        std::stringstream ss;
        for (unsigned char c : byteArray) {
            ss << std::hex << std::setfill('0') << std::setw(2) << static_cast<int>(c);
        }
        result = ss.str();
    } else if (type == "utf16") {
        std::wstring wide_str(valueStr.size(), L'\0');
        std::mbstowcs(&wide_str[0], valueStr.c_str(), valueStr.size());
        wide_str.resize(std::wcslen(wide_str.c_str()));

        std::u16string valueStringU16;

        for (wchar_t wc : wide_str) {
            if (wc <= 0xFFFF) {
                valueStringU16.push_back(static_cast<char16_t>(wc));
            } else {
                wc -= 0x10000;
                valueStringU16.push_back(static_cast<char16_t>(0xD800 | (wc >> 10)));
                valueStringU16.push_back(static_cast<char16_t>(0xDC00 | (wc & 0x3FF)));
            }
        }

        std::vector<unsigned char> byteArray;
        // convert to little endian
        for (char16_t ch : valueStringU16) {
            unsigned char low_byte = static_cast<unsigned char>(ch & 0x00FF);
            unsigned char high_byte = static_cast<unsigned char>((ch >> 8) & 0x00FF);

            byteArray.push_back(low_byte);
            byteArray.push_back(high_byte);
        }
        byteArray.push_back('\0');
        byteArray.push_back('\0');
        std::stringstream ss;

        for (unsigned char ch : byteArray) {
            ss << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(ch);
        }
        result = ss.str();
    } else if (type == "bytes") {
        result = valueStr;
    } else if (type == "mask" || type == "mask_jump32") {
        result = valueStr;
    } else {
        LOG_INFO(Loader, "Error applying Patch, unknown type: {}", type);
    }
    return result;
}

void ApplyPendingPatches();

void ApplyPatchesFromXML(std::filesystem::path path) {
    pugi::xml_document doc;
    pugi::xml_parse_result result = doc.load_file(path.c_str());

    auto* param_sfo = Common::Singleton<PSF>::Instance();
    auto app_version = param_sfo->GetString("APP_VER").value_or("Unknown version");

    if (result) {
        auto patchXML = doc.child("Patch");
        for (pugi::xml_node_iterator it = patchXML.children().begin();
             it != patchXML.children().end(); ++it) {

            if (std::string(it->name()) == "Metadata") {
                if (std::string(it->attribute("isEnabled").value()) == "true") {
                    std::string currentPatchName = it->attribute("Name").value();
                    std::string metadataAppVer = it->attribute("AppVer").value();
                    std::string metadataAppElf = it->attribute("AppElf").value();
                    bool versionMatches = metadataAppVer == app_version;

                    if (metadataAppElf != g_eboot_name)
                        continue;

                    auto patchList = it->first_child();
                    for (pugi::xml_node_iterator patchLineIt = patchList.children().begin();
                         patchLineIt != patchList.children().end(); ++patchLineIt) {

                        std::string type = patchLineIt->attribute("Type").value();
                        if (!versionMatches && type != "mask" && type != "mask_jump32")
                            continue;

                        std::string address = patchLineIt->attribute("Address").value();
                        std::string patchValue = patchLineIt->attribute("Value").value();
                        std::string maskOffsetStr = patchLineIt->attribute("Offset").value();
                        std::string targetStr = "";
                        std::string sizeStr = "";
                        if (type == "mask_jump32") {
                            targetStr = patchLineIt->attribute("Target").value();
                            sizeStr = patchLineIt->attribute("Size").value();
                        } else {
                            try {
                                patchValue = convertValueToHex(type, patchValue);
                            } catch (std::exception& e) {
                                ASSERT_MSG(false,
                                           "Failed to parse patch value \"{}\" for \"{}\" in "
                                           "patch \"{}\", error: \"{}\"\n"
                                           "If the patch was working on earlier versions, then it "
                                           "was using a format that was handled incorrectly, "
                                           "and the patch should instead be fixed.",
                                           patchValue, address, currentPatchName, e.what());
                            }
                        }

                        bool littleEndian = false;
                        if (type == "bytes16" || type == "bytes32" || type == "bytes64") {
                            littleEndian = true;
                        }

                        MemoryPatcher::PatchMask patchMask = MemoryPatcher::PatchMask::None;
                        int maskOffsetValue = 0;

                        if (type == "mask")
                            patchMask = MemoryPatcher::PatchMask::Mask;

                        if (type == "mask_jump32")
                            patchMask = MemoryPatcher::PatchMask::Mask_Jump32;

                        if ((type == "mask" || type == "mask_jump32") && !maskOffsetStr.empty()) {
                            maskOffsetValue = std::stoi(maskOffsetStr, 0, 10);
                        }

                        const patchInfo patch = {
                            .gameSerial = "*",
                            .modNameStr = currentPatchName,
                            .offsetStr = address,
                            .valueStr = patchValue,
                            .targetStr = targetStr,
                            .sizeStr = sizeStr,
                            .littleEndian = littleEndian,
                            .patchMask = patchMask,
                            .maskOffset = maskOffsetValue,
                        };
                        MemoryPatcher::PatchMemory(patch);
                    }
                }
            }
        }
    } else {
        LOG_ERROR(Loader, "Could not parse patch XML: {}", result.description());
    }
}

namespace {

/// NVIDIA's DLSS files sit in dlss\ next to the exe; with settings.ini fsr3 (INFAMOUS_UPSCALER =
/// fsr3) AMD's amd_fidelityfx_loader_vk.dll next to it upscales instead (render/vulkan/vk_fsr3.h).
bool DlssFilesPresent() {
    static const bool present = [] {
        wchar_t exe[MAX_PATH];
        const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
        if (n == 0 || n >= MAX_PATH) {
            return false;
        }
        const auto dir = std::filesystem::path{exe}.parent_path();
        std::error_code ec;
        const char* upscaler = std::getenv("INFAMOUS_UPSCALER");
        if (upscaler && std::string_view{upscaler} == "fsr3") {
            return std::filesystem::is_regular_file(dir / "amd_fidelityfx_loader_vk.dll", ec);
        }
        return std::filesystem::is_regular_file(dir / "dlss" / "sl.interposer.dll", ec);
    }();
    return present;
}

/// DLSS upscaling (settings.ini dlss = quality, balanced or performance): the game renders this
/// share of the window per side, and DLSS upscales it (render/vulkan/vk_dlss.h).
/// Quality used to keep the game's own 1920x1080, which in a 1080p window is DLAA's cost for
/// DLSS's name. ultra_performance is performance: its third of a 1080p or 1440p window is under
/// the 854x480 floor (and froze the picture when switched to while playing). DLAA renders the
/// whole window (the game's own 1080p stretched to a 1440p screen left the HUD soft).
float DlssRenderScaleFor(std::string_view mode) {
    return mode == "quality"                                      ? 2.0f / 3.0f
           : mode == "balanced"                                   ? 0.58f
           : mode == "performance" || mode == "ultra_performance" ? 0.5f
           : mode == "dlaa" || mode == "true"                     ? 1.0f
                                                                  : 0.0f;
}

/// The render size for a share of the window (DLSS) or of the game's 1920x1080 frame: even, 16:9
/// like the game's frame.
/// The width DLSS really outputs, once the presenter has a frame (RefitDlssRenderSize).
std::atomic<u32> g_dlss_output_width{0};
/// The DLSS share of the output last written into the game's size code (0 = none / not DLSS).
std::atomic<float> g_dlss_scale_written{0.0f};

std::pair<u32, u32> RenderSizeFor(float scale, bool for_dlss) {
    u32 out_width = 1920;
    if (for_dlss) {
        out_width = g_dlss_output_width.load(std::memory_order_relaxed);
        if (out_width == 0) {
            out_width = EmulatorSettings.GetWindowWidth();
            if (EmulatorSettings.IsFullScreen()) {
                out_width = static_cast<u32>(GetSystemMetrics(SM_CXSCREEN));
            }
        }
    }
    // DLSS: never under 854x480. The game keeps its quarter-size effect buffers at 480x270 or
    // more (eboot 0x1f0e39), so a smaller frame (Ultra Performance's 640x360 in a 1080p window)
    // draws reflections and lighting out of step: large white and black blocks.
    const u32 min_width = for_dlss ? 854 : 320;
    // DLSS: up to 2560 wide (the community's 2560x1440 patch shows the game's buffers take it;
    // its display size stays 1920x1080, which the presenter doesn't show while DLSS runs). DLAA
    // in a 1440p screen is then native 1440p and the HUD, drawn at the render size, sharp;
    // capped at 1920 it was 1080p stretched. A 4K screen's Quality renders 2560x1440.
    const u32 max_width = for_dlss ? 2560 : 1920;
    const u32 width =
        std::clamp<u32>(static_cast<u32>(out_width * scale) & ~1u, min_width, max_width);
    const u32 height = std::max<u32>((width * 9 / 16) & ~1u, 180);
    return {width, height};
}

float DlssRenderScale() {
    const char* v = std::getenv("INFAMOUS_DLSS");
    return v ? DlssRenderScaleFor(v) : 0.0f;
}

/// Where the game sets its render size, found before anything is patched, so the size can be
/// changed while it runs. The per-frame function at eboot 0x1f0be0 (CUSA00004) recomputes every
/// render and display size from these immediates when its cached display flags change (the PS4
/// Pro / HDR output switch), re-registers its video out buffers and flags the change; the
/// function at 0x1eff00 sets the sizes once at start.
struct RenderSizeSites {
    uintptr_t init_width{};  ///< 0x780 of the start-up store to +0xc
    uintptr_t init_height{}; ///< 0x438 of the store to +0x10
    uintptr_t display_width{};
    uintptr_t width{};
    uintptr_t display_height{};
    uintptr_t height{};
    uintptr_t cmov_width{};  ///< cmove ebx, esi: Pro / base display width choice
    uintptr_t cmov_height{}; ///< cmove ecx, edi
    uintptr_t state{};       ///< The renderer object; +0xdf0f08 caches a display flag.
    bool found{};
};
RenderSizeSites g_size_sites;

void FindRenderSizeSites() {
    auto& s = g_size_sites;
    s.init_width = PatternScan("80 07 00 00 C7 43 10");
    s.init_height = PatternScan("38 04 00 00 C7 03");
    s.display_width = PatternScan("00 0F 00 00 BE");
    s.width = PatternScan("80 07 00 00 B8");
    s.display_height = PatternScan("70 08 00 00 BF");
    s.height = PatternScan("38 04 00 00 BA");
    s.cmov_width = PatternScan("0F 44 DE 0F 44");
    s.cmov_height = PatternScan("0F 44 CF 0F 44");
    // lea rdi, [rip + renderer]; xor ecx, 1; shr eax, cl (right after the sizes are stored).
    if (const uintptr_t lea = PatternScan("48 8D 3D ?? ?? ?? ?? 83 F1 01 D3 E8")) {
        s32 disp;
        std::memcpy(&disp, reinterpret_cast<const void*>(lea + 3), sizeof(disp));
        s.state = lea + 7 + static_cast<intptr_t>(disp);
    }
    s.found = s.init_width && s.init_height && s.display_width && s.width && s.display_height &&
              s.height && s.cmov_width && s.cmov_height && s.state;
    if (!s.found) {
        LOG_WARNING(Loader, "Render size: not all of the game's size settings found, the DLSS "
                            "mode changes when the game starts only");
    }
}

/// Writes code bytes while the game runs.
void WriteCode(uintptr_t address, const void* bytes, size_t size) {
    DWORD old = 0;
    void* p = reinterpret_cast<void*>(address);
    if (!VirtualProtect(p, size, PAGE_EXECUTE_READWRITE, &old)) {
        LOG_ERROR(Loader, "Render size: can't write the game's code at {:#x}", address);
        return;
    }
    std::memcpy(p, bytes, size);
    VirtualProtect(p, size, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, size);
}

void WriteU32(uintptr_t address, u32 value) {
    WriteCode(address, &value, sizeof(value));
}

/// The game's render size for a scale of the output (0 = its own 1920x1080, unpatched).
void WriteRenderSize(float scale, bool for_dlss) {
    const auto& s = g_size_sites;
    g_dlss_scale_written.store(for_dlss ? scale : 0.0f, std::memory_order_relaxed);
    if (scale == 0.0f) {
        // The game's own code: 1920x1080, 3840x2160 display on a PS4 Pro.
        constexpr std::array<u8, 3> cmove_ebx_esi{0x0F, 0x44, 0xDE};
        constexpr std::array<u8, 3> cmove_ecx_edi{0x0F, 0x44, 0xCF};
        WriteU32(s.init_width, 1920);
        WriteU32(s.init_height, 1080);
        WriteU32(s.display_width, 3840);
        WriteU32(s.width, 1920);
        WriteU32(s.display_height, 2160);
        WriteU32(s.height, 1080);
        WriteCode(s.cmov_width, cmove_ebx_esi.data(), 3);
        WriteCode(s.cmov_height, cmove_ecx_edi.data(), 3);
        return;
    }
    const auto [width, height] = RenderSizeFor(scale, for_dlss);
    constexpr std::array<u8, 3> nops{0x90, 0x90, 0x90};
    WriteU32(s.init_width, width);
    WriteU32(s.init_height, height);
    WriteU32(s.display_width, 1920);
    WriteU32(s.width, width);
    WriteU32(s.display_height, 1080);
    WriteU32(s.height, height);
    WriteCode(s.cmov_width, nops.data(), 3);
    WriteCode(s.cmov_height, nops.data(), 3);
}

/// settings.ini render_resolution = 50 to 99 (percent per side) without DLSS: the game renders
/// that share of its 1920x1080 frame and scales it up itself, for GPUs that can't keep up with
/// 1080p (a GTX 1650 took 20-26 ms a frame, and 90-108 ms in heavy scenes).
float LowerRenderScale() {
    const char* v = std::getenv("INFAMOUS_RENDER_SCALE");
    if (!v) {
        return 0.0f;
    }
    const int percent = std::atoi(v);
    return percent >= 50 && percent < 100 ? static_cast<float>(percent) / 100.0f : 0.0f;
}

/// The render resolution patch, made for any size: the four places the game sets its width
/// and height, as the community's fixed-size patches do (InfamousSecondSon.xml, "Render
/// resolution 1280x720" and the others), for DLSS's share of the window, or without DLSS for
/// render_resolution's share of the game's 1920x1080.
void ApplyDlssRenderResolution() {
    // Found while the code is still the game's own, for DLSS mode changes while playing.
    FindRenderSizeSites();
    const char* dlss = std::getenv("INFAMOUS_DLSS");
    const bool dlss_on = DlssFilesPresent() && dlss && dlss[0] != '0';
    // Without NVIDIA's DLLs nothing would scale the smaller frame back up.
    float scale = dlss_on ? DlssRenderScale() : 0.0f;
    const bool for_dlss = scale != 0.0f;
    if (!for_dlss && !dlss_on) {
        scale = LowerRenderScale();
    }
    if (scale == 0.0f) {
        return;
    }
    const auto [width, height] = RenderSizeFor(scale, for_dlss);
    if (g_size_sites.found) {
        WriteRenderSize(scale, for_dlss);
        LOG_INFO(Loader, "{} render resolution {}x{} ({:.0f}% per side)",
                 for_dlss ? "DLSS" : "Lower", width, height, scale * 100.0f);
        return;
    }
    const u32 out_width = 1920;
    const u32 out_height = 1080;
    const auto dword = [](u32 value) {
        return fmt::format("{:02X}{:02X}{:02X}{:02X}", value & 0xFF, (value >> 8) & 0xFF,
                           (value >> 16) & 0xFF, (value >> 24) & 0xFF);
    };
    // Not named "Render resolution ...": PatchMemory leaves those out while DLSS is on.
    const std::string name =
        fmt::format("{} render resolution {}x{}", for_dlss ? "DLSS" : "Lower", width, height);
    const std::array<std::pair<const char*, std::string>, 8> lines{{
        {"80 07 00 00 C7 43 10", dword(width)},
        {"38 04 00 00 C7 03", dword(height)},
        {"00 0F 00 00 BE", dword(1920)},
        {"80 07 00 00 B8", dword(width)},
        {"70 08 00 00 BF", dword(1080)},
        {"38 04 00 00 BA", dword(height)},
        {"0F 44 DE 0F 44", "909090"},
        {"0F 44 CF 0F 44", "909090"},
    }};
    for (const auto& [pattern, value] : lines) {
        PatchMemory(patchInfo{
            .gameSerial = "*",
            .modNameStr = name,
            .offsetStr = pattern,
            .valueStr = value,
            .littleEndian = false,
            .patchMask = PatchMask::Mask,
            .maskOffset = 0,
        });
    }
    LOG_INFO(Loader, "{} for a {}x{} {} ({:.0f}% per side)", name, out_width, out_height,
             for_dlss ? "window" : "frame", scale * 100.0f);
}

/// inFAMOUS Second Son waits under 501 us by spinning on the time stamp counter, longer ones
/// with sceKernelUsleep (two copies of the function, at 0x53b200 and 0x53b2b0 in CUSA00004 and
/// CUSA00223). Its main thread polls GPU fences that way, ~43% of its time on a 20-thread CPU.
/// With 8 threads or fewer the spinning takes a core from the GPU command and draw threads, so
/// there the short waits sleep too (the jb to the spin loop becomes two nops). The sleep may
/// run ~0.5 ms over, which a big CPU would lose for nothing. INFAMOUS_GAME_SPIN_SLEEP=0/1
/// forces it off/on.
void ApplySpinWaitSleep() {
    const char* env = std::getenv("INFAMOUS_GAME_SPIN_SLEEP");
    const u32 threads = std::thread::hardware_concurrency();
    const bool on = env ? env[0] == '1' : (threads != 0 && threads <= 8);
    if (!on) {
        return;
    }
    // cmp ebx, 501; jb spin; mov edi, ebx; add rsp, 8; pop rbx; pop rbp; jmp sceKernelUsleep
    constexpr std::string_view Pattern = "81 FB F5 01 00 00 72 0D 89 DF 48 83 C4 08 5B 5D E9";
    u32 patched = 0;
    // Each patched copy no longer matches, so the next scan finds the next one.
    for (; patched < 2; ++patched) {
        const uintptr_t found = PatternScan(std::string{Pattern});
        if (found == 0) {
            break;
        }
        std::memset(reinterpret_cast<void*>(found + 6), 0x90, 2);
    }
    LOG_INFO(Loader, "Game's short waits: {} of 2 spin loops made to sleep ({} CPU threads)",
             patched, threads);
}

/// The game reads its particle control blocks (survivor counts, lights, collision) right after
/// it kicks the frame's particle work, so its main thread waited for the GPU mid-frame: about
/// half its time. Moved to the start of the next frame, just before they are used (the method
/// of the axylpup fork, particles one frame late): a cave in the unused function at 0x3ee160
/// calls the read (0x3edef0) and the collision join (0x3ee470), the main loop jumps to it at
/// 0x29cc89 and the old read at 0x29cd1e becomes a nop. Back from the cave the loop calls
/// ParticleArenaDiscardHook, so the arena half the frame refills is not copied back first.
/// Refused unless every byte matches. INFAMOUS_PARTICLE_LATE_READ=0 turns it off.
void ApplyParticleLateRead() {
    const char* env = std::getenv("INFAMOUS_PARTICLE_LATE_READ");
    if (env && env[0] == '0') {
        LOG_INFO(Loader, "Particle late read: off");
        return;
    }
    struct Bytes {
        u64 offset;
        std::vector<u8> bytes;
    };
    const std::vector<Bytes> original = {
        {0x3ee160, {0x55, 0x48, 0x89, 0xe5, 0x53, 0x50, 0x48, 0x8b, 0x5f, 0x58, 0xeb, 0x13,
                    0x0f, 0x1f, 0x40, 0x00, 0x48, 0x89, 0xdf, 0xe8, 0x58, 0x5d, 0x00, 0x00,
                    0x48, 0x8b, 0x9b, 0xb0, 0x00, 0x00, 0x00, 0x48, 0x85, 0xdb, 0x75, 0xec,
                    0x48, 0x83, 0xc4, 0x08, 0x5b, 0x5d, 0xc3, 0x90, 0x90, 0x90, 0x90, 0x90}},
        {0x29cc84, {0xe8, 0x47, 0xec, 0x17, 0x00, 0x48, 0x8d, 0x05, 0x40, 0xf0, 0xc7,
                    0x00, 0x48, 0x8d, 0x3d, 0x79, 0x1e, 0xaa, 0x07, 0x48, 0x8b, 0xb0,
                    0xa0, 0xdc, 0x01, 0x00, 0xe8, 0x2d, 0x1b, 0x15, 0x00}},
        {0x29cd14, {0x48, 0x8d, 0x1d, 0xf5, 0x1d, 0xaa, 0x07, 0x48, 0x89, 0xdf, 0xe8, 0xcd, 0x11,
                    0x15, 0x00}},
        {0x29cd53, {0x48, 0x89, 0xdf, 0xe8, 0x15, 0x17, 0x15, 0x00}},
    };
    for (const auto& o : original) {
        const auto* live = reinterpret_cast<const u8*>(g_eboot_address + o.offset);
        if (std::memcmp(live, o.bytes.data(), o.bytes.size()) != 0) {
            LOG_WARNING(Loader, "Particle late read: not applied, the game's code differs at {:#x}",
                        o.offset);
            return;
        }
    }
    // Cave: lea rbx,[arena]; mov rdi,rbx; call 0x3edef0; mov rdi,rbx; call 0x3ee470;
    // lea rax,[renderer]; mov rdi,rbx; mov rsi,[rax+0x1dca0]; jmp 0x29cc8e
    std::vector<u8> cave = {0x48, 0x8d, 0x1d, 0xa9, 0x09, 0x95, 0x07, 0x48, 0x89, 0xdf, 0xe8,
                            0x81, 0xfd, 0xff, 0xff, 0x48, 0x89, 0xdf, 0xe8, 0xf9, 0x02, 0x00,
                            0x00, 0x48, 0x8d, 0x05, 0x52, 0xdb, 0xb2, 0x00, 0x48, 0x89, 0xdf,
                            0x48, 0x8b, 0xb0, 0xa0, 0xdc, 0x01, 0x00, 0xe9, 0x01, 0xeb, 0xea,
                            0xff};
    // 0x29cc89: jmp cave; then at 0x29cc8e: push rdi; push rsi; movabs rax, hook; call rax;
    // pop rsi; pop rdi -> 0x29cc9e = call 0x3ee7d0 (the arena refill). The stack stays aligned
    // as at the original call (two pushes), and the hook keeps the callee-saved registers.
    const u64 hook = reinterpret_cast<u64>(&Render::ParticleArenaDiscardHook);
    std::vector<u8> jump = {0xe9, 0xd2, 0x14, 0x15, 0x00, 0x57, 0x56, 0x48, 0xb8};
    for (int i = 0; i < 8; ++i) {
        jump.push_back(static_cast<u8>(hook >> (8 * i)));
    }
    jump.insert(jump.end(), {0xff, 0xd0, 0x5e, 0x5f});
    ASSERT(jump.size() == 21);
    WriteCode(g_eboot_address + 0x3ee160, cave.data(), cave.size());
    WriteCode(g_eboot_address + 0x29cc89, jump.data(), jump.size());
    static constexpr u8 nop5[] = {0x0f, 0x1f, 0x44, 0x00, 0x00};
    WriteCode(g_eboot_address + 0x29cd1e, nop5, sizeof(nop5));
    LOG_INFO(Loader, "Particle late read: particle results read at the next frame's start, "
                     "dead arena halves not copied back");
}

/// The particles' CPU update (0x3fed00, esi = how many) allocates count * stride and copies them
/// without a check: a count read back wrong from the GPU asked for 873 MB, got no memory and took
/// every job thread down (11-25, once in about 20 runs). Past 262144 the update does nothing that
/// frame, as it does for none. Refused unless the bytes match.
void ApplyParticleCountGuard() {
    constexpr u64 Site = 0x3fed2b;
    static constexpr u8 original[] = {0x45, 0x85, 0xe4, 0x49, 0x8b, 0x00};
    const auto address = g_eboot_address + Site;
    if (std::memcmp(reinterpret_cast<const void*>(address), original, sizeof(original)) != 0) {
        LOG_WARNING(Loader, "Particle count guard: not applied, the game's code differs");
        return;
    }
    u8* const cave = Core::AllocateTrampolineSpace(reinterpret_cast<const void*>(address), 64);
    if (!cave) {
        LOG_WARNING(Loader, "Particle count guard: no trampoline space");
        return;
    }
    // cmp r12d,0x40000; jbe +9; xor r12d,r12d; inc dword [rip+27] (cave + 48);
    // test r12d,r12d; mov rax,[r8]; jmp back (the canary's store, then the je on none).
    std::vector<u8> code = {0x41, 0x81, 0xfc, 0x00, 0x00, 0x04, 0x00, 0x76, 0x09, 0x45, 0x31, 0xe4,
                            0xff, 0x05, 30,   0x00, 0x00, 0x00, 0x45, 0x85, 0xe4, 0x49, 0x8b, 0x00,
                            0xe9};
    const s64 back = static_cast<s64>(address + sizeof(original)) -
                     reinterpret_cast<s64>(cave + code.size() + 4);
    const s64 there = reinterpret_cast<s64>(cave) - static_cast<s64>(address + 5);
    if (back < INT32_MIN || back > INT32_MAX || there < INT32_MIN || there > INT32_MAX) {
        LOG_WARNING(Loader, "Particle count guard: cave out of jump range");
        return;
    }
    for (int i = 0; i < 4; ++i) {
        code.push_back(static_cast<u8>(static_cast<u32>(back) >> (8 * i)));
    }
    std::memset(cave, 0, 64);
    std::memcpy(cave, code.data(), code.size());
    g_particle_counts_refused = reinterpret_cast<const volatile u32*>(cave + 48);
    std::vector<u8> jump = {0xe9};
    for (int i = 0; i < 4; ++i) {
        jump.push_back(static_cast<u8>(static_cast<u32>(there) >> (8 * i)));
    }
    jump.push_back(0x90);
    WriteCode(address, jump.data(), jump.size());
    LOG_INFO(Loader, "Particle count guard: on");
}

/// The game's level-of-detail distance scale (settings.ini lod_detail): models, lights and small
/// objects keep their detail and fade out at the game's distances times it. The camera's scale
/// (camera +0x608 -> +0x5a8, read by 0x584280 for the mesh draw lists at 0x197d9a / 0x19cfdd /
/// 0x19fc97, the lights at 0x198e32 and a distance cull at 0x438400) is set at 0x581072 and
/// 0x5811e9: the field-of-view term, times the render settings' +0x9c (0xe87aa0), times a per-mode
/// table entry (0xda08c0 + 20 * [0xf39978]). Each tail is rewritten to the same work in fewer bytes
/// (rip-relative reads in place of the leas) and one more multiply, by a float in the padding
/// after the first (0x5810b8). Refused unless every byte matches.
constexpr u64 LodScaleSites[] = {0x581072, 0x5811e9};
constexpr u64 LodScaleFloat = 0x5810b8;
bool g_lod_patched = false;

float LodScaleFromEnv() {
    const char* env = std::getenv("INFAMOUS_LOD_SCALE");
    const float scale = env ? static_cast<float>(std::atof(env)) : 1.0f;
    return scale >= 0.25f && scale <= 4.0f ? scale : 1.0f;
}

void ApplyLodScale() {
    const float scale = LodScaleFromEnv();
    // lea rax,[rip+X]; lea rcx,[rip+Y]; vmovss xmm0,[rbx+0x5a8]; vmulss xmm0,[rax+0x9c];
    // movsxd rax,[rcx+0x1dca8]; lea rcx,[rip+T]; lea rax,[rax+rax*4]; vmulss xmm0,[rcx+rax*4];
    // vmovss [rbx+0x5a8],xmm0 (61 bytes; the rip displacements differ per site).
    const std::array<std::array<u8, 61>, 2> original = {{
        {0x48, 0x8d, 0x05, 0x27, 0x6a, 0x90, 0x00, 0x48, 0x8d, 0x0d, 0x50, 0xac, 0x99, 0x00, 0xc5,
         0xfa, 0x10, 0x83, 0xa8, 0x05, 0x00, 0x00, 0xc5, 0xfa, 0x59, 0x80, 0x9c, 0x00, 0x00, 0x00,
         0x48, 0x63, 0x81, 0xa8, 0xdc, 0x01, 0x00, 0x48, 0x8d, 0x0d, 0x22, 0xf8, 0x81, 0x00, 0x48,
         0x8d, 0x04, 0x80, 0xc5, 0xfa, 0x59, 0x04, 0x81, 0xc5, 0xfa, 0x11, 0x83, 0xa8, 0x05, 0x00,
         0x00},
        {0x48, 0x8d, 0x05, 0xb0, 0x68, 0x90, 0x00, 0x48, 0x8d, 0x0d, 0xd9, 0xaa, 0x99, 0x00, 0xc5,
         0xfa, 0x10, 0x83, 0xa8, 0x05, 0x00, 0x00, 0xc5, 0xfa, 0x59, 0x80, 0x9c, 0x00, 0x00, 0x00,
         0x48, 0x63, 0x81, 0xa8, 0xdc, 0x01, 0x00, 0x48, 0x8d, 0x0d, 0xab, 0xf6, 0x81, 0x00, 0x48,
         0x8d, 0x04, 0x80, 0xc5, 0xfa, 0x59, 0x04, 0x81, 0xc5, 0xfa, 0x11, 0x83, 0xa8, 0x05, 0x00,
         0x00},
    }};
    static constexpr u8 padding[4] = {0x90, 0x90, 0x90, 0x90};
    for (size_t i = 0; i < original.size(); ++i) {
        const auto* live = reinterpret_cast<const u8*>(g_eboot_address + LodScaleSites[i]);
        if (std::memcmp(live, original[i].data(), original[i].size()) != 0) {
            LOG_WARNING(Loader, "Level of detail: not applied, the game's code differs at {:#x}",
                        LodScaleSites[i]);
            return;
        }
    }
    if (std::memcmp(reinterpret_cast<const u8*>(g_eboot_address + LodScaleFloat), padding, 4) !=
        0) {
        LOG_WARNING(Loader, "Level of detail: not applied, no room for the scale at {:#x}",
                    LodScaleFloat);
        return;
    }
    WriteCode(g_eboot_address + LodScaleFloat, &scale, sizeof(scale));
    constexpr u64 SettingsScale = 0xe87aa0 + 0x9c;
    constexpr u64 ModeIndex = 0xf39978;
    constexpr u64 ModeTable = 0xda08c0;
    for (const u64 site : LodScaleSites) {
        std::vector<u8> code;
        const auto rip32 = [&](u64 target, u64 next) {
            const s32 disp = static_cast<s32>(static_cast<s64>(target) - static_cast<s64>(next));
            for (int b = 0; b < 4; ++b) {
                code.push_back(static_cast<u8>(static_cast<u32>(disp) >> (8 * b)));
            }
        };
        code.insert(code.end(), {0xc5, 0xfa, 0x10, 0x83, 0xa8, 0x05, 0x00, 0x00}); // vmovss xmm0,[rbx+0x5a8]
        code.insert(code.end(), {0xc5, 0xfa, 0x59, 0x05}); // vmulss xmm0,xmm0,[rip+settings]
        rip32(SettingsScale, site + code.size() + 4);
        code.insert(code.end(), {0x48, 0x63, 0x05}); // movsxd rax,[rip+mode]
        rip32(ModeIndex, site + code.size() + 4);
        code.insert(code.end(), {0x48, 0x8d, 0x0d}); // lea rcx,[rip+table]
        rip32(ModeTable, site + code.size() + 4);
        code.insert(code.end(), {0x48, 0x8d, 0x04, 0x80}); // lea rax,[rax+rax*4]
        code.insert(code.end(), {0xc5, 0xfa, 0x59, 0x04, 0x81}); // vmulss xmm0,xmm0,[rcx+rax*4]
        code.insert(code.end(), {0xc5, 0xfa, 0x59, 0x05}); // vmulss xmm0,xmm0,[rip+lod_detail]
        rip32(LodScaleFloat, site + code.size() + 4);
        code.insert(code.end(), {0xc5, 0xfa, 0x11, 0x83, 0xa8, 0x05, 0x00, 0x00}); // vmovss [rbx+0x5a8],xmm0
        code.insert(code.end(), {0x66, 0x0f, 0x1f, 0x44, 0x00, 0x00}); // 6-byte nop
        ASSERT(code.size() == 61);
        WriteCode(g_eboot_address + site, code.data(), code.size());
    }
    g_lod_patched = true;
    LOG_INFO(Loader, "Level of detail: the game's model and light distances x{:.2f}", scale);
}

} // Anonymous namespace

bool SetDlssModeLive(std::string_view mode) {
    const auto& s = g_size_sites;
    if (!s.found) {
        return false;
    }
    const float scale = DlssRenderScaleFor(mode);
    WriteRenderSize(scale, true);
    // A display flag the per-frame function caches, flipped: it sees the display mode change at
    // the game's next frame and switches to the size just written, as on a PS4 Pro.
    auto* cached = reinterpret_cast<volatile u8*>(s.state + 0xdf0f08);
    *cached = *cached ^ 1;
    if (scale == 0.0f) {
        LOG_INFO(Loader, "DLSS {}: the game's own 1920x1080 from its next frame", mode);
    } else {
        const auto [width, height] = RenderSizeFor(scale, true);
        LOG_INFO(Loader, "DLSS {}: render resolution {}x{} from the game's next frame", mode,
                 width, height);
    }
    return true;
}

bool RefitDlssRenderSize(unsigned int output_width) {
    if (output_width == 0 ||
        g_dlss_output_width.exchange(output_width, std::memory_order_relaxed) == output_width) {
        return false;
    }
    const auto& s = g_size_sites;
    const float scale = g_dlss_scale_written.load(std::memory_order_relaxed);
    if (!s.found || scale == 0.0f) {
        return false;
    }
    const auto [width, height] = RenderSizeFor(scale, true);
    u32 current;
    std::memcpy(&current, reinterpret_cast<const void*>(s.width), sizeof(current));
    if (current == width) {
        return false;
    }
    WriteRenderSize(scale, true);
    auto* cached = reinterpret_cast<volatile u8*>(s.state + 0xdf0f08);
    *cached = *cached ^ 1;
    LOG_INFO(Loader, "DLSS render resolution {}x{} for the {} wide output, from the game's next "
                     "frame",
             width, height, output_width);
    return true;
}

bool SetRenderScaleLive(int percent) {
    const auto& s = g_size_sites;
    if (!s.found) {
        return false;
    }
    const float scale = percent >= 50 && percent < 100 ? percent / 100.0f : 0.0f;
    WriteRenderSize(scale, false);
    auto* cached = reinterpret_cast<volatile u8*>(s.state + 0xdf0f08);
    *cached = *cached ^ 1;
    LOG_INFO(Loader, "Render resolution {}% from the game's next frame", scale == 0.0f ? 100 : percent);
    return true;
}

bool SetLodScaleLive(float scale) {
    if (!g_lod_patched) {
        return false;
    }
    scale = std::clamp(scale, 0.25f, 4.0f);
    WriteCode(g_eboot_address + LodScaleFloat, &scale, sizeof(scale));
    LOG_INFO(Loader, "Level of detail: the game's model and light distances x{:.2f}", scale);
    return true;
}

void OnGameLoaded() {    std::filesystem::path patch_dir = Common::FS::GetUserPath(Common::FS::PathType::PatchesDir);
    if (!patch_file.empty()) {

        auto file_path = (patch_dir / patch_file).native();
        if (std::filesystem::exists(patch_file)) {
            ApplyPatchesFromXML(patch_file);
        } else {
            ApplyPatchesFromXML(file_path);
        }
    } else if (EmulatorState::GetInstance()->IsAutoPatchesLoadEnabled()) {
        for (auto const& repo : std::filesystem::directory_iterator(patch_dir)) {
            if (!repo.is_directory()) {
                continue;
            }

            const auto files_json_path = repo.path() / "files.json";

            if (!std::filesystem::is_regular_file(files_json_path)) {
                LOG_ERROR(Loader, "The folder '{}' does not contain the files.json file.",
                          repo.path().filename().string());
                continue;
            }

            std::ifstream json_file{files_json_path};
            nlohmann::json available_patches;

            if (!json_file.is_open()) {
                LOG_ERROR(Loader, "Could not open patch index: {}", files_json_path.string());
                continue;
            }

            try {
                available_patches = nlohmann::json::parse(json_file);
            } catch (const nlohmann::json::parse_error& e) {
                LOG_ERROR(Loader, "Could not parse patch index {}: {}", files_json_path.string(),
                          e.what());
                continue;
            }

            std::filesystem::path game_patch_file;
            for (auto const& [filename, serials] : available_patches.items()) {
                if (std::find(serials.begin(), serials.end(), g_game_serial) != serials.end()) {
                    game_patch_file = repo.path() / filename;
                    break;
                }
            }
            if (std::filesystem::exists(game_patch_file)) {
                ApplyPatchesFromXML(game_patch_file);
            }
        }
    }
    ApplyDlssRenderResolution();
    if (g_game_serial == "CUSA00004" || g_game_serial == "CUSA00223") {
        ApplySpinWaitSleep();
        ApplyParticleLateRead();
        ApplyParticleCountGuard();
        ApplyLodScale();
    }
    ApplyPendingPatches();
}

void AddPatchToQueue(const patchInfo& patchToAdd) {
    if (patches_applied) {
        PatchMemory(patchToAdd);
        return;
    }
    pending_patches.push_back(patchToAdd);
}

void ApplyPendingPatches() {
    patches_applied = true;
    for (size_t i = 0; i < pending_patches.size(); ++i) {
        const patchInfo& currentPatch = pending_patches[i];

        if (currentPatch.gameSerial != "*" && currentPatch.gameSerial != g_game_serial)
            continue;

        PatchMemory(currentPatch);
    }

    pending_patches.clear();
}

void PatchMemory(const patchInfo& patch) {
    // DLSS works from the game's own 1920x1080 frame (its buffers at the addresses vk_dlss.h
    // knows) and upscales it to the window: a render resolution patch is left out while it is on
    // (settings.ini dlss = false keeps the patch).
    if (patch.modNameStr.starts_with("Render resolution")) {
        const char* dlss = std::getenv("INFAMOUS_DLSS");
        if (DlssFilesPresent() && !(dlss && dlss[0] == '0')) {
            static bool logged = false;
            if (!std::exchange(logged, true)) {
                LOG_INFO(Loader, "Patch {} left out: DLSS renders from the game's 1080p frame",
                         patch.modNameStr);
            }
            return;
        }
    }

    // Send a request to modify the process memory.
    void* cheatAddress = nullptr;

    if (patch.patchMask == PatchMask::None) {
        if (patch.isOffset) {
            cheatAddress =
                reinterpret_cast<void*>(g_eboot_address + std::stoi(patch.offsetStr, 0, 16));
        } else {
            cheatAddress = reinterpret_cast<void*>(g_eboot_address +
                                                   (std::stoi(patch.offsetStr, 0, 16) - 0x400000));
        }
    }

    if (patch.patchMask == PatchMask::Mask) {
        cheatAddress = reinterpret_cast<void*>(PatternScan(patch.offsetStr) + patch.maskOffset);
    }

    if (patch.patchMask == PatchMask::Mask_Jump32) {
        int jumpSize = std::stoi(patch.sizeStr);

        constexpr int MAX_PATTERN_LENGTH = 256;
        if (jumpSize < 5) {
            LOG_ERROR(Loader, "Jump size must be at least 5 bytes");
            return;
        }
        if (jumpSize > MAX_PATTERN_LENGTH) {
            LOG_ERROR(Loader, "Jump size must be no more than {} bytes.", MAX_PATTERN_LENGTH);
            return;
        }

        // Find the base address using "Address"
        uintptr_t baseAddress = PatternScan(patch.offsetStr);
        if (baseAddress == 0) {
            LOG_ERROR(Loader, "PatternScan failed for mask_jump32 with pattern: {}",
                      patch.offsetStr);
            return;
        }
        uintptr_t patchAddress = baseAddress + patch.maskOffset;

        // Fills the original region (jumpSize bytes) with NOPs
        std::vector<u8> nopBytes(jumpSize, 0x90);
        std::memcpy(reinterpret_cast<void*>(patchAddress), nopBytes.data(), nopBytes.size());

        // Use "Target" to locate the start of the code cave
        uintptr_t jump_target = PatternScan(patch.targetStr);
        if (jump_target == 0) {
            LOG_ERROR(Loader, "PatternScan failed to Target with pattern: {}", patch.targetStr);
            return;
        }

        // Converts the Value attribute to a byte array (payload)
        std::vector<u8> payload;
        for (size_t i = 0; i < patch.valueStr.length(); i += 2) {
            std::string tempStr = patch.valueStr.substr(i, 2);
            const char* byteStr = tempStr.c_str();
            char* endPtr;
            unsigned int byteVal = std::strtoul(byteStr, &endPtr, 16);

            if (endPtr != byteStr + 2) {
                LOG_ERROR(Loader, "Invalid byte in Value: {}", patch.valueStr.substr(i, 2));
                return;
            }
            payload.push_back(static_cast<u8>(byteVal));
        }

        // Calculates the end of the code cave (where the return jump will be inserted)
        uintptr_t code_cave_end = jump_target + payload.size();

        // Write the payload to the code cave, from jump_target
        std::memcpy(reinterpret_cast<void*>(jump_target), payload.data(), payload.size());

        // Inserts the initial jump in the original region to divert to the code cave
        u8 jumpInstruction[5];
        jumpInstruction[0] = 0xE9;
        s32 relJump = static_cast<s32>(jump_target - patchAddress - 5);
        std::memcpy(&jumpInstruction[1], &relJump, sizeof(relJump));
        std::memcpy(reinterpret_cast<void*>(patchAddress), jumpInstruction,
                    sizeof(jumpInstruction));

        // Inserts jump back at the end of the code cave to resume execution after patching
        u8 jumpBack[5];
        jumpBack[0] = 0xE9;
        // Calculates the relative offset to return to the instruction immediately following the
        // overwritten region
        s32 target_return = static_cast<s32>((patchAddress + jumpSize) - (code_cave_end + 5));
        std::memcpy(&jumpBack[1], &target_return, sizeof(target_return));
        std::memcpy(reinterpret_cast<void*>(code_cave_end), jumpBack, sizeof(jumpBack));

        LOG_INFO(Loader,
                 "Applied Patch mask_jump32: {}, PatchAddress: {:#x}, JumpTarget: {:#x}, "
                 "CodeCaveEnd: {:#x}, JumpSize: {}",
                 patch.modNameStr, patchAddress, jump_target, code_cave_end, jumpSize);
        return;
    }

    if (cheatAddress == nullptr) {
        LOG_ERROR(Loader, "Failed to get address for patch {}", patch.modNameStr);
        return;
    }

    std::vector<unsigned char> bytePatch;

    for (size_t i = 0; i < patch.valueStr.length(); i += 2) {
        unsigned char byte = static_cast<unsigned char>(
            std::strtol(patch.valueStr.substr(i, 2).c_str(), nullptr, 16));

        bytePatch.push_back(byte);
    }

    if (patch.littleEndian) {
        std::reverse(bytePatch.begin(), bytePatch.end());
    }

    std::memcpy(cheatAddress, bytePatch.data(), bytePatch.size());

    LOG_INFO(Loader, "Applied patch: {}, Offset: {:#x}, Value: {}", patch.modNameStr,
             (uintptr_t)cheatAddress, patch.valueStr);
}

static std::vector<int32_t> PatternToByte(const std::string& pattern) {
    std::vector<int32_t> bytes;
    const char* start = pattern.data();
    const char* end = start + pattern.size();

    for (const char* current = start; current < end; ++current) {
        if (*current == '?') {
            ++current;
            if (*current == '?')
                ++current;
            bytes.push_back(-1);
        } else {
            bytes.push_back(strtoul(current, const_cast<char**>(&current), 16));
        }
    }

    return bytes;
}

uintptr_t PatternScan(const std::string& signature) {
    std::vector<int32_t> patternBytes = PatternToByte(signature);
    const auto scanBytes = static_cast<uint8_t*>((void*)g_eboot_address);

    const int32_t* sigPtr = patternBytes.data();
    const size_t sigSize = patternBytes.size();

    uint32_t foundResults = 0;
    for (uint32_t i = 0; i < g_eboot_image_size - sigSize; ++i) {
        bool found = true;
        for (uint32_t j = 0; j < sigSize; ++j) {
            if (scanBytes[i + j] != sigPtr[j] && sigPtr[j] != -1) {
                found = false;
                break;
            }
        }

        if (found) {
            foundResults++;
            return reinterpret_cast<uintptr_t>(&scanBytes[i]);
        }
    }

    return 0;
}

} // namespace MemoryPatcher
